// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSystemInfo.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Utils/TypeDefines.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/sysinfo.h>
#include <sys/times.h>

namespace {
struct GuestSysinfo64 {
  std::int64_t Uptime;
  std::uint64_t Loads[3];
  std::uint64_t TotalRAM;
  std::uint64_t FreeRAM;
  std::uint64_t SharedRAM;
  std::uint64_t BufferRAM;
  std::uint64_t TotalSwap;
  std::uint64_t FreeSwap;
  std::uint16_t Processes;
  std::uint16_t Pad;
  std::uint32_t AlignmentPadding;
  std::uint64_t TotalHigh;
  std::uint64_t FreeHigh;
  std::uint32_t MemoryUnit;
  std::uint32_t Reserved;
};

struct GuestSysinfo32 {
  std::int32_t Uptime;
  std::uint32_t Loads[3];
  std::uint32_t TotalRAM;
  std::uint32_t FreeRAM;
  std::uint32_t SharedRAM;
  std::uint32_t BufferRAM;
  std::uint32_t TotalSwap;
  std::uint32_t FreeSwap;
  std::uint16_t Processes;
  std::uint16_t Pad;
  std::uint32_t TotalHigh;
  std::uint32_t FreeHigh;
  std::uint32_t MemoryUnit;
  std::uint8_t Reserved[8];
};

struct GuestTms64 {
  std::int64_t UserTime;
  std::int64_t SystemTime;
  std::int64_t ChildUserTime;
  std::int64_t ChildSystemTime;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 system information requires 64-bit pointers");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 sysinfo/tms words must be 64 bits");
static_assert(sizeof(clock_t) == sizeof(std::int64_t), "x86-64 clock_t must be 64 bits");

static_assert(sizeof(GuestSysinfo64) == 112);
static_assert(offsetof(GuestSysinfo64, Uptime) == 0);
static_assert(offsetof(GuestSysinfo64, Loads) == 8);
static_assert(offsetof(GuestSysinfo64, TotalRAM) == 32);
static_assert(offsetof(GuestSysinfo64, FreeRAM) == 40);
static_assert(offsetof(GuestSysinfo64, SharedRAM) == 48);
static_assert(offsetof(GuestSysinfo64, BufferRAM) == 56);
static_assert(offsetof(GuestSysinfo64, TotalSwap) == 64);
static_assert(offsetof(GuestSysinfo64, FreeSwap) == 72);
static_assert(offsetof(GuestSysinfo64, Processes) == 80);
static_assert(offsetof(GuestSysinfo64, Pad) == 82);
static_assert(offsetof(GuestSysinfo64, AlignmentPadding) == 84);
static_assert(offsetof(GuestSysinfo64, TotalHigh) == 88);
static_assert(offsetof(GuestSysinfo64, FreeHigh) == 96);
static_assert(offsetof(GuestSysinfo64, MemoryUnit) == 104);
static_assert(offsetof(GuestSysinfo64, Reserved) == 108);

static_assert(sizeof(GuestSysinfo32) == 64);
static_assert(FEXCore::Utils::FEX_PAGE_SIZE == 4096, "x32 sysinfo uses the x86 guest page size");
static_assert(offsetof(GuestSysinfo32, Uptime) == 0);
static_assert(offsetof(GuestSysinfo32, Loads) == 4);
static_assert(offsetof(GuestSysinfo32, TotalRAM) == 16);
static_assert(offsetof(GuestSysinfo32, FreeRAM) == 20);
static_assert(offsetof(GuestSysinfo32, SharedRAM) == 24);
static_assert(offsetof(GuestSysinfo32, BufferRAM) == 28);
static_assert(offsetof(GuestSysinfo32, TotalSwap) == 32);
static_assert(offsetof(GuestSysinfo32, FreeSwap) == 36);
static_assert(offsetof(GuestSysinfo32, Processes) == 40);
static_assert(offsetof(GuestSysinfo32, Pad) == 42);
static_assert(offsetof(GuestSysinfo32, TotalHigh) == 44);
static_assert(offsetof(GuestSysinfo32, FreeHigh) == 48);
static_assert(offsetof(GuestSysinfo32, MemoryUnit) == 52);
static_assert(offsetof(GuestSysinfo32, Reserved) == 56);

static_assert(offsetof(struct sysinfo, uptime) == 0);
static_assert(sizeof(((struct sysinfo*)nullptr)->uptime) == 8);
static_assert(offsetof(struct sysinfo, loads) == 8);
static_assert(sizeof(((struct sysinfo*)nullptr)->loads) == 24);
static_assert(offsetof(struct sysinfo, totalram) == 32);
static_assert(sizeof(((struct sysinfo*)nullptr)->totalram) == 8);
static_assert(offsetof(struct sysinfo, freeram) == 40);
static_assert(sizeof(((struct sysinfo*)nullptr)->freeram) == 8);
static_assert(offsetof(struct sysinfo, sharedram) == 48);
static_assert(sizeof(((struct sysinfo*)nullptr)->sharedram) == 8);
static_assert(offsetof(struct sysinfo, bufferram) == 56);
static_assert(sizeof(((struct sysinfo*)nullptr)->bufferram) == 8);
static_assert(offsetof(struct sysinfo, totalswap) == 64);
static_assert(sizeof(((struct sysinfo*)nullptr)->totalswap) == 8);
static_assert(offsetof(struct sysinfo, freeswap) == 72);
static_assert(sizeof(((struct sysinfo*)nullptr)->freeswap) == 8);
static_assert(offsetof(struct sysinfo, procs) == 80);
static_assert(sizeof(((struct sysinfo*)nullptr)->procs) == 2);
static_assert(offsetof(struct sysinfo, pad) == 82);
static_assert(sizeof(((struct sysinfo*)nullptr)->pad) == 2);
static_assert(offsetof(struct sysinfo, totalhigh) == 88);
static_assert(sizeof(((struct sysinfo*)nullptr)->totalhigh) == 8);
static_assert(offsetof(struct sysinfo, freehigh) == 96);
static_assert(sizeof(((struct sysinfo*)nullptr)->freehigh) == 8);
static_assert(offsetof(struct sysinfo, mem_unit) == 104);
static_assert(sizeof(((struct sysinfo*)nullptr)->mem_unit) == 4);
static_assert(sizeof(struct sysinfo) >= sizeof(GuestSysinfo64));

static_assert(sizeof(GuestTms64) == 32);
static_assert(offsetof(GuestTms64, UserTime) == 0);
static_assert(offsetof(GuestTms64, SystemTime) == 8);
static_assert(offsetof(GuestTms64, ChildUserTime) == 16);
static_assert(offsetof(GuestTms64, ChildSystemTime) == 24);
static_assert(sizeof(struct tms) == 32);
static_assert(offsetof(struct tms, tms_utime) == 0);
static_assert(sizeof(((struct tms*)nullptr)->tms_utime) == 8);
static_assert(offsetof(struct tms, tms_stime) == 8);
static_assert(sizeof(((struct tms*)nullptr)->tms_stime) == 8);
static_assert(offsetof(struct tms, tms_cutime) == 16);
static_assert(sizeof(((struct tms*)nullptr)->tms_cutime) == 8);
static_assert(offsetof(struct tms, tms_cstime) == 24);
static_assert(sizeof(((struct tms*)nullptr)->tms_cstime) == 8);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

GuestSysinfo64 FromHost(const struct sysinfo& Host) noexcept {
  GuestSysinfo64 Guest {};
  Guest.Uptime = static_cast<std::int64_t>(Host.uptime);
  for (std::size_t Index = 0; Index < 3; ++Index) {
    Guest.Loads[Index] = static_cast<std::uint64_t>(Host.loads[Index]);
  }
  Guest.TotalRAM = static_cast<std::uint64_t>(Host.totalram);
  Guest.FreeRAM = static_cast<std::uint64_t>(Host.freeram);
  Guest.SharedRAM = static_cast<std::uint64_t>(Host.sharedram);
  Guest.BufferRAM = static_cast<std::uint64_t>(Host.bufferram);
  Guest.TotalSwap = static_cast<std::uint64_t>(Host.totalswap);
  Guest.FreeSwap = static_cast<std::uint64_t>(Host.freeswap);
  Guest.Processes = Host.procs;
  Guest.Pad = 0;
  Guest.AlignmentPadding = 0;
  Guest.TotalHigh = static_cast<std::uint64_t>(Host.totalhigh);
  Guest.FreeHigh = static_cast<std::uint64_t>(Host.freehigh);
  Guest.MemoryUnit = Host.mem_unit;
  Guest.Reserved = 0;
  return Guest;
}

GuestSysinfo32 FromHost32(const struct sysinfo& Host) noexcept {
  GuestSysinfo32 Guest {};
  Guest.Uptime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.uptime));
  for (std::size_t Index = 0; Index < 3; ++Index) {
    Guest.Loads[Index] = static_cast<std::uint32_t>(Host.loads[Index]);
  }

  unsigned ShiftAmount = 0;
  std::uint32_t MemoryUnit = Host.mem_unit;
  if ((static_cast<std::uint64_t>(Host.totalram) >> 32) != 0 ||
      (static_cast<std::uint64_t>(Host.totalswap) >> 32) != 0) {
    while (MemoryUnit < FEXCore::Utils::FEX_PAGE_SIZE) {
      MemoryUnit <<= 1;
      ++ShiftAmount;
    }
  }

  Guest.TotalRAM = static_cast<std::uint32_t>(Host.totalram >> ShiftAmount);
  Guest.FreeRAM = static_cast<std::uint32_t>(Host.freeram >> ShiftAmount);
  Guest.SharedRAM = static_cast<std::uint32_t>(Host.sharedram >> ShiftAmount);
  Guest.BufferRAM = static_cast<std::uint32_t>(Host.bufferram >> ShiftAmount);
  Guest.TotalSwap = static_cast<std::uint32_t>(Host.totalswap >> ShiftAmount);
  Guest.FreeSwap = static_cast<std::uint32_t>(Host.freeswap >> ShiftAmount);
  Guest.Processes = static_cast<std::uint16_t>(Host.procs);
  Guest.Pad = 0;
  Guest.TotalHigh = static_cast<std::uint32_t>(Host.totalhigh >> ShiftAmount);
  Guest.FreeHigh = static_cast<std::uint32_t>(Host.freehigh >> ShiftAmount);
  Guest.MemoryUnit = MemoryUnit;
  // The kernel compat_sysinfo ABI clears its complete output struct before
  // assigning fields, including both the explicit padding and reserved tail.
  return Guest;
}

GuestTms64 FromHost(const struct tms& Host) noexcept {
  return GuestTms64 {
    .UserTime = static_cast<std::int64_t>(Host.tms_utime),
    .SystemTime = static_cast<std::int64_t>(Host.tms_stime),
    .ChildUserTime = static_cast<std::int64_t>(Host.tms_cutime),
    .ChildSystemTime = static_cast<std::int64_t>(Host.tms_cstime),
  };
}

bool CopyToGuest(std::uint64_t Address, const void* Source, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() ||
      Size > std::numeric_limits<std::uintptr_t>::max() - Address) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), Source, Size) == 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSysinfo(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct sysinfo HostInfo {};
  errno = 0;
  if (::sysinfo(&HostInfo) != 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  const GuestSysinfo64 GuestInfo = FromHost(HostInfo);
  return CopyToGuest(GuestOutput, &GuestInfo, sizeof(GuestInfo)) ? 0 : ErrorResult(EFAULT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSysinfo32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestOutput) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct sysinfo HostInfo {};
  errno = 0;
  if (::sysinfo(&HostInfo) != 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  const GuestSysinfo32 GuestInfo = FromHost32(HostInfo);
  return CopyToGuest(GuestOutput, &GuestInfo, sizeof(GuestInfo)) ? 0 : ErrorResult(EFAULT);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimes(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTms) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct tms HostTms {};
  struct tms* HostTmsPointer = GuestTms == 0 ? nullptr : &HostTms;
  errno = 0;
  const clock_t Result = ::times(HostTmsPointer);
  if (Result == static_cast<clock_t>(-1) && errno != 0) {
    const int Error = errno;
    return ErrorResult(Error);
  }

  if (GuestTms != 0) {
    const GuestTms64 GuestValue = FromHost(HostTms);
    if (!CopyToGuest(GuestTms, &GuestValue, sizeof(GuestValue))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(static_cast<std::int64_t>(Result));
}
