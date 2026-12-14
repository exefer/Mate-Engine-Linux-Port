CC ?= gcc
CFLAGS ?= -O2 -g
OUT = libmatelayer.so
SWAPCHAIN = libmateswapchain.so
XML = wlr-layer-shell-unstable-v1.xml
PROTOCOLS = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XDG_XML = $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml
REL_XML = $(PROTOCOLS)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
XDG_OUTPUT_XML = $(PROTOCOLS)/unstable/xdg-output/xdg-output-unstable-v1.xml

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

$(OUT): matelayer.c matelayer.h wlr-layer-shell-client.h wlr-layer-shell.c xdg-shell.c \
		relative-pointer-client.h relative-pointer.c xdg-output-client.h xdg-output.c
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden -foptimize-sibling-calls -Wall \
		-Wl,-soname,$(OUT) -o $@ matelayer.c wlr-layer-shell.c xdg-shell.c relative-pointer.c \
		xdg-output.c -lwayland-client -ldl

$(SWAPCHAIN): vkswapchain.c
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden -Wall \
		-Wl,-soname,$(SWAPCHAIN) -o $@ vkswapchain.c -ldl -lvulkan

clean:
	rm -f $(OUT) $(SWAPCHAIN) wlr-layer-shell-client.h wlr-layer-shell.c xdg-shell.c \
		relative-pointer-client.h relative-pointer.c xdg-output-client.h xdg-output.c

test:
	./test/run.sh

.PHONY: all clean test
