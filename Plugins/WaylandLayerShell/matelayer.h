/* API used by MateEngine's C# side (WaylandLayerManager.cs). Main thread only. */
#ifndef MATELAYER_H
#define MATELAYER_H

#include <stdint.h>

int  ml_is_active(void);                 /* 1 once Unity's window is a layer surface */
void ml_set_position(int x, int y);      /* global logical coordinates */
void ml_get_position(int *x, int *y);
void ml_set_size(int w, int h);
void ml_get_size(int *w, int *h);
void ml_set_topmost(int topmost);        /* OVERLAY layer, else BOTTOM */
void ml_set_dragging(int dragging);      /* window follows the pointer while set */
/* wp_cursor_shape_device_v1.shape: 0 hides, 1 default, 16 grab, 17 grabbing. */
void ml_set_cursor(int shape);
/* rects = x,y,w,h quadruples in surface coordinates. count 0: fully click-through.
 * count < 0: whole surface takes input. */
void ml_set_input_rects(const int *rects, int count);
/* Last pointer position seen over our surfaces; returns 1 if the pointer is over one now. */
int  ml_get_pointer(int *x, int *y);
unsigned ml_get_buttons(void);           /* bit0 left, bit1 right, bit2 middle */
int  ml_monitor_count(void);
int  ml_get_monitor(int index, int *x, int *y, int *w, int *h);
int  ml_monitor_name(int index, char *buf, int len);

/* Compositor windows from Hyprland, Sway or niri IPC (other clients' toplevels and
 * layer-shell docks). Handles are opaque, stay stable while a window exists and
 * are never 0 or 1. Rects are in global logical desktop coordinates. */
#define ML_WIN_VISIBLE    1
#define ML_WIN_FULLSCREEN 2
#define ML_WIN_MAXIMIZED  4
#define ML_WIN_DESKTOP    8
#define ML_WIN_DOCK       16

int  ml_window_count(void);              /* refreshes at most every 50 ms */
int  ml_window_list(int64_t *handles, int max);   /* stacking order, bottom to top */
int  ml_window_info(int64_t handle, int *pid, int *x, int *y, int *w, int *h, int *flags);
int  ml_window_class(int64_t handle, char *buf, int len);   /* returns bytes written */
/* Adds a synthetic dock at the bottom of every monitor while enabled. Useful for
 * niri and Sway, whose IPC does not expose the geometry of layer-shell panels. */
void ml_set_monitor_sitting(int enabled);
/* Global pointer position from compositor IPC; returns 0 when unavailable. */
int  ml_global_cursor(int *x, int *y);

/* Samples the average color of rects (x,y,w,h quadruples in global logical desktop
 * coordinates) from the compositor's screen capture. Fills rgb with 3 floats (0..1)
 * per rect and returns 1 when a previous capture result was ready; otherwise starts
 * a capture and returns 0. Capture events are processed by the display event pump. */
int  ml_screen_sample(const int *rects, int count, float *rgb);

#endif
