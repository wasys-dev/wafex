// SPDX-License-Identifier: MIT
#include <cstdlib>

extern "C" {

struct wl_surface;

struct wl_egl_window {
  wl_surface* surface;
  int width;
  int height;
  int attached_width;
  int attached_height;
};

wl_egl_window* wl_egl_window_create(wl_surface* surface, int width, int height) {
  auto* win = static_cast<wl_egl_window*>(std::calloc(1, sizeof(wl_egl_window)));
  if (!win) {
    return nullptr;
  }
  win->surface = surface;
  win->width = width;
  win->height = height;
  win->attached_width = width;
  win->attached_height = height;
  return win;
}

void wl_egl_window_destroy(wl_egl_window* egl_window) {
  std::free(egl_window);
}

void wl_egl_window_resize(wl_egl_window* egl_window, int width, int height, int dx, int dy) {
  (void)dx;
  (void)dy;
  if (!egl_window) {
    return;
  }
  egl_window->width = width;
  egl_window->height = height;
  egl_window->attached_width = width;
  egl_window->attached_height = height;
}

void wl_egl_window_get_attached_size(wl_egl_window* egl_window, int* width, int* height) {
  if (!egl_window) {
    return;
  }
  if (width) {
    *width = egl_window->attached_width;
  }
  if (height) {
    *height = egl_window->attached_height;
  }
}

} // extern "C"
