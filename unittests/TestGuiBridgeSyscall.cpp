// SPDX-License-Identifier: MIT
#include "wafex/DisplayBridgeABI.h"
#include "wafex/GpuBridgeABI.h"
#include "wafex/GuestDisplayGpuBridge.h"
#include "wafex/GuestGuiBridgeABI.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <linux/input.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct MockState {
  int32_t last_width = 0;
  int32_t last_height = 0;
  int presents = 0;
  int submits = 0;
  uint32_t last_write_offset = 0;
  uint64_t last_shm = 0;
};

int32_t MockDispCreate(uint32_t w, uint32_t h, uint32_t, uint64_t shm, uint32_t, void* ud) {
  auto* s = static_cast<MockState*>(ud);
  s->last_width = static_cast<int32_t>(w);
  s->last_height = static_cast<int32_t>(h);
  s->last_shm = shm;
  return 1;
}

int32_t MockDispDestroy(int32_t handle, void*) {
  return handle == 1 ? 0 : -9;
}

int32_t MockDispPresent(int32_t handle, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void* ud) {
  if (handle != 1) return -9;
  static_cast<MockState*>(ud)->presents++;
  return 0;
}

int32_t MockDispPoll(int32_t, uint64_t ring_ptr, uint32_t max_events, void*) {
  if (max_events == 0) return 0;
  auto* ring = reinterpret_cast<FexDispEventRing*>(static_cast<uintptr_t>(ring_ptr));
  ring->head = 0;
  ring->tail = 1;
  ring->events[0].type = FEX_DISP_EVENT_KEY_DOWN;
  ring->events[0].key_or_button = 65;
  return 1;
}

int32_t MockGpuCreate(int32_t, uint64_t, uint32_t, uint64_t, uint32_t, void*) {
  return 2;
}

int32_t MockGpuDestroy(int32_t ctx, void*) {
  return ctx == 2 ? 0 : -9;
}

int32_t MockGpuSubmit(int32_t ctx, uint32_t write_offset, uint32_t, void* ud) {
  if (ctx != 2) return -9;
  auto* s = static_cast<MockState*>(ud);
  s->submits++;
  s->last_write_offset = write_offset;
  return 0;
}

} // namespace

int main() {
  MockState Mock {};
  FEX::HLE::GuiBridgeHostDispatch Dispatch {
    .disp_surface_create = MockDispCreate,
    .disp_surface_destroy = MockDispDestroy,
    .disp_surface_present = MockDispPresent,
    .disp_poll_events = MockDispPoll,
    .gpu_context_create = MockGpuCreate,
    .gpu_context_destroy = MockGpuDestroy,
    .gpu_submit = MockGpuSubmit,
    .userdata = &Mock,
  };
  FEX::HLE::SetGuiBridgeHostDispatch(&Dispatch);

  FEXCore::Core::CpuStateFrame Frame {};

  // Non-GUI syscall is ignored
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = 1; // SYS_write
  assert(!FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));

  // Display surface create -> present -> poll -> destroy
  std::vector<uint32_t> FB(64 * 64, 0xFF112233u);
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ABGR8888;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(FB.data());
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 64 * 4;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 1);
  assert(Mock.last_width == 64 && Mock.last_height == 64);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_PRESENT;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_R9] = FEX_DISP_PRESENT_VSYNC;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);
  assert(Mock.presents == 1);

  FexDispEventRing Ring {};
  Ring.capacity = FEX_DISP_EVENT_RING_CAPACITY;
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 8;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 1);
  assert(Ring.events[0].type == FEX_DISP_EVENT_KEY_DOWN);
  assert(Ring.events[0].key_or_button == 65);

  // GPU context create -> submit -> destroy
  uint8_t CmdRing[256] {};
  uint8_t Staging[256] {};
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(Staging);
  Frame.State.gregs[FEXCore::X86State::REG_R8] = sizeof(Staging);
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 48;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_GPU_SUBMIT_PRESENT;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);
  assert(Mock.submits == 1 && Mock.last_write_offset == 48);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

  // Fast-fail validation: 32-bit width*4 overflow, null shm/ring, zero cmd ring bytes.
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 0x40000001u; // Width*4 wraps in 32-bit!
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ABGR8888;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(FB.data());
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 64;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22)); // -EINVAL

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 64;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0; // null shm
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 64 * 4;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-14)); // -EFAULT

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 0; // null ring
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 8;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-14)); // -EFAULT

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0; // zero CmdRingBytes
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22)); // -EINVAL

  // Undersized CmdRingBytes (< sizeof(FexGpuCmdRingHeader)) and 64-bit-wrapped sizes fail with -EINVAL
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(FexGpuCmdRingHeader) - 4;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22)); // -EINVAL

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = (1ULL << 32) | sizeof(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22)); // -EINVAL

  // UINTPTR_MAX wraparound on shm, poll ring, cmd_ring, and staging pointers fails with -EFAULT
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 4;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = 4;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ABGR8888;
  Frame.State.gregs[FEXCore::X86State::REG_R10] = UINTPTR_MAX - 8;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 16;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-14)); // -EFAULT

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = UINTPTR_MAX - 8;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 8;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-14)); // -EFAULT

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = UINTPTR_MAX - 8;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-14)); // -EFAULT

  // Out-of-bounds GPU_SUBMIT write_offset fails with -EINVAL
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(CmdRing);
  Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
  Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
  Frame.State.gregs[FEXCore::X86State::REG_RSI] = sizeof(CmdRing) + 4;
  Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22)); // -EINVAL

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
  Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
  assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
  assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

  FEX::HLE::SetGuiBridgeHostDispatch(nullptr);

  // Verify GuestBlockIoctl.cpp FD < 0, IsValidGuestRange, and errno fallback guards.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    auto ReadSrc = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string Src = ReadSrc("Source/Interface/HLE/GuestBlockIoctl.cpp");
    assert(Src.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(Src.find("IsValidGuestRange") != std::string::npos);
    assert(Src.find("Error == 0 ? EIO : Error") != std::string::npos);

    const std::string ThunksSrc = ReadSrc("Source/Interface/HLE/WasmThunks.cpp");
    assert(ThunksSrc.find("if (!std::has_single_bit(Alignment))") != std::string::npos);
    assert(ThunksSrc.find("OriginalRSP < RedZone || static_cast<uint64_t>(Size) > OriginalRSP - RedZone") != std::string::npos);
    assert(ThunksSrc.find("GuestPacket > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(Size)") != std::string::npos);

    const std::string ThunkArgsSrc = ReadSrc("Source/Interface/HLE/ThunkArguments.cpp");
    assert(ThunkArgsSrc.find("Size64 > std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);
    assert(ThunkArgsSrc.find("Offset64 > std::numeric_limits<uint64_t>::max() - GuestBase") != std::string::npos);

    const std::string RuntimeImportsSrc = ReadSrc("Source/Interface/HLE/RuntimeImports.cpp");
    assert(RuntimeImportsSrc.find("Config.FunctionImports.reserve(Config.FunctionImports.size() + 30);") != std::string::npos);

    const std::string TelemetrySrc = ReadSrc("Source/Interface/HLE/GuestTelemetry.cpp");
    assert(TelemetrySrc.find("if (Frame == nullptr)") != std::string::npos);
    assert(TelemetrySrc.find("Index >= static_cast<std::uint32_t>(FEXCore::Telemetry::TYPE_LAST)") != std::string::npos);
  }

  // Verify Linux /dev/fb0 + evdev fallback backend via temp backing files.
  {
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_fbdev_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto FbPath = TempDir / "fb0";
    const auto EvPath = TempDir / "event0";
    {
      std::ofstream FbOut(FbPath, std::ios::binary | std::ios::trunc);
      std::vector<uint8_t> Zeros(64, 0);
      FbOut.write(reinterpret_cast<const char*>(Zeros.data()), static_cast<std::streamsize>(Zeros.size()));
    }
    {
      std::ofstream EvOut(EvPath, std::ios::binary | std::ios::trunc);
      struct input_event Evs[4] {};
      Evs[0].type = EV_KEY;
      Evs[0].code = KEY_A;
      Evs[0].value = 1;
      Evs[1].type = EV_KEY;
      Evs[1].code = BTN_LEFT;
      Evs[1].value = 1;
      Evs[2].type = EV_REL;
      Evs[2].code = REL_X;
      Evs[2].value = 12;
      Evs[3].type = EV_REL;
      Evs[3].code = REL_WHEEL;
      Evs[3].value = 1;
      EvOut.write(reinterpret_cast<const char*>(Evs), sizeof(Evs));
    }

    ::setenv("WAFEX_DISPLAY_BACKEND", "fbdev", 1);
    ::setenv("WAFEX_FBDEV_PATH", FbPath.c_str(), 1);
    ::setenv("WAFEX_EVDEV_PATH", EvPath.c_str(), 1);

    uint32_t Shm[16] {};
    for (uint32_t& Px : Shm) {
      Px = 0xFF112233u;
    }

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ARGB8888;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(Shm);
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 16;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    const int64_t Handle = static_cast<int64_t>(Frame.State.gregs[FEXCore::X86State::REG_RAX]);
    assert(Handle >= 0x10000);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_PRESENT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Handle);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_R9] = FEX_DISP_PRESENT_FULL;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    {
      std::ifstream FbIn(FbPath, std::ios::binary);
      uint32_t ReadBack[16] {};
      FbIn.read(reinterpret_cast<char*>(ReadBack), sizeof(ReadBack));
      assert(FbIn.gcount() == sizeof(ReadBack));
      assert(ReadBack[0] == 0xFF112233u);
      assert(ReadBack[15] == 0xFF112233u);
    }

    FexDispEventRing Ring {};
    fex_disp_event_ring_init(&Ring, FEX_DISP_EVENT_RING_CAPACITY);
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Handle);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 8;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 4);
    assert(Ring.events[0].type == FEX_DISP_EVENT_KEY_DOWN && Ring.events[0].key_or_button == KEY_A);
    assert(Ring.events[1].type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN && Ring.events[1].key_or_button == 1);
    assert(Ring.events[2].type == FEX_DISP_EVENT_MOUSE_MOTION && Ring.events[2].x == 12 && Ring.events[2].dx == 12);
    assert(Ring.events[3].type == FEX_DISP_EVENT_MOUSE_WHEEL && Ring.events[3].dy == 1);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Handle);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_DISPLAY_BACKEND");
    ::unsetenv("WAFEX_FBDEV_PATH");
    ::unsetenv("WAFEX_EVDEV_PATH");
    std::filesystem::remove_all(TempDir);
  }

  // Verify Linux /dev/dri/renderD128 command-ring fallback backend via temp backing file.
  {
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_drm_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto DrmPath = TempDir / "renderD128";
    {
      std::ofstream Out(DrmPath, std::ios::binary | std::ios::trunc);
      assert(Out.is_open());
    }

    ::setenv("WAFEX_GPU_BACKEND", "drm", 1);
    ::setenv("WAFEX_DRM_RENDER_PATH", DrmPath.c_str(), 1);

    alignas(16) uint8_t RingBuf[sizeof(FexGpuCmdRingHeader) + 64] {};
    auto* Hdr = reinterpret_cast<FexGpuCmdRingHeader*>(RingBuf);
    Hdr->data_bytes = 64;
    const uint32_t CmdWords[2] = {0x11223344u, 0xAABBCCDDu};
    std::memcpy(RingBuf + sizeof(FexGpuCmdRingHeader), CmdWords, sizeof(CmdWords));
    Hdr->write_offset = sizeof(CmdWords);

    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(RingBuf);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(RingBuf);
    Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    const int64_t Ctx = static_cast<int64_t>(Frame.State.gregs[FEXCore::X86State::REG_RAX]);
    assert(Ctx >= 0x10000);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Ctx);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = sizeof(CmdWords);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);
    assert(Hdr->read_offset == sizeof(CmdWords));
    assert(Hdr->submit_seq == 1);

    struct PacketHdr {
      uint32_t Magic, Version;
      int32_t CtxId;
      uint32_t Flags, PayloadBytes, Seq;
    } Pkt {};
    uint32_t ReadCmd[2] {};
    {
      std::ifstream DrmIn(DrmPath, std::ios::binary);
      DrmIn.read(reinterpret_cast<char*>(&Pkt), sizeof(Pkt));
      DrmIn.read(reinterpret_cast<char*>(ReadCmd), sizeof(ReadCmd));
      assert(Pkt.Magic == 0x57464750u && Pkt.Version == 1 && Pkt.PayloadBytes == sizeof(CmdWords) && Pkt.Seq == 1);
      assert(ReadCmd[0] == CmdWords[0] && ReadCmd[1] == CmdWords[1]);
    }

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Ctx);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_GPU_BACKEND");
    ::unsetenv("WAFEX_DRM_RENDER_PATH");
    std::filesystem::remove_all(TempDir);
  }

  // Linux fbdev + multi-evdev (colon-separated WAFEX_EVDEV_PATH) end-to-end test
  {
    const auto TempDir = std::filesystem::temp_directory_path() / "wafex_fbdev_multi_evdev_test";
    std::filesystem::create_directories(TempDir);
    const auto FbPath = TempDir / "fb0.bin";
    const auto KbdPath = TempDir / "event0.bin";
    const auto PtrPath = TempDir / "event1.bin";

    {
      std::ofstream FbOut(FbPath, std::ios::binary | std::ios::trunc);
      std::vector<uint8_t> Zeros(4 * 4 * 4, 0);
      FbOut.write(reinterpret_cast<const char*>(Zeros.data()), static_cast<std::streamsize>(Zeros.size()));
    }
    {
      struct input_event KbdEv {};
      KbdEv.type = EV_KEY;
      KbdEv.code = KEY_A;
      KbdEv.value = 1;
      std::ofstream KbdOut(KbdPath, std::ios::binary | std::ios::trunc);
      KbdOut.write(reinterpret_cast<const char*>(&KbdEv), sizeof(KbdEv));
    }
    {
      struct input_event PtrEvs[3] {};
      PtrEvs[0].type = EV_ABS;
      PtrEvs[0].code = ABS_X;
      PtrEvs[0].value = 123;
      PtrEvs[1].type = EV_KEY;
      PtrEvs[1].code = BTN_LEFT;
      PtrEvs[1].value = 1;
      PtrEvs[2].type = EV_REL;
      PtrEvs[2].code = REL_WHEEL;
      PtrEvs[2].value = -1;
      std::ofstream PtrOut(PtrPath, std::ios::binary | std::ios::trunc);
      PtrOut.write(reinterpret_cast<const char*>(PtrEvs), sizeof(PtrEvs));
    }

    const std::string EvList = KbdPath.string() + ":" + PtrPath.string();
    ::setenv("WAFEX_DISPLAY_BACKEND", "fbdev", 1);
    ::setenv("WAFEX_FBDEV_PATH", FbPath.c_str(), 1);
    ::setenv("WAFEX_EVDEV_PATH", EvList.c_str(), 1);

    std::vector<uint8_t> GuestFB(4 * 4 * 4, 0x5Au);
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ABGR8888;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(GuestFB.data());
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 16;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    const int64_t Surf = static_cast<int64_t>(Frame.State.gregs[FEXCore::X86State::REG_RAX]);
    assert(Surf >= 0x10000);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_PRESENT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_R9] = FEX_DISP_PRESENT_FULL;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    FexDispEventRing Ring {};
    Ring.capacity = FEX_DISP_EVENT_RING_CAPACITY;
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 16;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 4);
    assert(Ring.events[0].type == FEX_DISP_EVENT_KEY_DOWN && Ring.events[0].key_or_button == KEY_A);
    assert(Ring.events[1].type == FEX_DISP_EVENT_MOUSE_MOTION && Ring.events[1].x == 123);
    assert(Ring.events[2].type == FEX_DISP_EVENT_MOUSE_BUTTON_DOWN && Ring.events[2].key_or_button == 1);
    assert(Ring.events[3].type == FEX_DISP_EVENT_MOUSE_WHEEL && Ring.events[3].dy == -1);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_DISPLAY_BACKEND");
    ::unsetenv("WAFEX_FBDEV_PATH");
    ::unsetenv("WAFEX_EVDEV_PATH");
    std::filesystem::remove_all(TempDir);
  }

  return 0;
}
