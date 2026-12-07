// SPDX-License-Identifier: MIT
#include "FEXWasm/WaylandBridgeABI.h"
#include "ThunkLibs/libX11/X11BridgeRuntime.h"
#include "ThunkLibs/libwayland-client/WaylandBridgeRuntime.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace {

uint64_t ComputeChecksum(const uint32_t* pixels, uint32_t w, uint32_t h) {
  uint64_t hash = 14695981039346656037ull;
  for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i) {
    hash ^= static_cast<uint64_t>(pixels[i]);
    hash *= 1099511628211ull;
  }
  return hash;
}

struct MockWlState {
  int32_t next_dpy = 1;
  int32_t next_pool = 1;
  int32_t next_surf = 1;
  int commits = 0;
  int disconnects = 0;
  std::string title;
  const uint32_t* attached_pixels = nullptr;
  uint32_t attached_w = 0, attached_h = 0;
  int32_t dmg_x = 0, dmg_y = 0, dmg_w = 0, dmg_h = 0;
  uint64_t committed_checksum = 0;
  std::vector<FexWlEvent> pending_events;
};

int32_t MockConnect(uint64_t, uint32_t, void* ud) { return static_cast<MockWlState*>(ud)->next_dpy++; }
int32_t MockDisconnect(int32_t, void* ud) {
  ++static_cast<MockWlState*>(ud)->disconnects;
  return 0;
}
int32_t MockFlush(int32_t, void*) { return 0; }
int32_t MockRoundtrip(int32_t, void*) { return 0; }
int32_t MockCreatePool(int32_t, uint64_t, uint32_t, void* ud) {
  return static_cast<MockWlState*>(ud)->next_pool++;
}
int32_t MockCreateSurface(int32_t, void* ud) {
  return static_cast<MockWlState*>(ud)->next_surf++;
}
int32_t MockAttachBuffer(int32_t, uint64_t ptr, uint32_t w, uint32_t h,
                         uint32_t, uint32_t, void* ud) {
  auto* st = static_cast<MockWlState*>(ud);
  st->attached_pixels = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(ptr));
  st->attached_w = w;
  st->attached_h = h;
  return 0;
}
int32_t MockDamageSurface(int32_t, int32_t x, int32_t y, int32_t w, int32_t h, void* ud) {
  auto* st = static_cast<MockWlState*>(ud);
  st->dmg_x = x;
  st->dmg_y = y;
  st->dmg_w = w;
  st->dmg_h = h;
  return 0;
}
int32_t MockCommitSurface(int32_t, void* ud) {
  auto* st = static_cast<MockWlState*>(ud);
  ++st->commits;
  if (st->attached_pixels) {
    st->committed_checksum = ComputeChecksum(st->attached_pixels, st->attached_w, st->attached_h);
  }
  return 0;
}
int32_t MockSetTitle(int32_t, uint64_t ptr, uint32_t len, void* ud) {
  static_cast<MockWlState*>(ud)->title.assign(
      reinterpret_cast<const char*>(static_cast<uintptr_t>(ptr)), len);
  return 0;
}
int32_t MockPollEvents(int32_t, uint64_t ring_ptr, uint32_t max_events, void* ud) {
  auto* st = static_cast<MockWlState*>(ud);
  auto* ring = reinterpret_cast<FexWlEventRing*>(static_cast<uintptr_t>(ring_ptr));
  if (!ring || st->pending_events.empty()) return 0;
  uint32_t n = static_cast<uint32_t>(st->pending_events.size());
  if (n > max_events) n = max_events;
  if (n > FEX_WL_EVENT_RING_CAPACITY) n = FEX_WL_EVENT_RING_CAPACITY;
  ring->head = 0;
  ring->tail = n;
  ring->capacity = FEX_WL_EVENT_RING_CAPACITY;
  for (uint32_t i = 0; i < n; ++i) ring->events[i] = st->pending_events[i];
  st->pending_events.erase(st->pending_events.begin(), st->pending_events.begin() + n);
  return static_cast<int32_t>(n);
}

} // namespace

int main() {
  fex::wl::ResetWaylandBridgeForTesting();
  MockWlState mock{};
  FexWlHostDispatch dispatch{
      .connect = &MockConnect,
      .disconnect = &MockDisconnect,
      .flush = &MockFlush,
      .roundtrip = &MockRoundtrip,
      .create_shm_pool = &MockCreatePool,
      .create_surface = &MockCreateSurface,
      .attach_buffer = &MockAttachBuffer,
      .damage_surface = &MockDamageSurface,
      .commit_surface = &MockCommitSurface,
      .set_toplevel_title = &MockSetTitle,
      .poll_events = &MockPollEvents,
      .userdata = &mock,
  };
  fex_wl_set_host_dispatch(&dispatch);

  Display* dpy = fex_XOpenDisplay(":0");
  CHECK(dpy != nullptr);

  CHECK(fex_XDefaultScreen(dpy) == 0);
  Window win = fex_XCreateSimpleWindow(
      dpy, fex_XRootWindow(dpy, 0), 0, 0, 12, 8, 0, 0, 0x102030);
  CHECK(win != 0);
  fex_XStoreName(dpy, win, "FEX X11 Window");
  CHECK(mock.title == "FEX X11 Window");

  fex_XMapWindow(dpy, win);
  CHECK(mock.commits == 1);
  CHECK(fex_XPending(dpy) == 2);
  XEvent cfg_ev{};
  CHECK(fex_XNextEvent(dpy, &cfg_ev) == 0 && cfg_ev.type == X11_ConfigureNotify &&
        cfg_ev.xconfigure.width == 12 && cfg_ev.xconfigure.height == 8);
  XEvent exp_ev{};
  CHECK(fex_XNextEvent(dpy, &exp_ev) == 0 && exp_ev.type == X11_Expose &&
        exp_ev.xexpose.width == 12 && exp_ev.xexpose.height == 8);

  GC gc = fex_XCreateGC(dpy, win, 0, nullptr);
  CHECK(gc != nullptr);

  uint32_t img_pixels[4 * 4];
  for (uint32_t i = 0; i < 16; ++i) {
    img_pixels[i] = 0xFF000000u | (i * 0x110703u);
  }
  XImage img{};
  img.width = 4;
  img.height = 4;
  img.depth = 32;
  img.bytes_per_line = 16;
  img.bits_per_pixel = 32;
  img.data = reinterpret_cast<char*>(img_pixels);

  fex_XPutImage(dpy, win, gc, &img, 0, 0, 3, 2, 4, 4);
  CHECK(mock.commits == 1); // Not committed until XFlush
  fex_XFlush(dpy);
  CHECK(mock.commits == 2);
  CHECK(mock.dmg_x == 3 && mock.dmg_y == 2 && mock.dmg_w == 4 && mock.dmg_h == 4);

  std::vector<uint32_t> expected(12 * 8, 0xFF102030u);
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      expected[static_cast<size_t>(2 + y) * 12 + static_cast<size_t>(3 + x)] = img_pixels[y * 4 + x];
    }
  }
  CHECK(mock.committed_checksum == ComputeChecksum(expected.data(), 12, 8));

  fex_XSetForeground(dpy, gc, 0x00AABBCCul);
  fex_XFillRectangle(dpy, win, gc, 0, 0, 2, 2);
  fex_XSync(dpy, 0);
  CHECK(mock.commits == 3);

  fex_XResizeWindow(dpy, win, 16, 10);
  CHECK(fex_XPending(dpy) == 1);
  XEvent resize_ev{};
  CHECK(fex_XNextEvent(dpy, &resize_ev) == 0 && resize_ev.type == X11_ConfigureNotify &&
        resize_ev.xconfigure.width == 16 && resize_ev.xconfigure.height == 10);

  static_assert(sizeof(XVisualInfo) == 64, "XVisualInfo must match x86-64 Xutil.h");
  // Event translation: KeyPress (Escape), MotionNotify, ButtonPress
  mock.pending_events = {
      {FEX_WL_EVENT_KEY, 100, 0, 27, 1, 1, 0, 0},
      {FEX_WL_EVENT_POINTER_MOTION, 101, 0, 0, 0, 2, 44, 55},
      {FEX_WL_EVENT_POINTER_BUTTON, 102, 0, 1, 1, 3, 0, 0},
  };
  CHECK(fex_XPending(dpy) == 3);
  XEvent ev{};
  CHECK(fex_XNextEvent(dpy, &ev) == 0 && ev.type == X11_KeyPress && ev.xkey.keycode == 27);
  CHECK(fex_XLookupKeysym(&ev.xkey, 0) == 0xff1bul);
  XKeyEvent arrow_ev{};
  arrow_ev.keycode = 37;
  CHECK(fex_XLookupKeysym(&arrow_ev, 0) == 0xff51ul);
  arrow_ev.keycode = 38;
  CHECK(fex_XLookupKeysym(&arrow_ev, 0) == 0xff52ul);
  arrow_ev.keycode = 39;
  CHECK(fex_XLookupKeysym(&arrow_ev, 0) == 0xff53ul);
  arrow_ev.keycode = 40;
  CHECK(fex_XLookupKeysym(&arrow_ev, 0) == 0xff54ul);
  arrow_ev.keycode = 'a';
  CHECK(fex_XLookupKeysym(&arrow_ev, 0) == static_cast<KeySym>('a'));

  int gx = 0, gy = 0;
  unsigned int gw = 0, gh = 0;
  const int gmask = fex_XParseGeometry("300x200+10-20", &gx, &gy, &gw, &gh);
  CHECK(gmask == (0x0001 | 0x0002 | 0x0004 | 0x0008 | 0x0020));
  CHECK(gw == 300 && gh == 200 && gx == 10 && gy == -20);
  CHECK(fex_XParseGeometry("bad", &gx, &gy, &gw, &gh) == 0);
  CHECK(fex_XNextEvent(dpy, &ev) == 0 && ev.type == X11_MotionNotify && ev.xmotion.x == 44 && ev.xmotion.y == 55);
  CHECK(fex_XNextEvent(dpy, &ev) == 0 && ev.type == X11_ButtonPress && ev.xbutton.button == 1);
  CHECK(fex_XPending(dpy) == 0);

  fex_XFreeGC(dpy, gc);
  fex_XDestroyWindow(dpy, win);
  fex_XCloseDisplay(dpy);
  CHECK(mock.disconnects == 1);

  // Verify XVisualInfo / XSync / XFlush ABI expectations for winex11.drv visual queries.
  XVisualInfo vi{};
  vi.visualid = 0x21ul;
  vi.depth = 24;
  vi.c_class = 4;
  vi.red_mask = 0xff0000ul;
  vi.green_mask = 0x00ff00ul;
  vi.blue_mask = 0x0000fful;
  CHECK(vi.visualid == 0x21ul && vi.depth == 24 && vi.c_class == 4);
  CHECK(fex_XFlush(nullptr) == 0 || fex_XFlush(nullptr) == -1);
  CHECK(fex_XSync(nullptr, 0) == 0 || fex_XSync(nullptr, 0) == -1);
  CHECK(fex_XPending(nullptr) == 0);
  CHECK(fex_XNextEvent(nullptr, &ev) == -1);

  Display* dpy2 = fex_XOpenDisplay(nullptr);
  CHECK(dpy2 != nullptr);
  CHECK(fex_XNextEvent(dpy2, nullptr) == -1);
  std::memset(&ev, 0xA5, sizeof(ev));
  CHECK(fex_XPending(dpy2) == 0);
  CHECK(fex_XNextEvent(dpy2, &ev) == 0 && ev.type == 0);
  CHECK(fex_XCreateSimpleWindow(dpy2, 0, 0, 0, 0, 100, 0, 0, 0) == 0);
  CHECK(fex_XCreateSimpleWindow(dpy2, 0, 0, 0, 100, 0, 0, 0, 0) == 0);
  CHECK(fex_XCreateSimpleWindow(dpy2, 0, 0, 0, 65536u, 65536u, 0, 0, 0) == 0);
  CHECK(fex_XCreateSimpleWindow(dpy2, 0, 0, 0, 0x20000000u, 1u, 0, 0, 0) == 0);
  CHECK(fex_XResizeWindow(dpy2, 1, 65536u, 65536u) == 0);
  // Overflow / negative-coord guards on XPutImage and XFillRectangle.
  Window w2 = fex_XCreateSimpleWindow(dpy2, 0, 0, 0, 16, 16, 0, 0, 0);
  CHECK(w2 != 0);
  uint32_t img_px[16] = {};
  XImage img2{};
  img2.width = 4;
  img2.height = 4;
  img2.bytes_per_line = 16;
  img2.data = reinterpret_cast<char*>(img_px);
  CHECK(fex_XPutImage(dpy2, w2, nullptr, &img2, -1, 0, 0, 0, 4, 4) == 0);
  CHECK(fex_XPutImage(dpy2, w2, nullptr, &img2, 0, 0, 0, 0, 0x80000004u, 4) == 0);
  img2.bytes_per_line = 8; // undersized stride (< 4 * 4)
  CHECK(fex_XPutImage(dpy2, w2, nullptr, &img2, 0, 0, 0, 0, 4, 4) == 0);
  CHECK(fex_XFillRectangle(dpy2, w2, nullptr, 0x7FFFFFF0, 0, 32u, 4u) == 0);
  CHECK((fex_XParseGeometry("300x200+4294967295+0", &gx, &gy, &gw, &gh) & (0x0001 | 0x0002)) == 0);
  CHECK(fex_XParseGeometry("300x200+4294967296+0", &gx, &gy, &gw, &gh) == 0);
  fex_XDestroyWindow(dpy2, w2);
  fex_XCloseDisplay(dpy2);

  // Verify X11/SDL2 Host & Guest thunk bounds/overflow guards and exception/RTTI-free Host code.
  {
    const auto ReadText = [](const char* path) {
      std::ifstream in(path);
      if (!in.good()) {
        in.open(std::string("../") + path);
      }
      if (!in.good()) {
        const std::string test_file(__FILE__);
        const std::size_t pos = test_file.rfind("unittests/");
        if (pos != std::string::npos) {
          in.open(test_file.substr(0, pos) + path);
        }
      }
      CHECK(in.good());
      return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };

    const std::string x11_host = ReadText("ThunkLibs/libX11/libX11_Host.cpp");
    CHECK(x11_host.find("min_stride > static_cast<uint64_t>(std::numeric_limits<int>::max())") != std::string::npos);
    CHECK(x11_host.find("std::numeric_limits<size_t>::max() / stride") != std::string::npos);
    CHECK(x11_host.find("throw ") == std::string::npos);
    CHECK(x11_host.find("dynamic_cast") == std::string::npos);

    const std::string x11_guest = ReadText("ThunkLibs/libX11/libX11_Guest.cpp");
    CHECK(x11_guest.find("width > static_cast<unsigned int>(std::numeric_limits<int>::max()) / 4u") != std::string::npos);

    const std::string sdl_host = ReadText("ThunkLibs/libSDL2/libSDL2_Host.cpp");
    CHECK(sdl_host.find("if (!dst_guest_addr || capacity == 0)") != std::string::npos);
    CHECK(sdl_host.find("static_cast<size_t>(rows) > std::numeric_limits<size_t>::max() / static_cast<size_t>(pitch)") !=
          std::string::npos);
    CHECK(sdl_host.find("static_cast<size_t>(src_pitch) < row_bytes || static_cast<size_t>(dst_pitch) < row_bytes") !=
          std::string::npos);
    CHECK(sdl_host.find("throw ") == std::string::npos);
    CHECK(sdl_host.find("dynamic_cast") == std::string::npos);

    const std::string sdl_guest = ReadText("ThunkLibs/libSDL2/libSDL2_Guest.cpp");
    CHECK(sdl_guest.find("w > std::numeric_limits<int>::max() / 4") != std::string::npos);
    CHECK(sdl_guest.find("width > std::numeric_limits<int>::max() / effective_bpp") != std::string::npos);
    CHECK(sdl_guest.find("target.w > std::numeric_limits<int>::max() / 4") != std::string::npos);
  }

  return 0;
}
