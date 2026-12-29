// SPDX-License-Identifier: MIT
#include "wafex/DisplayBridgeABI.h"
#include "wafex/GpuBridgeABI.h"
#include "Tools/LinuxEmulation/GuestDisplayGpuBridge.h"
#include "wafex/GuestGuiBridgeABI.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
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

int32_t MockDispPresentInt32Min(int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void*) {
  return std::numeric_limits<int32_t>::min();
}

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::exit(1);
  }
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
    const std::string Src = ReadSrc("Source/Tools/LinuxEmulation/GuestBlockIoctl.cpp");
    assert(Src.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(Src.find("IsValidGuestRange") != std::string::npos);
    assert(Src.find("Error == 0 ? EIO : Error") != std::string::npos);

    const std::string ThunksSrc = ReadSrc("Source/Tools/LinuxEmulation/WasmThunks.cpp");
    assert(ThunksSrc.find("if (!std::has_single_bit(Alignment))") != std::string::npos);
    assert(ThunksSrc.find("OriginalRSP < RedZone || static_cast<uint64_t>(Size) > OriginalRSP - RedZone") != std::string::npos);
    assert(ThunksSrc.find("GuestPacket > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(Size)") != std::string::npos);

    const std::string ThunkArgsSrc = ReadSrc("Source/Tools/LinuxEmulation/ThunkArguments.cpp");
    assert(ThunkArgsSrc.find("Size64 > std::numeric_limits<uint64_t>::max() - Address") != std::string::npos);
    assert(ThunkArgsSrc.find("Offset64 > std::numeric_limits<uint64_t>::max() - GuestBase") != std::string::npos);

    const std::string RuntimeImportsSrc = ReadSrc("Source/Interface/Core/Runtime/RuntimeImports.cpp");
    assert(RuntimeImportsSrc.find("Config.FunctionImports.reserve(Config.FunctionImports.size() + 30);") != std::string::npos);

    const std::string TelemetrySrc = ReadSrc("Source/Tools/LinuxEmulation/GuestTelemetry.cpp");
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

  // Verify evdev EV_SYN motion coalescing, modifier tracking, and bounded MaxEvents pagination.
  {
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_evdev_coalesce_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto FbPath = TempDir / "fb0.bin";
    const auto EvPath = TempDir / "event0.bin";

    {
      std::ofstream FbOut(FbPath, std::ios::binary | std::ios::trunc);
      std::vector<uint8_t> Zeros(64, 0);
      FbOut.write(reinterpret_cast<const char*>(Zeros.data()), static_cast<std::streamsize>(Zeros.size()));
    }
    {
      struct input_event Evs[13] {};
      Evs[0].type = EV_ABS; Evs[0].code = ABS_X; Evs[0].value = 100;
      Evs[1].type = EV_ABS; Evs[1].code = ABS_Y; Evs[1].value = 200;
      Evs[2].type = EV_SYN; Evs[2].code = SYN_REPORT; Evs[2].value = 0;
      Evs[3].type = EV_REL; Evs[3].code = REL_X; Evs[3].value = 5;
      Evs[4].type = EV_REL; Evs[4].code = REL_Y; Evs[4].value = -3;
      Evs[5].type = EV_SYN; Evs[5].code = SYN_REPORT; Evs[5].value = 0;
      Evs[6].type = EV_KEY; Evs[6].code = KEY_LEFTSHIFT; Evs[6].value = 1;
      Evs[7].type = EV_KEY; Evs[7].code = KEY_RIGHTSHIFT; Evs[7].value = 1;
      Evs[8].type = EV_KEY; Evs[8].code = KEY_A; Evs[8].value = 1;
      Evs[9].type = EV_KEY; Evs[9].code = KEY_LEFTSHIFT; Evs[9].value = 0;
      Evs[10].type = EV_KEY; Evs[10].code = KEY_B; Evs[10].value = 1;
      Evs[11].type = EV_KEY; Evs[11].code = KEY_RIGHTSHIFT; Evs[11].value = 0;
      Evs[12].type = EV_KEY; Evs[12].code = KEY_C; Evs[12].value = 1;
      std::ofstream EvOut(EvPath, std::ios::binary | std::ios::trunc);
      EvOut.write(reinterpret_cast<const char*>(Evs), sizeof(Evs));
    }

    ::setenv("WAFEX_DISPLAY_BACKEND", "fbdev", 1);
    ::setenv("WAFEX_FBDEV_PATH", FbPath.c_str(), 1);
    ::setenv("WAFEX_EVDEV_PATH", EvPath.c_str(), 1);

    std::vector<uint8_t> GuestFB(4 * 4 * 4, 0);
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

    // First poll with MaxEvents=2 must not drop events beyond the 2-event batch.
    FexDispEventRing Ring1 {};
    fex_disp_event_ring_init(&Ring1, FEX_DISP_EVENT_RING_CAPACITY);
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring1);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 2;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2);
    assert(Ring1.events[0].type == FEX_DISP_EVENT_MOUSE_MOTION &&
           Ring1.events[0].x == 100 && Ring1.events[0].y == 200 &&
           Ring1.events[0].dx == 100 && Ring1.events[0].dy == 200);
    assert(Ring1.events[1].type == FEX_DISP_EVENT_MOUSE_MOTION &&
           Ring1.events[1].x == 105 && Ring1.events[1].y == 197 &&
           Ring1.events[1].dx == 5 && Ring1.events[1].dy == -3);

    // Second poll drains remaining key events with Shift modifier tracking.
    FexDispEventRing Ring2 {};
    fex_disp_event_ring_init(&Ring2, FEX_DISP_EVENT_RING_CAPACITY);
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring2);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 16;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 7);
    assert(Ring2.events[2].type == FEX_DISP_EVENT_KEY_DOWN && Ring2.events[2].key_or_button == KEY_A);
    assert((Ring2.events[2].modifiers & FEX_DISP_MOD_SHIFT) != 0);
    assert(Ring2.events[4].type == FEX_DISP_EVENT_KEY_DOWN && Ring2.events[4].key_or_button == KEY_B);
    assert((Ring2.events[4].modifiers & FEX_DISP_MOD_SHIFT) != 0);
    assert(Ring2.events[6].type == FEX_DISP_EVENT_KEY_DOWN && Ring2.events[6].key_or_button == KEY_C);
    assert(Ring2.events[6].modifiers == 0);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_DISPLAY_BACKEND");
    ::unsetenv("WAFEX_FBDEV_PATH");
    ::unsetenv("WAFEX_EVDEV_PATH");
    std::filesystem::remove_all(TempDir);
  }

  // Verify MaxEvents=1 zero-drop PendingQueue regression test.
  {
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_evdev_max1_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto FbPath = TempDir / "fb0.bin";
    const auto EvPath = TempDir / "event0.bin";

    {
      std::ofstream FbOut(FbPath, std::ios::binary | std::ios::trunc);
      std::vector<uint8_t> Zeros(64, 0);
      FbOut.write(reinterpret_cast<const char*>(Zeros.data()), static_cast<std::streamsize>(Zeros.size()));
    }
    {
      struct input_event Evs[6] {};
      Evs[0].type = EV_ABS; Evs[0].code = ABS_X; Evs[0].value = 100;
      Evs[1].type = EV_KEY; Evs[1].code = KEY_A; Evs[1].value = 1;
      Evs[2].type = EV_ABS; Evs[2].code = ABS_X; Evs[2].value = 120;
      Evs[3].type = EV_ABS; Evs[3].code = ABS_Y; Evs[3].value = 240;
      Evs[4].type = EV_SYN; Evs[4].code = SYN_REPORT; Evs[4].value = 0;
      Evs[5].type = EV_KEY; Evs[5].code = KEY_B; Evs[5].value = 1;
      std::ofstream EvOut(EvPath, std::ios::binary | std::ios::trunc);
      EvOut.write(reinterpret_cast<const char*>(Evs), sizeof(Evs));
    }

    ::setenv("WAFEX_DISPLAY_BACKEND", "fbdev", 1);
    ::setenv("WAFEX_FBDEV_PATH", FbPath.c_str(), 1);
    ::setenv("WAFEX_EVDEV_PATH", EvPath.c_str(), 1);

    std::vector<uint8_t> GuestFB(4 * 4 * 4, 0);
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

    auto PollOne = [&](FexDispEvent& Out) -> int64_t {
      FexDispEventRing Ring {};
      fex_disp_event_ring_init(&Ring, FEX_DISP_EVENT_RING_CAPACITY);
      Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
      Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
      Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring);
      Frame.State.gregs[FEXCore::X86State::REG_RDX] = 1;
      assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
      const int64_t Rc = static_cast<int64_t>(Frame.State.gregs[FEXCore::X86State::REG_RAX]);
      if (Rc == 1) {
        Out = Ring.events[0];
      }
      return Rc;
    };

    FexDispEvent Ev {};
    assert(PollOne(Ev) == 1);
    assert(Ev.type == FEX_DISP_EVENT_MOUSE_MOTION && Ev.x == 100 && Ev.dx == 100);
    assert(PollOne(Ev) == 1);
    assert(Ev.type == FEX_DISP_EVENT_KEY_DOWN && Ev.key_or_button == KEY_A);
    assert(PollOne(Ev) == 1);
    assert(Ev.type == FEX_DISP_EVENT_MOUSE_MOTION && Ev.x == 120 && Ev.y == 240 && Ev.dx == 20 && Ev.dy == 240);
    assert(PollOne(Ev) == 1);
    assert(Ev.type == FEX_DISP_EVENT_KEY_DOWN && Ev.key_or_button == KEY_B);
    assert(PollOne(Ev) == 0);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Surf);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_DISPLAY_BACKEND");
    ::unsetenv("WAFEX_FBDEV_PATH");
    ::unsetenv("WAFEX_EVDEV_PATH");
    std::filesystem::remove_all(TempDir);
  }

  // Verify DRM command-ring wraparound submission (3-iovec WriteAllIov).
  {
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_drm_wrap_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto DrmPath = TempDir / "renderD128";
    {
      std::ofstream Out(DrmPath, std::ios::binary | std::ios::trunc);
      assert(Out.is_open());
    }

    ::setenv("WAFEX_GPU_BACKEND", "drm", 1);
    ::setenv("WAFEX_DRM_RENDER_PATH", DrmPath.c_str(), 1);

    alignas(16) uint8_t RingBuf[sizeof(FexGpuCmdRingHeader) + 32] {};
    auto* Hdr = reinterpret_cast<FexGpuCmdRingHeader*>(RingBuf);
    Hdr->data_bytes = 32;
    uint8_t* Data = RingBuf + sizeof(FexGpuCmdRingHeader);

    // Batch 1: 24 bytes [0..24)
    const uint32_t Batch1[6] = {1u, 2u, 3u, 4u, 5u, 6u};
    std::memcpy(Data, Batch1, sizeof(Batch1));
    Hdr->write_offset = 24;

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
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 24;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);
    assert(Hdr->read_offset == 24 && Hdr->submit_seq == 1);

    // Batch 2: 16 bytes wrapping [24..32) + [0..8)
    const uint32_t Batch2Tail[2] = {0xDEAD0001u, 0xDEAD0002u};
    const uint32_t Batch2Head[2] = {0xBEEF0003u, 0xBEEF0004u};
    std::memcpy(Data + 24, Batch2Tail, sizeof(Batch2Tail));
    std::memcpy(Data, Batch2Head, sizeof(Batch2Head));
    Hdr->write_offset = 8;

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Ctx);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 8;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);
    assert(Hdr->read_offset == 8 && Hdr->submit_seq == 2);

    struct PacketHdr {
      uint32_t Magic, Version;
      int32_t CtxId;
      uint32_t Flags, PayloadBytes, Seq;
    } Pkt1 {}, Pkt2 {};
    uint32_t Read1[6] {};
    uint32_t Read2[4] {};
    {
      std::ifstream DrmIn(DrmPath, std::ios::binary);
      DrmIn.read(reinterpret_cast<char*>(&Pkt1), sizeof(Pkt1));
      DrmIn.read(reinterpret_cast<char*>(Read1), sizeof(Read1));
      DrmIn.read(reinterpret_cast<char*>(&Pkt2), sizeof(Pkt2));
      DrmIn.read(reinterpret_cast<char*>(Read2), sizeof(Read2));
      assert(Pkt1.Magic == 0x57464750u && Pkt1.Seq == 1 && Pkt1.PayloadBytes == 24);
      assert(Pkt2.Magic == 0x57464750u && Pkt2.Seq == 2 && Pkt2.PayloadBytes == 16);
      assert(Read2[0] == 0xDEAD0001u && Read2[1] == 0xDEAD0002u);
      assert(Read2[2] == 0xBEEF0003u && Read2[3] == 0xBEEF0004u);
    }

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Ctx);
    assert(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame));
    assert(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0);

    ::unsetenv("WAFEX_GPU_BACKEND");
    ::unsetenv("WAFEX_DRM_RENDER_PATH");
    std::filesystem::remove_all(TempDir);
  }

  // W458 regressions: GPU ring DataCap bound (no silent modulo wrap/drop),
  // 64-bit arg truncation guards, INT32_MIN sign preservation, and evdev
  // saturating cursor/delta tracking (no signed int32_t overflow UB).
  {
    MockState Mock2 {};
    FEX::HLE::GuiBridgeHostDispatch Dispatch2 {
      .disp_surface_create = MockDispCreate,
      .disp_surface_destroy = MockDispDestroy,
      .disp_surface_present = MockDispPresentInt32Min,
      .disp_poll_events = MockDispPoll,
      .gpu_context_create = MockGpuCreate,
      .gpu_context_destroy = MockGpuDestroy,
      .gpu_submit = MockGpuSubmit,
      .userdata = &Mock2,
    };
    FEX::HLE::SetGuiBridgeHostDispatch(&Dispatch2);
    FEXCore::Core::CpuStateFrame Frame {};

    // INT32_MIN return stays negative instead of flipping sign in NegErrno.
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_PRESENT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "present int32_min handled");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0xFFFFFFFF80000000ULL,
                "INT32_MIN sign preserved");

    // 64-bit high-bit truncation rejected on format, max_events, handle, and flags.
    std::vector<uint32_t> FB2(16, 0);
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = (1ULL << 32) | FEX_DISP_FORMAT_ABGR8888;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(FB2.data());
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 16;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "create bad format handled");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                "high bits in format rejected");

    FexDispEventRing Ring2 {};
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&Ring2);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = (1ULL << 32);
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "poll bad max_events handled");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                "high bits in max_events rejected");

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = (1ULL << 32) | 1ULL;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "destroy aliased handle handled");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                "high bits in handle rejected");

    // GPU ring WriteOffset must be strictly < DataCap (= CmdRingBytes - sizeof(FexGpuCmdRingHeader)).
    alignas(16) uint8_t RingBuf[sizeof(FexGpuCmdRingHeader) + 32] {};
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(RingBuf);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(RingBuf);
    Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2, "gpu ctx create");

    for (uint64_t BadOff : {uint64_t {32}, uint64_t {36}, uint64_t {sizeof(RingBuf)}}) {
      Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
      Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
      Frame.State.gregs[FEXCore::X86State::REG_RSI] = BadOff;
      Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
      RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "gpu submit bad off handled");
      RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                  "write_offset >= DataCap rejected");
    }

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 8;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = (1ULL << 32);
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "gpu submit bad flags handled");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                "high bits in submit flags rejected");

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0, "gpu ctx destroy");

    // Zero-data-capacity ring (Bytes == sizeof(FexGpuCmdRingHeader)) rejects WriteOffset=0.
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 1;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(RingBuf);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = sizeof(FexGpuCmdRingHeader);
    Frame.State.gregs[FEXCore::X86State::REG_R10] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 0;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2, "zero-data gpu ctx create");

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_SUBMIT;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 0;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 0;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == static_cast<uint64_t>(-22),
                "zero-data ring submit rejected");

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_GPU_CONTEXT_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 2;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0, "zero-data gpu ctx destroy");

    FEX::HLE::SetGuiBridgeHostDispatch(nullptr);

    // Extreme evdev REL/ABS motion values saturate without signed overflow UB.
    const auto TempDir = std::filesystem::temp_directory_path() /
                         ("wafex_evdev_sat_test_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(TempDir);
    const auto FbPath = TempDir / "fb0";
    const auto EvPath = TempDir / "event0";
    {
      std::ofstream FbOut(FbPath, std::ios::binary | std::ios::trunc);
      std::vector<uint8_t> Zeros(64, 0);
      FbOut.write(reinterpret_cast<const char*>(Zeros.data()), static_cast<std::streamsize>(Zeros.size()));
    }
    {
      struct input_event Evs[5] {};
      Evs[0].type = EV_REL; Evs[0].code = REL_X; Evs[0].value = std::numeric_limits<int32_t>::max();
      Evs[1].type = EV_REL; Evs[1].code = REL_X; Evs[1].value = 10;
      Evs[2].type = EV_SYN; Evs[2].code = SYN_REPORT; Evs[2].value = 0;
      Evs[3].type = EV_ABS; Evs[3].code = ABS_X; Evs[3].value = std::numeric_limits<int32_t>::min();
      Evs[4].type = EV_SYN; Evs[4].code = SYN_REPORT; Evs[4].value = 0;
      std::ofstream EvOut(EvPath, std::ios::binary | std::ios::trunc);
      EvOut.write(reinterpret_cast<const char*>(Evs), sizeof(Evs));
    }
    ::setenv("WAFEX_DISPLAY_BACKEND", "fbdev", 1);
    ::setenv("WAFEX_FBDEV_PATH", FbPath.c_str(), 1);
    ::setenv("WAFEX_EVDEV_PATH", EvPath.c_str(), 1);

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_CREATE;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = 4;
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = FEX_DISP_FORMAT_ARGB8888;
    Frame.State.gregs[FEXCore::X86State::REG_R10] = reinterpret_cast<uint64_t>(FB2.data());
    Frame.State.gregs[FEXCore::X86State::REG_R8] = 16;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "sat surf create");
    const int64_t Handle = static_cast<int64_t>(Frame.State.gregs[FEXCore::X86State::REG_RAX]);
    RequireTrue(Handle >= 0x10000, "sat surf handle");

    FexDispEventRing EvRing {};
    fex_disp_event_ring_init(&EvRing, FEX_DISP_EVENT_RING_CAPACITY);
    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_POLL_EVENTS;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Handle);
    Frame.State.gregs[FEXCore::X86State::REG_RSI] = reinterpret_cast<uint64_t>(&EvRing);
    Frame.State.gregs[FEXCore::X86State::REG_RDX] = 8;
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame), "sat poll");
    RequireTrue(Frame.State.gregs[FEXCore::X86State::REG_RAX] == 2, "sat poll count == 2");
    RequireTrue(EvRing.events[0].x == std::numeric_limits<int32_t>::max(), "REL_X saturated");
    RequireTrue(EvRing.events[1].x == std::numeric_limits<int32_t>::min(), "ABS_X saturated");

    Frame.State.gregs[FEXCore::X86State::REG_RAX] = FEX_SYS_DISP_SURFACE_DESTROY;
    Frame.State.gregs[FEXCore::X86State::REG_RDI] = static_cast<uint64_t>(Handle);
    RequireTrue(FEX::HLE::TryHandleGuiBridgeSyscall(&Frame) &&
                Frame.State.gregs[FEXCore::X86State::REG_RAX] == 0, "sat surf destroy");

    ::unsetenv("WAFEX_DISPLAY_BACKEND");
    ::unsetenv("WAFEX_FBDEV_PATH");
    ::unsetenv("WAFEX_EVDEV_PATH");
    std::filesystem::remove_all(TempDir);
    std::printf("GUI_BRIDGE_W458_REGRESSIONS_PASS\n");
  }

  return 0;
}
