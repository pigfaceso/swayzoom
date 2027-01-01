# swayzoom

A screen zoomer for sway / wlroots on Wayland, written in C.
It freezes the screen, then lets you zoom with inertia, pan with momentum and use a flashlight.

## Motivation

[tsoding/boomer](https://github.com/tsoding/boomer), the zoomer this project is inspired by, only
works on X11. swayzoom brings the same idea to Wayland by capturing the output with
`ext-image-copy-capture-v1`, so zooming, panning and the flashlight work on sway / wlroots.

## Quick Start

    make && sudo make install
    # build deps: wayland-client, wayland-egl, egl, glesv2, wayland-protocols >= 1.37, wayland-scanner

## Usage

Add to `~/.config/sway/config`:

    bindsym $mod+z exec swayzoom

| Input | Action |
|---|---|
| wheel, `+` `-` | zoom in/out around the pointer (smooth) |
| left drag | pan (release while moving to fling) |
| `f` | toggle flashlight |
| Ctrl + wheel, Ctrl + `+` `-` | flashlight radius |
| `0` | reset |
| `Esc`, `q`, right click | quit |

### Config

`~/.config/swayzoom/config` (or `$XDG_CONFIG_HOME/swayzoom/config`), read once at start. Each line is `name = value`, and `#` starts a comment.
Missing settings, or no file at all, use the defaults. A bad line prints a warning and is skipped.
To start from the documented defaults:

    mkdir -p ~/.config/swayzoom && cp config.example ~/.config/swayzoom/config

| Setting | Default | Meaning |
|---|---|---|
| `min_scale` | 1.0 | smallest zoom; below 1 zooms out with black around |
| `scroll_speed` | 1.5 | zoom per wheel notch / `+` `-` press |
| `scale_friction` | 4.0 | how fast smooth zoom stops |
| `drag_friction` | 6.0 | how fast a fling stops |
| `velocity_threshold` | 15.0 | fling stops below this speed (px/s) |
| `flashlight_radius` | 200.0 | starting radius (px) |
| `flashlight_radius_step` | 250.0 | radius change per notch / Ctrl+`+` `-` |
| `flashlight_radius_friction` | 10.0 | how fast the radius change stops |
| `flashlight_shadow` | 0.8 | darkness outside the circle, 0 to 1 |

It captures every output with `ext-image-copy-capture-v1`, then draws the image of the current
output fullscreen with GLES2 and nearest filtering, so pixels stay sharp.

The frozen image never contains the mouse cursor. While a screen share is running, sway draws the
cursor into the frame, so swayzoom briefly runs `swaymsg 'seat * hide_cursor 1'` while it captures,
then sets it back to 0.

## Contributing

PRs are welcome. Keep the code in plain C matching the existing style, and add a note in the config
or input table for any new setting or binding. Report issues on the project's issue tracker.

# References

## Inspiration
- [tsoding/boomer](https://github.com/tsoding/boomer): the original zoomer for X11

## Wayland protocols
- [Wayland core (wl_compositor, wl_shm, wl_seat, wl_output)](https://wayland.app/protocols/wayland)
- [ext-image-copy-capture-v1](https://wayland.app/protocols/ext-image-copy-capture-v1): screen capture
- [ext-image-capture-source-v1](https://wayland.app/protocols/ext-image-capture-source-v1): output capture sources
- [xdg-shell](https://wayland.app/protocols/xdg-shell): fullscreen window
- [viewporter](https://wayland.app/protocols/viewporter): mapping output pixels onto the logical surface
- [cursor-shape-v1](https://wayland.app/protocols/cursor-shape-v1): pointer cursor
- [ext-foreign-toplevel-list-v1](https://wayland.app/protocols/ext-foreign-toplevel-list-v1): needed by ext-image-capture-source-v1
- [tablet-v2](https://wayland.app/protocols/tablet-v2): needed by cursor-shape-v1
- [wayland-protocols repository](https://gitlab.freedesktop.org/wayland/wayland-protocols)

## Wayland libraries and guides
- [libwayland (wayland-client, wayland-egl, wayland-scanner)](https://gitlab.freedesktop.org/wayland/wayland)
- [Wayland documentation](https://wayland.freedesktop.org/docs/html/)
- [The Wayland Book](https://wayland-book.com/)

## Graphics
- [EGL reference pages](https://registry.khronos.org/EGL/sdk/docs/man/)
- [OpenGL ES 2.0 reference pages](https://registry.khronos.org/OpenGL-Refpages/es2.0/)
- [GLSL ES 1.00 specification](https://registry.khronos.org/OpenGL/specs/es/2.0/GLSL_ES_Specification_1.00.pdf)

## Compositor
- [sway](https://github.com/swaywm/sway)
- [wlroots](https://gitlab.freedesktop.org/wlroots/wlroots)
