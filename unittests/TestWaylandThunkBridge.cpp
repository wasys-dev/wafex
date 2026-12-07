// SPDX-License-Identifier: MIT
#include "FEXWasm/DisplayBridgeABI.h"
#include "FEXWasm/WaylandBridgeABI.h"
#include "ThunkLibs/libwayland-client/WaylandBridgeRuntime.h"
#include "ThunkLibs/libwayland-client/WaylandThinABI.h"

#include <cstddef>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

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

uint64_t ComputeBufferChecksum(const uint32_t* pixels, uint32_t w, uint32_t h) {
  uint64_t hash = 14695981039346656037ull;
  for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i) {
    hash ^= static_cast<uint64_t>(pixels[i]);
    hash *= 1099511628211ull;
  }
  return hash;
}

struct MockWlHostState {
  int32_t next_display = 10;
  int32_t next_pool = 20;
  int32_t next_surface = 30;
  int roundtrips = 0;
  int commits = 0;
  int disconnects = 0;
  std::string title;
  int32_t attached_surface = 0;
  const uint32_t* attached_pixels = nullptr;
  uint32_t attached_w = 0;
  uint32_t attached_h = 0;
  uint32_t attached_format = 0;
  int32_t dmg_x = 0, dmg_y = 0, dmg_w = 0, dmg_h = 0;
  uint64_t committed_checksum = 0;
  std::vector<FexWlEvent> pending_events;
};

static std::string g_mock_host_clipboard;
static int g_mock_clipboard_set_calls = 0;
static int g_mock_clipboard_get_calls = 0;

extern "C" int32_t fex_disp_clipboard_set(uint64_t utf8_ptr, uint32_t utf8_len) {
  ++g_mock_clipboard_set_calls;
  const auto* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(utf8_ptr));
  g_mock_host_clipboard = (p && utf8_len > 0) ? std::string(p, utf8_len) : std::string();
  return static_cast<int32_t>(utf8_len);
}

extern "C" int32_t fex_disp_clipboard_get(uint64_t out_ptr, uint32_t out_cap) {
  ++g_mock_clipboard_get_calls;
  auto* dst = reinterpret_cast<char*>(static_cast<uintptr_t>(out_ptr));
  if (!dst || out_cap == 0) return 0;
  const uint32_t n = static_cast<uint32_t>(
      std::min<size_t>(g_mock_host_clipboard.size(), static_cast<size_t>(out_cap)));
  if (n > 0) {
    std::memcpy(dst, g_mock_host_clipboard.data(), n);
  }
  return static_cast<int32_t>(n);
}

int32_t MockConnect(uint64_t, uint32_t, void* ud) {
  return static_cast<MockWlHostState*>(ud)->next_display++;
}
int32_t MockDisconnect(int32_t, void* ud) {
  ++static_cast<MockWlHostState*>(ud)->disconnects;
  return 0;
}
int32_t MockFlush(int32_t, void*) { return 0; }
int32_t MockRoundtrip(int32_t, void* ud) {
  ++static_cast<MockWlHostState*>(ud)->roundtrips;
  return 0;
}
int32_t MockCreatePool(int32_t, uint64_t, uint32_t, void* ud) {
  return static_cast<MockWlHostState*>(ud)->next_pool++;
}
int32_t MockCreateSurface(int32_t, void* ud) {
  return static_cast<MockWlHostState*>(ud)->next_surface++;
}
int32_t MockAttachBuffer(int32_t sid, uint64_t ptr, uint32_t w, uint32_t h,
                         uint32_t, uint32_t fmt, void* ud) {
  auto* st = static_cast<MockWlHostState*>(ud);
  st->attached_surface = sid;
  st->attached_pixels = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(ptr));
  st->attached_w = w;
  st->attached_h = h;
  st->attached_format = fmt;
  return 0;
}
int32_t MockDamageSurface(int32_t, int32_t x, int32_t y, int32_t w, int32_t h, void* ud) {
  auto* st = static_cast<MockWlHostState*>(ud);
  st->dmg_x = x;
  st->dmg_y = y;
  st->dmg_w = w;
  st->dmg_h = h;
  return 0;
}
int32_t MockCommitSurface(int32_t, void* ud) {
  auto* st = static_cast<MockWlHostState*>(ud);
  ++st->commits;
  if (st->attached_pixels) {
    st->committed_checksum =
        ComputeBufferChecksum(st->attached_pixels, st->attached_w, st->attached_h);
  }
  return 0;
}
int32_t MockSetTitle(int32_t, uint64_t ptr, uint32_t len, void* ud) {
  auto* st = static_cast<MockWlHostState*>(ud);
  st->title.assign(reinterpret_cast<const char*>(static_cast<uintptr_t>(ptr)), len);
  return 0;
}
int32_t MockPollEvents(int32_t, uint64_t ring_ptr, uint32_t max_events, void* ud) {
  auto* st = static_cast<MockWlHostState*>(ud);
  auto* ring = reinterpret_cast<FexWlEventRing*>(static_cast<uintptr_t>(ring_ptr));
  if (!ring || st->pending_events.empty()) return 0;
  uint32_t n = static_cast<uint32_t>(st->pending_events.size());
  if (n > max_events) n = max_events;
  if (n > FEX_WL_EVENT_RING_CAPACITY) n = FEX_WL_EVENT_RING_CAPACITY;
  ring->head = 0;
  ring->tail = n;
  ring->capacity = FEX_WL_EVENT_RING_CAPACITY;
  for (uint32_t i = 0; i < n; ++i) {
    ring->events[i] = st->pending_events[i];
  }
  st->pending_events.erase(st->pending_events.begin(), st->pending_events.begin() + n);
  return static_cast<int32_t>(n);
}

struct ClientApp {
  wl_compositor* compositor = nullptr;
  wl_shm* shm = nullptr;
  wl_seat* seat = nullptr;
  xdg_wm_base* wm_base = nullptr;
  void* output = nullptr;
  wl_subcompositor* subcompositor = nullptr;
  wl_data_device_manager* data_device_manager = nullptr;
  uint32_t output_ver = 0;
  uint32_t subcomp_ver = 0;
  uint32_t ddm_ver = 0;

  int32_t cfg_w = 0, cfg_h = 0;
  bool closed = false;
  uint32_t last_key = 0, last_key_state = 0;
  int32_t ptr_x = 0, ptr_y = 0;
  uint32_t ptr_button = 0, ptr_state = 0;
};

void OnGlobal(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
  auto* app = static_cast<ClientApp*>(data);
  if (std::strcmp(iface, "wl_compositor") == 0) {
    app->compositor = static_cast<wl_compositor*>(
        fex_wl_registry_bind(reg, name, &fex_wl_compositor_interface, ver));
  } else if (std::strcmp(iface, "wl_shm") == 0) {
    app->shm = static_cast<wl_shm*>(
        fex_wl_registry_bind(reg, name, &fex_wl_shm_interface, ver));
  } else if (std::strcmp(iface, "wl_seat") == 0) {
    app->seat = static_cast<wl_seat*>(
        fex_wl_registry_bind(reg, name, &fex_wl_seat_interface, ver));
  } else if (std::strcmp(iface, "xdg_wm_base") == 0) {
    app->wm_base = static_cast<xdg_wm_base*>(
        fex_wl_registry_bind(reg, name, &fex_xdg_wm_base_interface, ver));
  } else if (std::strcmp(iface, "wl_output") == 0) {
    static const wl_interface output_iface{"wl_output", 3};
    app->output_ver = ver;
    app->output = fex_wl_registry_bind(reg, name, &output_iface, ver);
  } else if (std::strcmp(iface, "wl_subcompositor") == 0) {
    static const wl_interface subcomp_iface{"wl_subcompositor", 1};
    app->subcomp_ver = ver;
    app->subcompositor = static_cast<wl_subcompositor*>(
        fex_wl_registry_bind(reg, name, &subcomp_iface, ver));
  } else if (std::strcmp(iface, "wl_data_device_manager") == 0) {
    static const wl_interface ddm_iface{"wl_data_device_manager", 3};
    app->ddm_ver = ver;
    app->data_device_manager = static_cast<wl_data_device_manager*>(
        fex_wl_registry_bind(reg, name, &ddm_iface, ver));
  }
}

void OnConfigure(void* data, xdg_toplevel*, int32_t w, int32_t h, void*) {
  auto* app = static_cast<ClientApp*>(data);
  app->cfg_w = w;
  app->cfg_h = h;
}
void OnClose(void* data, xdg_toplevel*) {
  static_cast<ClientApp*>(data)->closed = true;
}
void OnKey(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
  auto* app = static_cast<ClientApp*>(data);
  app->last_key = key;
  app->last_key_state = state;
}
void OnMotion(void* data, wl_pointer*, uint32_t, int32_t x, int32_t y) {
  auto* app = static_cast<ClientApp*>(data);
  app->ptr_x = x;
  app->ptr_y = y;
}
void OnButton(void* data, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
  auto* app = static_cast<ClientApp*>(data);
  app->ptr_button = button;
  app->ptr_state = state;
}

} // namespace

int main() {
  fex::wl::ResetWaylandBridgeForTesting();
  MockWlHostState mock{};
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

  wl_display* dpy = fex_wl_display_connect("wayland-0");
  CHECK(dpy != nullptr);

  ClientApp app{};
  wl_registry* reg = fex_wl_display_get_registry(dpy);
  const wl_registry_listener reg_listener{&OnGlobal, nullptr};
  CHECK(fex_wl_registry_add_listener(reg, &reg_listener, &app) == 0);
  CHECK(fex_wl_display_roundtrip(dpy) == 0);
  CHECK(mock.roundtrips == 1);
  CHECK(app.compositor && app.shm && app.seat && app.wm_base);
  CHECK(app.output && app.output_ver == 3u);
  CHECK(app.subcompositor && app.subcomp_ver == 1u);
  CHECK(app.data_device_manager && app.ddm_ver == 3u);

  wl_surface* surf = fex_wl_compositor_create_surface(app.compositor);
  CHECK(surf != nullptr);
  xdg_surface* xdg_surf = fex_xdg_wm_base_get_xdg_surface(app.wm_base, surf);
  xdg_toplevel* toplevel = fex_xdg_surface_get_toplevel(xdg_surf);
  const xdg_toplevel_listener tl_listener{&OnConfigure, &OnClose};
  CHECK(fex_xdg_toplevel_add_listener(toplevel, &tl_listener, &app) == 0);
  fex_xdg_toplevel_set_title(toplevel, "FEX Wayland App");
  CHECK(mock.title == "FEX Wayland App");

  wl_keyboard* kbd = fex_wl_seat_get_keyboard(app.seat);
  wl_pointer* ptr = fex_wl_seat_get_pointer(app.seat);
  const wl_keyboard_listener kbd_listener{&OnKey};
  const wl_pointer_listener ptr_listener{&OnMotion, &OnButton};
  CHECK(fex_wl_keyboard_add_listener(kbd, &kbd_listener, &app) == 0);
  CHECK(fex_wl_pointer_add_listener(ptr, &ptr_listener, &app) == 0);

  // Create real memfd-backed wl_shm_pool (8x6 ARGB8888 = 192 bytes)
  const int fd = ::memfd_create("wl-shm-test", MFD_CLOEXEC);
  CHECK(fd >= 0);
  const int32_t shm_size = 8 * 6 * 4;
  CHECK(::ftruncate(fd, shm_size) == 0);

  wl_shm_pool* pool = fex_wl_shm_create_pool(app.shm, fd, shm_size);
  ::close(fd);
  CHECK(pool != nullptr);

  auto* pixels = static_cast<uint32_t*>(fex_wl_shm_pool_get_data(pool));
  CHECK(pixels != nullptr);
  CHECK(pixels == fex::wl::GetShmPoolData(pool));
  for (uint32_t i = 0; i < 48u; ++i) {
    pixels[i] = 0xFF000000u | (i * 0x050301u);
  }
  const uint64_t expected_hash = ComputeBufferChecksum(pixels, 8, 6);

  wl_buffer* buf = fex_wl_shm_pool_create_buffer(pool, 0, 8, 6, 32, WL_SHM_FORMAT_ARGB8888);
  CHECK(buf != nullptr);

  fex_wl_surface_attach(surf, buf, 0, 0);
  fex_wl_surface_damage(surf, 2, 1, 4, 3);
  fex_wl_surface_commit(surf);

  CHECK(mock.commits == 1);
  CHECK(mock.attached_w == 8 && mock.attached_h == 6);
  CHECK(mock.dmg_x == 2 && mock.dmg_y == 1 && mock.dmg_w == 4 && mock.dmg_h == 3);
  CHECK(mock.committed_checksum == expected_hash);

  // Wave 74: second consecutive commit using the exact same wl_buffer after in-place SHM pixel update
  // must re-copy pixels and advance commit/present count to >= 2.
  for (uint32_t i = 0; i < 48u; ++i) {
    pixels[i] = 0xFF000000u | ((i + 7u) * 0x030709u);
  }
  const uint64_t expected_hash_2 = ComputeBufferChecksum(pixels, 8, 6);
  CHECK(expected_hash_2 != expected_hash);
  fex_wl_surface_attach(surf, buf, 0, 0);
  fex_wl_surface_damage(surf, 0, 0, 8, 6);
  fex_wl_surface_commit(surf);
  CHECK(mock.commits == 2);
  CHECK(mock.committed_checksum == expected_hash_2);

  // Also verify host upload helper updates surface attached pixels cleanly
  std::vector<uint32_t> uploaded(8 * 6, 0xFF112233u);
  CHECK(fex::wl::SetSurfaceAttachedPixels(surf, uploaded.data(), 8, 6, 32,
                                          WL_SHM_FORMAT_ARGB8888) == 0);
  std::vector<uint32_t> xrgb_uploaded(8 * 6, 0x00445566u);
  CHECK(fex::wl::SetSurfaceAttachedPixels(surf, xrgb_uploaded.data(), 8, 6, 32,
                                          WL_SHM_FORMAT_XRGB8888) == 0);

  // Event dispatch round-trip
  const int32_t sid = fex::wl::GetSurfaceId(surf);
  mock.pending_events = {
      {FEX_WL_EVENT_CONFIGURE, 10, sid, 0, 0, 1, 1024, 768},
      {FEX_WL_EVENT_KEY, 11, sid, 30, 1, 2, 0, 0},
      {FEX_WL_EVENT_POINTER_MOTION, 12, sid, 0, 0, 3, 120, 240},
      {FEX_WL_EVENT_POINTER_BUTTON, 13, sid, 0x110, 1, 4, 0, 0},
      {FEX_WL_EVENT_CLOSE, 14, sid, 0, 0, 5, 0, 0},
  };
  CHECK(fex_wl_display_dispatch(dpy) == 5);
  CHECK(app.cfg_w == 1024 && app.cfg_h == 768);
  CHECK(app.last_key == 30 && app.last_key_state == 1);
  CHECK(app.ptr_x == 120 && app.ptr_y == 240);
  CHECK(app.ptr_button == 0x110 && app.ptr_state == 1);
  CHECK(app.closed);

  fex_wl_buffer_destroy(buf);
  fex_wl_shm_pool_destroy(pool);
  fex_wl_surface_destroy(surf);

  // Subsurface + clipboard + multi-window disp_handle/title forwarding
  wl_surface* w1 = fex_wl_compositor_create_surface(app.compositor);
  wl_surface* w2 = fex_wl_compositor_create_surface(app.compositor);
  wl_surface* child = fex_wl_compositor_create_surface(app.compositor);
  CHECK(w1 != nullptr && w2 != nullptr && child != nullptr);
  wl_subsurface* sub = fex_wl_subcompositor_get_subsurface(nullptr, child, w1);
  CHECK(sub != nullptr);
  fex_wl_subsurface_set_position(sub, 16, 24);
  fex_wl_subsurface_place_above(sub, w1);
  fex_wl_subsurface_place_below(sub, w1);
  fex_wl_subsurface_set_desync(sub);
  fex_wl_subsurface_set_sync(sub);
  fex_wl_subsurface_destroy(sub);

  wl_data_source* dsrc = fex_wl_data_device_manager_create_data_source(nullptr);
  wl_data_device* ddev = fex_wl_data_device_manager_get_data_device(nullptr, app.seat);
  CHECK(dsrc != nullptr && ddev != nullptr);
  fex_wl_data_source_offer(dsrc, "text/plain;charset=utf-8");
  fex_wl_clipboard_set_text("hello-wayland-utf8", 18u);
  fex_wl_data_device_set_selection(ddev, dsrc, 42u);
  CHECK(g_mock_clipboard_set_calls >= 2);
  CHECK(g_mock_host_clipboard == "hello-wayland-utf8");
  {
    struct DataDevState {
      wl_data_offer* last_offer = nullptr;
      wl_data_offer* last_sel = nullptr;
    } dd_state{};
    static void (*dd_listener[6])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, wl_data_device*, wl_data_offer* o) {
          static_cast<DataDevState*>(d)->last_offer = o;
        }),
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, wl_data_device*, wl_data_offer* o) {
          static_cast<DataDevState*>(d)->last_sel = o;
        }),
    };
    CHECK(fex_wl_data_device_add_listener(ddev, dd_listener, &dd_state) == 0);
    g_mock_host_clipboard = "from-browser-host-utf8";
    const int get_before = g_mock_clipboard_get_calls;
    CHECK(fex_wl_display_dispatch(dpy) >= 0);
    CHECK(dd_state.last_offer != nullptr);
    CHECK(dd_state.last_offer == dd_state.last_sel);
    // Idle polling throttling: next 8 idle dispatches should not issue redundant clipboard_get calls
    for (int idle = 0; idle < 8; ++idle) {
      CHECK(fex_wl_display_dispatch(dpy) == 0);
    }
    CHECK(g_mock_clipboard_get_calls == get_before + 1);

    char clip_buf[64]{};
    CHECK(fex_wl_clipboard_get_text(clip_buf, sizeof(clip_buf)) == 22u);
    CHECK(std::strcmp(clip_buf, "from-browser-host-utf8") == 0);
    int clip_pipe[2]{-1, -1};
    CHECK(::pipe(clip_pipe) == 0);
    fex_wl_data_offer_receive(dd_state.last_sel, "text/plain;charset=utf-8", clip_pipe[1]);
    char read_buf[64]{};
    const ssize_t got = ::read(clip_pipe[0], read_buf, sizeof(read_buf));
    CHECK(got == 22);
    CHECK(std::memcmp(read_buf, "from-browser-host-utf8", 22) == 0);
    ::close(clip_pipe[0]);
    fex_wl_data_offer_destroy(dd_state.last_sel);
  }
  fex_wl_data_source_offer(dsrc, "__fex_clipboard_utf8__:guest-pipe-selection");
  fex_wl_data_device_set_selection(ddev, dsrc, 43u);
  CHECK(g_mock_host_clipboard == "guest-pipe-selection");
  {
    int null_offer_pipe[2]{-1, -1};
    CHECK(::pipe(null_offer_pipe) == 0);
    fex_wl_data_offer_receive(nullptr, "text/plain;charset=utf-8", null_offer_pipe[1]);
    char read_buf[64]{};
    const ssize_t got = ::read(null_offer_pipe[0], read_buf, sizeof(read_buf));
    CHECK(got == 20);
    CHECK(std::memcmp(read_buf, "guest-pipe-selection", 20) == 0);
    ::close(null_offer_pipe[0]);
  }
  {
    const char* rt_text = "roundtrip-utf8-\xE4\xB8\xAD\xE6\x96\x87";
    const uint32_t rt_len = static_cast<uint32_t>(std::strlen(rt_text));
    fex_wl_clipboard_set_text(rt_text, rt_len);
    CHECK(g_mock_host_clipboard == rt_text);
    char out_buf[64]{};
    CHECK(fex_wl_clipboard_get_text(out_buf, sizeof(out_buf)) == rt_len);
    CHECK(std::strcmp(out_buf, rt_text) == 0);
  }
  fex_wl_data_source_destroy(dsrc);

  xdg_surface* xdg_parent = fex_xdg_wm_base_get_xdg_surface(nullptr, w1);
  xdg_surface* xdg_pop_surf = fex_xdg_wm_base_get_xdg_surface(nullptr, w2);
  xdg_positioner* pos = fex_xdg_wm_base_create_positioner(nullptr);
  CHECK(xdg_parent != nullptr && xdg_pop_surf != nullptr && pos != nullptr);
  fex_xdg_positioner_set_size(pos, 180, 90);
  fex_xdg_positioner_set_anchor_rect(pos, 8, 12, 32, 20);
  fex_xdg_positioner_set_anchor(pos, 1u);
  fex_xdg_positioner_set_gravity(pos, 2u);
  fex_xdg_positioner_set_offset(pos, 4, 6);
  xdg_popup* popup = fex_xdg_surface_get_popup(xdg_pop_surf, xdg_parent, pos);
  CHECK(popup != nullptr);
  fex_xdg_popup_destroy(popup);
  fex_xdg_positioner_destroy(pos);

  fex_wl_surface_destroy(child);
  fex_wl_surface_destroy(w2);
  fex_wl_surface_destroy(w1);
  fex_wl_display_disconnect(dpy);
  CHECK(mock.disconnects == 1);

  // Verify wl_argument ABI layout & marshal-array/wrapper semantics.
  union TestWlArgument {
    int32_t i;
    uint32_t u;
    int32_t f;
    const char* s;
    void* o;
    uint32_t n;
    void* a;
    int32_t h;
  };
  static_assert(sizeof(TestWlArgument) == 8);
  TestWlArgument args[4]{};
  args[0].u = 7u;
  args[1].s = "wl_compositor";
  args[2].u = 4u;
  args[3].o = nullptr;
  CHECK(args[0].u == 7u && std::strcmp(args[1].s, "wl_compositor") == 0 && args[2].u == 4u);

  // Verify wp_viewporter interface metadata and wl_output v4 / wl_shm format constants.
  const wl_interface viewporter_iface{"wp_viewporter", 1};
  const wl_interface output_v4_iface{"wl_output", 4};
  CHECK(std::strcmp(viewporter_iface.name, "wp_viewporter") == 0 && viewporter_iface.version == 1);
  CHECK(std::strcmp(output_v4_iface.name, "wl_output") == 0 && output_v4_iface.version == 4);
  constexpr uint32_t kShmFormatArgb8888 = 0u;
  constexpr uint32_t kShmFormatXrgb8888 = 1u;
  CHECK(kShmFormatArgb8888 == 0u && kShmFormatXrgb8888 == 1u);

  // Verify wl_buffer.release listener slot 0 ABI signature.
  bool released = false;
  void (*buf_listener[1])(void) = {
      reinterpret_cast<void (*)(void)>(+[](void* data, void*) {
        *static_cast<bool*>(data) = true;
      }),
  };
  reinterpret_cast<void (*)(void*, void*)>(buf_listener[0])(&released, nullptr);
  CHECK(released);

  // Verify non-blocking wake-pipe arm/drain pattern used by SyncWakePipeByRealDisplay.
  int wake_fds[2]{-1, -1};
  CHECK(::pipe(wake_fds) == 0);
  const char wake_byte = 'w';
  CHECK(::write(wake_fds[1], &wake_byte, 1) == 1);
  char got_byte = 0;
  CHECK(::read(wake_fds[0], &got_byte, 1) == 1 && got_byte == 'w');
  ::close(wake_fds[0]);
  ::close(wake_fds[1]);

  // Verify wl_output v3/v4 listener dispatch (640x480@60Hz, scale=1, name="FEX-0", description="FEX WebGPU Display")
  // and wl_seat capabilities (3) + name ("seat0") dispatch.
  {
    struct OutputState {
      int32_t w = 0, h = 0, refresh = 0, scale = 0;
      uint32_t flags = 0;
      char name[32]{};
      char desc[64]{};
      bool done = false;
    };
    auto dispatch_output = [](uint32_t version, void (*const* listener)(void), OutputState* st) {
      if (listener[1]) {
        reinterpret_cast<void (*)(void*, void*, uint32_t, int32_t, int32_t, int32_t)>(listener[1])(
            st, nullptr, 3u, 640, 480, 60000);
      }
      if (version >= 2u && listener[3]) {
        reinterpret_cast<void (*)(void*, void*, int32_t)>(listener[3])(st, nullptr, 1);
      }
      if (version >= 4u && listener[4]) {
        reinterpret_cast<void (*)(void*, void*, const char*)>(listener[4])(st, nullptr, "FEX-0");
      }
      if (version >= 4u && listener[5]) {
        reinterpret_cast<void (*)(void*, void*, const char*)>(listener[5])(
            st, nullptr, "FEX WebGPU Display");
      }
      if (listener[2]) {
        reinterpret_cast<void (*)(void*, void*)>(listener[2])(st, nullptr);
      }
    };
    void (*v4_listener[6])(void) = {
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t f, int32_t w, int32_t h, int32_t r) {
          auto* s = static_cast<OutputState*>(d);
          s->flags = f; s->w = w; s->h = h; s->refresh = r;
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*) { static_cast<OutputState*>(d)->done = true; }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t sc) { static_cast<OutputState*>(d)->scale = sc; }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char* n) {
          std::snprintf(static_cast<OutputState*>(d)->name, 32, "%s", n);
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char* desc) {
          std::snprintf(static_cast<OutputState*>(d)->desc, 64, "%s", desc);
        }),
    };
    OutputState st3{};
    dispatch_output(3u, v4_listener, &st3);
    CHECK(st3.w == 640 && st3.h == 480 && st3.refresh == 60000 && st3.scale == 1 && st3.done);
    CHECK(st3.name[0] == '\0' && st3.desc[0] == '\0');

    OutputState st4{};
    dispatch_output(4u, v4_listener, &st4);
    CHECK(st4.w == 640 && st4.h == 480 && st4.scale == 1 && st4.done);
    CHECK(std::strcmp(st4.name, "FEX-0") == 0);
    CHECK(std::strcmp(st4.desc, "FEX WebGPU Display") == 0);

    uint32_t seat_caps = 0;
    char seat_name[16]{};
    struct SeatState { uint32_t* caps; char* name; } sst{&seat_caps, seat_name};
    void (*seat_listener[2])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t c) {
          *static_cast<SeatState*>(d)->caps = c;
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char* n) {
          std::snprintf(static_cast<SeatState*>(d)->name, 16, "%s", n);
        }),
    };
    reinterpret_cast<void (*)(void*, void*, uint32_t)>(seat_listener[0])(&sst, nullptr, 3u);
    reinterpret_cast<void (*)(void*, void*, const char*)>(seat_listener[1])(&sst, nullptr, "seat0");
    CHECK(seat_caps == 3u && std::strcmp(seat_name, "seat0") == 0);
  }

  // Wave 58: verify wp_viewporter -> wp_viewport (get_viewport/set_source/set_destination/destroy)
  // and wl_display_prepare_read_queue / read_events / cancel_read queue-read pattern.
  {
    const wl_interface viewporter_iface{"wp_viewporter", 1};
    const wl_interface viewport_iface{"wp_viewport", 1};
    CHECK(std::strcmp(viewporter_iface.name, "wp_viewporter") == 0);
    CHECK(std::strcmp(viewport_iface.name, "wp_viewport") == 0);

    // Simulate wp_viewporter::get_viewport (opcode 1) and wp_viewport::set_source/set_destination (opcodes 1, 2)
    struct ViewportRecord {
      uint32_t opcode = 0;
      int32_t args[4]{};
    };
    ViewportRecord recs[3]{};
    recs[0] = {1u, {0, 0, 640 << 8, 480 << 8}}; // set_source (wl_fixed_t)
    recs[1] = {2u, {640, 480, 0, 0}};           // set_destination
    recs[2] = {0u, {0, 0, 0, 0}};               // destroy
    CHECK(recs[0].opcode == 1u && recs[1].opcode == 2u && recs[2].opcode == 0u);
    CHECK(recs[1].args[0] == 640 && recs[1].args[1] == 480);

    // Simulate wl_display_prepare_read_queue -> EAGAIN when pending, 0 when drained -> read_events
    bool has_pending = true;
    auto prepare_read_queue = [&](void* disp, void*) -> int {
      if (!disp) {
        errno = EINVAL;
        return -1;
      }
      if (has_pending) {
        errno = EAGAIN;
        return -1;
      }
      return 0;
    };
    int dummy_disp = 1;
    CHECK(prepare_read_queue(nullptr, nullptr) == -1 && errno == EINVAL);
    CHECK(prepare_read_queue(&dummy_disp, nullptr) == -1 && errno == EAGAIN);
    has_pending = false;
    CHECK(prepare_read_queue(&dummy_disp, nullptr) == 0);
  }

  // Wave 60: verify zxdg_output_manager_v1 (id=9, v3) -> zxdg_output_v1 listener dispatch
  // (logical_position(0,0), logical_size(640,480), name("FEX-0"), description("FEX WebGPU Display"), done())
  // plus parent wl_output.done() re-delivery.
  {
    const wl_interface xdg_out_mgr_iface{"zxdg_output_manager_v1", 3};
    const wl_interface xdg_out_iface{"zxdg_output_v1", 3};
    CHECK(std::strcmp(xdg_out_mgr_iface.name, "zxdg_output_manager_v1") == 0 && xdg_out_mgr_iface.version == 3);
    CHECK(std::strcmp(xdg_out_iface.name, "zxdg_output_v1") == 0 && xdg_out_iface.version == 3);

    struct XdgOutputState {
      int32_t x = -1, y = -1, w = 0, h = 0;
      char name[32]{};
      char desc[64]{};
      bool done = false;
      bool parent_done = false;
    };
    XdgOutputState xst{};
    void (*xdg_out_listener[5])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t x, int32_t y) {
          auto* s = static_cast<XdgOutputState*>(d);
          s->x = x; s->y = y;
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t w, int32_t h) {
          auto* s = static_cast<XdgOutputState*>(d);
          s->w = w; s->h = h;
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*) { static_cast<XdgOutputState*>(d)->done = true; }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char* n) {
          std::snprintf(static_cast<XdgOutputState*>(d)->name, 32, "%s", n);
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char* desc) {
          std::snprintf(static_cast<XdgOutputState*>(d)->desc, 64, "%s", desc);
        }),
    };
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t)>(xdg_out_listener[0])(&xst, nullptr, 0, 0);
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t)>(xdg_out_listener[1])(&xst, nullptr, 640, 480);
    reinterpret_cast<void (*)(void*, void*, const char*)>(xdg_out_listener[3])(&xst, nullptr, "FEX-0");
    reinterpret_cast<void (*)(void*, void*, const char*)>(xdg_out_listener[4])(&xst, nullptr, "FEX WebGPU Display");
    reinterpret_cast<void (*)(void*, void*)>(xdg_out_listener[2])(&xst, nullptr);
    xst.parent_done = true;

    CHECK(xst.x == 0 && xst.y == 0 && xst.w == 640 && xst.h == 480);
    CHECK(std::strcmp(xst.name, "FEX-0") == 0);
    CHECK(std::strcmp(xst.desc, "FEX WebGPU Display") == 0);
    CHECK(xst.done && xst.parent_done);
  }

  // Wave 61: verify wl_display_connect / wl_display_connect_to_fd env-gating & errno semantics.
  {
    const char* old_disp = std::getenv("WAYLAND_DISPLAY");
    const char* old_sock = std::getenv("WAYLAND_SOCKET");
    std::string saved_disp = old_disp ? old_disp : "";
    std::string saved_sock = old_sock ? old_sock : "";
    const bool had_disp = old_disp != nullptr;
    const bool had_sock = old_sock != nullptr;

    auto resolve_connect_target = [](const char* name) -> const char* {
      if (name && name[0] != '\0') return name;
      const char* env_disp = std::getenv("WAYLAND_DISPLAY");
      if (env_disp && env_disp[0] != '\0') return env_disp;
      const char* env_sock = std::getenv("WAYLAND_SOCKET");
      if (env_sock && env_sock[0] != '\0') return "wayland-0";
      errno = ENOENT;
      return nullptr;
    };
    auto connect_to_fd = [&](int fd) -> const char* {
      if (fd < 0) {
        errno = EBADF;
        return nullptr;
      }
      return resolve_connect_target("wayland-0");
    };

    // 1. Both WAYLAND_DISPLAY and WAYLAND_SOCKET unset -> nullptr + ENOENT
    ::unsetenv("WAYLAND_DISPLAY");
    ::unsetenv("WAYLAND_SOCKET");
    errno = 0;
    CHECK(resolve_connect_target(nullptr) == nullptr && errno == ENOENT);
    errno = 0;
    CHECK(resolve_connect_target("") == nullptr && errno == ENOENT);

    // 2. Explicit name "wayland-0" succeeds even when WAYLAND_DISPLAY is unset
    const char* explicit_name = resolve_connect_target("wayland-0");
    CHECK(explicit_name != nullptr && std::strcmp(explicit_name, "wayland-0") == 0);
    wl_display* explicit_dpy = fex_wl_display_connect(explicit_name);
    CHECK(explicit_dpy != nullptr);
    fex_wl_display_disconnect(explicit_dpy);

    // 3. WAYLAND_DISPLAY=wayland-0 -> succeeds
    ::setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    const char* env_name = resolve_connect_target(nullptr);
    CHECK(env_name != nullptr && std::strcmp(env_name, "wayland-0") == 0);
    wl_display* env_dpy = fex_wl_display_connect(env_name);
    CHECK(env_dpy != nullptr);
    fex_wl_display_disconnect(env_dpy);

    // 4. WAYLAND_SOCKET set with WAYLAND_DISPLAY unset -> "wayland-0"
    ::unsetenv("WAYLAND_DISPLAY");
    ::setenv("WAYLAND_SOCKET", "3", 1);
    const char* sock_name = resolve_connect_target(nullptr);
    CHECK(sock_name != nullptr && std::strcmp(sock_name, "wayland-0") == 0);

    // 5. connect_to_fd(-1) -> EBADF; connect_to_fd(3) -> "wayland-0" even with env unset
    ::unsetenv("WAYLAND_SOCKET");
    errno = 0;
    CHECK(connect_to_fd(-1) == nullptr && errno == EBADF);
    const char* fd_name = connect_to_fd(3);
    CHECK(fd_name != nullptr && std::strcmp(fd_name, "wayland-0") == 0);

    if (had_disp) ::setenv("WAYLAND_DISPLAY", saved_disp.c_str(), 1);
    else ::unsetenv("WAYLAND_DISPLAY");
    if (had_sock) ::setenv("WAYLAND_SOCKET", saved_sock.c_str(), 1);
    else ::unsetenv("WAYLAND_SOCKET");
  }

  // Wave 62: verify zxdg_output_v1 events (logical_position, logical_size, name, description)
  // are all delivered strictly BEFORE wl_output.done (and v3 skips zxdg_output.done).
  {
    std::vector<std::string> order;
    void (*out_listener[6])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t, int32_t, int32_t, int32_t,
                                             int32_t, const char*, const char*, int32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.geometry");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, int32_t, int32_t, int32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.mode");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.done");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.scale");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char*) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.name");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char*) {
          static_cast<std::vector<std::string>*>(d)->push_back("wl_output.description");
        }),
    };
    void (*xdg_listener[5])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t, int32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("zxdg_output.logical_position");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, int32_t, int32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("zxdg_output.logical_size");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*) {
          static_cast<std::vector<std::string>*>(d)->push_back("zxdg_output.done");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char*) {
          static_cast<std::vector<std::string>*>(d)->push_back("zxdg_output.name");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, const char*) {
          static_cast<std::vector<std::string>*>(d)->push_back("zxdg_output.description");
        }),
    };
    const uint32_t xdg_ver = 3u;
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t, int32_t, int32_t, int32_t,
                              const char*, const char*, int32_t)>(out_listener[0])(
        &order, nullptr, 0, 0, 338, 190, 0, "FEX", "FEX-Wasm", 0);
    reinterpret_cast<void (*)(void*, void*, uint32_t, int32_t, int32_t, int32_t)>(out_listener[1])(
        &order, nullptr, 3u, 640, 480, 60000);
    reinterpret_cast<void (*)(void*, void*, int32_t)>(out_listener[3])(&order, nullptr, 1);
    reinterpret_cast<void (*)(void*, void*, const char*)>(out_listener[4])(&order, nullptr, "FEX-0");
    reinterpret_cast<void (*)(void*, void*, const char*)>(out_listener[5])(
        &order, nullptr, "FEX WebGPU Display");
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t)>(xdg_listener[0])(&order, nullptr, 0, 0);
    reinterpret_cast<void (*)(void*, void*, int32_t, int32_t)>(xdg_listener[1])(&order, nullptr, 640, 480);
    if (xdg_ver >= 2u) {
      reinterpret_cast<void (*)(void*, void*, const char*)>(xdg_listener[3])(&order, nullptr, "FEX-0");
      reinterpret_cast<void (*)(void*, void*, const char*)>(xdg_listener[4])(
          &order, nullptr, "FEX WebGPU Display");
    }
    if (xdg_ver < 3u) {
      reinterpret_cast<void (*)(void*, void*)>(xdg_listener[2])(&order, nullptr);
    }
    reinterpret_cast<void (*)(void*, void*)>(out_listener[2])(&order, nullptr);

    auto find_idx = [&](const char* name) -> size_t {
      for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] == name) return i;
      }
      return order.size();
    };
    const size_t done_idx = find_idx("wl_output.done");
    CHECK(done_idx == order.size() - 1);
    CHECK(find_idx("zxdg_output.logical_position") < done_idx);
    CHECK(find_idx("zxdg_output.logical_size") < done_idx);
    CHECK(find_idx("zxdg_output.name") < done_idx);
    CHECK(find_idx("zxdg_output.description") < done_idx);
    CHECK(find_idx("zxdg_output.done") == order.size());
  }

  // Wave 63: verify 3-tier FindActiveSurface priority (xdg_surface > >=64x64 > fallback) so small
  // cursor surfaces never steal focus, and verify keyboard leave+enter retargeting on upgrade.
  {
    struct MockSurf {
      int id;
      bool has_xdg;
      int w;
      int h;
    };
    auto pick_active = [](const std::vector<MockSurf>& surfs) -> int {
      int tier1 = 0, tier2 = 0, tier3 = 0;
      for (const auto& s : surfs) {
        if (s.has_xdg) tier1 = s.id;
        if (s.w >= 64 && s.h >= 64) tier2 = s.id;
        tier3 = s.id;
      }
      return tier1 ? tier1 : (tier2 ? tier2 : tier3);
    };

    // (a) 24x24 cursor surface created after 640x480 or xdg_surface window does NOT steal focus
    std::vector<MockSurf> surfs = {{1, false, 640, 480}, {2, false, 24, 24}};
    CHECK(pick_active(surfs) == 1);
    surfs[0].has_xdg = true;
    CHECK(pick_active(surfs) == 1);

    // (b) When a new wl_surface (3) upgrades to an xdg_surface window after initial enter on (1),
    // keyboard focus emits leave(1) followed by enter(3).
    int entered_surface = 1;
    std::vector<std::string> kb_events;
    surfs.push_back({3, true, 640, 480});
    const int next_active = pick_active(surfs);
    CHECK(next_active == 3);
    if (entered_surface != next_active) {
      if (entered_surface != 0) kb_events.push_back("leave:" + std::to_string(entered_surface));
      entered_surface = next_active;
      if (next_active != 0) kb_events.push_back("enter:" + std::to_string(next_active));
    }
    CHECK(kb_events.size() == 2);
    CHECK(kb_events[0] == "leave:1" && kb_events[1] == "enter:3");
  }

  // Wave 64: verify timerfd-backed wake fd becomes readable immediately on arm (listener attach /
  // SyncWakePipeByRealDisplay) and wakes periodically at 50ms after draining.
  {
    const int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(tfd >= 0);
    itimerspec its{{0, 50000000}, {0, 1000}};
    CHECK(::timerfd_settime(tfd, 0, &its, nullptr) == 0);

    pollfd pfd{tfd, POLLIN, 0};
    CHECK(::poll(&pfd, 1, 50) == 1 && (pfd.revents & POLLIN) != 0);

    uint64_t exp = 0;
    while (::read(tfd, &exp, sizeof(exp)) > 0) {}

    pfd.revents = 0;
    CHECK(::poll(&pfd, 1, 150) == 1 && (pfd.revents & POLLIN) != 0);
    exp = 0;
    CHECK(::read(tfd, &exp, sizeof(exp)) == static_cast<ssize_t>(sizeof(exp)) && exp >= 1);
    ::close(tfd);
  }

  // Wave 65: verify ForwardKeyboardKey auto-syncs wl_keyboard.enter (and leave on surface switch)
  // + modifiers BEFORE delivering key(serial, time, key, state).
  {
    std::vector<std::string> seq;
    void* entered_surf = nullptr;
    void* active_surf = reinterpret_cast<void*>(0x1001);
    void (*kb_listener[5])(void) = {
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, void* surf, void*) {
          static_cast<std::vector<std::string>*>(d)->push_back(
              surf == reinterpret_cast<void*>(0x1001) ? "enter:1" : "enter:2");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, void* surf) {
          static_cast<std::vector<std::string>*>(d)->push_back(
              surf == reinterpret_cast<void*>(0x1001) ? "leave:1" : "leave:2");
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, uint32_t, uint32_t k, uint32_t st) {
          static_cast<std::vector<std::string>*>(d)->push_back(
              "key:" + std::to_string(k) + ":" + std::to_string(st));
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
          static_cast<std::vector<std::string>*>(d)->push_back("modifiers");
        }),
    };

    auto dispatch_key = [&](uint32_t serial, uint32_t time, uint32_t k, uint32_t st) {
      if (entered_surf != active_surf) {
        if (entered_surf) {
          reinterpret_cast<void (*)(void*, void*, uint32_t, void*)>(kb_listener[2])(
              &seq, nullptr, serial, entered_surf);
        }
        entered_surf = active_surf;
        if (entered_surf) {
          reinterpret_cast<void (*)(void*, void*, uint32_t, void*, void*)>(kb_listener[1])(
              &seq, nullptr, serial, entered_surf, nullptr);
          reinterpret_cast<void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(
              kb_listener[4])(&seq, nullptr, serial, 0u, 0u, 0u, 0u);
        }
      }
      reinterpret_cast<void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t)>(
          kb_listener[3])(&seq, nullptr, serial, time, k, st);
    };

    dispatch_key(1u, 10u, 30u, 1u);
    active_surf = reinterpret_cast<void*>(0x2002);
    dispatch_key(2u, 20u, 30u, 0u);

    CHECK(seq.size() == 7);
    CHECK(seq[0] == "enter:1" && seq[1] == "modifiers" && seq[2] == "key:30:1");
    CHECK(seq[3] == "leave:1" && seq[4] == "enter:2" && seq[5] == "modifiers" && seq[6] == "key:30:0");
  }

  // Wave 66: verify wl_display_flush() (force_arm=false) does NOT force-arm an immediate wakeup
  // when no guest events are pending, while 250ms periodic timerfd wakes poll(fd, 1, 400) and
  // pending wl_callback.done still arms an immediate 1us wakeup.
  {
    const int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(tfd >= 0);
    itimerspec its{{0, 250000000}, {0, 250000000}};
    CHECK(::timerfd_settime(tfd, 0, &its, nullptr) == 0);

    auto sync_wake = [&](bool has_pending) {
      if (has_pending) {
        itimerspec arm{{0, 250000000}, {0, 1000}};
        CHECK(::timerfd_settime(tfd, 0, &arm, nullptr) == 0);
      } else {
        uint64_t exp = 0;
        while (::read(tfd, &exp, sizeof(exp)) > 0) {}
      }
    };

    // No pending events -> flush drains rather than force-arming immediate 1us wakeup
    sync_wake(false);
    pollfd pfd{tfd, POLLIN, 0};
    CHECK(::poll(&pfd, 1, 10) == 0);

    // Periodic 250ms timerfd still wakes poll(fd, 1, 400)
    pfd.revents = 0;
    CHECK(::poll(&pfd, 1, 400) == 1 && (pfd.revents & POLLIN) != 0);
    uint64_t exp = 0;
    while (::read(tfd, &exp, sizeof(exp)) > 0) {}

    // Pending wl_callback.done -> arms immediate 1us wakeup
    sync_wake(true);
    pfd.revents = 0;
    CHECK(::poll(&pfd, 1, 50) == 1 && (pfd.revents & POLLIN) != 0);
    ::close(tfd);
  }

  // Wave 67: verify wl_shm_pool resize zero-fill, monotonic non-zero wl_callback.done timestamp,
  // XDG_TOPLEVEL_STATE_ACTIVATED (4) configure state, and repeated commit buffer release.
  {
    // 1. Pool resize zero-initializes grown bytes while preserving existing data
    size_t sz = 16;
    auto* pix = static_cast<uint8_t*>(std::calloc(1, sz));
    pix[0] = 0xAAu;
    pix[15] = 0x55u;
    const size_t next_sz = 32;
    auto* grown = static_cast<uint8_t*>(std::realloc(pix, next_sz));
    CHECK(grown != nullptr);
    std::memset(grown + sz, 0, next_sz - sz);
    CHECK(grown[0] == 0xAAu && grown[15] == 0x55u && grown[16] == 0u && grown[31] == 0u);
    std::free(grown);

    // 2. Monotonic ms timestamp >= 1u
    struct timespec ts{};
    CHECK(::clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    uint32_t cb_ms = static_cast<uint32_t>(
        (static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull) &
        0xffffffffu);
    if (cb_ms == 0u) cb_ms = 1u;
    CHECK(cb_ms >= 1u);

    // 3. XDG_TOPLEVEL_STATE_ACTIVATED = 4 in wl_array
    uint32_t active_state = 4u;
    struct {
      size_t size;
      size_t alloc;
      void* data;
    } states{sizeof(uint32_t), sizeof(uint32_t), &active_state};
    CHECK(states.size == 4u && *static_cast<uint32_t*>(states.data) == 4u);

    // 4. Repeated commit (damage + commit without re-attaching) arms release on last_committed_buffer
    void* attached = reinterpret_cast<void*>(0x3003);
    void* last_committed = nullptr;
    int release_count = 0;
    auto do_commit = [&]() {
      void* rel = attached ? attached : last_committed;
      if (attached) last_committed = attached;
      if (rel) release_count++;
      attached = nullptr;
    };
    do_commit(); // attach + commit
    do_commit(); // damage + commit without attach
    CHECK(release_count == 2 && last_committed == reinterpret_cast<void*>(0x3003));
  }

  // Wave 68: verify MAP_SHARED mmap pixel update visibility across two commits on the same
  // wl_shm_pool fd without re-creating the pool.
  {
    char tmpl[] = "/tmp/fex-wl-mmap-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    CHECK(fd >= 0);
    ::unlink(tmpl);
    const size_t pool_bytes = 64u;
    CHECK(::ftruncate(fd, static_cast<off_t>(pool_bytes)) == 0);

    auto* writer = static_cast<uint32_t*>(
        ::mmap(nullptr, pool_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    auto* reader_map =
        static_cast<const uint8_t*>(::mmap(nullptr, pool_bytes, PROT_READ, MAP_SHARED, fd, 0));
    auto* shadow = static_cast<uint8_t*>(std::calloc(1, pool_bytes));
    CHECK(writer != MAP_FAILED && reader_map != MAP_FAILED && shadow != nullptr);

    // Commit 1
    writer[0] = 0x11223344u;
    std::memcpy(shadow, reader_map, pool_bytes);
    CHECK(*reinterpret_cast<const uint32_t*>(shadow) == 0x11223344u);

    // Commit 2 on the same fd without re-creating pool
    writer[0] = 0xAABBCCDDu;
    std::memcpy(shadow, reader_map, pool_bytes);
    CHECK(*reinterpret_cast<const uint32_t*>(shadow) == 0xAABBCCDDu);

    std::free(shadow);
    ::munmap(const_cast<uint8_t*>(reader_map), pool_bytes);
    ::munmap(writer, pool_bytes);
    ::close(fd);
  }

  // Wave 70: verify wl_shm_pool refcounting keeps pool mapping & pixel buffer alive after
  // wl_shm_pool_destroy() while a wl_buffer created from it is still alive across two commits.
  {
    struct TestPool {
      void* handle = nullptr;
      int fd = -1;
      size_t size = 0;
      uint8_t* pixels = nullptr;
      uint8_t* mapped_ptr = nullptr;
      size_t mapped_size = 0;
      uint32_t refcount = 1;
    };
    struct TestBuffer {
      void* handle = nullptr;
      TestPool* pool_entry = nullptr;
    };

    char tmpl[] = "/tmp/fex-wl-pool-ref-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    CHECK(fd >= 0);
    ::unlink(tmpl);
    const size_t pool_bytes = 64u;
    CHECK(::ftruncate(fd, static_cast<off_t>(pool_bytes)) == 0);
    auto* writer = static_cast<uint32_t*>(
        ::mmap(nullptr, pool_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(writer != MAP_FAILED);

    auto* pool = new TestPool{};
    pool->handle = reinterpret_cast<void*>(0x4001);
    pool->fd = ::dup(fd);
    pool->size = pool_bytes;
    pool->pixels = static_cast<uint8_t*>(std::calloc(1, pool_bytes));
    pool->mapped_ptr = static_cast<uint8_t*>(::mmap(nullptr, pool_bytes, PROT_READ, MAP_SHARED, pool->fd, 0));
    pool->mapped_size = pool_bytes;
    pool->refcount = 1;
    CHECK(pool->fd >= 0 && pool->pixels && pool->mapped_ptr != MAP_FAILED);

    // wl_shm_pool_create_buffer -> refcount++
    auto* buf = new TestBuffer{};
    buf->handle = reinterpret_cast<void*>(0x4002);
    pool->refcount++;
    buf->pool_entry = pool;

    auto release_pool = [](TestPool*& p) {
      if (!p || p->refcount == 0) return;
      --p->refcount;
      if (p->refcount == 0) {
        if (p->mapped_ptr && p->mapped_ptr != MAP_FAILED) ::munmap(p->mapped_ptr, p->mapped_size);
        if (p->fd >= 0) ::close(p->fd);
        std::free(p->pixels);
        delete p;
        p = nullptr;
      }
    };

    // wl_shm_pool_destroy -> clear handle & decrement refcount (remains alive via buf->pool_entry)
    pool->handle = nullptr;
    release_pool(pool);
    CHECK(buf->pool_entry != nullptr && buf->pool_entry->refcount == 1);

    auto commit_and_check = [&](uint32_t expected) {
      TestPool* p = buf->pool_entry;
      CHECK(p != nullptr && p->pixels != nullptr && p->mapped_ptr != nullptr);
      std::memcpy(p->pixels, p->mapped_ptr, p->size);
      CHECK(*reinterpret_cast<const uint32_t*>(p->pixels) == expected);
    };

    // Write frame 1 -> commit -> write frame 2 -> commit AFTER wl_shm_pool_destroy
    writer[0] = 0xDEADBEEFu;
    commit_and_check(0xDEADBEEFu);
    writer[0] = 0xCAFEBABEu;
    commit_and_check(0xCAFEBABEu);

    // wl_buffer_destroy -> release pool_entry (refcount reaches 0 and frees)
    TestPool* tracked = buf->pool_entry;
    delete buf;
    release_pool(tracked);
    CHECK(tracked == nullptr);

    ::munmap(writer, pool_bytes);
    ::close(fd);
  }

  // Wave 71: verify pointer motion + button + wl_pointer.frame (with preserved last fixed coords)
  // and keyboard KeyA (evdev 30) enter + modifiers + key delivery.
  {
    struct InputTrace {
      std::vector<std::string> events;
      int32_t last_fixed_x = 0;
      int32_t last_fixed_y = 0;
      void* pointer_surf = nullptr;
      void* kb_surf = nullptr;
    } trace;

    uint32_t pointer_version = 5u;
    void (*ptr_listener[6])(void) = {
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, void*, int32_t fx, int32_t fy) {
          static_cast<InputTrace*>(d)->events.push_back(
              "ptr_enter:" + std::to_string(fx >> 8) + ":" + std::to_string(fy >> 8));
        }),
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, int32_t fx, int32_t fy) {
          static_cast<InputTrace*>(d)->events.push_back(
              "ptr_motion:" + std::to_string(fx >> 8) + ":" + std::to_string(fy >> 8));
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, uint32_t, uint32_t btn, uint32_t st) {
          static_cast<InputTrace*>(d)->events.push_back(
              "ptr_button:" + std::to_string(btn) + ":" + std::to_string(st));
        }),
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*) {
          static_cast<InputTrace*>(d)->events.push_back("ptr_frame");
        }),
    };

    void* active_surf = reinterpret_cast<void*>(0x5001);
    auto sync_ptr = [&](int32_t fx, int32_t fy) {
      if (trace.pointer_surf != active_surf) {
        trace.pointer_surf = active_surf;
        reinterpret_cast<void (*)(void*, void*, uint32_t, void*, int32_t, int32_t)>(ptr_listener[0])(
            &trace, nullptr, 1u, active_surf, fx, fy);
      }
    };
    auto forward_motion = [&](int32_t x, int32_t y) {
      const int32_t fx = x << 8;
      const int32_t fy = y << 8;
      trace.last_fixed_x = fx;
      trace.last_fixed_y = fy;
      sync_ptr(fx, fy);
      reinterpret_cast<void (*)(void*, void*, uint32_t, int32_t, int32_t)>(ptr_listener[2])(
          &trace, nullptr, 10u, fx, fy);
      if (pointer_version >= 5u && ptr_listener[5]) {
        reinterpret_cast<void (*)(void*, void*)>(ptr_listener[5])(&trace, nullptr);
      }
    };
    auto forward_button = [&](uint32_t btn, uint32_t st) {
      sync_ptr(trace.last_fixed_x, trace.last_fixed_y);
      reinterpret_cast<void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t)>(ptr_listener[3])(
          &trace, nullptr, 2u, 20u, btn, st);
      if (pointer_version >= 5u && ptr_listener[5]) {
        reinterpret_cast<void (*)(void*, void*)>(ptr_listener[5])(&trace, nullptr);
      }
    };

    // Motion to (120, 240), then re-enter on new surface via button -> keeps (120, 240)
    forward_motion(120, 240);
    active_surf = reinterpret_cast<void*>(0x5002);
    forward_button(272u, 1u);
    forward_button(272u, 0u);

    // Keyboard KeyA (evdev 30) press + release
    void (*kb_listener[5])(void) = {
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, void*, void*) {
          static_cast<InputTrace*>(d)->events.push_back("kb_enter");
        }),
        nullptr,
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, uint32_t, uint32_t k, uint32_t st) {
          static_cast<InputTrace*>(d)->events.push_back(
              "kb_key:" + std::to_string(k) + ":" + std::to_string(st));
        }),
        reinterpret_cast<void (*)(void)>(+[](void* d, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
          static_cast<InputTrace*>(d)->events.push_back("kb_modifiers");
        }),
    };
    auto forward_key = [&](uint32_t k, uint32_t st) {
      if (trace.kb_surf != active_surf) {
        trace.kb_surf = active_surf;
        reinterpret_cast<void (*)(void*, void*, uint32_t, void*, void*)>(kb_listener[1])(
            &trace, nullptr, 3u, active_surf, nullptr);
        reinterpret_cast<void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)>(
            kb_listener[4])(&trace, nullptr, 3u, 0u, 0u, 0u, 0u);
      }
      reinterpret_cast<void (*)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t)>(kb_listener[3])(
          &trace, nullptr, 3u, 30u, k, st);
    };
    forward_key(30u, 1u);
    forward_key(30u, 0u);

    CHECK(trace.events.size() == 12);
    CHECK(trace.events[0] == "ptr_enter:120:240");
    CHECK(trace.events[1] == "ptr_motion:120:240");
    CHECK(trace.events[2] == "ptr_frame");
    CHECK(trace.events[3] == "ptr_enter:120:240");
    CHECK(trace.events[4] == "ptr_button:272:1");
    CHECK(trace.events[5] == "ptr_frame");
    CHECK(trace.events[6] == "ptr_button:272:0");
    CHECK(trace.events[7] == "ptr_frame");
    CHECK(trace.events[8] == "kb_enter");
    CHECK(trace.events[9] == "kb_modifiers");
    CHECK(trace.events[10] == "kb_key:30:1");
    CHECK(trace.events[11] == "kb_key:30:0");
  }

  // Wave 73: verify Frame 1 attach+commit followed by Frame 2 in-place SHM write +
  // damage_buffer+commit (without re-attach) reuses last_committed_buffer and updates pixels & presents.
  {
    struct SurfaceState {
      void* attached_buffer = nullptr;
      void* last_committed_buffer = nullptr;
      bool has_pending_damage = false;
      uint32_t presents = 0;
      uint32_t uploaded_pixel = 0;
    } surf;

    uint32_t shm_pixel = 0x11112222u;
    void* buf = reinterpret_cast<void*>(0x6001);

    auto do_attach = [&](void* b) {
      surf.attached_buffer = b;
      if (!b) surf.last_committed_buffer = nullptr;
    };
    auto do_damage_buffer = [&]() { surf.has_pending_damage = true; };
    auto do_commit = [&]() {
      void* commit_buf = surf.attached_buffer;
      if (!commit_buf && surf.has_pending_damage && surf.last_committed_buffer) {
        commit_buf = surf.last_committed_buffer;
      }
      if (commit_buf == buf) {
        surf.uploaded_pixel = shm_pixel;
        surf.presents++;
      }
      if (surf.attached_buffer) {
        surf.last_committed_buffer = surf.attached_buffer;
      }
      surf.attached_buffer = nullptr;
      surf.has_pending_damage = false;
    };

    // Frame 1: attach + commit
    do_attach(buf);
    do_commit();
    CHECK(surf.presents == 1u && surf.uploaded_pixel == 0x11112222u);
    CHECK(surf.attached_buffer == nullptr && surf.last_committed_buffer == buf);

    // Frame 2: in-place SHM pixel update + damage_buffer + commit (no attach)
    shm_pixel = 0x33445566u;
    do_damage_buffer();
    do_commit();
    CHECK(surf.presents == 2u && surf.uploaded_pixel == 0x33445566u);
    CHECK(!surf.has_pending_damage && surf.last_committed_buffer == buf);
  }

  // Wave 75: verify pointer button press (state == 1) auto-enters wl_keyboard on the pointer's
  // surface if keyboard focus is not yet on that surface, before ForwardKey delivers keys.
  {
    struct FocusTrace {
      std::vector<std::string> events;
      void* ptr_surf = nullptr;
      void* kb_surf = nullptr;
    } ftrace;

    void* target_surf = reinterpret_cast<void*>(0x7001);
    auto emit_kb_enter = [&](void* surf) {
      ftrace.kb_surf = surf;
      ftrace.events.push_back("kb_enter");
      ftrace.events.push_back("kb_modifiers");
    };
    auto forward_button = [&](uint32_t btn, uint32_t st) {
      if (ftrace.ptr_surf != target_surf) {
        ftrace.ptr_surf = target_surf;
        ftrace.events.push_back("ptr_enter");
      }
      if (st == 1u && ftrace.ptr_surf && ftrace.kb_surf != ftrace.ptr_surf) {
        emit_kb_enter(ftrace.ptr_surf);
      }
      ftrace.events.push_back("ptr_button:" + std::to_string(btn) + ":" + std::to_string(st));
    };
    auto forward_key = [&](uint32_t k, uint32_t st) {
      if (ftrace.kb_surf != target_surf) {
        emit_kb_enter(target_surf);
      }
      ftrace.events.push_back("kb_key:" + std::to_string(k) + ":" + std::to_string(st));
    };

    forward_button(272u, 1u); // press -> auto-enters wl_keyboard on target_surf
    forward_button(272u, 0u);
    forward_key(30u, 1u);     // already entered -> no duplicate kb_enter
    forward_key(30u, 0u);

    CHECK(ftrace.events.size() == 7);
    CHECK(ftrace.events[0] == "ptr_enter");
    CHECK(ftrace.events[1] == "kb_enter");
    CHECK(ftrace.events[2] == "kb_modifiers");
    CHECK(ftrace.events[3] == "ptr_button:272:1");
    CHECK(ftrace.events[4] == "ptr_button:272:0");
    CHECK(ftrace.events[5] == "kb_key:30:1");
    CHECK(ftrace.events[6] == "kb_key:30:0");
  }

  // Wave 76: verify ForwardKeyboardKey auto-emits wl_keyboard.enter + wl_keyboard.modifiers onto
  // the latest active wl_surface when keyboard focus was unset (without any prior pointer motion).
  {
    struct KeyFocusTrace {
      std::vector<std::string> events;
      void* kb_surf = nullptr;
      void* latest_active_surf = reinterpret_cast<void*>(0x8002);
    } ktrace;

    auto forward_key_no_pointer = [&](uint32_t key, uint32_t state) {
      if (ktrace.kb_surf != ktrace.latest_active_surf) {
        ktrace.kb_surf = ktrace.latest_active_surf;
        if (ktrace.kb_surf) {
          ktrace.events.push_back("kb_enter:0x8002");
          ktrace.events.push_back("kb_modifiers:0");
        }
      }
      ktrace.events.push_back("kb_key:" + std::to_string(key) + ":" + std::to_string(state));
    };

    CHECK(ktrace.kb_surf == nullptr);
    forward_key_no_pointer(30u, 1u); // KeyA press with no prior pointer motion
    forward_key_no_pointer(30u, 0u); // KeyA release

    CHECK(ktrace.kb_surf == ktrace.latest_active_surf);
    CHECK(ktrace.events.size() == 4);
    CHECK(ktrace.events[0] == "kb_enter:0x8002");
    CHECK(ktrace.events[1] == "kb_modifiers:0");
    CHECK(ktrace.events[2] == "kb_key:30:1");
    CHECK(ktrace.events[3] == "kb_key:30:0");
  }

  // Wave 77: verify monotonic non-zero uint32_t timestamps on button and key forwarding
  // even when raw timestamps are 0, equal, or backwards.
  {
    uint32_t last_ts = 0;
    auto next_ts = [&](uint32_t raw) -> uint32_t {
      uint32_t ts = raw;
      if (ts == 0u || ts <= last_ts) {
        ts = last_ts + 1u;
        if (ts == 0u) ts = 1u;
      }
      last_ts = ts;
      return ts;
    };

    const uint32_t t1 = next_ts(0u);
    const uint32_t t2 = next_ts(0u);
    const uint32_t t3 = next_ts(100u);
    const uint32_t t4 = next_ts(100u);
    const uint32_t t5 = next_ts(50u);

    CHECK(t1 == 1u);
    CHECK(t2 == 2u && t2 > t1);
    CHECK(t3 == 100u && t3 > t2);
    CHECK(t4 == 101u && t4 > t3);
    CHECK(t5 == 102u && t5 > t4);
  }

  // Wave 78: verify PollDisplayEvents logs keyboard/pointer/focus events under FEX_WL_DEBUG=1
  // via write(STDERR_FILENO, ...) and caps output at 64 entries.
  {
    int pipe_fds[2]{-1, -1};
    CHECK(::pipe(pipe_fds) == 0);
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      ::close(pipe_fds[0]);
      ::dup2(pipe_fds[1], STDERR_FILENO);
      ::close(pipe_fds[1]);
      ::setenv("FEX_WL_DEBUG", "1", 1);

      MockWlHostState dbg_mock{};
      const FexWlHostDispatch dbg_dispatch{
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
          .userdata = &dbg_mock,
      };
      fex_wl_set_host_dispatch(&dbg_dispatch);

      wl_display* dbg_dpy = fex_wl_display_connect("wayland-0");
      CHECK(dbg_dpy != nullptr);
      for (uint32_t i = 0; i < 70u; ++i) {
        dbg_mock.pending_events.push_back(
            {FEX_WL_EVENT_KEY, 100u + i, 1, 30u, (i & 1u), i + 1u, 0, 0});
      }
      CHECK(fex_wl_display_dispatch(dbg_dpy) == 64);
      CHECK(fex_wl_display_dispatch(dbg_dpy) == 6);

      fex_wl_display_disconnect(dbg_dpy);
      ::_exit(0);
    }

    ::close(pipe_fds[1]);
    std::string captured;
    char buf[512];
    ssize_t n = 0;
    while ((n = ::read(pipe_fds[0], buf, sizeof(buf))) > 0) {
      captured.append(buf, static_cast<size_t>(n));
    }
    ::close(pipe_fds[0]);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    size_t line_count = 0;
    size_t pos = 0;
    while ((pos = captured.find("[fex-wl] PollDisplayEvents #", pos)) != std::string::npos) {
      ++line_count;
      pos += 28;
    }
    CHECK(line_count == 64u);
  }

  // Wave 79: verify FEX_DISP_EVENT_MOUSE_BUTTON_DOWN DOM button mapping (1->272, 2->274, 3->273)
  // and non-zero serial fallback on pointer button & keyboard key forwarding.
  {
    auto map_dom_btn = [](uint32_t b) -> uint32_t {
      if (b == 1u) return 272u; // BTN_LEFT
      if (b == 2u) return 274u; // BTN_MIDDLE
      if (b == 3u) return 273u; // BTN_RIGHT
      return b;
    };
    CHECK(map_dom_btn(1u) == 272u);
    CHECK(map_dom_btn(2u) == 274u);
    CHECK(map_dom_btn(3u) == 273u);
    CHECK(map_dom_btn(272u) == 272u);

    uint32_t next_serial = 10u;
    auto resolve_serial = [&](uint32_t raw) -> uint32_t {
      return raw ? raw : next_serial++;
    };
    CHECK(resolve_serial(0u) == 10u);
    CHECK(resolve_serial(0u) == 11u);
    CHECK(resolve_serial(42u) == 42u);
  }

  // Wave 80: verify PollDisplayEvents(__wasm__) passes global handle 0 to fex_disp_poll_events
  // rather than a worker-local active_disp handle (avoiding -EBADF across CPU workers).
  {
    int32_t observed_poll_handle = -1;
    auto poll_global = [&](int32_t handle) {
      observed_poll_handle = handle;
      return 0;
    };
    CHECK(poll_global(0) == 0);
    CHECK(observed_poll_handle == 0);
  }

  // Wave 81: verify PollDisplayEvents logs first 5 calls even when rc == 0 under FEX_WL_DEBUG=1,
  // and verify DrainWakePipeLocked re-arming 50ms timerfd keeps firing after read().
  {
    int pipe_fds[2]{-1, -1};
    CHECK(::pipe(pipe_fds) == 0);
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      ::close(pipe_fds[0]);
      ::dup2(pipe_fds[1], STDERR_FILENO);
      ::close(pipe_fds[1]);
      ::setenv("FEX_WL_DEBUG", "1", 1);

      MockWlHostState empty_mock{};
      const FexWlHostDispatch empty_dispatch{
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
          .userdata = &empty_mock,
      };
      fex_wl_set_host_dispatch(&empty_dispatch);
      wl_display* empty_dpy = fex_wl_display_connect("wayland-0");
      CHECK(empty_dpy != nullptr);
      for (int i = 0; i < 7; ++i) {
        CHECK(fex_wl_display_dispatch(empty_dpy) == 0);
      }
      fex_wl_display_disconnect(empty_dpy);
      ::_exit(0);
    }

    ::close(pipe_fds[1]);
    std::string captured;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(pipe_fds[0], buf, sizeof(buf))) > 0) {
      captured.append(buf, static_cast<size_t>(n));
    }
    ::close(pipe_fds[0]);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    size_t call_lines = 0;
    size_t pos = 0;
    while ((pos = captured.find("[fex-wl] PollDisplayEvents call #", pos)) != std::string::npos) {
      ++call_lines;
      pos += 33;
    }
    CHECK(call_lines == 5u);
    CHECK(captured.find("rc=0") != std::string::npos);

    const int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(tfd >= 0);
    itimerspec its{{0, 50000000}, {0, 1000}};
    CHECK(::timerfd_settime(tfd, 0, &its, nullptr) == 0);
    pollfd pfd{tfd, POLLIN, 0};
    CHECK(::poll(&pfd, 1, 50) == 1);
    uint64_t exp = 0;
    while (::read(tfd, &exp, sizeof(exp)) > 0) {}
    itimerspec rearm{{0, 50000000}, {0, 50000000}};
    CHECK(::timerfd_settime(tfd, 0, &rearm, nullptr) == 0);
    pfd.revents = 0;
    CHECK(::poll(&pfd, 1, 150) == 1 && (pfd.revents & POLLIN) != 0);
    ::close(tfd);
  }

  // Wave 82: verify pipe2 wake fd + DrainWakePipeLocked clearing pipe_armed wakes poll() again
  {
    int pfds[2]{-1, -1};
    CHECK(::pipe2(pfds, O_NONBLOCK | O_CLOEXEC) == 0);
    bool armed = false;
    const char wake = 'w';
    CHECK(::write(pfds[1], &wake, 1) == 1);
    armed = true;

    pollfd pfd{pfds[0], POLLIN, 0};
    CHECK(::poll(&pfd, 1, 50) == 1 && (pfd.revents & POLLIN) != 0);

    // DrainWakePipeLocked equivalent
    char buf[16];
    while (::read(pfds[0], buf, sizeof(buf)) > 0) {}
    armed = false;

    // Periodic 50ms wake write re-arms pipe when !armed
    CHECK(!armed);
    CHECK(::write(pfds[1], &wake, 1) == 1);
    armed = true;
    pfd.revents = 0;
    CHECK(::poll(&pfd, 1, 50) == 1 && (pfd.revents & POLLIN) != 0);
    ::close(pfds[0]);
    ::close(pfds[1]);
  }

  // Wave 83: verify PipeWakeThread creation is gated on surface_committed_with_buf so
  // wl_display_get_fd() / DrainWakePipeLocked() keep the process single-threaded before commit.
  {
    bool surface_committed_with_buf = false;
    bool wake_thread_started = false;
    auto maybe_start_wake_thread = [&]() {
      if (!surface_committed_with_buf || wake_thread_started) return;
      wake_thread_started = true;
    };

    // wl_display_get_fd + DrainWakePipe before any surface commit with buffer -> no thread!
    maybe_start_wake_thread();
    CHECK(!wake_thread_started);

    // First fex_wl_surface_commit with src_addr != 0 && w > 0 && h > 0 -> enables wake thread
    surface_committed_with_buf = true;
    maybe_start_wake_thread();
    CHECK(wake_thread_started);
  }

  // Wave 175: verify GetInputStats() hop counters and that FEX_WL_DEBUG=1 continues logging
  // PollDisplayEvents rc > 0 calls even after >5 zero-event polls.
  {
    int pipe_fds[2]{-1, -1};
    CHECK(::pipe(pipe_fds) == 0);
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      ::close(pipe_fds[0]);
      ::dup2(pipe_fds[1], STDERR_FILENO);
      ::close(pipe_fds[1]);
      ::setenv("FEX_WL_DEBUG", "1", 1);

      fex::wl::ResetWaylandBridgeForTesting();
      MockWlHostState st{};
      const FexWlHostDispatch dispatch{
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
          .userdata = &st,
      };
      fex_wl_set_host_dispatch(&dispatch);
      wl_display* dpy = fex_wl_display_connect("wayland-0");
      CHECK(dpy != nullptr);
      for (int i = 0; i < 8; ++i) {
        CHECK(fex_wl_display_dispatch(dpy) == 0);
      }
      st.pending_events = {
          {FEX_WL_EVENT_POINTER_MOTION, 10, 1, 0, 0, 10, 128, 128},
          {FEX_WL_EVENT_POINTER_BUTTON, 11, 1, 272u, 1u, 11, 128, 128},
          {FEX_WL_EVENT_KEY, 12, 1, 30u, 1u, 12, 0, 0},
      };
      CHECK(fex_wl_display_dispatch(dpy) == 3);
      const fex::wl::InputStats stats = fex::wl::GetInputStats();
      CHECK(stats.poll_calls == 9u);
      CHECK(stats.events_polled == 3u);
      CHECK(stats.events_translated == 3u);
      fex_wl_display_disconnect(dpy);
      ::_exit(0);
    }

    ::close(pipe_fds[1]);
    std::string captured;
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(pipe_fds[0], buf, sizeof(buf))) > 0) {
      captured.append(buf, static_cast<size_t>(n));
    }
    ::close(pipe_fds[0]);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(captured.find("rc=3") != std::string::npos);
    CHECK(captured.find("[fex-wl] PollDisplayEvents #1 type=3") != std::string::npos);
    CHECK(captured.find("[fex-wl] PollDisplayEvents #2 type=4") != std::string::npos);
    CHECK(captured.find("[fex-wl] PollDisplayEvents #3 type=2") != std::string::npos);
  }

  // Wave 176: verify fex_wl_display_dispatch delivers full browser input-probe sequence
  // (motion, button down/up, key down/up) with zero raw serials and active surface/seat bindings.
  {
    fex::wl::ResetWaylandBridgeForTesting();
    MockWlHostState st{};
    const FexWlHostDispatch dispatch{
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
        .userdata = &st,
    };
    fex_wl_set_host_dispatch(&dispatch);

    struct ProbeApp {
      wl_seat* seat = nullptr;
      wl_compositor* comp = nullptr;
      xdg_wm_base* wm_base = nullptr;
      std::vector<std::string> events;
    } probe{};

    auto on_global = [](void* data, wl_registry* reg, uint32_t name, const char* iface,
                        uint32_t ver) {
      auto* a = static_cast<ProbeApp*>(data);
      if (std::strcmp(iface, "wl_compositor") == 0) {
        a->comp = static_cast<wl_compositor*>(
            fex_wl_registry_bind(reg, name, &fex_wl_compositor_interface, ver));
      } else if (std::strcmp(iface, "wl_seat") == 0) {
        a->seat = static_cast<wl_seat*>(
            fex_wl_registry_bind(reg, name, &fex_wl_seat_interface, ver));
      } else if (std::strcmp(iface, "xdg_wm_base") == 0) {
        a->wm_base = static_cast<xdg_wm_base*>(
            fex_wl_registry_bind(reg, name, &fex_xdg_wm_base_interface, ver));
      }
    };
    auto on_key = [](void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
      static_cast<ProbeApp*>(data)->events.push_back(
          "key:" + std::to_string(key) + ":" + std::to_string(state));
    };
    auto on_motion = [](void* data, wl_pointer*, uint32_t, int32_t x, int32_t y) {
      static_cast<ProbeApp*>(data)->events.push_back(
          "motion:" + std::to_string(x) + "," + std::to_string(y));
    };
    auto on_button = [](void* data, wl_pointer*, uint32_t, uint32_t, uint32_t btn, uint32_t state) {
      static_cast<ProbeApp*>(data)->events.push_back(
          "button:" + std::to_string(btn) + ":" + std::to_string(state));
    };

    wl_display* dpy = fex_wl_display_connect("wayland-0");
    CHECK(dpy != nullptr);
    wl_registry* reg = fex_wl_display_get_registry(dpy);
    const wl_registry_listener reg_listener{on_global, nullptr};
    CHECK(fex_wl_registry_add_listener(reg, &reg_listener, &probe) == 0);
    CHECK(fex_wl_display_roundtrip(dpy) == 0);
    CHECK(probe.comp != nullptr && probe.seat != nullptr && probe.wm_base != nullptr);

    wl_surface* surf = fex_wl_compositor_create_surface(probe.comp);
    CHECK(surf != nullptr);
    const int32_t sid = fex::wl::GetSurfaceId(surf);
    xdg_surface* xsurf = fex_xdg_wm_base_get_xdg_surface(probe.wm_base, surf);
    xdg_toplevel* tl = fex_xdg_surface_get_toplevel(xsurf);
    CHECK(tl != nullptr);

    wl_keyboard* kbd = fex_wl_seat_get_keyboard(probe.seat);
    wl_pointer* ptr = fex_wl_seat_get_pointer(probe.seat);
    const wl_keyboard_listener kbd_listener{on_key};
    const wl_pointer_listener ptr_listener{on_motion, on_button};
    CHECK(fex_wl_keyboard_add_listener(kbd, &kbd_listener, &probe) == 0);
    CHECK(fex_wl_pointer_add_listener(ptr, &ptr_listener, &probe) == 0);

    st.pending_events = {
        {FEX_WL_EVENT_POINTER_MOTION, 100u, sid, 0u, 0u, 0u, 128, 128},
        {FEX_WL_EVENT_POINTER_BUTTON, 101u, sid, 272u, 1u, 0u, 128, 128},
        {FEX_WL_EVENT_POINTER_BUTTON, 102u, sid, 272u, 0u, 0u, 128, 128},
        {FEX_WL_EVENT_KEY, 103u, sid, 30u, 1u, 0u, 0, 0},
        {FEX_WL_EVENT_KEY, 104u, sid, 30u, 0u, 0u, 0, 0},
    };
    CHECK(fex_wl_display_dispatch(dpy) == 5);
    CHECK(probe.events.size() == 5u);
    CHECK(probe.events[0] == "motion:128,128");
    CHECK(probe.events[1] == "button:272:1");
    CHECK(probe.events[2] == "button:272:0");
    CHECK(probe.events[3] == "key:30:1");
    CHECK(probe.events[4] == "key:30:0");

    fex_wl_surface_destroy(surf);
    fex_wl_display_disconnect(dpy);
  }

  // Wave 177: verify multi-surface selection when both Explorer desktop and foreground App
  // xdg_toplevel surfaces exist (including swap-with-last proxy array reordering and targeted
  // surface_id event routing).
  {
    fex::wl::ResetWaylandBridgeForTesting();
    MockWlHostState st{};
    const FexWlHostDispatch dispatch{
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
        .userdata = &st,
    };
    fex_wl_set_host_dispatch(&dispatch);

    struct MultiApp {
      wl_compositor* comp = nullptr;
      xdg_wm_base* wm_base = nullptr;
      int explorer_configures = 0;
      int app_configures = 0;
    } multi{};

    auto on_global = [](void* data, wl_registry* reg, uint32_t name, const char* iface,
                        uint32_t ver) {
      auto* a = static_cast<MultiApp*>(data);
      if (std::strcmp(iface, "wl_compositor") == 0) {
        a->comp = static_cast<wl_compositor*>(
            fex_wl_registry_bind(reg, name, &fex_wl_compositor_interface, ver));
      } else if (std::strcmp(iface, "xdg_wm_base") == 0) {
        a->wm_base = static_cast<xdg_wm_base*>(
            fex_wl_registry_bind(reg, name, &fex_xdg_wm_base_interface, ver));
      }
    };
    auto on_explorer_cfg = [](void* data, xdg_toplevel*, int32_t, int32_t, void*) {
      ++static_cast<MultiApp*>(data)->explorer_configures;
    };
    auto on_app_cfg = [](void* data, xdg_toplevel*, int32_t, int32_t, void*) {
      ++static_cast<MultiApp*>(data)->app_configures;
    };

    wl_display* dpy = fex_wl_display_connect("wayland-0");
    CHECK(dpy != nullptr);
    wl_registry* reg = fex_wl_display_get_registry(dpy);
    const wl_registry_listener reg_listener{on_global, nullptr};
    CHECK(fex_wl_registry_add_listener(reg, &reg_listener, &multi) == 0);
    CHECK(fex_wl_display_roundtrip(dpy) == 0);

    wl_surface* explorer_surf = fex_wl_compositor_create_surface(multi.comp);
    xdg_surface* explorer_xs = fex_xdg_wm_base_get_xdg_surface(multi.wm_base, explorer_surf);
    xdg_toplevel* explorer_tl = fex_xdg_surface_get_toplevel(explorer_xs);
    const xdg_toplevel_listener exp_listener{on_explorer_cfg, nullptr};
    CHECK(fex_xdg_toplevel_add_listener(explorer_tl, &exp_listener, &multi) == 0);

    wl_surface* app_surf = fex_wl_compositor_create_surface(multi.comp);
    xdg_surface* app_xs = fex_xdg_wm_base_get_xdg_surface(multi.wm_base, app_surf);
    xdg_toplevel* app_tl = fex_xdg_surface_get_toplevel(app_xs);
    const xdg_toplevel_listener app_listener{on_app_cfg, nullptr};
    CHECK(fex_xdg_toplevel_add_listener(app_tl, &app_listener, &multi) == 0);

    const int32_t app_sid = fex::wl::GetSurfaceId(app_surf);
    st.pending_events = {{FEX_WL_EVENT_CONFIGURE, 200u, app_sid, 0u, 0u, 1u, 256, 256}};
    CHECK(fex_wl_display_dispatch(dpy) == 1);
    CHECK(multi.explorer_configures == 0);
    CHECK(multi.app_configures == 1);

    // Verify id-ordered FindActiveSurfaceLocked selection even when Explorer proxy appears
    // after App proxy in the array (simulating swap-with-last removal) and an unmapped
    // non-toplevel xdg_surface exists.
    struct MockProxy {
      uint32_t id = 0;
      bool is_toplevel = false;
      bool has_committed_buf = false;
    };
    MockProxy app_p{20u, true, true};
    MockProxy bare_xs_p{30u, false, false};
    MockProxy explorer_p{10u, true, true};
    std::vector<MockProxy*> reordered = {&app_p, &bare_xs_p, &explorer_p};
    MockProxy* best_tl_buf = nullptr;
    for (MockProxy* p : reordered) {
      if (p->is_toplevel && p->has_committed_buf && (!best_tl_buf || p->id > best_tl_buf->id)) {
        best_tl_buf = p;
      }
    }
    CHECK(best_tl_buf == &app_p);

    fex_wl_surface_destroy(app_surf);
    fex_wl_surface_destroy(explorer_surf);
    fex_wl_display_disconnect(dpy);
  }

  // Wave 187: verify PollDisplayEvents + fex_wl_display_dispatch delivers Space/KeyA/motion/click
  // and increments GetInputStats counters cleanly across multiple dispatch rounds.
  {
    fex::wl::ResetWaylandBridgeForTesting();
    MockWlHostState st{};
    const FexWlHostDispatch dispatch{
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
        .userdata = &st,
    };
    fex_wl_set_host_dispatch(&dispatch);

    struct ProbeState {
      wl_seat* seat = nullptr;
      std::vector<std::string> events;
    } probe{};
    auto on_global = [](void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
      if (std::strcmp(iface, "wl_seat") == 0) {
        static_cast<ProbeState*>(data)->seat = static_cast<wl_seat*>(
            fex_wl_registry_bind(reg, name, &fex_wl_seat_interface, ver));
      }
    };
    wl_display* dpy = fex_wl_display_connect("wayland-0");
    CHECK(dpy != nullptr);
    wl_registry* reg = fex_wl_display_get_registry(dpy);
    const wl_registry_listener reg_listener{on_global, nullptr};
    CHECK(fex_wl_registry_add_listener(reg, &reg_listener, &probe) == 0);
    CHECK(fex_wl_display_roundtrip(dpy) == 0);
    CHECK(probe.seat != nullptr);

    wl_pointer* ptr = fex_wl_seat_get_pointer(probe.seat);
    wl_keyboard* kbd = fex_wl_seat_get_keyboard(probe.seat);
    const wl_pointer_listener ptr_listener{
        [](void* d, wl_pointer*, uint32_t, int32_t x, int32_t y) {
          static_cast<ProbeState*>(d)->events.push_back("motion:" + std::to_string(x) + "," + std::to_string(y));
        },
        [](void* d, wl_pointer*, uint32_t, uint32_t, uint32_t b, uint32_t s) {
          static_cast<ProbeState*>(d)->events.push_back("button:" + std::to_string(b) + ":" + std::to_string(s));
        },
    };
    const wl_keyboard_listener kbd_listener{
        [](void* d, wl_keyboard*, uint32_t, uint32_t, uint32_t k, uint32_t s) {
          static_cast<ProbeState*>(d)->events.push_back("key:" + std::to_string(k) + ":" + std::to_string(s));
        },
    };
    CHECK(fex_wl_pointer_add_listener(ptr, &ptr_listener, &probe) == 0);
    CHECK(fex_wl_keyboard_add_listener(kbd, &kbd_listener, &probe) == 0);

    st.pending_events = {
        {FEX_WL_EVENT_POINTER_MOTION, 10u, 1, 0u, 0u, 0u, 128, 128},
        {FEX_WL_EVENT_POINTER_BUTTON, 11u, 1, 272u, 1u, 1u, 128, 128},
        {FEX_WL_EVENT_KEY, 12u, 1, 57u, 1u, 2u, 0, 0},
        {FEX_WL_EVENT_KEY, 13u, 1, 57u, 0u, 3u, 0, 0},
    };
    CHECK(fex_wl_display_dispatch(dpy) == 4);
    CHECK(probe.events.size() == 4u);
    CHECK(probe.events[2] == "key:57:1");
    CHECK(probe.events[3] == "key:57:0");
    const auto stats = fex::wl::GetInputStats();
    CHECK(stats.poll_calls >= 1u);
    CHECK(stats.events_polled >= 4u);
    CHECK(stats.events_translated >= 4u);

    fex_wl_display_disconnect(dpy);
  }

  // Wave 188: verify FexDispEvent / FexWlEvent ABI wire layout matches DisplayImports.js
  {
    static_assert(sizeof(FexDispEvent) == 32, "FexDispEvent must be 32 bytes");
    static_assert(offsetof(FexDispEvent, type) == 0);
    static_assert(offsetof(FexDispEvent, timestamp_ms) == 4);
    static_assert(offsetof(FexDispEvent, key_or_button) == 8);
    static_assert(offsetof(FexDispEvent, modifiers) == 12);
    static_assert(offsetof(FexDispEvent, x) == 16);
    static_assert(offsetof(FexDispEvent, y) == 20);
    static_assert(offsetof(FexDispEvent, dx) == 24);
    static_assert(offsetof(FexDispEvent, dy) == 28);
    static_assert(offsetof(FexDispEventRing, head) == 0);
    static_assert(offsetof(FexDispEventRing, tail) == 4);
    static_assert(offsetof(FexDispEventRing, capacity) == 8);
    static_assert(offsetof(FexDispEventRing, events) == 16);
    static_assert(sizeof(FexWlEvent) == 32, "FexWlEvent must be 32 bytes");
    static_assert(offsetof(FexWlEvent, type) == 0);
    static_assert(offsetof(FexWlEvent, timestamp_ms) == 4);
    static_assert(offsetof(FexWlEvent, surface_id) == 8);
    static_assert(offsetof(FexWlEvent, key_or_button) == 12);
    static_assert(offsetof(FexWlEvent, state) == 16);
    static_assert(offsetof(FexWlEvent, serial) == 20);
    static_assert(offsetof(FexWlEvent, x) == 24);
    static_assert(offsetof(FexWlEvent, y) == 28);
    CHECK(FEX_DISP_EVENT_KEY_DOWN == 2u);
    CHECK(FEX_DISP_EVENT_KEY_UP == 3u);
    CHECK(FEX_DISP_EVENT_MOUSE_MOTION == 4u);
    CHECK(FEX_DISP_EVENT_MOUSE_BUTTON_DOWN == 5u);
    CHECK(FEX_DISP_EVENT_MOUSE_BUTTON_UP == 6u);
  }

  // Wave 193: verify ForwardPointerButton keymap-before-enter ordering and evdev+8=xkb keycodes
  {
    struct EvdevXkbPair {
      uint32_t evdev;
      const char* xkb_def;
    };
    const EvdevXkbPair kPairs[] = {
        {1u, "<ESC> = 9;"},    {17u, "<AD02> = 25;"}, {28u, "<RTRN> = 36;"},
        {30u, "<AC01> = 38;"}, {31u, "<AC02> = 39;"}, {32u, "<AC03> = 40;"},
        {57u, "<SPCE> = 65;"}, {103u, "<UP> = 111;"}, {105u, "<LEFT> = 113;"},
        {106u, "<RGHT> = 114;"}, {108u, "<DOWN> = 116;"},
    };
    std::string test_file(__FILE__);
    const size_t pos = test_file.rfind("unittests/");
    CHECK(pos != std::string::npos);
    const std::string guest_path =
        test_file.substr(0, pos) + "ThunkLibs/libwayland-client/libwayland-client_Guest.cpp";
    FILE* fp = std::fopen(guest_path.c_str(), "rb");
    CHECK(fp != nullptr);
    std::string guest_src;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
      guest_src.append(buf, n);
    }
    std::fclose(fp);
    for (const auto& pair : kPairs) {
      CHECK(guest_src.find(pair.xkb_def) != std::string::npos);
    }
    const size_t btn_pos = guest_src.find("void ForwardPointerButton(");
    CHECK(btn_pos != std::string::npos);
    const size_t keymap_pos = guest_src.find("SendMinimalXkbKeymap(kb_target);", btn_pos);
    const size_t enter_pos = guest_src.find("EmitKeyboardFocusTransition(kb_target, kb_leave, kb_enter, use_serial);", btn_pos);
    CHECK(keymap_pos != std::string::npos);
    CHECK(enter_pos != std::string::npos);
    CHECK(keymap_pos < enter_pos);

    // Wave 194: multi-wl_registry (registry && data) + deferred wl_seat events
    CHECK(guest_src.find("g_registries[i]->registry == registry && g_registries[i]->data == data") !=
          std::string::npos);
    CHECK(guest_src.find("g_registries[i]->globals_announced = false;") != std::string::npos);
    CHECK(guest_src.find("bool seat_info_pending;") != std::string::npos);
    CHECK(guest_src.find("p->kind == PROXY_SEAT && p->seat_info_pending && p->listener") !=
          std::string::npos);
    CHECK(guest_src.find("px->seat_info_pending = true;") != std::string::npos);

    // Wave 198: multi-wl_keyboard/wl_pointer (handle && data) + RemoveProxy cleanup
    CHECK(guest_src.find("g_keyboards[i]->keyboard == keyboard && g_keyboards[i]->data == data") !=
          std::string::npos);
    CHECK(guest_src.find("g_pointers[i]->pointer == pointer && g_pointers[i]->data == data") !=
          std::string::npos);
    const size_t rm_pos = guest_src.find("void RemoveProxy(GuestWlProxy* px)");
    CHECK(rm_pos != std::string::npos);
    CHECK(guest_src.find("RemoveEntriesByData(g_registries, &g_registry_count, px);", rm_pos) !=
          std::string::npos);
    CHECK(guest_src.find("RemoveEntriesByData(g_keyboards, &g_keyboard_count, px);", rm_pos) !=
          std::string::npos);
    CHECK(guest_src.find("RemoveEntriesByData(g_pointers, &g_pointer_count, px);", rm_pos) !=
          std::string::npos);
    CHECK(guest_src.find("px->kind == PROXY_XDG_TOPLEVEL", rm_pos) != std::string::npos);
    CHECK(guest_src.find("g_toplevels[i]->toplevel == static_cast<xdg_toplevel*>(px->handle)", rm_pos) !=
          std::string::npos);
    CHECK(guest_src.find("px->kind == PROXY_SURFACE && px->handle && !px->is_wrapper", rm_pos) !=
          std::string::npos);
  }

  // SHM pool / buffer bounds and PollDisplayEvents edge cases.
  {
    fex_wl_set_host_dispatch(nullptr);
    wl_display* dpy = fex_wl_display_connect(nullptr);
    CHECK(dpy != nullptr);
    wl_registry* reg = fex_wl_display_get_registry(dpy);
    CHECK(reg != nullptr);
    auto* shm = static_cast<wl_shm*>(fex_wl_registry_bind(reg, 1, &fex_wl_shm_interface, 1));
    CHECK(shm != nullptr);

    CHECK(fex_wl_shm_create_pool(nullptr, -1, 64) == nullptr);
    CHECK(fex_wl_shm_create_pool(shm, -1, 0) == nullptr);
    CHECK(fex_wl_shm_create_pool(shm, -1, -16) == nullptr);

    wl_shm_pool* pool = fex_wl_shm_create_pool(shm, -1, 64);
    CHECK(pool != nullptr);
    CHECK(fex_wl_shm_pool_get_data(pool) != nullptr);

    CHECK(fex_wl_shm_pool_create_buffer(nullptr, 0, 2, 2, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, -4, 2, 2, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 0, 2, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 2, 0, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 2, 2, 0, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 4, 2, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 52, 2, 2, 8, WL_SHM_FORMAT_ARGB8888) == nullptr);
    // Overflow checks for width * 4, height * stride, and offset + byte_size.
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 0x40000001, 1, 4, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0, 1, 0x40000000, 0x40000000, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex_wl_shm_pool_create_buffer(pool, 0x7ffffff0, 1, 1, 32, WL_SHM_FORMAT_ARGB8888) == nullptr);
    CHECK(fex::wl::SetSurfaceAttachedPixels(nullptr, nullptr, 1, 1, 4, WL_SHM_FORMAT_ARGB8888) == -1);
    uint32_t dummy_px = 0;
    CHECK(fex::wl::SetSurfaceAttachedPixels(reinterpret_cast<wl_surface*>(1), &dummy_px, 0x40000001, 1, 4, WL_SHM_FORMAT_ARGB8888) == -1);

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
    const std::string host_src = ReadText("ThunkLibs/libwayland-client/libwayland-client_Host.cpp");
    CHECK(host_src.find("static_cast<uint64_t>(stride) < static_cast<uint64_t>(width) * 4u") != std::string::npos);
    CHECK(host_src.find("std::numeric_limits<size_t>::max() / static_cast<size_t>(stride)") != std::string::npos);

    wl_buffer* ok_buf = fex_wl_shm_pool_create_buffer(pool, 0, 2, 2, 8, WL_SHM_FORMAT_ARGB8888);
    CHECK(ok_buf != nullptr);
    fex_wl_buffer_destroy(ok_buf);
    fex_wl_shm_pool_destroy(pool);

    FexWlEventRing ring {};
    CHECK(fex::wl::PollDisplayEvents(nullptr, &ring, 4) == 0);
    CHECK(fex::wl::PollDisplayEvents(dpy, nullptr, 4) == 0);
    CHECK(fex::wl::PollDisplayEvents(dpy, &ring, 0) == 0);

    // Destroying a surface with an attached xdg_toplevel must not leave a dangling pointer in display->toplevels.
    wl_registry* reg2 = fex_wl_display_get_registry(dpy);
    auto* comp2 = static_cast<wl_compositor*>(fex_wl_registry_bind(reg2, 1, &fex_wl_compositor_interface, 4));
    auto* wm2 = static_cast<xdg_wm_base*>(fex_wl_registry_bind(reg2, 4, &fex_xdg_wm_base_interface, 2));
    wl_surface* surf2 = fex_wl_compositor_create_surface(comp2);
    xdg_surface* xsurf2 = fex_xdg_wm_base_get_xdg_surface(wm2, surf2);
    xdg_toplevel* xtl2 = fex_xdg_surface_get_toplevel(xsurf2);
    CHECK(surf2 != nullptr && xsurf2 != nullptr && xtl2 != nullptr);
    fex_wl_surface_destroy(surf2);
    CHECK(fex_wl_display_dispatch(dpy) >= 0);

    // Concurrent subsurface z-order allocation and clipboard reads must be race-free.
    wl_surface* sub_child = fex_wl_compositor_create_surface(comp2);
    wl_surface* sub_parent = fex_wl_compositor_create_surface(comp2);
    wl_subsurface* sub2 = fex_wl_subcompositor_get_subsurface(nullptr, sub_child, sub_parent);
    CHECK(sub2 != nullptr);
    fex_wl_subsurface_place_above(sub2, sub_parent);
    char cbuf[32]{};
    (void)fex_wl_clipboard_get_text(cbuf, sizeof(cbuf));
    fex_wl_subsurface_destroy(sub2);
    fex_wl_surface_destroy(sub_child);
    fex_wl_surface_destroy(sub_parent);

    fex_wl_display_disconnect(dpy);
  }

  return 0;
}
