/* Stand-in for the Unity player: builds its window through dlopen()ed libwayland
 * and xdg-shell exactly as UnityPlayer does, then checks libmatelayer's behaviour.
 * The binary name must contain "UnityPlayer" for the shim to act on it. See run.sh. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "../matelayer.h"

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct wl_surface *surf;
static struct wl_buffer *buf;
static int configured, failures;

static void reg(void *d, struct wl_registry *r, uint32_t n, const char *i, uint32_t v)
{
    if (!strcmp(i, "wl_compositor")) comp = wl_registry_bind(r, n, &wl_compositor_interface, 4);
    if (!strcmp(i, "wl_shm")) shm = wl_registry_bind(r, n, &wl_shm_interface, 1);
    if (!strcmp(i, "xdg_wm_base")) wm = wl_registry_bind(r, n, &xdg_wm_base_interface, 1);
}
static void unreg(void *d, struct wl_registry *r, uint32_t n) {}
static const struct wl_registry_listener reg_l = { reg, unreg };
static void xs_conf(void *d, struct xdg_surface *s, uint32_t serial)
{ xdg_surface_ack_configure(s, serial); configured = 1; }
static const struct xdg_surface_listener xs_l = { xs_conf };
static void tl_conf(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s) {}
static void tl_close(void *d, struct xdg_toplevel *t) {}
static const struct xdg_toplevel_listener tl_l = { .configure = tl_conf, .close = tl_close };

/* Keep committing frames, like a game loop. */
static void frames(int n)
{
    while (n--) {
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage(surf, 0, 0, 300, 300);
        wl_surface_commit(surf);
        wl_display_roundtrip(dpy);
        usleep(16000);
    }
}

#define CHECK(cond, what) do { int ok_ = (cond); if (!ok_) failures++; \
    printf("%s  %s\n", ok_ ? "PASS" : "FAIL", what); } while (0)

int main(void)
{
    void *lib = dlopen("libwayland-client.so.0", RTLD_NOW);
    struct wl_display *(*connect_)(const char *) = dlsym(lib, "wl_display_connect");
    dpy = connect_(NULL);
    wl_registry_add_listener(wl_display_get_registry(dpy), &reg_l, NULL);
    wl_display_roundtrip(dpy);

    surf = wl_compositor_create_surface(comp);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, surf);
    xdg_surface_add_listener(xs, &xs_l, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tl_l, NULL);
    xdg_surface_set_window_geometry(xs, 0, 0, 300, 300);
    wl_surface_commit(surf);
    while (!configured && wl_display_dispatch(dpy) >= 0) {}

    size_t len = 300 * 300 * 4;
    int fd = memfd_create("buf", 0);
    if (ftruncate(fd, len)) return 2;
    uint32_t *px = mmap(NULL, len, PROT_WRITE, MAP_SHARED, fd, 0);
    for (size_t i = 0; i < len / 4; i++) px[i] = 0xffff0000;   /* opaque red */
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, len);
    buf = wl_shm_pool_create_buffer(pool, 0, 300, 300, 1200, WL_SHM_FORMAT_ARGB8888);

    FILE *mouse = popen(getenv("VPTR"), "w");
#define MOUSE(c, a, b) do { fprintf(mouse, "%c %d %d\n", c, a, b); fflush(mouse); frames(8); } while (0)
    int x, y, w, h, mx, my;

    CHECK(ml_is_active(), "toplevel became a layer surface");
    ml_set_position(100, 100); frames(5);
    ml_get_position(&x, &y); ml_get_size(&w, &h);
    CHECK(x == 100 && y == 100 && w == 300 && h == 300, "position and size");
    int exp_w = getenv("TEST_MONITOR_W") ? atoi(getenv("TEST_MONITOR_W")) : 1920;
    int exp_h = getenv("TEST_MONITOR_H") ? atoi(getenv("TEST_MONITOR_H")) : 1080;
    int got = ml_get_monitor(0, &x, &y, &w, &h);
    printf("      monitor %dx%d (expected %dx%d)\n", w, h, exp_w, exp_h);
    CHECK(got && w == exp_w && h == exp_h, "monitor geometry");

    MOUSE('m', 150, 160);
    CHECK(ml_get_pointer(&mx, &my) && mx == 150 && my == 160, "pointer position is global");

    MOUSE('b', 1, 0);
    CHECK(ml_get_buttons() == 1, "left button state");
    ml_set_dragging(1); frames(3);
    /* Absolute virtual-pointer motion carries no relative deltas, so drag with
     * relative motion like a real mouse. */
    MOUSE('r', 100, 40);
    MOUSE('r', 200, 150);
    ml_get_position(&x, &y);
    printf("      window at %d,%d after drag\n", x, y);
    CHECK(x == 400 && y == 290, "drag moves the window with the pointer");
    MOUSE('b', 0, 0);
    ml_set_dragging(0);

    int rect[] = { 0, 0, 100, 100 };       /* only the top-left corner is solid */
    ml_set_input_rects(rect, 1); frames(5);
    /* the window sits at 400,290 now; (450,500) is inside it but transparent */
    MOUSE('m', 450, 500);
    CHECK(!ml_get_pointer(&mx, &my), "transparent area is click-through");
    MOUSE('m', 450, 350);
    CHECK(ml_get_pointer(&mx, &my), "solid area takes input");

    ml_set_cursor(17); frames(3);          /* grabbing */
    ml_set_cursor(1); frames(3);           /* default */
    ml_set_topmost(0); frames(5);
    ml_set_topmost(1); frames(5);
    CHECK(wl_display_get_error(dpy) == 0, "no protocol errors");

    if (getenv("SHOT")) { frames(3); if (system(getenv("SHOT"))) failures++; }
    pclose(mouse);
    xdg_toplevel_destroy(tl);
    xdg_surface_destroy(xs);
    wl_surface_destroy(surf);
    wl_display_roundtrip(dpy);
    CHECK(wl_display_get_error(dpy) == 0 && !ml_is_active(), "clean teardown");
    return failures != 0;
}
