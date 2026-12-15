#define _GNU_SOURCE
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "screencopy.h"
#include "screencopy-client.h"
#include "capture-source-client.h"
#include "capture-client.h"

#define MAX_SLOTS 32
#define CYCLE_TIMEOUT_MS 1000
#define RETRY_DELAY_MS 500
#define SAMPLE_PIXELS 200000

struct cap_buffer {
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
    int width, height, stride;
    uint32_t format;
};

struct slot {
    struct wl_output *wl;
    int x, y, w, h;
    int out_transform;  /* wl_output.transform */
    int transform;      /* transform of the buffer being captured */
    int mark;
    int in_cycle, done, failed;
    int y_invert;
    struct cap_buffer buf;

    /* zwlr-screencopy */
    struct zwlr_screencopy_frame_v1 *wlr_frame;
    int wlr_have_info, wlr_copy_sent;
    uint32_t wlr_format;
    int wlr_width, wlr_height, wlr_stride;
    uint32_t frame_flags;

    /* ext-image-copy-capture */
    struct ext_image_capture_source_v1 *ext_source;
    struct ext_image_copy_capture_session_v1 *ext_session;
    int ext_session_done;
    int ext_have_size, ext_have_fmt;
    int ext_width, ext_height;
    uint32_t ext_format;

    struct ext_image_copy_capture_frame_v1 *ext_frame;
};

static struct wl_display *dpy;
static struct wl_shm *shm;
static struct zwlr_screencopy_manager_v1 *wlr_mgr;
static struct ext_image_copy_capture_manager_v1 *ext_mgr;
static struct ext_output_image_capture_source_manager_v1 *ext_src_mgr;

static struct slot slots[MAX_SLOTS];
static int mark_gen;

static int cycle_active;
static int64_t cycle_start_ms;
static int64_t retry_after_ms;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Returns bytes per pixel for packed 8-bit formats we can average, with byte
 * offsets into one pixel. wl_shm lets compositors pick 24-bit formats too. */
static int fmt_offsets(uint32_t fmt, int *r, int *g, int *b)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    switch (fmt) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
        *r = 2; *g = 1; *b = 0; return 4;
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
        *r = 0; *g = 1; *b = 2; return 4;
    case WL_SHM_FORMAT_RGBX8888:
    case WL_SHM_FORMAT_RGBA8888:
        *r = 3; *g = 2; *b = 1; return 4;
    case WL_SHM_FORMAT_BGRX8888:
    case WL_SHM_FORMAT_BGRA8888:
        *r = 1; *g = 2; *b = 3; return 4;
    case WL_SHM_FORMAT_RGB888:
        *r = 2; *g = 1; *b = 0; return 3;
    case WL_SHM_FORMAT_BGR888:
        *r = 0; *g = 1; *b = 2; return 3;
    default:
        return 0;
    }
#else
    switch (fmt) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
        *r = 1; *g = 2; *b = 3; return 4;
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
        *r = 3; *g = 2; *b = 1; return 4;
    case WL_SHM_FORMAT_RGBX8888:
    case WL_SHM_FORMAT_RGBA8888:
        *r = 0; *g = 1; *b = 2; return 4;
    case WL_SHM_FORMAT_BGRX8888:
    case WL_SHM_FORMAT_BGRA8888:
        *r = 2; *g = 1; *b = 0; return 4;
    case WL_SHM_FORMAT_RGB888:
        *r = 0; *g = 1; *b = 2; return 3;
    case WL_SHM_FORMAT_BGR888:
        *r = 2; *g = 1; *b = 0; return 3;
    default:
        return 0;
    }
#endif
}

static void buffer_destroy(struct cap_buffer *b)
{
    if (b->buffer) wl_buffer_destroy(b->buffer);
    if (b->data && b->data != MAP_FAILED) munmap(b->data, b->size);
    memset(b, 0, sizeof *b);
}

static int buffer_ensure(struct cap_buffer *b, int width, int height, int stride,
                         uint32_t format)
{
    int r, g, bl;
    int bpp = fmt_offsets(format, &r, &g, &bl);
    if (!shm || !bpp || width <= 0 || height <= 0 || width > 32768 || height > 32768)
        return 0;
    if (stride < width * bpp)
        return 0;
    if ((size_t)stride > ((size_t)-1) / (size_t)height)
        return 0;
    if (b->buffer && b->data && b->width == width && b->height == height &&
        b->stride == stride && b->format == format)
        return 1;

    buffer_destroy(b);
    size_t size = (size_t)stride * (size_t)height;
    int fd = memfd_create("matelayer-shm", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return 0; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return 0; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    if (!pool) { munmap(p, size); close(fd); return 0; }
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                         stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!buffer) { munmap(p, size); return 0; }
    b->buffer = buffer;
    b->data = p;
    b->size = size;
    b->width = width;
    b->height = height;
    b->stride = stride;
    b->format = format;
    return 1;
}

static void wlr_destroy_frame(struct slot *s)
{
    if (!s->wlr_frame) return;
    struct zwlr_screencopy_frame_v1 *f = s->wlr_frame;
    s->wlr_frame = NULL;
    zwlr_screencopy_frame_v1_destroy(f);
}

static void ext_destroy_frame(struct slot *s)
{
    if (!s->ext_frame) return;
    struct ext_image_copy_capture_frame_v1 *f = s->ext_frame;
    s->ext_frame = NULL;
    ext_image_copy_capture_frame_v1_destroy(f);
}

static void ext_abort_session(struct slot *s)
{
    ext_destroy_frame(s);
    if (s->ext_session) {
        struct ext_image_copy_capture_session_v1 *session = s->ext_session;
        s->ext_session = NULL;
        ext_image_copy_capture_session_v1_destroy(session);
    }
    s->ext_session_done = 0;
    s->ext_have_size = 0;
    s->ext_have_fmt = 0;
}

static void slot_reset(struct slot *s)
{
    wlr_destroy_frame(s);
    ext_abort_session(s);
    if (s->ext_source) {
        ext_image_capture_source_v1_destroy(s->ext_source);
        s->ext_source = NULL;
    }
    buffer_destroy(&s->buf);
    memset(s, 0, sizeof *s);
}

static void pump(void);

static void wlr_send_copy(struct slot *s)
{
    if (!s->wlr_frame || s->wlr_copy_sent) return;
    s->wlr_copy_sent = 1;
    if (!s->wlr_have_info ||
        !buffer_ensure(&s->buf, s->wlr_width, s->wlr_height, s->wlr_stride,
                       s->wlr_format)) {
        wlr_destroy_frame(s);
        s->failed = 1;
        return;
    }
    zwlr_screencopy_frame_v1_copy(s->wlr_frame, s->buf.buffer);
}

static void wlr_frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                             uint32_t format, uint32_t width, uint32_t height,
                             uint32_t stride)
{
    struct slot *s = data;
    int r, g, b;
    int bpp = fmt_offsets(format, &r, &g, &b);
    if (frame != s->wlr_frame) return;
    /* Version 3 advertises every format it supports through this event;
     * pick the first one we can average instead of overwriting it. */
    if (s->wlr_have_info || !bpp || width == 0 || height == 0 ||
        stride < (size_t)width * (size_t)bpp)
        return;
    s->wlr_format = format;
    s->wlr_width = (int)width;
    s->wlr_height = (int)height;
    s->wlr_stride = (int)stride;
    s->wlr_have_info = 1;
    /* buffer_done only exists since version 3. */
    if (wl_proxy_get_version((struct wl_proxy *)frame) < 3)
        wlr_send_copy(s);
}

static void wlr_frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame,
                            uint32_t flags)
{
    struct slot *s = data;
    if (frame == s->wlr_frame) s->frame_flags = flags;
}

static void wlr_frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame,
                            uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec)
{
    (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    struct slot *s = data;
    if (frame != s->wlr_frame) return;
    s->y_invert = (s->frame_flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
    wlr_destroy_frame(s);
    s->done = 1;
}

static void wlr_frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    struct slot *s = data;
    if (frame != s->wlr_frame) return;
    wlr_destroy_frame(s);
    s->failed = 1;
}

static void wlr_frame_damage(void *data, struct zwlr_screencopy_frame_v1 *frame,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    (void)data; (void)frame; (void)x; (void)y; (void)w; (void)h;
}

static void wlr_frame_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                   uint32_t format, uint32_t width, uint32_t height)
{
    (void)data; (void)frame; (void)format; (void)width; (void)height;
}

static void wlr_frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    struct slot *s = data;
    if (frame != s->wlr_frame) return;
    if (!s->wlr_have_info) {
        wlr_destroy_frame(s);
        s->failed = 1;
        return;
    }
    wlr_send_copy(s);
}

static const struct zwlr_screencopy_frame_v1_listener wlr_listener = {
    .buffer = wlr_frame_buffer,
    .flags = wlr_frame_flags,
    .ready = wlr_frame_ready,
    .failed = wlr_frame_failed,
    .damage = wlr_frame_damage,
    .linux_dmabuf = wlr_frame_linux_dmabuf,
    .buffer_done = wlr_frame_buffer_done,
};

static void start_wlr_slot(struct slot *s)
{
    s->wlr_have_info = 0;
    s->wlr_copy_sent = 0;
    s->frame_flags = 0;
    s->wlr_frame = zwlr_screencopy_manager_v1_capture_output(wlr_mgr, 0, s->wl);
    if (!s->wlr_frame) { s->failed = 1; return; }
    zwlr_screencopy_frame_v1_add_listener(s->wlr_frame, &wlr_listener, s);
}

static void ext_start_frame(struct slot *s);

static void ext_session_buffer_size(void *data,
        struct ext_image_copy_capture_session_v1 *session,
        uint32_t width, uint32_t height)
{
    struct slot *s = data;
    if (session != s->ext_session) return;
    s->ext_width = (int)width;
    s->ext_height = (int)height;
    s->ext_have_size = width > 0 && height > 0;
}

static void ext_session_shm_format(void *data,
        struct ext_image_copy_capture_session_v1 *session, uint32_t format)
{
    struct slot *s = data;
    int r, g, b;
    if (session != s->ext_session || s->ext_have_fmt) return;
    if (fmt_offsets(format, &r, &g, &b)) {
        s->ext_format = format;
        s->ext_have_fmt = 1;
    }
}

static void ext_session_dmabuf_device(void *data,
        struct ext_image_copy_capture_session_v1 *session, struct wl_array *device)
{
    (void)data; (void)session; (void)device;
}

static void ext_session_dmabuf_format(void *data,
        struct ext_image_copy_capture_session_v1 *session, uint32_t format,
        struct wl_array *modifiers)
{
    (void)data; (void)session; (void)format; (void)modifiers;
}

static void ext_session_done(void *data,
        struct ext_image_copy_capture_session_v1 *session)
{
    struct slot *s = data;
    if (session != s->ext_session) return;
    s->ext_session_done = 1;
    if (!s->ext_have_size || !s->ext_have_fmt) {
        if (s->in_cycle && !s->done) s->failed = 1;
        ext_abort_session(s);
        return;
    }
    if (cycle_active && s->in_cycle && !s->done && !s->failed && !s->ext_frame)
        ext_start_frame(s);
}

static void ext_session_stopped(void *data,
        struct ext_image_copy_capture_session_v1 *session)
{
    struct slot *s = data;
    if (session != s->ext_session) return;
    if (s->in_cycle && !s->done) s->failed = 1;
    ext_abort_session(s);
}

static const struct ext_image_copy_capture_session_v1_listener ext_session_listener = {
    .buffer_size = ext_session_buffer_size,
    .shm_format = ext_session_shm_format,
    .dmabuf_device = ext_session_dmabuf_device,
    .dmabuf_format = ext_session_dmabuf_format,
    .done = ext_session_done,
    .stopped = ext_session_stopped,
};

static void ext_frame_transform(void *data,
        struct ext_image_copy_capture_frame_v1 *frame, uint32_t transform)
{
    struct slot *s = data;
    if (frame == s->ext_frame) s->transform = (int)transform;
}

static void ext_frame_damage(void *data,
        struct ext_image_copy_capture_frame_v1 *frame,
        int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)data; (void)frame; (void)x; (void)y; (void)width; (void)height;
}

static void ext_frame_presentation_time(void *data,
        struct ext_image_copy_capture_frame_v1 *frame,
        uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec)
{
    (void)data; (void)frame; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
}

static void ext_frame_ready(void *data,
        struct ext_image_copy_capture_frame_v1 *frame)
{
    struct slot *s = data;
    if (frame != s->ext_frame) return;
    ext_destroy_frame(s);
    s->done = 1;
}

static void ext_frame_failed(void *data,
        struct ext_image_copy_capture_frame_v1 *frame, uint32_t reason)
{
    struct slot *s = data;
    if (frame != s->ext_frame) return;
    ext_destroy_frame(s);
    s->failed = 1;
    /* Buffer constraints changed or the session stopped: recreate it. */
    if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS ||
        reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED)
        ext_abort_session(s);
}

static const struct ext_image_copy_capture_frame_v1_listener ext_frame_listener = {
    .transform = ext_frame_transform,
    .damage = ext_frame_damage,
    .presentation_time = ext_frame_presentation_time,
    .ready = ext_frame_ready,
    .failed = ext_frame_failed,
};

static void ext_ensure_session(struct slot *s)
{
    if (!ext_mgr || !ext_src_mgr || s->ext_session) return;
    if (!s->ext_source) {
        s->ext_source = ext_output_image_capture_source_manager_v1_create_source(
                ext_src_mgr, s->wl);
        if (!s->ext_source) { s->failed = 1; return; }
    }
    s->ext_session_done = 0;
    s->ext_have_size = 0;
    s->ext_have_fmt = 0;
    s->ext_session = ext_image_copy_capture_manager_v1_create_session(
            ext_mgr, s->ext_source, 0);
    if (!s->ext_session) { s->failed = 1; return; }
    ext_image_copy_capture_session_v1_add_listener(s->ext_session,
            &ext_session_listener, s);
}

static void ext_start_frame(struct slot *s)
{
    if (!s->ext_session || !s->ext_session_done || s->ext_frame) return;
    int r, g, b;
    int bpp = fmt_offsets(s->ext_format, &r, &g, &b);
    if (!s->ext_have_size || !s->ext_have_fmt || !bpp ||
        !buffer_ensure(&s->buf, s->ext_width, s->ext_height, s->ext_width * bpp,
                       s->ext_format)) {
        s->failed = 1;
        return;
    }
    s->ext_frame = ext_image_copy_capture_session_v1_create_frame(s->ext_session);
    if (!s->ext_frame) { s->failed = 1; return; }
    ext_image_copy_capture_frame_v1_add_listener(s->ext_frame, &ext_frame_listener, s);
    ext_image_copy_capture_frame_v1_attach_buffer(s->ext_frame, s->buf.buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(s->ext_frame, 0, 0,
            s->ext_width, s->ext_height);
    ext_image_copy_capture_frame_v1_capture(s->ext_frame);
}

static void pump(void)
{
    if (!dpy) return;
    wl_display_dispatch_pending(dpy);
    wl_display_flush(dpy);

    struct pollfd pfd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
    int prepared = 0;
    for (int i = 0; i < 8; i++) {
        if (wl_display_prepare_read(dpy) == 0) { prepared = 1; break; }
        if (wl_display_dispatch_pending(dpy) < 0) return;
    }
    if (prepared) {
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN))
            wl_display_read_events(dpy);
        else
            wl_display_cancel_read(dpy);
    }
    wl_display_dispatch_pending(dpy);
}

static void sync_slots(const struct msc_output *outs, int n_outputs)
{
    mark_gen++;
    if (mark_gen <= 0) mark_gen = 1;
    for (int i = 0; i < n_outputs; i++) {
        if (!outs[i].wl || outs[i].w <= 0 || outs[i].h <= 0) continue;
        struct slot *s = NULL;
        for (int j = 0; j < MAX_SLOTS; j++)
            if (slots[j].wl == outs[i].wl) { s = &slots[j]; break; }
        if (!s) {
            for (int j = 0; j < MAX_SLOTS; j++)
                if (!slots[j].wl) { s = &slots[j]; break; }
        }
        if (!s) continue;
        if (!s->wl) memset(s, 0, sizeof *s);
        s->wl = outs[i].wl;
        s->x = outs[i].x; s->y = outs[i].y;
        s->w = outs[i].w; s->h = outs[i].h;
        s->out_transform = outs[i].transform & 7;
        s->mark = mark_gen;
    }
    for (int j = 0; j < MAX_SLOTS; j++)
        if (slots[j].wl && slots[j].mark != mark_gen)
            slot_reset(&slots[j]);
}

void msc_output_removed(struct wl_output *wl)
{
    for (int j = 0; j < MAX_SLOTS; j++)
        if (slots[j].wl == wl) slot_reset(&slots[j]);
}

static int start_cycle(void)
{
    int n = 0;
    for (int j = 0; j < MAX_SLOTS; j++) {
        struct slot *s = &slots[j];
        if (!s->wl) continue;
        s->in_cycle = 1;
        s->done = 0;
        s->failed = 0;
        s->y_invert = 0;
        s->transform = s->out_transform;
        n++;
    }
    if (n == 0) { cycle_active = 0; return 0; }
    cycle_active = 1;
    cycle_start_ms = now_ms();

    int use_wlr = wlr_mgr != NULL;
    int use_ext = !use_wlr && ext_mgr && ext_src_mgr;
    for (int j = 0; j < MAX_SLOTS; j++) {
        struct slot *s = &slots[j];
        if (!s->wl || !s->in_cycle) continue;
        if (use_wlr) {
            start_wlr_slot(s);
        } else if (use_ext) {
            ext_ensure_session(s);
            if (s->ext_session_done && !s->failed) ext_start_frame(s);
        } else {
            s->failed = 1;
        }
    }
    if (dpy) wl_display_flush(dpy);
    return 1;
}

static int cycle_pending(void)
{
    for (int j = 0; j < MAX_SLOTS; j++) {
        struct slot *s = &slots[j];
        if (s->wl && s->in_cycle && !s->done && !s->failed) return 1;
    }
    return 0;
}

static void cancel_pending(void)
{
    for (int j = 0; j < MAX_SLOTS; j++) {
        struct slot *s = &slots[j];
        if (!s->wl || !s->in_cycle || s->done || s->failed) continue;
        wlr_destroy_frame(s);
        ext_destroy_frame(s);
        if (!s->ext_session_done) ext_abort_session(s);
        s->failed = 1;
    }
}

/* Maps a normalized logical output point to normalized buffer coordinates.
 * transform is the wl_output.transform applied to buffer contents when presenting. */
static void inv_transform(int transform, double u, double v, double *ub, double *vb)
{
    switch (transform & 7) {
    case 1: *ub = 1.0 - v; *vb = u; break;
    case 2: *ub = 1.0 - u; *vb = 1.0 - v; break;
    case 3: *ub = v;       *vb = 1.0 - u; break;
    case 4: *ub = 1.0 - u; *vb = v; break;
    case 5: *ub = v;       *vb = u; break;
    case 6: *ub = u;       *vb = 1.0 - v; break;
    case 7: *ub = 1.0 - v; *vb = 1.0 - u; break;
    default: *ub = u;      *vb = v; break;
    }
}

static void average_rect(const int *r, float *out)
{
    int rx = r[0], ry = r[1], rw = r[2], rh = r[3];
    if (rw <= 0 || rh <= 0) { out[0] = out[1] = out[2] = 0; return; }

    uint64_t sr = 0, sg = 0, sb = 0, count = 0;
    int rx1 = rx + rw, ry1 = ry + rh;
    for (int j = 0; j < MAX_SLOTS; j++) {
        struct slot *s = &slots[j];
        if (!s->wl || !s->in_cycle || !s->done || !s->buf.data ||
            !s->buf.buffer || s->w <= 0 || s->h <= 0)
            continue;
        int ix0 = rx > s->x ? rx : s->x;
        int iy0 = ry > s->y ? ry : s->y;
        int ix1 = rx1 < s->x + s->w ? rx1 : s->x + s->w;
        int iy1 = ry1 < s->y + s->h ? ry1 : s->y + s->h;
        if (ix1 <= ix0 || iy1 <= iy0) continue;

        int ro, go, bo;
        int bpp = fmt_offsets(s->buf.format, &ro, &go, &bo);
        if (!bpp) continue;

        double u0 = (double)(ix0 - s->x) / s->w, u1 = (double)(ix1 - s->x) / s->w;
        double v0 = (double)(iy0 - s->y) / s->h, v1 = (double)(iy1 - s->y) / s->h;
        double ub0 = 2, vb0 = 2, ub1 = -1, vb1 = -1;
        const double us[2] = { u0, u1 }, vs[2] = { v0, v1 };
        for (int c = 0; c < 4; c++) {
            double ub, vb;
            inv_transform(s->transform, us[c >> 1], vs[c & 1], &ub, &vb);
            if (ub < ub0) ub0 = ub;
            if (ub > ub1) ub1 = ub;
            if (vb < vb0) vb0 = vb;
            if (vb > vb1) vb1 = vb;
        }
        if (s->y_invert) {
            double t = 1.0 - vb1;
            vb1 = 1.0 - vb0;
            vb0 = t;
        }
        int px0 = (int)floor(ub0 * s->buf.width);
        int py0 = (int)floor(vb0 * s->buf.height);
        int px1 = (int)ceil(ub1 * s->buf.width);
        int py1 = (int)ceil(vb1 * s->buf.height);
        if (px0 < 0) px0 = 0;
        if (py0 < 0) py0 = 0;
        if (px1 > s->buf.width) px1 = s->buf.width;
        if (py1 > s->buf.height) py1 = s->buf.height;
        if (px1 <= px0 || py1 <= py0) continue;

        int step = 1;
        while (((double)(px1 - px0) / step) * ((double)(py1 - py0) / step) >
               SAMPLE_PIXELS)
            step++;

        for (int py = py0; py < py1; py += step) {
            const uint8_t *p = s->buf.data + (size_t)py * (size_t)s->buf.stride;
            for (int px = px0; px < px1; px += step) {
                const uint8_t *q = p + (size_t)px * (size_t)bpp;
                sr += q[ro]; sg += q[go]; sb += q[bo];
                count++;
            }
        }
    }
    if (!count) { out[0] = out[1] = out[2] = 0; return; }
    out[0] = (float)((double)sr / ((double)count * 255.0));
    out[1] = (float)((double)sg / ((double)count * 255.0));
    out[2] = (float)((double)sb / ((double)count * 255.0));
}

int msc_is_global(const char *iface)
{
    return !strcmp(iface, zwlr_screencopy_manager_v1_interface.name) ||
           !strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) ||
           !strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name);
}

void msc_bind_global(struct wl_registry *reg, uint32_t name, const char *iface,
                     uint32_t version)
{
    if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
        uint32_t v = version < 3 ? version : 3;
        if (v >= 1) wlr_mgr = wl_registry_bind(reg, name,
                &zwlr_screencopy_manager_v1_interface, v);
    } else if (!strcmp(iface, ext_image_copy_capture_manager_v1_interface.name)) {
        if (version >= 1) ext_mgr = wl_registry_bind(reg, name,
                &ext_image_copy_capture_manager_v1_interface, 1);
    } else if (!strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name)) {
        if (version >= 1) ext_src_mgr = wl_registry_bind(reg, name,
                &ext_output_image_capture_source_manager_v1_interface, 1);
    }
}

void msc_configure(struct wl_display *display, struct wl_shm *wl_shm)
{
    dpy = display;
    shm = wl_shm;
    if (wlr_mgr) wl_proxy_set_queue((struct wl_proxy *)wlr_mgr, NULL);
    if (ext_mgr) wl_proxy_set_queue((struct wl_proxy *)ext_mgr, NULL);
    if (ext_src_mgr) wl_proxy_set_queue((struct wl_proxy *)ext_src_mgr, NULL);
}

int msc_sample(const struct msc_output *outs, int n_outputs,
               const int *rects, int count, float *rgb)
{
    if (!dpy || !shm || !rects || !rgb || count <= 0) return 0;
    if (!wlr_mgr && !(ext_mgr && ext_src_mgr)) return 0;

    sync_slots(outs, n_outputs);
    pump();

    if (cycle_active) {
        int64_t now = now_ms();
        if (now - cycle_start_ms >= CYCLE_TIMEOUT_MS)
            cancel_pending();
        if (cycle_pending())
            return 0;

        int done_count = 0;
        for (int j = 0; j < MAX_SLOTS; j++)
            if (slots[j].wl && slots[j].in_cycle && slots[j].done) done_count++;

        if (done_count > 0)
            for (int i = 0; i < count; i++)
                average_rect(&rects[i * 4], &rgb[i * 3]);

        cycle_active = 0;
        for (int j = 0; j < MAX_SLOTS; j++)
            if (slots[j].wl) slots[j].in_cycle = 0;

        if (done_count > 0) {
            start_cycle();
            return 1;
        }
        retry_after_ms = now_ms() + RETRY_DELAY_MS;
        return 0;
    }

    if (now_ms() < retry_after_ms) return 0;
    start_cycle();
    pump();
    return 0;
}
