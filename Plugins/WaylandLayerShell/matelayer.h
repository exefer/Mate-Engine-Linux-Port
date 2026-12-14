/* API used by MateEngine's C# side (WaylandLayerManager.cs). Main thread only. */
#ifndef MATELAYER_H
#define MATELAYER_H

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

#endif
