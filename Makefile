PROTO := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XMLS := $(PROTO)/stable/xdg-shell/xdg-shell.xml \
	$(PROTO)/stable/viewporter/viewporter.xml \
	$(PROTO)/stable/tablet/tablet-v2.xml \
	$(PROTO)/staging/cursor-shape/cursor-shape-v1.xml \
	$(PROTO)/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml \
	$(PROTO)/staging/ext-image-capture-source/ext-image-capture-source-v1.xml \
	$(PROTO)/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml
NAMES := $(basename $(notdir $(XMLS)))
GEN_C := $(NAMES:%=build/%-protocol.c)
GEN_H := $(NAMES:%=build/%-client-protocol.h)

CFLAGS ?= -O2 -g -Wall -Wextra
LDLIBS := $(shell pkg-config --libs wayland-client wayland-egl egl glesv2) -lm
PREFIX ?= /usr/local

swayzoom: swayzoom.c $(GEN_C) $(GEN_H)
	$(CC) -std=gnu17 $(CFLAGS) -Ibuild -o $@ swayzoom.c $(GEN_C) $(LDLIBS)

vpath %.xml $(sort $(dir $(XMLS)))
build/%-client-protocol.h: %.xml | build
	wayland-scanner client-header $< $@
build/%-protocol.c: %.xml | build
	wayland-scanner private-code $< $@
build:
	mkdir -p $@

install: swayzoom
	install -Dm755 swayzoom $(DESTDIR)$(PREFIX)/bin/swayzoom
	install -Dm644 config.example $(DESTDIR)$(PREFIX)/share/doc/swayzoom/config.example

clean:
	rm -rf swayzoom build

.PHONY: install clean
