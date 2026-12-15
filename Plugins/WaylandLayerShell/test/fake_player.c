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

    int64_t handles[8];
    int wn = 0, client = -1;
    int cpid = 0, cx = 0, cy = 0, cw = 0, ch = 0, cflags = 0;
    char cls[64] = {0};
    for (int tries = 0; tries < 50 && client < 0; tries++) {
        wn = ml_window_list(handles, 8);
        for (int i = 0; i < wn; i++) {
            cls[0] = '\0';
            if (!ml_window_info(handles[i], &cpid, &cx, &cy, &cw, &ch, &cflags))
                continue;
            ml_window_class(handles[i], cls, sizeof cls);
            if (!strcmp(cls, "mateengine-test-client")) { client = i; break; }
        }
        if (client < 0) usleep(20000);
    }
    printf("      %d compositor window(s), client %s\n", wn,
           client >= 0 ? "found" : "missing");
    CHECK(client >= 0, "niri IPC reports a client window");
    CHECK(client >= 0 && cpid > 0 && cw == 300 && ch == 200 &&
          (cflags & ML_WIN_VISIBLE) && !(cflags & ML_WIN_DOCK),
          "niri IPC client geometry and flags");

    ml_set_monitor_sitting(1);
    int dx = 0, dy = 0, dw = 0, dh = 0, dflags = 0, dock = -1;
    int64_t dock_handle = 0;
    for (int tries = 0; tries < 50 && dock < 0; tries++) {
        wn = ml_window_list(handles, 8);
        for (int i = 0; i < wn; i++) {
            cls[0] = '\0';
            if (!ml_window_info(handles[i], NULL, &dx, &dy, &dw, &dh, &dflags))
                continue;
            ml_window_class(handles[i], cls, sizeof cls);
            if (!strcmp(cls, "mateengine-dock") && (dflags & ML_WIN_DOCK)) {
                dock = i;
                dock_handle = handles[i];
                break;
            }
        }
        if (dock < 0) usleep(20000);
    }
    printf("      %d compositor window(s), dock %s\n", wn,
           dock >= 0 ? "found" : "missing");
    CHECK(dock >= 0 && dock_handle != 0 && dock_handle != 1,
          "niri IPC reports synthetic monitor dock");
    CHECK(dock >= 0 && dx == 0 && dy == exp_h - 2 && dw == exp_w && dh == 100 &&
          (dflags & ML_WIN_VISIBLE), "synthetic dock geometry");
    cls[0] = '\0';
    if (dock >= 0) ml_window_class(dock_handle, cls, sizeof cls);
    CHECK(!strcmp(cls, "mateengine-dock"), "synthetic dock class");
    ml_set_monitor_sitting(0);

    int sample_rect[] = { 400, 290, 300, 300 };
    float rgb[3] = { 0, 0, 0 };
    int sampled = 0;
    for (int i = 0; i < 100 && !sampled; i++) {
        sampled = ml_screen_sample(sample_rect, 1, rgb);
        if (!sampled) usleep(10000);
    }
    printf("      sampled %d: %.2f %.2f %.2f\n", sampled, rgb[0], rgb[1], rgb[2]);
    CHECK(sampled, "screen capture completes");
    CHECK(sampled && rgb[0] > 0.75f && rgb[1] < 0.2f && rgb[2] < 0.2f,
          "screen capture sees the red surface");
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
