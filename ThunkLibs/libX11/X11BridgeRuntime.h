// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
#include <cstdint>
extern "C" {
#else
#include <stdint.h>
#endif

typedef struct Display Display;
typedef uintptr_t Window;
typedef uintptr_t Drawable;
typedef uintptr_t Colormap;
typedef uintptr_t Pixmap;
typedef unsigned long Atom;
typedef unsigned long VisualID;
typedef unsigned long KeySym;
typedef struct Visual Visual;
typedef struct XSetWindowAttributes XSetWindowAttributes;
typedef struct XSizeHints XSizeHints;
typedef struct _XGC* GC;
typedef int Bool;

typedef struct XVisualInfo {
  Visual* visual;
  VisualID visualid;
  int screen;
  int depth;
  int c_class;
  unsigned long red_mask;
  unsigned long green_mask;
  unsigned long blue_mask;
  int colormap_size;
  int bits_per_rgb;
} XVisualInfo;

#define X11_KeyPress 2
#define X11_KeyRelease 3
#define X11_ButtonPress 4
#define X11_ButtonRelease 5
#define X11_MotionNotify 6
#define X11_Expose 12
#define X11_ConfigureNotify 22
#define X11_ClientMessage 33

typedef struct XImage {
  int width;
  int height;
  int xoffset;
  int format;
  char* data;
  int byte_order;
  int bitmap_unit;
  int bitmap_bit_order;
  int bitmap_pad;
  int depth;
  int bytes_per_line;
  int bits_per_pixel;
} XImage;

typedef struct XKeyEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window window;
  Window root;
  Window subwindow;
  unsigned long time;
  int x;
  int y;
  int x_root;
  int y_root;
  unsigned int state;
  unsigned int keycode;
  Bool same_screen;
} XKeyEvent;

typedef struct XButtonEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window window;
  Window root;
  Window subwindow;
  unsigned long time;
  int x;
  int y;
  int x_root;
  int y_root;
  unsigned int state;
  unsigned int button;
  Bool same_screen;
} XButtonEvent;

typedef struct XMotionEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window window;
  Window root;
  Window subwindow;
  unsigned long time;
  int x;
  int y;
  int x_root;
  int y_root;
  unsigned int state;
  char is_hint;
  Bool same_screen;
} XMotionEvent;

typedef struct XConfigureEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window event;
  Window window;
  int x;
  int y;
  int width;
  int height;
} XConfigureEvent;

typedef struct XClientMessageEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window window;
  unsigned long message_type;
  int format;
} XClientMessageEvent;

typedef struct XExposeEvent {
  int type;
  unsigned long serial;
  Bool send_event;
  Display* display;
  Window window;
  int x;
  int y;
  int width;
  int height;
  int count;
} XExposeEvent;

typedef union XEvent {
  int type;
  XKeyEvent xkey;
  XButtonEvent xbutton;
  XMotionEvent xmotion;
  XExposeEvent xexpose;
  XConfigureEvent xconfigure;
  XClientMessageEvent xclient;
  long pad[24];
} XEvent;

Display* fex_XOpenDisplay(const char* display_name);
int fex_XCloseDisplay(Display* display);
Window fex_XDefaultRootWindow(Display* display);
Window fex_XCreateSimpleWindow(Display* display, Window parent, int x, int y,
                               unsigned int width, unsigned int height,
                               unsigned int border_width, unsigned long border,
                               unsigned long background);
int fex_XDestroyWindow(Display* display, Window w);
int fex_XMapWindow(Display* display, Window w);
int fex_XStoreName(Display* display, Window w, const char* window_name);
int fex_XSelectInput(Display* display, Window w, long event_mask);
GC fex_XCreateGC(Display* display, Drawable d, unsigned long valuemask, const void* values);
int fex_XFreeGC(Display* display, GC gc);
int fex_XPutImage(Display* display, Drawable d, GC gc, XImage* image,
                  int src_x, int src_y, int dest_x, int dest_y,
                  unsigned int width, unsigned int height);
int fex_XFlush(Display* display);
int fex_XSync(Display* display, Bool discard);
int fex_XPending(Display* display);
int fex_XNextEvent(Display* display, XEvent* event_return);
int fex_XDefaultScreen(Display* display);
Window fex_XRootWindow(Display* display, int screen_number);
int fex_XSetForeground(Display* display, GC gc, unsigned long foreground);
int fex_XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                       unsigned int width, unsigned int height);
int fex_XResizeWindow(Display* display, Window w, unsigned int width, unsigned int height);
KeySym fex_XLookupKeysym(XKeyEvent* ev, int index);
int fex_XParseGeometry(const char* parsestring, int* x_return, int* y_return,
                       unsigned int* width_return, unsigned int* height_return);

#ifdef __cplusplus
} // extern "C"
#endif
