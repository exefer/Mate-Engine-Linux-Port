/* Screen capture through zwlr-screencopy or ext-image-copy-capture.
 * See ml_screen_sample() in matelayer.h. */
#ifndef SCREENCOPY_H
#define SCREENCOPY_H

#include <stdint.h>

struct wl_display;
struct wl_registry;
struct wl_shm;
struct wl_output;

struct msc_output {
    struct wl_output *wl;
    int x, y, w, h;     /* logical desktop rectangle */
    int transform;      /* wl_output.transform */
};

int  msc_is_global(const char *iface);
void msc_bind_global(struct wl_registry *reg, uint32_t name, const char *iface,
                     uint32_t version);
void msc_configure(struct wl_display *dpy, struct wl_shm *shm);
void msc_output_removed(struct wl_output *wl);
int  msc_sample(const struct msc_output *outs, int n_outputs,
                const int *rects, int count, float *rgb);

#endif
