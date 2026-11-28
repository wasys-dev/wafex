// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|X11
$end_info$
*/

#include "X11BridgeRuntime.h"
#include "common/Guest.h"

#include <cstdlib>

#include "thunkgen_guest_libX11.inl"

LOAD_LIB(libX11)

extern "C" {

Display* XOpenDisplay(const char* display_name) {
  return fex_XOpenDisplay(display_name);
}

int XCloseDisplay(Display* display) {
  return fex_XCloseDisplay(display);
}

int XDefaultScreen(Display* display) {
  return fex_XDefaultScreen(display);
}

Window XDefaultRootWindow(Display* display) {
  return fex_XDefaultRootWindow(display);
}

Window XRootWindow(Display* display, int screen_number) {
  return fex_XRootWindow(display, screen_number);
}

Window XCreateSimpleWindow(Display* display, Window parent, int x, int y,
                           unsigned int width, unsigned int height,
                           unsigned int border_width, unsigned long border,
                           unsigned long background) {
  return fex_XCreateSimpleWindow(display, parent, x, y, width, height, border_width, border,
                                 background);
}

int XDestroyWindow(Display* display, Window w) {
  return fex_XDestroyWindow(display, w);
}

int XMapWindow(Display* display, Window w) {
  return fex_XMapWindow(display, w);
}

int XStoreName(Display* display, Window w, const char* window_name) {
  return fex_XStoreName(display, w, window_name);
}

int XSelectInput(Display* display, Window w, long event_mask) {
  return fex_XSelectInput(display, w, event_mask);
}

GC XCreateGC(Display* display, Drawable d, unsigned long valuemask, const void* values) {
  return fex_XCreateGC(display, d, valuemask, values);
}

int XFreeGC(Display* display, GC gc) {
  return fex_XFreeGC(display, gc);
}

int XSetForeground(Display* display, GC gc, unsigned long foreground) {
  return fex_XSetForeground(display, gc, foreground);
}

int XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                   unsigned int width, unsigned int height) {
  return fex_XFillRectangle(display, d, gc, x, y, width, height);
}

XImage* XCreateImage(Display* display, void* visual, unsigned int depth, int format,
                     int offset, char* data, unsigned int width, unsigned int height,
                     int bitmap_pad, int bytes_per_line) {
  (void)display;
  (void)visual;
  auto* img = static_cast<XImage*>(std::calloc(1, sizeof(XImage)));
  if (!img) {
    return nullptr;
  }
  img->width = static_cast<int>(width);
  img->height = static_cast<int>(height);
  img->xoffset = offset;
  img->format = format;
  img->data = data;
  img->bitmap_unit = 32;
  img->bitmap_pad = (bitmap_pad > 0) ? bitmap_pad : 32;
  img->depth = static_cast<int>(depth);
  img->bits_per_pixel = 32;
  img->bytes_per_line = (bytes_per_line > 0) ? bytes_per_line : static_cast<int>(width * 4u);
  return img;
}

int XDestroyImage(XImage* img) {
  if (!img) {
    return 0;
  }
  std::free(img->data);
  std::free(img);
  return 1;
}

int XPutImage(Display* display, Drawable d, GC gc, XImage* image,
              int src_x, int src_y, int dest_x, int dest_y,
              unsigned int width, unsigned int height) {
  return fex_XPutImage(display, d, gc, image, src_x, src_y, dest_x, dest_y, width, height);
}

int XFlush(Display* display) {
  return fex_XFlush(display);
}

int XSync(Display* display, Bool discard) {
  return fex_XSync(display, discard);
}

int XPending(Display* display) {
  return fex_XPending(display);
}

int XNextEvent(Display* display, XEvent* event_return) {
  return fex_XNextEvent(display, event_return);
}

} // extern "C"
