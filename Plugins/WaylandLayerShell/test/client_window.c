/* A second client window for the nested compositor, so the IPC backends have
 * another toplevel to report while the fake player runs as a layer surface. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"

static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static int configured;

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

int main(void)
{
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return 2;
    wl_registry_add_listener(wl_display_get_registry(dpy), &reg_l, NULL);
    wl_display_roundtrip(dpy);
    if (!comp || !shm || !wm) return 3;

    struct wl_surface *surf = wl_compositor_create_surface(comp);
    struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm, surf);
    xdg_surface_add_listener(xs, &xs_l, NULL);
    struct xdg_toplevel *tl = xdg_surface_get_toplevel(xs);
    xdg_toplevel_add_listener(tl, &tl_l, NULL);
    xdg_toplevel_set_app_id(tl, "mateengine-test-client");
    xdg_toplevel_set_title(tl, "Mate Engine Test Window");
    wl_surface_commit(surf);
    while (!configured && wl_display_dispatch(dpy) >= 0) {}

    size_t len = 300 * 200 * 4;
    int fd = memfd_create("testwin", 0);
    if (fd < 0 || ftruncate(fd, (off_t)len)) return 4;
    uint32_t *px = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) return 4;
    for (size_t i = 0; i < len / 4; i++) px[i] = 0xff0000ff;
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int)len);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, 300, 200, 1200,
                                                       WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage(surf, 0, 0, 300, 200);
    wl_surface_commit(surf);
    wl_display_roundtrip(dpy);
    printf("MAPPED %d\n", (int)getpid());
    fflush(stdout);
    while (wl_display_dispatch(dpy) >= 0) {}
    return 0;
}
