// SPDX-License-Identifier: MIT
#include "X11BridgeRuntime.h"
#include "WaylandBridgeRuntime.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <unordered_map>

struct _XGC {
  unsigned long foreground = 0xFFFFFFFFul;
};

namespace {

struct X11WindowState {
  Window id = 0;
  int width = 0;
  int height = 0;
  int stride = 0;
  wl_surface* surface = nullptr;
  xdg_surface* xdg_surf = nullptr;
  xdg_toplevel* toplevel = nullptr;
  wl_shm_pool* pool = nullptr;
  wl_buffer* buffer = nullptr;
  uint32_t* pixels = nullptr;
  bool mapped = false;
  bool dirty = false;
  int dmg_x0 = 0, dmg_y0 = 0, dmg_x1 = 0, dmg_y1 = 0;
};

} // namespace

struct Display {
  wl_display* wl = nullptr;
  wl_compositor* compositor = nullptr;
  wl_shm* shm = nullptr;
  wl_seat* seat = nullptr;
  xdg_wm_base* wm_base = nullptr;
  wl_keyboard* keyboard = nullptr;
  wl_pointer* pointer = nullptr;

  std::mutex mutex;
  Window next_window_id = 1;
  Window active_window = 0;
  std::unordered_map<Window, X11WindowState*> windows;
  std::deque<XEvent> events;
};

namespace {

void OnWlGlobal(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
  auto* dpy = static_cast<Display*>(data);
  if (std::strcmp(iface, "wl_compositor") == 0) {
    dpy->compositor = static_cast<wl_compositor*>(
        fex_wl_registry_bind(reg, name, &fex_wl_compositor_interface, ver));
  } else if (std::strcmp(iface, "wl_shm") == 0) {
    dpy->shm = static_cast<wl_shm*>(
        fex_wl_registry_bind(reg, name, &fex_wl_shm_interface, ver));
  } else if (std::strcmp(iface, "wl_seat") == 0) {
    dpy->seat = static_cast<wl_seat*>(
        fex_wl_registry_bind(reg, name, &fex_wl_seat_interface, ver));
  } else if (std::strcmp(iface, "xdg_wm_base") == 0) {
    dpy->wm_base = static_cast<xdg_wm_base*>(
        fex_wl_registry_bind(reg, name, &fex_xdg_wm_base_interface, ver));
  }
}

void OnWlConfigure(void* data, xdg_toplevel*, int32_t w, int32_t h, void*) {
  auto* dpy = static_cast<Display*>(data);
  XEvent ev{};
  ev.type = X11_ConfigureNotify;
  ev.xconfigure.type = X11_ConfigureNotify;
  ev.xconfigure.display = dpy;
  ev.xconfigure.window = dpy->active_window;
  ev.xconfigure.event = dpy->active_window;
  ev.xconfigure.width = w;
  ev.xconfigure.height = h;
  dpy->events.push_back(ev);
}

void OnWlClose(void* data, xdg_toplevel*) {
  auto* dpy = static_cast<Display*>(data);
  XEvent ev{};
  ev.type = X11_ClientMessage;
  ev.xclient.type = X11_ClientMessage;
  ev.xclient.display = dpy;
  ev.xclient.window = dpy->active_window;
  ev.xclient.format = 32;
  dpy->events.push_back(ev);
}

void OnWlKey(void* data, wl_keyboard*, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
  auto* dpy = static_cast<Display*>(data);
  XEvent ev{};
  ev.type = state ? X11_KeyPress : X11_KeyRelease;
  ev.xkey.type = ev.type;
  ev.xkey.serial = serial;
  ev.xkey.display = dpy;
  ev.xkey.window = dpy->active_window;
  ev.xkey.time = time;
  ev.xkey.keycode = key;
  ev.xkey.state = state;
  ev.xkey.same_screen = 1;
  dpy->events.push_back(ev);
}

void OnWlMotion(void* data, wl_pointer*, uint32_t time, int32_t x, int32_t y) {
  auto* dpy = static_cast<Display*>(data);
  XEvent ev{};
  ev.type = X11_MotionNotify;
  ev.xmotion.type = X11_MotionNotify;
  ev.xmotion.display = dpy;
  ev.xmotion.window = dpy->active_window;
  ev.xmotion.time = time;
  ev.xmotion.x = x;
  ev.xmotion.y = y;
  ev.xmotion.same_screen = 1;
  dpy->events.push_back(ev);
}

void OnWlButton(void* data, wl_pointer*, uint32_t serial, uint32_t time,
                uint32_t button, uint32_t state) {
  auto* dpy = static_cast<Display*>(data);
  XEvent ev{};
  ev.type = state ? X11_ButtonPress : X11_ButtonRelease;
  ev.xbutton.type = ev.type;
  ev.xbutton.serial = serial;
  ev.xbutton.display = dpy;
  ev.xbutton.window = dpy->active_window;
  ev.xbutton.time = time;
  ev.xbutton.button = button;
  ev.xbutton.state = state;
  ev.xbutton.same_screen = 1;
  dpy->events.push_back(ev);
}

const wl_registry_listener kRegListener{&OnWlGlobal, nullptr};
const xdg_toplevel_listener kToplevelListener{&OnWlConfigure, &OnWlClose};
const wl_keyboard_listener kKeyboardListener{&OnWlKey};
const wl_pointer_listener kPointerListener{&OnWlMotion, &OnWlButton};

} // namespace

extern "C" {

Display* fex_XOpenDisplay(const char* display_name) {
  (void)display_name;
  wl_display* wl = fex_wl_display_connect("wayland-0");
  if (!wl) {
    return nullptr;
  }
  auto* dpy = new Display();
  dpy->wl = wl;

  wl_registry* reg = fex_wl_display_get_registry(wl);
  fex_wl_registry_add_listener(reg, &kRegListener, dpy);
  fex_wl_display_roundtrip(wl);

  if (!dpy->compositor || !dpy->shm || !dpy->wm_base) {
    fex_wl_display_disconnect(wl);
    delete dpy;
    return nullptr;
  }

  if (dpy->seat) {
    dpy->keyboard = fex_wl_seat_get_keyboard(dpy->seat);
    dpy->pointer = fex_wl_seat_get_pointer(dpy->seat);
    if (dpy->keyboard) fex_wl_keyboard_add_listener(dpy->keyboard, &kKeyboardListener, dpy);
    if (dpy->pointer) fex_wl_pointer_add_listener(dpy->pointer, &kPointerListener, dpy);
  }
  return dpy;
}

int fex_XCloseDisplay(Display* display) {
  if (!display) {
    return 0;
  }
  {
    std::lock_guard<std::mutex> lock(display->mutex);
    for (auto& [id, win] : display->windows) {
      (void)id;
      if (win->buffer) fex_wl_buffer_destroy(win->buffer);
      if (win->pool) fex_wl_shm_pool_destroy(win->pool);
      if (win->surface) fex_wl_surface_destroy(win->surface);
      delete win;
    }
    display->windows.clear();
    fex_wl_display_disconnect(display->wl);
  }
  delete display;
  return 0;
}

Window fex_XDefaultRootWindow(Display* display) {
  (void)display;
  return 0;
}

Window fex_XCreateSimpleWindow(Display* display, Window parent, int x, int y,
                               unsigned int width, unsigned int height,
                               unsigned int border_width, unsigned long border,
                               unsigned long background) {
  (void)parent;
  (void)x;
  (void)y;
  (void)border_width;
  (void)border;
  if (!display || width == 0 || height == 0 ||
      width > static_cast<unsigned int>(std::numeric_limits<int32_t>::max() / 4) ||
      static_cast<uint64_t>(width) * 4u * static_cast<uint64_t>(height) >
          static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(display->mutex);
  wl_surface* surf = fex_wl_compositor_create_surface(display->compositor);
  if (!surf) {
    return 0;
  }
  xdg_surface* xdg_surf = fex_xdg_wm_base_get_xdg_surface(display->wm_base, surf);
  xdg_toplevel* tl = xdg_surf ? fex_xdg_surface_get_toplevel(xdg_surf) : nullptr;
  if (!xdg_surf || !tl) {
    fex_wl_surface_destroy(surf);
    return 0;
  }
  fex_xdg_toplevel_add_listener(tl, &kToplevelListener, display);

  const int w = static_cast<int>(width);
  const int h = static_cast<int>(height);
  const int stride = w * 4;
  wl_shm_pool* pool = fex_wl_shm_create_pool(display->shm, -1, stride * h);
  if (!pool) {
    fex_wl_surface_destroy(surf);
    return 0;
  }
  wl_buffer* buf = fex_wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  auto* pixels = static_cast<uint32_t*>(fex::wl::GetShmPoolData(pool));
  if (!buf || !pixels) {
    if (buf) fex_wl_buffer_destroy(buf);
    fex_wl_shm_pool_destroy(pool);
    fex_wl_surface_destroy(surf);
    return 0;
  }

  const uint32_t bg = 0xFF000000u | static_cast<uint32_t>(background & 0x00FFFFFFul);
  std::fill(pixels, pixels + static_cast<size_t>(w) * static_cast<size_t>(h), bg);

  auto* win = new X11WindowState();
  win->id = display->next_window_id++;
  win->width = w;
  win->height = h;
  win->stride = stride;
  win->surface = surf;
  win->xdg_surf = xdg_surf;
  win->toplevel = tl;
  win->pool = pool;
  win->buffer = buf;
  win->pixels = pixels;

  display->windows[win->id] = win;
  if (display->active_window == 0) {
    display->active_window = win->id;
  }
  return win->id;
}

int fex_XDestroyWindow(Display* display, Window w) {
  if (!display) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(w);
  if (it == display->windows.end()) {
    return 0;
  }
  auto* win = it->second;
  display->windows.erase(it);
  if (display->active_window == w) {
    display->active_window = display->windows.empty() ? 0 : display->windows.begin()->first;
  }
  if (win->buffer) fex_wl_buffer_destroy(win->buffer);
  if (win->pool) fex_wl_shm_pool_destroy(win->pool);
  if (win->surface) fex_wl_surface_destroy(win->surface);
  delete win;
  return 0;
}

int fex_XMapWindow(Display* display, Window w) {
  if (!display) return 0;
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(w);
  if (it == display->windows.end()) return 0;
  auto* win = it->second;
  win->mapped = true;
  fex_wl_surface_attach(win->surface, win->buffer, 0, 0);
  fex_wl_surface_damage(win->surface, 0, 0, win->width, win->height);
  fex_wl_surface_commit(win->surface);

  XEvent cfg{};
  cfg.type = X11_ConfigureNotify;
  cfg.xconfigure.type = X11_ConfigureNotify;
  cfg.xconfigure.display = display;
  cfg.xconfigure.event = w;
  cfg.xconfigure.window = w;
  cfg.xconfigure.x = 0;
  cfg.xconfigure.y = 0;
  cfg.xconfigure.width = win->width;
  cfg.xconfigure.height = win->height;
  display->events.push_back(cfg);

  XEvent exp{};
  exp.type = X11_Expose;
  exp.xexpose.type = X11_Expose;
  exp.xexpose.display = display;
  exp.xexpose.window = w;
  exp.xexpose.x = 0;
  exp.xexpose.y = 0;
  exp.xexpose.width = win->width;
  exp.xexpose.height = win->height;
  exp.xexpose.count = 0;
  display->events.push_back(exp);
  return 0;
}

int fex_XStoreName(Display* display, Window w, const char* window_name) {
  if (!display || !window_name) return 0;
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(w);
  if (it == display->windows.end() || !it->second->toplevel) return 0;
  fex_xdg_toplevel_set_title(it->second->toplevel, window_name);
  return 0;
}

int fex_XSelectInput(Display* display, Window w, long event_mask) {
  (void)display;
  (void)w;
  (void)event_mask;
  return 0;
}

GC fex_XCreateGC(Display* display, Drawable d, unsigned long valuemask, const void* values) {
  (void)display;
  (void)d;
  (void)valuemask;
  (void)values;
  return new _XGC();
}

int fex_XFreeGC(Display* display, GC gc) {
  (void)display;
  delete gc;
  return 0;
}

int fex_XPutImage(Display* display, Drawable d, GC gc, XImage* image,
                  int src_x, int src_y, int dest_x, int dest_y,
                  unsigned int width, unsigned int height) {
  (void)gc;
  if (!display || !image || !image->data) return 0;
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(d);
  if (it == display->windows.end()) return 0;
  auto* win = it->second;

  if (src_x < 0 || src_y < 0 || dest_x < 0 || dest_y < 0 || width == 0 || height == 0 ||
      image->width <= 0 || image->height <= 0 || src_x >= image->width || src_y >= image->height ||
      dest_x >= win->width || dest_y >= win->height) {
    return 0;
  }
  if (image->bytes_per_line <= 0 && image->width > std::numeric_limits<int>::max() / 4) {
    return 0;
  }

  const int max_w = std::min(image->width - src_x, win->width - dest_x);
  const int max_h = std::min(image->height - src_y, win->height - dest_y);
  const int copy_w = static_cast<int>(std::min<unsigned int>(width, static_cast<unsigned int>(max_w)));
  const int copy_h = static_cast<int>(std::min<unsigned int>(height, static_cast<unsigned int>(max_h)));
  if (copy_w <= 0 || copy_h <= 0) {
    return 0;
  }

  const int src_stride = (image->bytes_per_line > 0) ? image->bytes_per_line : (image->width * 4);
  if (static_cast<uint64_t>(src_stride) <
      (static_cast<uint64_t>(src_x) + static_cast<uint64_t>(copy_w)) * 4u) {
    return 0;
  }
  for (int row = 0; row < copy_h; ++row) {
    const auto* src_row = reinterpret_cast<const uint8_t*>(image->data) +
                          static_cast<size_t>(src_y + row) * static_cast<size_t>(src_stride) +
                          static_cast<size_t>(src_x) * 4u;
    uint32_t* dst_row = win->pixels +
                        static_cast<size_t>(dest_y + row) * static_cast<size_t>(win->width) +
                        static_cast<size_t>(dest_x);
    std::memcpy(dst_row, src_row, static_cast<size_t>(copy_w) * 4u);
  }

  if (!win->dirty) {
    win->dirty = true;
    win->dmg_x0 = dest_x;
    win->dmg_y0 = dest_y;
    win->dmg_x1 = dest_x + copy_w;
    win->dmg_y1 = dest_y + copy_h;
  } else {
    win->dmg_x0 = std::min(win->dmg_x0, dest_x);
    win->dmg_y0 = std::min(win->dmg_y0, dest_y);
    win->dmg_x1 = std::max(win->dmg_x1, dest_x + copy_w);
    win->dmg_y1 = std::max(win->dmg_y1, dest_y + copy_h);
  }
  return 0;
}

int fex_XFlush(Display* display) {
  if (!display) return 0;
  std::lock_guard<std::mutex> lock(display->mutex);
  for (auto& [id, win] : display->windows) {
    (void)id;
    if (win->dirty) {
      fex_wl_surface_attach(win->surface, win->buffer, 0, 0);
      fex_wl_surface_damage(win->surface, win->dmg_x0, win->dmg_y0,
                            win->dmg_x1 - win->dmg_x0, win->dmg_y1 - win->dmg_y0);
      fex_wl_surface_commit(win->surface);
      win->dirty = false;
    }
  }
  return 0;
}

int fex_XPending(Display* display) {
  if (!display) return 0;
  std::lock_guard<std::mutex> lock(display->mutex);
  if (display->events.empty()) {
    fex_wl_display_dispatch(display->wl);
  }
  return static_cast<int>(display->events.size());
}

int fex_XNextEvent(Display* display, XEvent* event_return) {
  if (!display || !event_return) return -1;
  std::lock_guard<std::mutex> lock(display->mutex);
  if (display->events.empty()) {
    fex_wl_display_dispatch(display->wl);
  }
  if (display->events.empty()) {
    std::memset(event_return, 0, sizeof(*event_return));
    return 0;
  }
  *event_return = display->events.front();
  display->events.pop_front();
  return 0;
}

int fex_XSync(Display* display, Bool discard) {
  (void)discard;
  return fex_XFlush(display);
}

int fex_XDefaultScreen(Display* display) {
  (void)display;
  return 0;
}

Window fex_XRootWindow(Display* display, int screen_number) {
  (void)screen_number;
  return fex_XDefaultRootWindow(display);
}

int fex_XSetForeground(Display* display, GC gc, unsigned long foreground) {
  (void)display;
  if (gc) {
    gc->foreground = foreground;
  }
  return 0;
}

int fex_XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                       unsigned int width, unsigned int height) {
  if (!display || width == 0 || height == 0 ||
      width > static_cast<unsigned int>(std::numeric_limits<int32_t>::max() / 4) ||
      static_cast<uint64_t>(width) * 4u * static_cast<uint64_t>(height) >
          static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(d);
  if (it == display->windows.end()) {
    return 0;
  }
  auto* win = it->second;
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = static_cast<int>(std::min<int64_t>(win->width, static_cast<int64_t>(x) + static_cast<int64_t>(width)));
  const int y1 = static_cast<int>(std::min<int64_t>(win->height, static_cast<int64_t>(y) + static_cast<int64_t>(height)));
  if (x0 >= x1 || y0 >= y1) {
    return 0;
  }
  const uint32_t fg =
      0xFF000000u | static_cast<uint32_t>((gc ? gc->foreground : 0xFFFFFFFFul) & 0x00FFFFFFul);
  for (int row = y0; row < y1; ++row) {
    uint32_t* dst_row = win->pixels + static_cast<size_t>(row) * static_cast<size_t>(win->width);
    std::fill(dst_row + x0, dst_row + x1, fg);
  }
  if (!win->dirty) {
    win->dirty = true;
    win->dmg_x0 = x0;
    win->dmg_y0 = y0;
    win->dmg_x1 = x1;
    win->dmg_y1 = y1;
  } else {
    win->dmg_x0 = std::min(win->dmg_x0, x0);
    win->dmg_y0 = std::min(win->dmg_y0, y0);
    win->dmg_x1 = std::max(win->dmg_x1, x1);
    win->dmg_y1 = std::max(win->dmg_y1, y1);
  }
  return 0;
}

int fex_XResizeWindow(Display* display, Window w, unsigned int width, unsigned int height) {
  if (!display || width == 0 || height == 0 ||
      width > static_cast<unsigned int>(std::numeric_limits<int32_t>::max() / 4) ||
      static_cast<uint64_t>(width) * 4u * static_cast<uint64_t>(height) >
          static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(display->mutex);
  auto it = display->windows.find(w);
  if (it == display->windows.end()) {
    return 0;
  }
  auto* win = it->second;
  const int new_w = static_cast<int>(width);
  const int new_h = static_cast<int>(height);
  if (new_w != win->width || new_h != win->height) {
    const int new_stride = new_w * 4;
    wl_shm_pool* new_pool = fex_wl_shm_create_pool(display->shm, -1, new_stride * new_h);
    if (!new_pool) {
      return 0;
    }
    wl_buffer* new_buf =
        fex_wl_shm_pool_create_buffer(new_pool, 0, new_w, new_h, new_stride, WL_SHM_FORMAT_ARGB8888);
    auto* new_pixels = static_cast<uint32_t*>(fex::wl::GetShmPoolData(new_pool));
    if (!new_buf || !new_pixels) {
      if (new_buf) fex_wl_buffer_destroy(new_buf);
      fex_wl_shm_pool_destroy(new_pool);
      return 0;
    }
    std::fill(new_pixels, new_pixels + static_cast<size_t>(new_w) * static_cast<size_t>(new_h),
              0xFF000000u);
    if (win->buffer) fex_wl_buffer_destroy(win->buffer);
    if (win->pool) fex_wl_shm_pool_destroy(win->pool);
    win->pool = new_pool;
    win->buffer = new_buf;
    win->pixels = new_pixels;
    win->width = new_w;
    win->height = new_h;
    win->stride = new_stride;
  }
  XEvent cfg{};
  cfg.type = X11_ConfigureNotify;
  cfg.xconfigure.type = X11_ConfigureNotify;
  cfg.xconfigure.display = display;
  cfg.xconfigure.event = w;
  cfg.xconfigure.window = w;
  cfg.xconfigure.x = 0;
  cfg.xconfigure.y = 0;
  cfg.xconfigure.width = new_w;
  cfg.xconfigure.height = new_h;
  display->events.push_back(cfg);
  return 0;
}

KeySym fex_XLookupKeysym(XKeyEvent* ev, int index) {
  (void)index;
  if (!ev) {
    return 0;
  }
  switch (ev->keycode) {
    case 27u:
    case 0xff1bu:
      return 0xff1bul;
    case 37u:
    case 113u:
    case 0xff51u:
      return 0xff51ul;
    case 38u:
    case 111u:
    case 0xff52u:
      return 0xff52ul;
    case 39u:
    case 114u:
    case 0xff53u:
      return 0xff53ul;
    case 40u:
    case 116u:
    case 0xff54u:
      return 0xff54ul;
    default:
      if (ev->keycode >= 32u && ev->keycode <= 126u) {
        return static_cast<KeySym>(ev->keycode);
      }
      return 0;
  }
}

int fex_XParseGeometry(const char* parsestring, int* x_return, int* y_return,
                       unsigned int* width_return, unsigned int* height_return) {
  if (!parsestring || !*parsestring) {
    return 0;
  }
  const char* p = parsestring;
  if (*p == '=') {
    ++p;
  }
  int mask = 0;
  unsigned int w = 0;
  unsigned int h = 0;
  int x = 0;
  int y = 0;

  auto parse_uint = [](const char*& s, unsigned int& out) -> bool {
    if (*s < '0' || *s > '9') {
      return false;
    }
    unsigned int val = 0;
    while (*s >= '0' && *s <= '9') {
      const unsigned int digit = static_cast<unsigned int>(*s - '0');
      if (val > (std::numeric_limits<unsigned int>::max() - digit) / 10u) {
        return false;
      }
      val = val * 10u + digit;
      ++s;
    }
    out = val;
    return true;
  };

  if (*p >= '0' && *p <= '9') {
    if (!parse_uint(p, w)) {
      return 0;
    }
    mask |= 0x0004;
  }
  if (*p == 'x' || *p == 'X') {
    ++p;
    if (!parse_uint(p, h)) {
      return 0;
    }
    mask |= 0x0008;
  }
  if (*p == '+' || *p == '-') {
    const bool neg = (*p == '-');
    ++p;
    if (*p == '-') {
      return 0;
    }
    unsigned int ux = 0;
    if (!parse_uint(p, ux) || ux > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
      return 0;
    }
    x = neg ? -static_cast<int>(ux) : static_cast<int>(ux);
    mask |= 0x0001 | (neg ? 0x0010 : 0);
  }
  if (*p == '+' || *p == '-') {
    const bool neg = (*p == '-');
    ++p;
    if (*p == '-') {
      return 0;
    }
    unsigned int uy = 0;
    if (!parse_uint(p, uy) || uy > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
      return 0;
    }
    y = neg ? -static_cast<int>(uy) : static_cast<int>(uy);
    mask |= 0x0002 | (neg ? 0x0020 : 0);
  }
  if (*p != '\0') {
    return 0;
  }
  if ((mask & 0x0004) && width_return) *width_return = w;
  if ((mask & 0x0008) && height_return) *height_return = h;
  if ((mask & 0x0001) && x_return) *x_return = x;
  if ((mask & 0x0002) && y_return) *y_return = y;
  return mask;
}

} // extern "C"
