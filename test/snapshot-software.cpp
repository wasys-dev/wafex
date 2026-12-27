// SPDX-License-Identifier: MIT
// Isolated fixture for the normal SoftwareMM provider in a wasm64 SDK build.
#include "Runtime/GuestAddressSpace.h"
#include "Runtime/SnapshotFrame.h"
#include <FEXCore/Core/CoreState.h>

using Space = FEXCore::CPU::WasmGuestAddressSpace;
alignas(4096) static uint8_t backing[3 * 4096];
alignas(64) static uint8_t storage[SnapshotExtendedSize];
void BindSoftwareProbeThread(FEXCore::Core::InternalThreadState* thread) {
  reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage)->Thread = thread;
}

extern "C" __attribute__((export_name("PrepareScalarProbe"))) uintptr_t PrepareScalarProbe() {
  static Space space;
  constexpr uint64_t va = 0x123450000ULL;
  constexpr auto rw = Space::Read | Space::Write;
  // Publishing the initial map enables permission checks. MapBacking alone
  // updates the existing mode and would leave this fresh space in flat mode.
  if (space.ReplaceMappings({}) || !space.PermissionsEnabledFast() ||
      space.MapBacking(va, reinterpret_cast<uintptr_t>(backing), 4096, rw) ||
      space.MapBacking(va + 4096, reinterpret_cast<uintptr_t>(backing + 8192), 4096, rw)) return 0;
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  f->WasmAddressSpace = &space;
  f->State.gregs[3] = va + 4093;
  f->State.gregs[0] = 0x765432109abcdef0ULL;
  f->CooperativeDispatchBudget = 1;
  return reinterpret_cast<uintptr_t>(storage);
}

extern "C" __attribute__((export_name("CheckScalarProbe"))) int CheckScalarProbe() {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  return !f->SynchronousFaultData.FaultToTopAndGeneratedException &&
         f->State.gregs[1] == 0x765432109abcdef0ULL &&
         backing[4093] == 0xf0 && backing[4095] == 0xbc && backing[4096] == 0 &&
         backing[8192] == 0x9a && backing[8196] == 0x76;
}

extern "C" __attribute__((export_name("PrepareAtomicProbe"))) void PrepareAtomicProbe() {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  f->State.gregs[0] = 0x1000000ULL;
  f->CooperativeDispatchBudget = 1;
}

extern "C" __attribute__((export_name("CheckAtomicProbe"))) int CheckAtomicProbe() {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  return !f->SynchronousFaultData.FaultToTopAndGeneratedException &&
         f->State.gregs[0] == 0x765432109abcdef0ULL && f->State.gregs[1] == 0x765432109bbcdef0ULL &&
         backing[4093] == 0xf0 && backing[4095] == 0xbc && backing[4096] == 0 &&
         backing[8192] == 0x9b && backing[8196] == 0x76;
}

extern "C" __attribute__((export_name("PrepareVectorProbe"))) void PrepareVectorProbe() {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  f->State.xmm.sse.data[15][0] = 0x3b2a19084d5e6f78ULL;
  f->State.xmm.sse.data[15][1] = 0x89876543a10fedcbULL;
  f->CooperativeDispatchBudget = 1;
}

extern "C" __attribute__((export_name("CheckVectorProbe"))) int CheckVectorProbe() {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  constexpr uint64_t Expected[2] = {0x765432109abcdef0ULL, 0x130eca86421fdb96ULL};
  if (f->SynchronousFaultData.FaultToTopAndGeneratedException || backing[4092] || backing[4096] || backing[8205])
    return 0;
  for (unsigned i = 0; i < 16; ++i) {
    const auto Byte = static_cast<uint8_t>(Expected[i / 8] >> (8 * (i % 8)));
    if (backing[i < 3 ? 4093 + i : 8192 + i - 3] != Byte) return 0;
  }
  for (unsigned i = 0; i < 2; ++i) {
    if (f->State.xmm.sse.data[15][i] != Expected[i] || f->State.xmm.sse.data[1][i] != Expected[i]) return 0;
  }
  return 1;
}

// Fail the same ADD first on the read and then on the store. Both faults
// are writes from the x86 program's perspective.
extern "C" __attribute__((export_name("PrepareRmwProbe"))) int PrepareRmwProbe(int phase) {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  constexpr uint32_t protections[] = {0, Space::Read, Space::Read | Space::Write};
  if (phase < 0 || phase > 2 || f->WasmAddressSpace->Protect(0x123451000ULL, 4096, protections[phase])) return 0;
  if (!phase) {
    f->State.gregs[3] -= 8;
    f->State.gregs[0] = 0x1000011;
    f->State.pf_raw = 0x46;
    f->State.af_raw = 0x10;
    const uint32_t nzcv = 0x50000000;
    __builtin_memcpy(storage + SnapshotFlags + 24, &nzcv, sizeof(nzcv));
  }
  f->SynchronousFaultData = {};
  f->WasmMemoryFaultAddress = 0;
  f->CooperativeDispatchBudget = 1;
  return 1;
}

extern "C" __attribute__((export_name("CheckRmwProbe"))) int CheckRmwProbe(int phase) {
  auto* f = reinterpret_cast<FEXCore::Core::CpuStateFrame*>(storage);
  if (f->State.gregs[0] != 0x1000011 || f->State.gregs[3] != 0x123450ff5ULL) return 0;
  uint32_t word = backing[4093] | (backing[4094] << 8) | (backing[4095] << 16) | (uint32_t{backing[8192]} << 24);
  if (phase == 2) return !f->SynchronousFaultData.FaultToTopAndGeneratedException && word == 0x9bbcdf01;
  uint32_t nzcv;
  __builtin_memcpy(&nzcv, storage + SnapshotFlags + 24, sizeof(nzcv));
  return f->SynchronousFaultData.FaultToTopAndGeneratedException && f->SynchronousFaultData.err_code == (phase ? 7 : 6) &&
         f->WasmMemoryFaultAddress == 0x123451000ULL && f->State.rip == 0x404000 && word == 0x9abcdef0 &&
         f->State.pf_raw == 0x46 && f->State.af_raw == 0x10 && nzcv == 0x50000000;
}
