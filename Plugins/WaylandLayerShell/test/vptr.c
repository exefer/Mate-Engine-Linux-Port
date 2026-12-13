/* Test helper: a persistent virtual mouse. Reads "m x y" and "b state 0" lines.
 * VPTR_WIDTH/VPTR_HEIGHT are the output's logical size, so coordinates map 1:1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include "vp.h"
static struct zwlr_virtual_pointer_manager_v1 *m;
static void g(void*d,struct wl_registry*r,uint32_t n,const char*i,uint32_t v){ if(!strcmp(i,zwlr_virtual_pointer_manager_v1_interface.name)) m=wl_registry_bind(r,n,&zwlr_virtual_pointer_manager_v1_interface,1);}
static void gr(void*d,struct wl_registry*r,uint32_t n){}
static const struct wl_registry_listener l={g,gr};
int main(void){ struct wl_display*d=wl_display_connect(0); wl_registry_add_listener(wl_display_get_registry(d),&l,0); wl_display_roundtrip(d);
 struct zwlr_virtual_pointer_v1*p=zwlr_virtual_pointer_manager_v1_create_virtual_pointer(m,0); wl_display_roundtrip(d);
 int extent_w=1920, extent_h=1080; const char*ew=getenv("VPTR_WIDTH"),*eh=getenv("VPTR_HEIGHT");
 if(ew) extent_w=atoi(ew); if(eh) extent_h=atoi(eh);
 char c; int a,b; unsigned t=1; while(scanf(" %c %d %d",&c,&a,&b)==3){ t+=16;
  if(c=='m') zwlr_virtual_pointer_v1_motion_absolute(p,t,a,b,extent_w,extent_h);
  if(c=='r') zwlr_virtual_pointer_v1_motion(p,t,wl_fixed_from_int(a),wl_fixed_from_int(b));
  if(c=='b') zwlr_virtual_pointer_v1_button(p,t,0x110,a);
  zwlr_virtual_pointer_v1_frame(p); wl_display_roundtrip(d);} return 0; }
