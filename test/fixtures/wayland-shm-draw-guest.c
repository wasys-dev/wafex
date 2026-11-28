// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "WaylandThinABI.h"

typedef struct AppState {
  wl_compositor* compositor;
  wl_shm* shm;
  wl_seat* seat;
  xdg_wm_base* wm_base;
  int32_t cfg_w;
  int32_t cfg_h;
  int closed;
} AppState;

static void on_global(void* data, wl_registry* reg, uint32_t name,
                      const char* iface, uint32_t ver) {
  AppState* app = (AppState*)data;
  if (strcmp(iface, "wl_compositor") == 0) {
    app->compositor = (wl_compositor*)fex_wl_registry_bind(
        reg, name, &fex_wl_compositor_interface, ver);
  } else if (strcmp(iface, "wl_shm") == 0) {
    app->shm = (wl_shm*)fex_wl_registry_bind(
        reg, name, &fex_wl_shm_interface, ver);
  } else if (strcmp(iface, "wl_seat") == 0) {
    app->seat = (wl_seat*)fex_wl_registry_bind(
        reg, name, &fex_wl_seat_interface, ver);
  } else if (strcmp(iface, "xdg_wm_base") == 0) {
    app->wm_base = (xdg_wm_base*)fex_wl_registry_bind(
        reg, name, &fex_xdg_wm_base_interface, ver);
  }
}

static void on_global_remove(void* data, wl_registry* reg, uint32_t name) {
  (void)data;
  (void)reg;
  (void)name;
}

static void on_configure(void* data, xdg_toplevel* toplevel,
                         int32_t w, int32_t h, void* states) {
  (void)toplevel;
  (void)states;
  AppState* app = (AppState*)data;
  app->cfg_w = w;
  app->cfg_h = h;
}

static void on_close(void* data, xdg_toplevel* toplevel) {
  (void)toplevel;
  ((AppState*)data)->closed = 1;
}

int main(void) {
  const int32_t width = 128;
  const int32_t height = 128;
  const int32_t stride = width * 4;
  const int32_t shm_size = stride * height;

  wl_display* dpy = fex_wl_display_connect("wayland-0");
  if (!dpy) {
    fprintf(stderr, "fex_wl_display_connect failed\n");
    return 1;
  }

  AppState app;
  memset(&app, 0, sizeof(app));

  wl_registry* reg = fex_wl_display_get_registry(dpy);
  if (!reg) {
    fprintf(stderr, "fex_wl_display_get_registry failed\n");
    fex_wl_display_disconnect(dpy);
    return 2;
  }

  const wl_registry_listener reg_listener = {on_global, on_global_remove};
  if (fex_wl_registry_add_listener(reg, &reg_listener, &app) != 0 ||
      fex_wl_display_roundtrip(dpy) != 0 ||
      !app.compositor || !app.shm || !app.wm_base) {
    fprintf(stderr, "Wayland registry bind failed\n");
    fex_wl_display_disconnect(dpy);
    return 3;
  }

  wl_surface* surf = fex_wl_compositor_create_surface(app.compositor);
  xdg_surface* xdg_surf = surf ? fex_xdg_wm_base_get_xdg_surface(app.wm_base, surf) : NULL;
  xdg_toplevel* toplevel = xdg_surf ? fex_xdg_surface_get_toplevel(xdg_surf) : NULL;
  if (!surf || !xdg_surf || !toplevel) {
    fprintf(stderr, "Wayland surface/toplevel creation failed\n");
    fex_wl_display_disconnect(dpy);
    return 4;
  }

  const xdg_toplevel_listener tl_listener = {on_configure, on_close};
  fex_xdg_toplevel_add_listener(toplevel, &tl_listener, &app);
  fex_xdg_toplevel_set_title(toplevel, "FEX Wayland SHM Draw");

  int fd = memfd_create("wl-shm-draw", MFD_CLOEXEC);
  if (fd >= 0 && ftruncate(fd, shm_size) != 0) {
    close(fd);
    fd = -1;
  }

  wl_shm_pool* pool = fex_wl_shm_create_pool(app.shm, fd, shm_size);
  if (fd >= 0) {
    close(fd);
  }
  if (!pool) {
    fprintf(stderr, "fex_wl_shm_create_pool failed\n");
    fex_wl_surface_destroy(surf);
    fex_wl_display_disconnect(dpy);
    return 5;
  }

  uint32_t* pixels = (uint32_t*)fex_wl_shm_pool_get_data(pool);
  if (!pixels) {
    fprintf(stderr, "fex_wl_shm_pool_get_data failed\n");
    fex_wl_shm_pool_destroy(pool);
    fex_wl_surface_destroy(surf);
    fex_wl_display_disconnect(dpy);
    return 6;
  }

  wl_buffer* buf = fex_wl_shm_pool_create_buffer(
      pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
  if (!buf) {
    fprintf(stderr, "fex_wl_shm_pool_create_buffer failed\n");
    fex_wl_shm_pool_destroy(pool);
    fex_wl_surface_destroy(surf);
    fex_wl_display_disconnect(dpy);
    return 7;
  }

  for (int frame = 0; frame < 2; ++frame) {
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        const int checker = (((x >> 4) ^ (y >> 4)) & 1);
        const uint32_t r = (uint32_t)((x * 2 + frame * 48) & 0xFF);
        const uint32_t g = (uint32_t)((y * 2 + (checker ? 64 : 0)) & 0xFF);
        const uint32_t b = checker ? 0xD0u : 0x30u;
        pixels[y * width + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
      }
    }
    fex_wl_surface_attach(surf, buf, 0, 0);
    fex_wl_surface_damage(surf, 0, 0, width, height);
    fex_wl_surface_commit(surf);
    if (fex_wl_display_dispatch(dpy) < 0) {
      fprintf(stderr, "fex_wl_display_dispatch failed\n");
      fex_wl_buffer_destroy(buf);
      fex_wl_shm_pool_destroy(pool);
      fex_wl_surface_destroy(surf);
      fex_wl_display_disconnect(dpy);
      return 8;
    }
  }

  fex_wl_buffer_destroy(buf);
  fex_wl_shm_pool_destroy(pool);
  fex_wl_surface_destroy(surf);
  fex_wl_display_disconnect(dpy);

  printf("WAYLAND_SHM_DRAW_OK frames=2\n");
  return 0;
}
