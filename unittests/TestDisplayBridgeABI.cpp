// SPDX-License-Identifier: MIT
#include "FEXWasm/DisplayBridgeABI.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

static std::string g_abi_test_clip;

extern "C" int32_t fex_disp_clipboard_set(uint64_t utf8_ptr, uint32_t utf8_len) {
  const auto* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(utf8_ptr));
  g_abi_test_clip = (p && utf8_len > 0) ? std::string(p, utf8_len) : std::string();
  return static_cast<int32_t>(utf8_len);
}

extern "C" int32_t fex_disp_clipboard_get(uint64_t out_ptr, uint32_t out_cap) {
  auto* dst = reinterpret_cast<char*>(static_cast<uintptr_t>(out_ptr));
  if (!dst || out_cap == 0) return 0;
  const uint32_t n = static_cast<uint32_t>(
      g_abi_test_clip.size() < out_cap ? g_abi_test_clip.size() : out_cap);
  if (n > 0) std::memcpy(dst, g_abi_test_clip.data(), n);
  return static_cast<int32_t>(n);
}

int main() {
  static_assert(sizeof(FEXDispPresentRect) == 24);
  static_assert(sizeof(FexDispEvent) == 32);
  static_assert(sizeof(FexDispEventRing) == 16 + FEX_DISP_EVENT_RING_CAPACITY * 32);

  FexDispEventRing Ring {};
  fex_disp_event_ring_init(&Ring, 4);
  assert(Ring.capacity == 4);
  assert(fex_disp_event_ring_available(&Ring) == 0);

  FexDispEvent Out {};
  assert(fex_disp_event_ring_pop(&Ring, &Out) == 0);

  for (uint32_t i = 0; i < 4; ++i) {
    FexDispEvent Ev {};
    Ev.type = FEX_DISP_EVENT_KEY_DOWN;
    Ev.timestamp_ms = 1000u + i;
    Ev.key_or_button = static_cast<int32_t>(65 + i);
    Ev.modifiers = FEX_DISP_MOD_SHIFT;
    Ev.x = static_cast<int32_t>(i * 10);
    Ev.y = static_cast<int32_t>(i * 20);
    assert(fex_disp_event_ring_push(&Ring, &Ev) == 1);
  }
  assert(fex_disp_event_ring_available(&Ring) == 4);

  FexDispEvent OverflowEv {};
  OverflowEv.type = FEX_DISP_EVENT_KEY_UP;
  assert(fex_disp_event_ring_push(&Ring, &OverflowEv) == 0);

  assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
  assert(Out.type == FEX_DISP_EVENT_KEY_DOWN);
  assert(Out.key_or_button == 65);
  assert(Out.timestamp_ms == 1000u);

  assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
  assert(Out.key_or_button == 66);
  assert(fex_disp_event_ring_available(&Ring) == 2);

  for (uint32_t i = 4; i < 6; ++i) {
    FexDispEvent Ev {};
    Ev.type = FEX_DISP_EVENT_MOUSE_MOTION;
    Ev.x = static_cast<int32_t>(i);
    Ev.y = static_cast<int32_t>(i * 2);
    Ev.key_or_button = static_cast<int32_t>(i);
    assert(fex_disp_event_ring_push(&Ring, &Ev) == 1);
  }
  assert(fex_disp_event_ring_available(&Ring) == 4);

  for (uint32_t i = 2; i < 6; ++i) {
    assert(fex_disp_event_ring_pop(&Ring, &Out) == 1);
    assert(Out.key_or_button == static_cast<int32_t>(i < 4 ? 65 + i : i));
  }
  assert(fex_disp_event_ring_available(&Ring) == 0);
  assert(fex_disp_event_ring_pop(&Ring, &Out) == 0);

  // Oversized capacity must clamp to FEX_DISP_EVENT_RING_CAPACITY, and corrupted
  // ring->capacity (> FEX_DISP_EVENT_RING_CAPACITY or 0) must be rejected safely.
  {
    FexDispEventRing GuardRing {};
    fex_disp_event_ring_init(&GuardRing, FEX_DISP_EVENT_RING_CAPACITY + 17u);
    assert(GuardRing.capacity == FEX_DISP_EVENT_RING_CAPACITY);

    FexDispEvent Ev {};
    Ev.type = FEX_DISP_EVENT_KEY_DOWN;
    Ev.key_or_button = 77;
    GuardRing.capacity = FEX_DISP_EVENT_RING_CAPACITY + 1u;
    assert(fex_disp_event_ring_available(&GuardRing) == 0);
    assert(fex_disp_event_ring_push(&GuardRing, &Ev) == 0);
    assert(fex_disp_event_ring_pop(&GuardRing, &Out) == 0);

    GuardRing.capacity = 0u;
    assert(fex_disp_event_ring_available(&GuardRing) == 0);
    assert(fex_disp_event_ring_push(&GuardRing, &Ev) == 0);
    assert(fex_disp_event_ring_pop(&GuardRing, &Out) == 0);

    // uint32_t wraparound across 0xFFFFFFFF -> 0 with power-of-two capacity.
    fex_disp_event_ring_init(&GuardRing, 4u);
    GuardRing.head = 0xFFFFFFFEu;
    GuardRing.tail = 0xFFFFFFFEu;
    for (uint32_t i = 0; i < 4; ++i) {
      Ev.key_or_button = static_cast<int32_t>(100 + i);
      assert(fex_disp_event_ring_push(&GuardRing, &Ev) == 1);
    }
    assert(GuardRing.tail == 2u);
    assert(fex_disp_event_ring_available(&GuardRing) == 4u);
    for (uint32_t i = 0; i < 4; ++i) {
      assert(fex_disp_event_ring_pop(&GuardRing, &Out) == 1);
      assert(Out.key_or_button == static_cast<int32_t>(100 + i));
    }
    assert(GuardRing.head == 2u);
    assert(fex_disp_event_ring_available(&GuardRing) == 0u);
  }

  const char* sample = "clip-abi-utf8";
  assert(fex_disp_clipboard_set(
             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sample)),
             static_cast<uint32_t>(std::strlen(sample))) == 13);
  char got[32]{};
  assert(fex_disp_clipboard_get(
             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(got)),
             sizeof(got)) == 13);
  assert(std::strcmp(got, sample) == 0);

  // Verify libEGL runtime and host thunk guards.
  {
    const std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string RuntimeSrc = ReadFileStr(Root + "ThunkLibs/libEGL/EGLBridgeRuntime.cpp");
    assert(RuntimeSrc.find("if (!d || !d->initialized || (configs && config_size < 0))") != std::string::npos);
    assert(RuntimeSrc.find("if (!d || !d->initialized || !surf || !cur)") != std::string::npos);
    assert(RuntimeSrc.find("if (api != EGL_OPENGL_ES_API && api != kEglOpenGLApi)") != std::string::npos);

    const std::string HostSrc = ReadFileStr(Root + "ThunkLibs/libEGL/libEGL_Host.cpp");
    assert(HostSrc.find("if (c && s < 0)") != std::string::npos);
    assert(HostSrc.find("std::numeric_limits<size_t>::max() / sizeof(EGLConfig)") != std::string::npos);
    assert(HostSrc.find("throw ") == std::string::npos);

    const std::string GuestSrc = ReadFileStr(Root + "ThunkLibs/libEGL/libEGL_Guest.cpp");
    assert(GuestSrc.find("if (!procname)") != std::string::npos);
  }

  return 0;
}
