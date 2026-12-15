/*
 * libmatelayer: turns the Unity player's Wayland toplevel into a wlr-layer-shell surface.
 *
 * LD_PRELOAD this into a player started with -force-wayland. Unity dlopen()s
 * libwayland-client and speaks xdg-shell itself, so we:
 *   1. hand it this library when it asks for libwayland-client (other symbols
 *      still resolve from the real library, which we link against);
 *   2. when UnityPlayer asks for an xdg_surface, build it on a dummy wl_surface
 *      that is never committed (so never shown), and give Unity's real surface
 *      the layer-surface role instead;
 *   3. translate layer-surface configure events into the xdg ones Unity expects.
 * Only UnityPlayer's first toplevel is converted; GTK dialogs are left alone.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>

#include "matelayer.h"
#include "wlr-layer-shell-client.h"
#include "relative-pointer-client.h"
#include "xdg-output-client.h"
#include "cursor-shape-client.h"
#include "screencopy.h"

#define EXPORT __attribute__((visibility("default")))
#define LOG(...) (fprintf(stderr, "[matelayer] " __VA_ARGS__), fputc('\n', stderr))
#define MAX_OUTPUTS 16

/* xdg-shell opcodes (stable protocol, fixed ABI). */
enum { WM_BASE_GET_XDG_SURFACE = 2 };
enum { XS_DESTROY = 0, XS_GET_TOPLEVEL = 1, XS_SET_WINDOW_GEOMETRY = 3, XS_ACK_CONFIGURE = 4 };

/* wp_linux_drm_syncobj_v1 opcodes. */
enum { SYNC_GET_SURFACE = 1, SYNC_SURFACE_DESTROY = 0 };

struct xdg_surface_events  { void (*configure)(void *, void *, uint32_t); };
struct xdg_toplevel_events { void (*configure)(void *, void *, int32_t, int32_t, struct wl_array *);
                             void (*close)(void *, void *); };

struct output {
    struct wl_output *wl;
    struct zxdg_output_v1 *xdg;
    uint32_t global;
    int x, y, w, h;                      /* logical layout coordinates */
    int geom_x, geom_y;                  /* wl_output.geometry, used without xdg-output */
    int mode_w, mode_h;                  /* current mode, physical pixels */
    int scale;
    int transform;
    int has_logical;
    char name[64];
};

static struct {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct zwlr_layer_shell_v1 *shell;
    struct zxdg_output_manager_v1 *xdg_output_manager;
    struct wp_cursor_shape_manager_v1 *cursor_shape_manager;
    struct wp_cursor_shape_device_v1 *cursor_shape_device;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
    struct zwp_relative_pointer_v1 *relative;
    struct output outputs[MAX_OUTPUTS];
    int n_outputs;

    struct wl_surface *surface;          /* Unity's surface */
    struct wl_surface *dummy;
    struct zwlr_layer_surface_v1 *layer;
    struct output *output;
    int kb_raised;                       /* keyboard was switched on after the first configure */
    int need_layer;                      /* layer lost its output; rebuild on the next commit */

    struct wl_proxy *xdg_surface, *xdg_toplevel;
    const struct xdg_surface_events *xs_events;
    const struct xdg_toplevel_events *tl_events;
    void *xs_data, *tl_data;

    int x, y, w, h;                      /* x,y relative to output */
    int topmost;

    int over, local_x, local_y;          /* pointer */
    int ptr_x, ptr_y;                    /* last known global pointer position */
    unsigned buttons;
    int dragging, grab_x, grab_y;
    double drag_x, drag_y;               /* unrounded position while dragging */

    int cursor_shape;                    /* wp_cursor_shape_device_v1.shape, 0 hidden */
    uint32_t cursor_serial;              /* serial from the last pointer enter */
} S = { .w = 512, .h = 512, .topmost = 1, .cursor_shape = 1 /* default */ };

/* Only one wp_linux_drm_syncobj_surface may exist per wl_surface, but NVIDIA's
 * EGL and Vulkan backends each create one for Unity's window; the second one
 * is a protocol error that makes strict compositors (niri) kill the client.
 * Hand every caller the same object instead, reference counted, so explicit
 * synchronization keeps working. */
#define MAX_SYNC_SHARES 8
static struct {
    uint32_t surface_id;
    struct wl_proxy *syncobj;
    int refs;
} sync_shares[MAX_SYNC_SHARES];
static int n_sync_shares;

typedef struct wl_proxy *(*marshal_array_flags_t)(struct wl_proxy *, uint32_t,
        const struct wl_interface *, uint32_t, uint32_t, union wl_argument *);
static marshal_array_flags_t real_marshal;
static int (*real_add_listener)(struct wl_proxy *, void (**)(void), void *);

static void resolve(void)
{
    if (real_marshal) return;
    real_add_listener = dlsym(RTLD_NEXT, "wl_proxy_add_listener");
    real_marshal = (marshal_array_flags_t)dlsym(RTLD_NEXT, "wl_proxy_marshal_array_flags");
    if (!real_marshal) { LOG("libwayland-client >= 1.20 is required"); abort(); }
}

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
                         int32_t ph, int32_t sub, const char *mk, const char *md, int32_t t)
{ struct output *out = d; out->geom_x = x; out->geom_y = y; out->transform = t; }
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t r)
{ struct output *out = d; if (flags & WL_OUTPUT_MODE_CURRENT) { out->mode_w = w; out->mode_h = h; } }
static void out_done(void *d, struct wl_output *o) {}
static void out_scale(void *d, struct wl_output *o, int32_t s) { ((struct output *)d)->scale = s; }
static void out_name(void *d, struct wl_output *o, const char *n)
{ struct output *out = d; snprintf(out->name, sizeof out->name, "%s", n); }
static void out_desc(void *d, struct wl_output *o, const char *s) {}
static const struct wl_output_listener output_listener = {
    out_geometry, out_mode, out_done, out_scale, out_name, out_desc
};

/* xdg-output gives the logical position and size, which is what layer-shell
 * margins and the C# monitor rectangles use. Without it, fall back to the
 * wl_output mode divided by an integer scale. */
static void xdg_out_position(void *d, struct zxdg_output_v1 *x, int32_t px, int32_t py)
{ struct output *o = d; o->x = px; o->y = py; o->has_logical = 1; }
static void xdg_out_size(void *d, struct zxdg_output_v1 *x, int32_t w, int32_t h)
{ struct output *o = d; o->w = w; o->h = h; o->has_logical = 1; }
static void xdg_out_done(void *d, struct zxdg_output_v1 *x) {}
static void xdg_out_name(void *d, struct zxdg_output_v1 *x, const char *n)
{ struct output *o = d; if (!o->name[0]) snprintf(o->name, sizeof o->name, "%s", n); }
static void xdg_out_desc(void *d, struct zxdg_output_v1 *x, const char *s) {}
static const struct zxdg_output_v1_listener xdg_output_listener = {
    xdg_out_position, xdg_out_size, xdg_out_done, xdg_out_name, xdg_out_desc
};

static void output_attach_xdg(struct output *o)
{
    if (!S.xdg_output_manager || o->xdg || !o->wl) return;
    o->xdg = zxdg_output_manager_v1_get_xdg_output(S.xdg_output_manager, o->wl);
    zxdg_output_v1_add_listener(o->xdg, &xdg_output_listener, o);
}

static void output_logical(const struct output *o, int *x, int *y, int *w, int *h)
{
    if (o->has_logical) {
        *x = o->x; *y = o->y; *w = o->w; *h = o->h;
    } else {
        int s = o->scale > 0 ? o->scale : 1;
        *x = o->geom_x; *y = o->geom_y;
        *w = o->mode_w / s; *h = o->mode_h / s;
    }
}

static void apply_margin(void)
{
    if (S.layer)
        zwlr_layer_surface_v1_set_margin(S.layer, S.y, 0, 0, S.x);
}

/* The layer surface owns the pointer image. Shapes come from wp_cursor_shape_v1;
 * with only the core protocol the compositor's default arrow is left alone. */
static void apply_cursor(void)
{
    if (!S.pointer || !S.cursor_serial) return;
    if (S.cursor_shape <= 0) {
        wl_pointer_set_cursor(S.pointer, S.cursor_serial, NULL, 0, 0);
    } else if (S.cursor_shape_device) {
        wp_cursor_shape_device_v1_set_shape(S.cursor_shape_device,
                S.cursor_serial, (uint32_t)S.cursor_shape);
    }
}

static void sync_pointer_global(void)
{
    int ox = 0, oy = 0, w, h;
    if (S.output) output_logical(S.output, &ox, &oy, &w, &h);
    S.ptr_x = ox + S.x + S.local_x;
    S.ptr_y = oy + S.y + S.local_y;
}
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
                      wl_fixed_t x, wl_fixed_t y)
{
    if (s != S.surface) return;
    S.over = 1; S.local_x = wl_fixed_to_int(x); S.local_y = wl_fixed_to_int(y);
    if (!S.dragging) sync_pointer_global();
    S.cursor_serial = serial;
    apply_cursor();
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    if (s == S.surface) {
        S.over = 0; S.buttons = 0; S.dragging = 0; S.cursor_serial = 0;
    }
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    if (S.over) {
        S.local_x = wl_fixed_to_int(x); S.local_y = wl_fixed_to_int(y);
        /* While dragging, relative motion tracks the cursor; the compositor's
         * surface-local motion can lag behind layer-margin moves. */
        if (!S.dragging) sync_pointer_global();
    }
}

static double clamp(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Drags use relative motion: whether surface-local coordinates follow a surface
 * that moves during a button grab differs between compositors. */
static void relative_motion(void *d, struct zwp_relative_pointer_v1 *rp, uint32_t hi, uint32_t lo,
                            wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    if (!S.dragging || !(S.buttons & 1)) { S.dragging = 0; return; }
    S.drag_x += wl_fixed_to_double(dx);
    S.drag_y += wl_fixed_to_double(dy);
    if (S.output) {                      /* keep the grabbed point on screen */
        int ox, oy, w, h;
        output_logical(S.output, &ox, &oy, &w, &h);
        if (w > 0 && h > 0) {
            S.drag_x = clamp(S.drag_x, -S.grab_x, w - 1 - S.grab_x);
            S.drag_y = clamp(S.drag_y, -S.grab_y, h - 1 - S.grab_y);
        }
        S.ptr_x = ox + (int)(S.drag_x + S.grab_x);
        S.ptr_y = oy + (int)(S.drag_y + S.grab_y);
    }
    S.x = (int)S.drag_x; S.y = (int)S.drag_y;
    apply_margin();                      /* takes effect on Unity's next commit */
}
static const struct zwp_relative_pointer_v1_listener relative_listener = { relative_motion };

static void watch_relative(void)
{
    if (S.relative || !S.relative_manager || !S.pointer) return;
    S.relative = zwp_relative_pointer_manager_v1_get_relative_pointer(S.relative_manager, S.pointer);
    zwp_relative_pointer_v1_add_listener(S.relative, &relative_listener, NULL);
}

static void ptr_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time,
                       uint32_t button, uint32_t state)
{
    unsigned bit = button == BTN_LEFT ? 1 : button == BTN_RIGHT ? 2 : button == BTN_MIDDLE ? 4 : 0;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) S.buttons |= bit;
    else { S.buttons &= ~bit; if (button == BTN_LEFT) S.dragging = 0; }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {}
/* Seat is bound at version <= 4, so no frame/axis_source events arrive. */
static const struct wl_pointer_listener pointer_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion,
    .button = ptr_button, .axis = ptr_axis
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps)
{
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !S.pointer) {
        S.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(S.pointer, &pointer_listener, NULL);
        if (S.cursor_shape_manager)
            S.cursor_shape_device = wp_cursor_shape_manager_v1_get_pointer(
                    S.cursor_shape_manager, S.pointer);
        watch_relative();
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && S.pointer) {
        if (S.cursor_shape_device) wp_cursor_shape_device_v1_destroy(S.cursor_shape_device);
        S.cursor_shape_device = NULL;
        if (S.relative) zwp_relative_pointer_v1_destroy(S.relative);
        S.relative = NULL;
        wl_pointer_destroy(S.pointer);
        S.pointer = NULL; S.over = 0; S.buttons = 0; S.dragging = 0;
        S.cursor_serial = 0;
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) {}
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

#define MIN(a, b) ((a) < (b) ? (a) : (b))

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v)
{
    if (!strcmp(iface, wl_compositor_interface.name)) {
        S.compositor = wl_registry_bind(r, name, &wl_compositor_interface, MIN(v, 4));
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        S.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (msc_is_global(iface)) {
        msc_bind_global(r, name, iface, v);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        S.shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, MIN(v, 4));
    } else if (!strcmp(iface, zxdg_output_manager_v1_interface.name)) {
        S.xdg_output_manager = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, MIN(v, 3));
        for (int i = 0; i < S.n_outputs; i++)
            output_attach_xdg(&S.outputs[i]);
    } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
        S.cursor_shape_manager = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
        if (S.pointer && !S.cursor_shape_device)
            S.cursor_shape_device = wp_cursor_shape_manager_v1_get_pointer(
                    S.cursor_shape_manager, S.pointer);
    } else if (!strcmp(iface, zwp_relative_pointer_manager_v1_interface.name)) {
        S.relative_manager = wl_registry_bind(r, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (!strcmp(iface, wl_seat_interface.name) && !S.seat) {
        S.seat = wl_registry_bind(r, name, &wl_seat_interface, MIN(v, 4));
        wl_seat_add_listener(S.seat, &seat_listener, NULL);
    } else if (!strcmp(iface, wl_output_interface.name) && S.n_outputs < MAX_OUTPUTS) {
        struct output *o = &S.outputs[S.n_outputs++];
        o->global = name;
        o->wl = wl_registry_bind(r, name, &wl_output_interface, MIN(v, 4));
        wl_output_add_listener(o->wl, &output_listener, o);
        output_attach_xdg(o);
    }
}

/* A monitor went away: drop its objects, keep the array dense (the listener
 * data and the current-output pointer move with it) and rebuild the layer on
 * another output if the surface was on this one. */
static void output_remove(int index)
{
    struct output *o = &S.outputs[index];
    struct output *cur = S.output;
    int was_current = cur == o;

    if (o->wl) msc_output_removed(o->wl);
    if (o->xdg) { zxdg_output_v1_destroy(o->xdg); o->xdg = NULL; }
    if (o->wl) {
        if (wl_output_get_version(o->wl) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
            wl_output_release(o->wl);
        else
            wl_output_destroy(o->wl);
        o->wl = NULL;
    }
    for (int i = index; i < S.n_outputs - 1; i++) {
        S.outputs[i] = S.outputs[i + 1];
        if (S.outputs[i].wl) wl_output_set_user_data(S.outputs[i].wl, &S.outputs[i]);
        if (S.outputs[i].xdg) zxdg_output_v1_set_user_data(S.outputs[i].xdg, &S.outputs[i]);
    }
    S.n_outputs--;
    memset(&S.outputs[S.n_outputs], 0, sizeof S.outputs[0]);

    if (was_current) S.output = NULL;
    else if (cur > o) S.output = cur - 1;
    else S.output = cur;

    /* Do not talk to the compositor from inside a registry event; the next
     * surface commit rebuilds the layer. */
    if (was_current) S.need_layer = 1;
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t name)
{
    for (int i = 0; i < S.n_outputs; i++)
        if (S.outputs[i].global == name) { output_remove(i); return; }
}
static const struct wl_registry_listener registry_listener = { reg_global, reg_remove };

/* Bind our globals on a private queue (we are inside one of Unity's requests),
 * then move everything to the default queue so Unity's event pump serves us. */
static int bind_globals(struct wl_display *display)
{
    if (S.shell) return 1;
    struct wl_event_queue *q = wl_display_create_queue(display);
    struct wl_display *wrapper = wl_proxy_create_wrapper(display);
    wl_proxy_set_queue((struct wl_proxy *)wrapper, q);
    struct wl_registry *reg = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip_queue(display, q);
    wl_display_roundtrip_queue(display, q);   /* output and seat properties */

    struct wl_proxy *bound[] = { (void *)reg, (void *)S.compositor, (void *)S.shm,
                                 (void *)S.shell,
                                 (void *)S.xdg_output_manager, (void *)S.cursor_shape_manager,
                                 (void *)S.cursor_shape_device, (void *)S.seat, (void *)S.pointer,
                                 (void *)S.relative_manager, (void *)S.relative };
    for (size_t i = 0; i < sizeof bound / sizeof *bound; i++)
        if (bound[i]) wl_proxy_set_queue(bound[i], NULL);
    for (int i = 0; i < S.n_outputs; i++) {
        wl_proxy_set_queue((struct wl_proxy *)S.outputs[i].wl, NULL);
        if (S.outputs[i].xdg)
            wl_proxy_set_queue((struct wl_proxy *)S.outputs[i].xdg, NULL);
    }
    msc_configure(display, S.shm);
    watch_relative();   /* the manager may be announced after the seat */
    wl_event_queue_destroy(q);
    return S.shell && S.compositor;
}

static void layer_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial,
                            uint32_t w, uint32_t h)
{
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    /* New layer surfaces are unfocusable when they map (on-demand would take
     * the keyboard right away). Ask for it once the surface is on screen. */
    if (!S.kb_raised) {
        S.kb_raised = 1;
        if (zwlr_layer_surface_v1_get_version(ls) >= 4)
            zwlr_layer_surface_v1_set_keyboard_interactivity(ls,
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND);
    }
    /* 0x0 lets Unity keep the size it chose. */
    struct wl_array states;
    wl_array_init(&states);
    if (S.tl_events) S.tl_events->configure(S.tl_data, S.xdg_toplevel, 0, 0, &states);
    wl_array_release(&states);
    if (S.xs_events) S.xs_events->configure(S.xs_data, S.xdg_surface, serial);
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *ls)
{
    /* The compositor gave up on the surface (its output went away). Do not
     * close Unity's window; a new layer surface is created before the next
     * commit, on one of the outputs that are left. */
    zwlr_layer_surface_v1_destroy(ls);
    if (S.layer == ls) { S.layer = NULL; S.need_layer = 1; }
    LOG("layer surface closed by the compositor");
}
static const struct zwlr_layer_surface_v1_listener layer_listener = { layer_configure, layer_closed };

static uint32_t layer_for(int topmost)
{ return topmost ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY : ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM; }

static void create_layer(void)
{
    if (!S.surface || !S.shell) return;
    const char *want = getenv("MATE_LAYER_OUTPUT");
    S.output = S.n_outputs ? &S.outputs[0] : NULL;
    for (int i = 0; want && i < S.n_outputs; i++)
        if (!strcmp(S.outputs[i].name, want)) S.output = &S.outputs[i];

    S.layer = zwlr_layer_shell_v1_get_layer_surface(S.shell, S.surface,
            S.output ? S.output->wl : NULL, layer_for(S.topmost), "mateengine");
    zwlr_layer_surface_v1_add_listener(S.layer, &layer_listener, NULL);
    zwlr_layer_surface_v1_set_anchor(S.layer,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_exclusive_zone(S.layer, -1);   /* margins ignore panels */
    zwlr_layer_surface_v1_set_size(S.layer, S.w, S.h);
    if (zwlr_layer_surface_v1_get_version(S.layer) >= 4)
        zwlr_layer_surface_v1_set_keyboard_interactivity(S.layer,
                ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    S.kb_raised = 0;
    apply_margin();
    LOG("layer surface created on %s", S.output ? S.output->name : "(compositor's choice)");
}

static void destroy_layer(void)
{
    if (S.layer) zwlr_layer_surface_v1_destroy(S.layer);
    S.layer = NULL;
    S.kb_raised = 0;
    S.over = 0; S.dragging = 0;
}

static int from_unity(void *caller)
{
    Dl_info info;
    return dladdr(caller, &info) && info.dli_fname && strstr(info.dli_fname, "UnityPlayer");
}

static struct wl_proxy *marshal(void *caller, struct wl_proxy *p, uint32_t op,
        const struct wl_interface *iface, uint32_t version, uint32_t flags, va_list ap)
{
    resolve();
    const struct wl_interface *self = *(const struct wl_interface *const *)p;  /* wl_object */
    union wl_argument a[20];
    int n = 0;
    for (const char *s = self->methods[op].signature; *s && n < 20; s++) {
        switch (*s) {
        case 'i': a[n++].i = va_arg(ap, int32_t); break;
        case 'u': a[n++].u = va_arg(ap, uint32_t); break;
        case 'f': a[n++].f = va_arg(ap, wl_fixed_t); break;
        case 's': a[n++].s = va_arg(ap, const char *); break;
        case 'o': case 'n': a[n++].o = va_arg(ap, struct wl_object *); break;
        case 'a': a[n++].a = va_arg(ap, struct wl_array *); break;
        case 'h': a[n++].h = va_arg(ap, int32_t); break;
        default: break;   /* version digits and '?' */
        }
    }

    if (!strcmp(self->name, "xdg_wm_base") && op == WM_BASE_GET_XDG_SURFACE &&
        !S.xdg_surface && from_unity(caller)) {
        if (S.display && bind_globals(S.display)) {
            S.surface = (struct wl_surface *)a[1].o;
            /* Unity marks the whole window opaque before we see the surface;
             * the layer must stay transparent. Later calls are filtered below. */
            wl_surface_set_opaque_region(S.surface, NULL);
            S.dummy = wl_compositor_create_surface(S.compositor);
            create_layer();
            a[1].o = (struct wl_object *)S.dummy;
            S.xdg_surface = real_marshal(p, op, iface, version, flags, a);
            return S.xdg_surface;
        }
        LOG("compositor has no zwlr_layer_shell_v1; keeping a normal window");
    } else if (S.xdg_surface && p == S.xdg_surface) {
        if (op == XS_SET_WINDOW_GEOMETRY) { ml_set_size(a[2].i, a[3].i); return NULL; }
        if (op == XS_ACK_CONFIGURE) return NULL;   /* serial belongs to the layer surface */
        if (op == XS_GET_TOPLEVEL)
            return S.xdg_toplevel = real_marshal(p, op, iface, version, flags, a);
        if (op == XS_DESTROY) {
            destroy_layer();
            struct wl_proxy *r = real_marshal(p, op, iface, version, flags, a);
            wl_surface_destroy(S.dummy);
            S.dummy = NULL; S.surface = NULL;
            S.xdg_surface = S.xdg_toplevel = NULL;
            S.xs_events = NULL; S.tl_events = NULL;
            return r;
        }
    } else if (!strcmp(self->name, "wp_linux_drm_syncobj_manager_v1") &&
               op == SYNC_GET_SURFACE) {
        uint32_t sid = wl_proxy_get_id((struct wl_proxy *)a[1].o);
        for (int i = 0; i < n_sync_shares; i++) {
            if (sync_shares[i].surface_id == sid) {
                sync_shares[i].refs++;
                LOG("shared syncobj surface %u (refs=%d)", sid, sync_shares[i].refs);
                return sync_shares[i].syncobj;
            }
        }
        struct wl_proxy *r = real_marshal(p, op, iface, version, flags, a);
        if (r && n_sync_shares < MAX_SYNC_SHARES) {
            sync_shares[n_sync_shares].surface_id = sid;
            sync_shares[n_sync_shares].syncobj = r;
            sync_shares[n_sync_shares].refs = 1;
            n_sync_shares++;
        }
        return r;
    } else if (!strcmp(self->name, "wp_linux_drm_syncobj_surface_v1") &&
               op == SYNC_SURFACE_DESTROY) {
        for (int i = 0; i < n_sync_shares; i++) {
            if (sync_shares[i].syncobj != p) continue;
            if (--sync_shares[i].refs > 0) return NULL;   /* keep it alive for the others */
            sync_shares[i] = sync_shares[--n_sync_shares];
            break;
        }
    } else if (S.surface && p == (struct wl_proxy *)S.surface) {
        if (op == WL_SURFACE_COMMIT && S.need_layer && !S.layer) {
            /* The old layer surface is gone with its output; give the same
             * wl_surface a new role before Unity commits, so it maps again. */
            S.need_layer = 0;
            create_layer();
        }
        if (from_unity(caller)) {
            if (op == WL_SURFACE_SET_INPUT_REGION) return NULL;   /* ours to manage */
            if (op == WL_SURFACE_SET_OPAQUE_REGION) a[0].o = NULL; /* stay transparent */
        }
        if (op == WL_SURFACE_DESTROY) {
            destroy_layer();
            uint32_t sid = wl_proxy_get_id(p);
            for (int i = 0; i < n_sync_shares; ) {
                if (sync_shares[i].surface_id == sid)
                    sync_shares[i] = sync_shares[--n_sync_shares];   /* id may be reused */
                else
                    i++;
            }
            S.surface = NULL;
        }
    }
    return real_marshal(p, op, iface, version, flags, a);
}

#define FORWARD(iface, version, flags)                                          \
    va_list ap; va_start(ap, last);                                             \
    struct wl_proxy *r = marshal(__builtin_return_address(0), p, op,            \
                                 iface, version, flags, ap);                    \
    va_end(ap)

EXPORT void wl_proxy_marshal(struct wl_proxy *p, uint32_t op, ...)
{
    va_list ap; va_start(ap, op);
    marshal(__builtin_return_address(0), p, op, NULL, wl_proxy_get_version(p), 0, ap);
    va_end(ap);
}

EXPORT struct wl_proxy *wl_proxy_marshal_constructor(struct wl_proxy *p, uint32_t op,
        const struct wl_interface *last, ...)
{ FORWARD(last, wl_proxy_get_version(p), 0); return r; }

EXPORT struct wl_proxy *wl_proxy_marshal_constructor_versioned(struct wl_proxy *p, uint32_t op,
        const struct wl_interface *iface, uint32_t last, ...)
{ FORWARD(iface, last, 0); return r; }

EXPORT struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *p, uint32_t op,
        const struct wl_interface *iface, uint32_t version, uint32_t last, ...)
{ FORWARD(iface, version, last); return r; }

EXPORT int wl_proxy_add_listener(struct wl_proxy *p, void (**impl)(void), void *data)
{
    resolve();
    if (p && p == S.xdg_surface) { S.xs_events = (const void *)impl; S.xs_data = data; return 0; }
    if (p && p == S.xdg_toplevel) { S.tl_events = (const void *)impl; S.tl_data = data; return 0; }
    return real_add_listener(p, impl, data);
}

/* libwayland < 1.23 cannot get the display from a proxy, so note it here. */
EXPORT struct wl_display *wl_display_connect(const char *name)
{
    static struct wl_display *(*real_connect)(const char *);
    if (!real_connect) real_connect = dlsym(RTLD_NEXT, "wl_display_connect");
    struct wl_display *d = real_connect(name);
    if (d && from_unity(__builtin_return_address(0))) {
        S.display = d;
        unsetenv("LD_PRELOAD");   /* helpers Unity spawns must not inherit the hook */
    }
    return d;
}

/* libmateswapchain (below) needs the real loader without going through our
 * own dlopen hook below, which would send it back to the shim. */
EXPORT void *ml_real_dlopen(const char *file, int mode)
{
    static void *(*real_dlopen)(const char *, int);
    if (!real_dlopen) real_dlopen = dlsym(RTLD_NEXT, "dlopen");
    return real_dlopen(file, mode);
}

/* Replace "libX.so" with a sibling of this library. */
static const char *sibling(const char *name)
{
    static char path[4096];
    Dl_info self;
    if (!dladdr((void *)&S, &self) || !self.dli_fname) return name;
    snprintf(path, sizeof path, "%s", self.dli_fname);
    char *slash = strrchr(path, '/');
    if (!slash) return name;
    snprintf(slash + 1, sizeof path - (slash + 1 - path), "%s", name);
    return path;
}

EXPORT void *dlopen(const char *file, int mode)
{
    if (file && !strcmp(file, "libwayland-client.so.0"))
        file = sibling("libmatelayer.so");
    /* Unity asks the Vulkan loader for an opaque window; the shim makes the
     * swapchain alpha-capable so the layer surface can be transparent. */
    else if (file && !strcmp(file, "libvulkan.so.1"))
        file = sibling("libmateswapchain.so");
    return ml_real_dlopen(file, mode);   /* tail call keeps the caller's RUNPATH */
}

EXPORT int ml_is_active(void) { return S.layer != NULL; }

EXPORT void ml_set_position(int x, int y)
{
    if (S.output) {
        int ox, oy, ow, oh;
        output_logical(S.output, &ox, &oy, &ow, &oh);
        x -= ox; y -= oy;
    }
    S.x = x; S.y = y;
    apply_margin();
}
EXPORT void ml_get_position(int *x, int *y)
{
    int ox = 0, oy = 0, ow, oh;
    if (S.output) output_logical(S.output, &ox, &oy, &ow, &oh);
    *x = S.x + ox;
    *y = S.y + oy;
}
EXPORT void ml_set_size(int w, int h)
{
    if (w <= 0 || h <= 0 || (w == S.w && h == S.h)) return;
    S.w = w; S.h = h;
    if (S.layer) zwlr_layer_surface_v1_set_size(S.layer, w, h);
}
EXPORT void ml_get_size(int *w, int *h) { *w = S.w; *h = S.h; }

EXPORT void ml_set_topmost(int topmost)
{
    S.topmost = !!topmost;
    if (S.layer && zwlr_layer_surface_v1_get_version(S.layer) >= 2)
        zwlr_layer_surface_v1_set_layer(S.layer, layer_for(S.topmost));
}

EXPORT void ml_set_dragging(int dragging)
{
    int want = dragging && (S.buttons & 1);
    if (want == S.dragging) return;   /* repeated calls must not reset the grab */
    S.dragging = want;
    if (want) {
        S.grab_x = S.local_x; S.grab_y = S.local_y;
        S.drag_x = S.x; S.drag_y = S.y;
    }
}

EXPORT void ml_set_input_rects(const int *rects, int count)
{
    if (!S.surface || !S.compositor) return;
    if (count < 0) { wl_surface_set_input_region(S.surface, NULL); return; }
    struct wl_region *region = wl_compositor_create_region(S.compositor);
    for (int i = 0; i < count; i++, rects += 4)
        wl_region_add(region, rects[0], rects[1], rects[2], rects[3]);
    wl_surface_set_input_region(S.surface, region);
    wl_region_destroy(region);
}

EXPORT int ml_get_pointer(int *x, int *y)
{
    if (x) *x = S.ptr_x;
    if (y) *y = S.ptr_y;
    return S.over;
}
EXPORT unsigned ml_get_buttons(void) { return S.buttons; }

EXPORT int ml_monitor_count(void) { return S.n_outputs; }
EXPORT int ml_get_monitor(int i, int *x, int *y, int *w, int *h)
{
    int lw, lh;
    if (i < 0 || i >= S.n_outputs) return 0;
    output_logical(&S.outputs[i], x, y, &lw, &lh);
    if (lw <= 0 || lh <= 0) return 0;
    *w = lw; *h = lh;
    return 1;
}
EXPORT int ml_monitor_name(int i, char *buf, int len)
{
    if (i < 0 || i >= S.n_outputs || !buf || len <= 0) return 0;
    snprintf(buf, len, "%s", S.outputs[i].name);
    return (int)strlen(buf);
}

EXPORT int ml_screen_sample(const int *rects, int count, float *rgb)
{
    struct msc_output outs[MAX_OUTPUTS];
    int n = 0;
    for (int i = 0; i < S.n_outputs; i++) {
        int x, y, w, h;
        if (!S.outputs[i].wl) continue;
        output_logical(&S.outputs[i], &x, &y, &w, &h);
        if (w <= 0 || h <= 0) continue;
        outs[n].wl = S.outputs[i].wl;
        outs[n].x = x; outs[n].y = y;
        outs[n].w = w; outs[n].h = h;
        outs[n].transform = S.outputs[i].transform;
        n++;
    }
    return msc_sample(outs, n, rects, count, rgb);
}

EXPORT void ml_set_cursor(int shape)
{
    /* wp_cursor_shape_device_v1.shape: 0 hides, 1 default, 16 grab, 17 grabbing. */
    if (shape < 0) shape = 1;
    if (S.cursor_shape == shape) return;
    S.cursor_shape = shape;
    if (S.over) apply_cursor();
}
