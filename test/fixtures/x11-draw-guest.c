// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "X11BridgeRuntime.h"

Display* XOpenDisplay(const char* display_name);
int XCloseDisplay(Display* display);
int XDefaultScreen(Display* display);
Window XRootWindow(Display* display, int screen_number);
Window XCreateSimpleWindow(Display* display, Window parent, int x, int y,
                           unsigned int width, unsigned int height,
                           unsigned int border_width, unsigned long border,
                           unsigned long background);
int XDestroyWindow(Display* display, Window w);
int XMapWindow(Display* display, Window w);
int XStoreName(Display* display, Window w, const char* window_name);
int XSelectInput(Display* display, Window w, long event_mask);
GC XCreateGC(Display* display, Drawable d, unsigned long valuemask, const void* values);
int XFreeGC(Display* display, GC gc);
int XSetForeground(Display* display, GC gc, unsigned long foreground);
int XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                   unsigned int width, unsigned int height);
XImage* XCreateImage(Display* display, void* visual, unsigned int depth, int format,
                     int offset, char* data, unsigned int width, unsigned int height,
                     int bitmap_pad, int bytes_per_line);
int XDestroyImage(XImage* img);
int XPutImage(Display* display, Drawable d, GC gc, XImage* image,
              int src_x, int src_y, int dest_x, int dest_y,
              unsigned int width, unsigned int height);
int XFlush(Display* display);
int XSync(Display* display, Bool discard);
int XPending(Display* display);
int XNextEvent(Display* display, XEvent* event_return);

#define ZPixmap 2
#define ExposureMask (1L << 15)
#define KeyPressMask (1L << 0)

int main(void) {
  const unsigned int width = 128;
  const unsigned int height = 128;

  Display* dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "XOpenDisplay failed\n");
    return 1;
  }

  int screen = XDefaultScreen(dpy);
  Window root = XRootWindow(dpy, screen);
  Window win = XCreateSimpleWindow(dpy, root, 0, 0, width, height, 0, 0, 0);
  if (!win) {
    fprintf(stderr, "XCreateSimpleWindow failed\n");
    XCloseDisplay(dpy);
    return 2;
  }

  XStoreName(dpy, win, "FEX X11 Draw");
  XSelectInput(dpy, win, ExposureMask | KeyPressMask);
  XMapWindow(dpy, win);

  GC gc = XCreateGC(dpy, win, 0, NULL);
  if (!gc) {
    fprintf(stderr, "XCreateGC failed\n");
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 3;
  }
  XSetForeground(dpy, gc, 0x00FFFFFFul);

  uint32_t* pixels = (uint32_t*)calloc((size_t)width * (size_t)height, sizeof(uint32_t));
  if (!pixels) {
    fprintf(stderr, "calloc pixels failed\n");
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 4;
  }

  XImage* img = XCreateImage(dpy, NULL, 24, ZPixmap, 0, (char*)pixels,
                             width, height, 32, (int)(width * 4u));
  if (!img) {
    fprintf(stderr, "XCreateImage failed\n");
    free(pixels);
    XFreeGC(dpy, gc);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 5;
  }

  for (int frame = 0; frame < 2; ++frame) {
    for (unsigned int y = 0; y < height; ++y) {
      for (unsigned int x = 0; x < width; ++x) {
        const unsigned int checker = (((x >> 4) ^ (y >> 4)) & 1u);
        const uint32_t r = (x * 2u + (unsigned int)(frame * 48)) & 0xFFu;
        const uint32_t g = (y * 2u + (checker ? 64u : 0u)) & 0xFFu;
        const uint32_t b = checker ? 0xD0u : 0x30u;
        pixels[y * width + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
      }
    }
    XPutImage(dpy, win, gc, img, 0, 0, 0, 0, width, height);
    XFlush(dpy);
    XSync(dpy, 0);
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
    }
  }

  XDestroyImage(img);
  XFreeGC(dpy, gc);
  XDestroyWindow(dpy, win);
  XCloseDisplay(dpy);

  printf("X11_DRAW_OK frames=2\n");
  return 0;
}
