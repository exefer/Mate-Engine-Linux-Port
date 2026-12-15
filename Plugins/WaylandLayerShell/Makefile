CC ?= gcc
CFLAGS ?= -O2 -g
OUT = libmatelayer.so
SWAPCHAIN = libmateswapchain.so
XML = wlr-layer-shell-unstable-v1.xml
SCREENCOPY_XML = wlr-screencopy-unstable-v1.xml
CAPTURE_SOURCE_XML = ext-image-capture-source-v1.xml
CAPTURE_XML = ext-image-copy-capture-v1.xml
FOREIGN_XML = ext-foreign-toplevel-list-v1.xml
PROTOCOLS = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XDG_XML = $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
REL_XML = $(PROTOCOLS)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
XDG_OUTPUT_XML = $(PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml
CURSOR_XML = $(PROTOCOLS)/staging/cursor-shape/cursor-shape-v1.xml
TABLET_XML = $(PROTOCOLS)/unstable/tablet/tablet-unstable-v2.xml
CJSON_CFLAGS = $(shell pkg-config --cflags libcjson 2>/dev/null)
CJSON_LIBS = $(shell pkg-config --libs libcjson 2>/dev/null || echo -lcjson)

all: $(OUT) $(SWAPCHAIN)

wlr-layer-shell-client.h: $(XML)
	wayland-scanner client-header $< $@
wlr-layer-shell.c: $(XML)
	wayland-scanner private-code $< $@
# wlr-layer-shell refers to xdg_popup, so its interface table is needed too.
xdg-shell.c: $(XDG_XML)
	wayland-scanner private-code $< $@
relative-pointer-client.h: $(REL_XML)
	wayland-scanner client-header $< $@
relative-pointer.c: $(REL_XML)
	wayland-scanner private-code $< $@
xdg-output-client.h: $(XDG_OUTPUT_XML)
	wayland-scanner client-header $< $@
xdg-output.c: $(XDG_OUTPUT_XML)
	wayland-scanner private-code $< $@
cursor-shape-client.h: $(CURSOR_XML)
	wayland-scanner client-header $< $@
cursor-shape.c: $(CURSOR_XML)
	wayland-scanner private-code $< $@
# cursor-shape's interface table refers to the tablet-v2 tool interface.
tablet-v2.c: $(TABLET_XML)
	wayland-scanner private-code $< $@
screencopy-client.h: $(SCREENCOPY_XML)
	wayland-scanner client-header $< $@
screencopy-protocol.c: $(SCREENCOPY_XML)
	wayland-scanner private-code $< $@
capture-source-client.h: $(CAPTURE_SOURCE_XML)
	wayland-scanner client-header $< $@
capture-source-protocol.c: $(CAPTURE_SOURCE_XML)
	wayland-scanner private-code $< $@
capture-client.h: $(CAPTURE_XML)
	wayland-scanner client-header $< $@
capture-protocol.c: $(CAPTURE_XML)
	wayland-scanner private-code $< $@
foreign-toplevel-protocol.c: $(FOREIGN_XML)
	wayland-scanner private-code $< $@

$(OUT): matelayer.c matelayer.h compositor.c screencopy.c screencopy.h \
		wlr-layer-shell-client.h wlr-layer-shell.c xdg-shell.c \
		relative-pointer-client.h relative-pointer.c xdg-output-client.h xdg-output.c \
		cursor-shape-client.h cursor-shape.c tablet-v2.c \
		screencopy-client.h screencopy-protocol.c \
		capture-source-client.h capture-source-protocol.c \
		capture-client.h capture-protocol.c foreign-toplevel-protocol.c
	$(CC) $(CFLAGS) $(CJSON_CFLAGS) -fPIC -shared -fvisibility=hidden -foptimize-sibling-calls -Wall \
		-Wl,-soname,$(OUT) -o $@ matelayer.c compositor.c screencopy.c \
		wlr-layer-shell.c xdg-shell.c relative-pointer.c xdg-output.c cursor-shape.c tablet-v2.c \
		screencopy-protocol.c capture-source-protocol.c capture-protocol.c foreign-toplevel-protocol.c \
		-lwayland-client -ldl -lm $(CJSON_LIBS)

$(SWAPCHAIN): vkswapchain.c
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden -Wall \
		-Wl,-soname,$(SWAPCHAIN) -o $@ vkswapchain.c -ldl -lvulkan

clean:
	rm -f $(OUT) $(SWAPCHAIN) wlr-layer-shell-client.h wlr-layer-shell.c xdg-shell.c \
		relative-pointer-client.h relative-pointer.c xdg-output-client.h xdg-output.c \
		cursor-shape-client.h cursor-shape.c tablet-v2.c \
		screencopy-client.h screencopy-protocol.c \
		capture-source-client.h capture-source-protocol.c \
		capture-client.h capture-protocol.c foreign-toplevel-protocol.c

test:
	./test/run.sh

.PHONY: all clean test
