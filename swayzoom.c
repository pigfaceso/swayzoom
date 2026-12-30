// swayzoom: Screen zoomer for sway / wlroots (Wayland).
// Freezes the screen (ext-image-copy-capture-v1), shows it fullscreen and lets you zoom with
// inertia, pan with momentum and use a flashlight. Rendering: GLES2, nearest filtering.
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "cursor-shape-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define MAX_OUTPUTS 16
// Feel. Overridable in ~/.config/swayzoom/config. min_scale < 1 shows black around a shrunken screenshot.
static double min_scale = 1.0, scroll_speed = 1.5, scale_friction = 4.0, drag_friction = 6.0,
	velocity_threshold = 15.0, flashlight_radius = 200.0, flashlight_radius_step = 250.0,
	flashlight_radius_friction = 10.0, flashlight_shadow = 0.8;

struct out {
	struct wl_output *wl;
	struct ext_image_copy_capture_session_v1 *session;
	struct ext_image_copy_capture_frame_v1 *frame;
	struct wl_buffer *buf;
	void *pixels;
	int32_t w, h;
	uint32_t fmt, transform;
	int have_fmt, state; // state: 0 pending, 1 ready, -1 failed
};

static struct out outs[MAX_OUTPUTS];
static int nouts;

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;
static struct wp_viewporter *viewporter;
static struct ext_output_image_capture_source_manager_v1 *src_mgr;
static struct ext_image_copy_capture_manager_v1 *cap_mgr;
static struct wp_cursor_shape_manager_v1 *cursor_mgr;

static struct wl_surface *surface;
static struct wp_viewport *viewport;
static struct wl_egl_window *egl_win;
static struct wp_cursor_shape_device_v1 *cursor_dev;
static struct out *cur;
static int running = 1, configured, dirty = 1;
static int32_t dw, dh; // surface size (logical) from configure; buffer is cur->w x cur->h

// Camera. All in buffer pixels: world point `pos` is drawn at the screen centre.
static double scale = 1, dscale, posx, posy, velx, vely, pivx, pivy;
// Input. Pointer in buffer pixels.
static double mx, my;
static int dragging, ctrl;
static uint32_t last_motion_ms;
// Flashlight.
static int fl_on;
static double fl_radius, fl_dradius, fl_shadow;

static GLint u_size, u_pos, u_scale, u_cursor, u_radius, u_shadow, u_bgr;

static void die(const char *msg) {
	fprintf(stderr, "swayzoom: %s\n", msg);
	exit(1);
}

static void noop() {}

// Screen sharing (e.g. xdg-desktop-portal-wlr with cursor embedded) makes sway draw a software
// cursor into the frame, so every capture contains it whatever options we pass. Hide it via IPC.
// shortcut: restores hide_cursor to 0 (sway default); a custom hide_cursor in the user's config is
// lost until `swaymsg reload`. Read it from `swaymsg -t get_config` if that matters.
static int cursor_hidden;
static void unhide_cursor(void) {
	if (cursor_hidden && system("swaymsg -q 'seat * hide_cursor 0'") != 0)
		fprintf(stderr, "swayzoom: could not restore sway cursor (run: swaymsg 'seat * hide_cursor 0')\n");
	cursor_hidden = 0;
}
static void hide_cursor(void) {
	if (!getenv("SWAYSOCK") || system("swaymsg -q 'seat * hide_cursor 1'") != 0)
		return; // not sway: nothing to do
	cursor_hidden = 1;
	atexit(unhide_cursor); // even if capture dies
	usleep(100 * 1000);    // 1 ms idle timeout fires, then sway renders a frame without the cursor
}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void reset_camera(void) {
	scale = 1;
	dscale = velx = vely = 0;
	posx = cur->w / 2.0;
	posy = cur->h / 2.0;
	dirty = 1;
}

static int animating(void) {
	return fabs(dscale) > 0.5 || (!dragging && hypot(velx, vely) > velocity_threshold) ||
	       fabs(fl_dradius) > 1.0 || fl_shadow != (fl_on ? flashlight_shadow : 0);
}

static void update(double dt) {
	double hw = cur->w / 2.0, hh = cur->h / 2.0;
	if (fabs(dscale) > 0.5) {
		// keep the world point under the pivot fixed while scale changes
		double p0x = (pivx - hw) / scale, p0y = (pivy - hh) / scale;
		scale = scale + dscale * dt;
		if (scale <= min_scale) {
			scale = min_scale;
			dscale = 0;
		}
		posx += p0x - (pivx - hw) / scale;
		posy += p0y - (pivy - hh) / scale;
		dscale -= dscale * dt * scale_friction;
	}
	if (!dragging && hypot(velx, vely) > velocity_threshold) {
		posx += velx * dt;
		posy += vely * dt;
		velx -= velx * dt * drag_friction;
		vely -= vely * dt * drag_friction;
	}
	if (fabs(fl_dradius) > 1.0) {
		fl_radius = fmax(fl_radius + fl_dradius * dt, 0);
		fl_dradius -= fl_dradius * dt * flashlight_radius_friction;
	}
	fl_shadow = fl_on ? fmin(fl_shadow + 6 * dt, flashlight_shadow) : fmax(fl_shadow - 6 * dt, 0);
	// keep the view inside the screenshot (drag and fling too: both render through here)
	double vw = hw / scale, vh = hh / scale;
	posx = vw >= hw ? hw : fmin(fmax(posx, vw), cur->w - vw); // zoomed out (min_scale < 1): centre
	posy = vh >= hh ? hh : fmin(fmax(posy, vh), cur->h - vh);
}

// ---- GL ----

static const char *vs_src =
	"attribute vec2 a;\n"
	"void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";
static const char *fs_src =
	"precision highp float;\n"
	"uniform sampler2D tex;\n"
	"uniform vec2 size, pos, cursor;\n"
	"uniform float scale, radius, shadow;\n"
	"uniform bool bgr;\n"
	"void main() {\n"
	"  vec2 p = vec2(gl_FragCoord.x, size.y - gl_FragCoord.y);\n"
	"  vec2 uv = (pos + (p - size * 0.5) / scale) / size;\n"
	"  vec3 c = vec3(0.0);\n"
	"  if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)))) {\n"
	"    vec4 t = texture2D(tex, uv);\n"
	"    c = bgr ? t.bgr : t.rgb;\n"
	"  }\n"
	"  if (distance(p, cursor) > radius) c *= 1.0 - shadow;\n"
	"  gl_FragColor = vec4(c, 1.0);\n"
	"}\n";

static GLuint compile(GLenum type, const char *src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		fprintf(stderr, "swayzoom: shader: %s\n", log);
		exit(1);
	}
	return s;
}

static void gl_init(void) {
	GLuint p = glCreateProgram();
	glAttachShader(p, compile(GL_VERTEX_SHADER, vs_src));
	glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs_src));
	glBindAttribLocation(p, 0, "a");
	glLinkProgram(p);
	GLint ok;
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok)
		die("shader link failed");
	glUseProgram(p);
	u_size = glGetUniformLocation(p, "size");
	u_pos = glGetUniformLocation(p, "pos");
	u_scale = glGetUniformLocation(p, "scale");
	u_cursor = glGetUniformLocation(p, "cursor");
	u_radius = glGetUniformLocation(p, "radius");
	u_shadow = glGetUniformLocation(p, "shadow");
	u_bgr = glGetUniformLocation(p, "bgr");

	static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);

	GLuint tex;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// Make `o` the displayed screenshot.
static void show(struct out *o) {
	cur = o;
	// wl_shm 32-bit formats are little-endian: XRGB8888 is B,G,R,X in memory, XBGR8888 is R,G,B,X
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, o->w, o->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, o->pixels);
	glUniform1i(u_bgr, o->fmt == WL_SHM_FORMAT_ARGB8888 || o->fmt == WL_SHM_FORMAT_XRGB8888);
	wl_egl_window_resize(egl_win, o->w, o->h, 0, 0);
	wp_viewport_set_destination(viewport, dw ? dw : o->w, dh ? dh : o->h);
	reset_camera();
}

static void render(void) {
	glViewport(0, 0, cur->w, cur->h);
	glUniform2f(u_size, cur->w, cur->h);
	glUniform2f(u_pos, posx, posy);
	glUniform1f(u_scale, scale);
	glUniform2f(u_cursor, mx, my);
	glUniform1f(u_radius, fl_radius);
	glUniform1f(u_shadow, fl_shadow);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ---- capture ----

static int fmt_ok(uint32_t f) {
	return f == WL_SHM_FORMAT_ARGB8888 || f == WL_SHM_FORMAT_XRGB8888 ||
	       f == WL_SHM_FORMAT_ABGR8888 || f == WL_SHM_FORMAT_XBGR8888;
}

static void frame_transform(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {
	(void)f;
	((struct out *)data)->transform = t;
}
static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f) {
	(void)f;
	((struct out *)data)->state = 1;
}
static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
	(void)f;
	fprintf(stderr, "swayzoom: capture failed (reason %u)\n", reason);
	((struct out *)data)->state = -1;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
	.transform = frame_transform,
	.damage = noop,
	.presentation_time = noop,
	.ready = frame_ready,
	.failed = frame_failed,
};

static void session_size(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
	(void)s;
	struct out *o = data;
	o->w = w;
	o->h = h;
}
static void session_shm_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
	(void)s;
	struct out *o = data;
	if (!o->have_fmt && fmt_ok(fmt)) {
		o->fmt = fmt;
		o->have_fmt = 1;
	}
}
static void session_done(void *data, struct ext_image_copy_capture_session_v1 *s) {
	struct out *o = data;
	if (o->buf || o->state)
		return; // constraints re-sent; we capture only once
	if (!o->have_fmt || o->w <= 0 || o->h <= 0) {
		fprintf(stderr, "swayzoom: output offers no usable shm format\n");
		o->state = -1;
		return;
	}
	int32_t stride = o->w * 4, size = stride * o->h;
	int fd = memfd_create("swayzoom", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0)
		die("cannot allocate capture buffer");
	o->pixels = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (o->pixels == MAP_FAILED)
		die("cannot map capture buffer");
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	o->buf = wl_shm_pool_create_buffer(pool, 0, o->w, o->h, stride, o->fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	o->frame = ext_image_copy_capture_session_v1_create_frame(s);
	ext_image_copy_capture_frame_v1_add_listener(o->frame, &frame_listener, o);
	ext_image_copy_capture_frame_v1_attach_buffer(o->frame, o->buf);
	ext_image_copy_capture_frame_v1_damage_buffer(o->frame, 0, 0, o->w, o->h);
	ext_image_copy_capture_frame_v1_capture(o->frame);
}
static void session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s) {
	(void)s;
	struct out *o = data;
	if (!o->state)
		o->state = -1;
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
	.buffer_size = session_size,
	.shm_format = session_shm_format,
	.dmabuf_device = noop,
	.dmabuf_format = noop,
	.done = session_done,
	.stopped = session_stopped,
};

// ---- window ----

static void wm_ping(void *data, struct xdg_wm_base *b, uint32_t serial) {
	(void)data;
	xdg_wm_base_pong(b, serial);
}
static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void xsurf_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
	(void)data;
	xdg_surface_ack_configure(xs, serial);
	wp_viewport_set_destination(viewport, dw ? dw : cur->w, dh ? dh : cur->h);
	configured = dirty = 1;
}
static const struct xdg_surface_listener xsurf_listener = {.configure = xsurf_configure};

static void top_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
	(void)data, (void)t, (void)states;
	if (w > 0 && h > 0) {
		dw = w;
		dh = h;
	}
}
static void top_close(void *data, struct xdg_toplevel *t) {
	(void)data, (void)t;
	running = 0;
}
static const struct xdg_toplevel_listener top_listener = {
	.configure = top_configure,
	.close = top_close,
	.configure_bounds = noop,
	.wm_capabilities = noop,
};

// We map with the first output's image, then switch to the image of the output sway put us on.
static void surf_enter(void *data, struct wl_surface *s, struct wl_output *wl) {
	(void)data, (void)s;
	for (int i = 0; i < nouts; i++)
		if (outs[i].wl == wl && outs[i].state == 1 && cur != &outs[i])
			show(&outs[i]);
}
static const struct wl_surface_listener surf_listener = {.enter = surf_enter, .leave = noop};

// ---- input ----

static void set_mouse(wl_fixed_t x, wl_fixed_t y) {
	mx = wl_fixed_to_double(x) * cur->w / (dw ? dw : cur->w);
	my = wl_fixed_to_double(y) * cur->h / (dh ? dh : cur->h);
}

// One wheel notch (or +/- key) = 1. Plain: smooth zoom toward the pointer. Ctrl: flashlight radius.
static void wheel_step(double notches) {
	if (ctrl) {
		fl_dradius += notches * flashlight_radius_step;
		return;
	}
	dscale += notches * scroll_speed;
	pivx = mx;
	pivy = my;
}

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	(void)data, (void)p, (void)s;
	set_mouse(x, y);
	if (cursor_dev)
		wp_cursor_shape_device_v1_set_shape(cursor_dev, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}
static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
	(void)data, (void)p;
	double ox = mx, oy = my;
	set_mouse(x, y);
	if (dragging) {
		double dx = (ox - mx) / scale, dy = (oy - my) / scale;
		posx += dx;
		posy += dy;
		double dt = fmax((time - last_motion_ms) / 1000.0, 1 / 240.0);
		velx = dx / dt;
		vely = dy / dt;
	}
	last_motion_ms = time;
	dirty = 1; // flashlight follows the pointer
}
static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
	(void)data, (void)p, (void)serial;
	// quit on release, so the window underneath never gets a stray release (e.g. a context menu)
	if (button == BTN_RIGHT && state == WL_POINTER_BUTTON_STATE_RELEASED)
		running = 0;
	if (button != BTN_LEFT)
		return;
	dragging = state == WL_POINTER_BUTTON_STATE_PRESSED;
	if (dragging || time - last_motion_ms > 50)
		velx = vely = 0; // held still before release: no fling
}
static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value) {
	(void)data, (void)p, (void)time;
	if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
		return;
	wheel_step(-wl_fixed_to_double(value) / 15.0); // sway: one wheel notch = 15
}
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
	(void)data, (void)p, (void)serial, (void)s;
	dragging = 0;
}
static const struct wl_pointer_listener ptr_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
};

static void kb_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
	(void)data, (void)k, (void)format, (void)size;
	close(fd);
}
static void kb_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
	(void)data, (void)k, (void)serial, (void)s;
	ctrl = 0;
}
// shortcut: raw evdev keycodes, so q/f/0/=/- follow physical QWERTY positions; use xkbcommon if layouts matter.
static void kb_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
	(void)data, (void)k, (void)serial, (void)time;
	int down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
	if (key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL)
		ctrl = down;
	if (!down)
		return;
	switch (key) {
	case KEY_ESC:
	case KEY_Q: running = 0; break;
	case KEY_0: reset_camera(); break;
	case KEY_F: fl_on = !fl_on; break;
	case KEY_EQUAL: // '+' is shift+'=' on most layouts
	case KEY_KPPLUS: wheel_step(1); break;
	case KEY_MINUS:
	case KEY_KPMINUS: wheel_step(-1); break;
	}
}
static const struct wl_keyboard_listener kb_listener = {
	.keymap = kb_keymap,
	.enter = noop,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = noop,
};

// shortcut: devices are taken once; hot-unplug of the only mouse/keyboard while zooming is not handled.
static void seat_caps(void *data, struct wl_seat *s, uint32_t caps) {
	(void)data;
	static struct wl_pointer *ptr;
	static struct wl_keyboard *kb;
	if (!ptr && (caps & WL_SEAT_CAPABILITY_POINTER)) {
		ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ptr, &ptr_listener, NULL);
		if (cursor_mgr)
			cursor_dev = wp_cursor_shape_manager_v1_get_pointer(cursor_mgr, ptr);
	}
	if (!kb && (caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
		kb = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(kb, &kb_listener, NULL);
	}
}
static const struct wl_seat_listener seat_listener = {.capabilities = seat_caps};

// ---- config ----

static const struct {
	const char *name;
	double *v, min, max;
} cfg[] = {
	{"min_scale", &min_scale, 0.01, 100},
	{"scroll_speed", &scroll_speed, 0, 100},
	{"scale_friction", &scale_friction, 0, 1000},
	{"drag_friction", &drag_friction, 0, 1000},
	{"velocity_threshold", &velocity_threshold, 0, 1e6},
	{"flashlight_radius", &flashlight_radius, 0, 1e5},
	{"flashlight_radius_step", &flashlight_radius_step, 0, 1e5},
	{"flashlight_radius_friction", &flashlight_radius_friction, 0, 1000},
	{"flashlight_shadow", &flashlight_shadow, 0, 1},
};

// $XDG_CONFIG_HOME (default ~/.config)/swayzoom/config: "name = value" per line, '#' starts a comment. No file: defaults.
// A bad line is reported and skipped, so a typo never stops swayzoom.
static void load_config(void) {
	const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	char path[4096], line[512];
	if (xdg && *xdg)
		snprintf(path, sizeof path, "%s/swayzoom/config", xdg);
	else if (home)
		snprintf(path, sizeof path, "%s/.config/swayzoom/config", home);
	else
		return;
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	for (int n = 1; fgets(line, sizeof line, f); n++) {
		char *hash = strchr(line, '#'), name[64], extra;
		double v;
		if (hash)
			*hash = 0;
		int k = sscanf(line, " %63[a-z_] = %lf %c", name, &v, &extra);
		if (k == EOF)
			continue; // blank or comment
		size_t i = 0;
		while (k == 2 && i < sizeof cfg / sizeof *cfg && strcmp(cfg[i].name, name))
			i++;
		if (k != 2)
			fprintf(stderr, "swayzoom: %s:%d: expected 'name = number'\n", path, n);
		else if (i == sizeof cfg / sizeof *cfg)
			fprintf(stderr, "swayzoom: %s:%d: unknown setting '%s'\n", path, n, name);
		else if (!(v >= cfg[i].min && v <= cfg[i].max)) // also rejects NaN
			fprintf(stderr, "swayzoom: %s:%d: %s must be in [%g, %g]\n", path, n, name, cfg[i].min, cfg[i].max);
		else
			*cfg[i].v = v;
	}
	fclose(f);
}

// ---- globals ----

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	(void)data, (void)ver;
#define BIND(var, type, v) \
	if (!strcmp(iface, type##_interface.name)) var = wl_registry_bind(r, name, &type##_interface, v)
	BIND(compositor, wl_compositor, 4);
	BIND(shm, wl_shm, 1);
	BIND(wm_base, xdg_wm_base, 1);
	BIND(viewporter, wp_viewporter, 1);
	BIND(src_mgr, ext_output_image_capture_source_manager_v1, 1);
	BIND(cap_mgr, ext_image_copy_capture_manager_v1, 1);
	BIND(cursor_mgr, wp_cursor_shape_manager_v1, 1);
#undef BIND
	if (!strcmp(iface, wl_seat_interface.name)) {
		// listen now: capabilities arrives during capture, before the window exists
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1); // v1: no axis_source/frame events
		wl_seat_add_listener(seat, &seat_listener, NULL);
	}
	if (!strcmp(iface, wl_output_interface.name) && nouts < MAX_OUTPUTS)
		outs[nouts++].wl = wl_registry_bind(r, name, &wl_output_interface, 1);
}
static const struct wl_registry_listener reg_listener = {.global = reg_global, .global_remove = noop};

int main(void) {
	load_config();
	fl_radius = flashlight_radius;
	struct wl_display *dpy = wl_display_connect(NULL);
	if (!dpy)
		die("cannot connect to Wayland display");
	wl_registry_add_listener(wl_display_get_registry(dpy), &reg_listener, NULL);
	wl_display_roundtrip(dpy);
	if (!compositor || !shm || !wm_base || !viewporter)
		die("compositor lacks wl_compositor v4 / wl_shm / xdg_wm_base / wp_viewporter");
	if (!src_mgr || !cap_mgr)
		die("compositor lacks ext-image-copy-capture-v1 (sway >= 1.11 needed)");
	if (!nouts)
		die("no outputs");

	// 1. freeze: capture every output before our window exists
	hide_cursor();
	for (int i = 0; i < nouts; i++) {
		struct ext_image_capture_source_v1 *src =
			ext_output_image_capture_source_manager_v1_create_source(src_mgr, outs[i].wl);
		outs[i].session = ext_image_copy_capture_manager_v1_create_session(cap_mgr, src, 0);
		ext_image_capture_source_v1_destroy(src);
		ext_image_copy_capture_session_v1_add_listener(outs[i].session, &session_listener, &outs[i]);
	}
	for (int i = 0; i < nouts; i++)
		while (!outs[i].state)
			if (wl_display_dispatch(dpy) < 0)
				die("display error during capture");
	for (int i = 0; i < nouts; i++) {
		if (outs[i].frame)
			ext_image_copy_capture_frame_v1_destroy(outs[i].frame);
		ext_image_copy_capture_session_v1_destroy(outs[i].session);
		if (!cur && outs[i].state == 1)
			cur = &outs[i];
	}
	unhide_cursor();
	if (!cur)
		die("could not capture any output");
	// shortcut: rotated/flipped outputs (transform != normal) are shown in buffer orientation; map
	// uv through the transform in the shader if anyone runs a rotated monitor.

	// 2. fullscreen window
	xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
	surface = wl_compositor_create_surface(compositor);
	wl_surface_add_listener(surface, &surf_listener, NULL);
	viewport = wp_viewporter_get_viewport(viewporter, surface);
	struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xs, &xsurf_listener, NULL);
	struct xdg_toplevel *top = xdg_surface_get_toplevel(xs);
	xdg_toplevel_add_listener(top, &top_listener, NULL);
	xdg_toplevel_set_title(top, "swayzoom");
	xdg_toplevel_set_app_id(top, "swayzoom");
	xdg_toplevel_set_fullscreen(top, NULL);
	wl_surface_commit(surface);
	while (!configured)
		if (wl_display_dispatch(dpy) < 0)
			die("display error");

	// 3. GL. The buffer is in output pixels; the viewport maps it onto the logical surface size.
	EGLDisplay egl = eglGetDisplay((EGLNativeDisplayType)dpy);
	if (egl == EGL_NO_DISPLAY || !eglInitialize(egl, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
		die("EGL init failed");
	static const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
	static const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLConfig cfg;
	EGLint n;
	if (!eglChooseConfig(egl, cfg_attr, &cfg, 1, &n) || n < 1)
		die("no EGL config");
	EGLContext ctx = eglCreateContext(egl, cfg, EGL_NO_CONTEXT, ctx_attr);
	egl_win = wl_egl_window_create(surface, cur->w, cur->h);
	EGLSurface esurf = eglCreateWindowSurface(egl, cfg, (EGLNativeWindowType)egl_win, NULL);
	if (ctx == EGL_NO_CONTEXT || esurf == EGL_NO_SURFACE || !eglMakeCurrent(egl, esurf, esurf, ctx))
		die("EGL surface/context failed");
	gl_init();
	show(cur);

	// 4. loop: render only while something moves; eglSwapBuffers waits for the frame callback
	double last = now();
	while (running) {
		if (!dirty && !animating()) {
			if (wl_display_dispatch(dpy) < 0)
				break;
			last = now();
			continue;
		}
		if (wl_display_dispatch_pending(dpy) < 0)
			break;
		double t = now();
		update(fmin(t - last, 0.05));
		last = t;
		dirty = 0;
		render();
		if (!eglSwapBuffers(egl, esurf))
			die("eglSwapBuffers failed");
	}
	wl_display_disconnect(dpy);
	return 0;
}
