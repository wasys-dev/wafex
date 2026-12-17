// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|X11
$end_info$
*/

#include "X11BridgeRuntime.h"
#include "common/Host.h"
#include "Tools/LinuxEmulation/ThunkArguments.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#include "thunkgen_host_libX11.inl"

namespace {

struct FreeDeleter {
  void operator()(void* p) const noexcept { std::free(p); }
};

template <typename T>
using HostBuf = std::unique_ptr<T[], FreeDeleter>;

template <typename T>
HostBuf<T> AllocHostBuf(size_t count) noexcept {
  if (count == 0) {
    return {};
  }
  return HostBuf<T>{static_cast<T*>(std::calloc(count, sizeof(T)))};
}

bool ReadGuestCString(const char* guest_str, char* out_buf, size_t capacity,
                      const char** out_ptr) noexcept {
  if (!guest_str) {
    *out_ptr = nullptr;
    return true;
  }
  size_t len = 0;
  const auto res = WafexReadThunkString(
      out_buf, reinterpret_cast<uint64_t>(guest_str), capacity, &len);
  if (res == WafexThunkStringReadResult::GuestFault) {
    return false;
  }
  *out_ptr = (res == WafexThunkStringReadResult::Success) ? out_buf : "";
  return true;
}

} // namespace

static Display* fexfn_impl_libX11_fex_XOpenDisplay(const char* display_name) {
  char name_buf[256] = {};
  const char* host_name = nullptr;
  if (!ReadGuestCString(display_name, name_buf, sizeof(name_buf), &host_name)) {
    return nullptr;
  }
  return ::fex_XOpenDisplay(host_name);
}

static int fexfn_impl_libX11_fex_XCloseDisplay(Display* display) {
  return ::fex_XCloseDisplay(display);
}

static Window fexfn_impl_libX11_fex_XDefaultRootWindow(Display* display) {
  return ::fex_XDefaultRootWindow(display);
}

static Window fexfn_impl_libX11_fex_XCreateSimpleWindow(
    Display* display, Window parent, int x, int y, unsigned int width, unsigned int height,
    unsigned int border_width, unsigned long border, unsigned long background) {
  return ::fex_XCreateSimpleWindow(display, parent, x, y, width, height, border_width, border,
                                   background);
}

static int fexfn_impl_libX11_fex_XDestroyWindow(Display* display, Window w) {
  return ::fex_XDestroyWindow(display, w);
}

static int fexfn_impl_libX11_fex_XMapWindow(Display* display, Window w) {
  return ::fex_XMapWindow(display, w);
}

static int fexfn_impl_libX11_fex_XStoreName(Display* display, Window w, const char* window_name) {
  char title_buf[512] = {};
  const char* host_title = nullptr;
  if (!ReadGuestCString(window_name, title_buf, sizeof(title_buf), &host_title)) {
    return 0;
  }
  return ::fex_XStoreName(display, w, host_title);
}

static int fexfn_impl_libX11_fex_XSelectInput(Display* display, Window w, long event_mask) {
  return ::fex_XSelectInput(display, w, event_mask);
}

static GC fexfn_impl_libX11_fex_XCreateGC(Display* display, Drawable d, unsigned long valuemask,
                                          const void* values) {
  (void)values;
  return ::fex_XCreateGC(display, d, valuemask, nullptr);
}

static int fexfn_impl_libX11_fex_XFreeGC(Display* display, GC gc) {
  return ::fex_XFreeGC(display, gc);
}

static int fexfn_impl_libX11_fex_XPutImage(Display* display, Drawable d, GC gc, XImage* image,
                                           int src_x, int src_y, int dest_x, int dest_y,
                                           unsigned int width, unsigned int height) {
  if (!display || !image) {
    return 0;
  }
  XImage local_img{};
  if (!Wasm64ReadThunkArguments(&local_img, reinterpret_cast<uint64_t>(image),
                                 sizeof(local_img))) {
    return 0;
  }
  if (!local_img.data || local_img.width <= 0 || local_img.height <= 0) {
    return 0;
  }
  const uint64_t min_stride = static_cast<uint64_t>(local_img.width) * 4u;
  if (local_img.bytes_per_line <= 0 &&
      min_stride > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
    return 0;
  }
  const size_t stride = (local_img.bytes_per_line > 0)
                            ? static_cast<size_t>(local_img.bytes_per_line)
                            : static_cast<size_t>(min_stride);
  if (static_cast<size_t>(local_img.height) > std::numeric_limits<size_t>::max() / stride) {
    return 0;
  }
  const size_t total_bytes = static_cast<size_t>(local_img.height) * stride;
  char stack_pixels[4096];
  HostBuf<char> heap_pixels;
  char* dst_pixels = stack_pixels;
  if (total_bytes > sizeof(stack_pixels)) {
    heap_pixels = AllocHostBuf<char>(total_bytes);
    dst_pixels = heap_pixels.get();
  }
  if (!dst_pixels ||
      !Wasm64ReadThunkArguments(dst_pixels, reinterpret_cast<uint64_t>(local_img.data),
                                 total_bytes)) {
    return 0;
  }
  local_img.data = dst_pixels;
  return ::fex_XPutImage(display, d, gc, &local_img, src_x, src_y, dest_x, dest_y, width, height);
}

static int fexfn_impl_libX11_fex_XFlush(Display* display) {
  return ::fex_XFlush(display);
}

static int fexfn_impl_libX11_fex_XSync(Display* display, Bool discard) {
  return ::fex_XSync(display, discard);
}

static int fexfn_impl_libX11_fex_XPending(Display* display) {
  return ::fex_XPending(display);
}

static int fexfn_impl_libX11_fex_XNextEvent(Display* display, XEvent* event_return) {
  XEvent local_ev{};
  const int rc = ::fex_XNextEvent(display, &local_ev);
  if (rc == 0 && event_return &&
      !Wasm64WriteThunkResult(reinterpret_cast<uint64_t>(event_return), &local_ev,
                               sizeof(local_ev))) {
    return -1;
  }
  return rc;
}

static int fexfn_impl_libX11_fex_XDefaultScreen(Display* display) {
  return ::fex_XDefaultScreen(display);
}

static Window fexfn_impl_libX11_fex_XRootWindow(Display* display, int screen_number) {
  return ::fex_XRootWindow(display, screen_number);
}

static int fexfn_impl_libX11_fex_XSetForeground(Display* display, GC gc,
                                                unsigned long foreground) {
  return ::fex_XSetForeground(display, gc, foreground);
}

static int fexfn_impl_libX11_fex_XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                                                unsigned int width, unsigned int height) {
  return ::fex_XFillRectangle(display, d, gc, x, y, width, height);
}

static int fexfn_impl_libX11_fex_XResizeWindow(Display* display, Window w, unsigned int width,
                                               unsigned int height) {
  return ::fex_XResizeWindow(display, w, width, height);
}

extern "C" __attribute__((visibility("default"))) ExportEntry* fexthunks_exports_libX11() {
  return exports;
}
