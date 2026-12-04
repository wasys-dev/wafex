// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPath.h"
#include "FEXWasm/GuestStat.h"
#include "FEXWasm/UserMemory.h"
#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x64/Types.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

namespace FEX::HLE {
SyscallHandler* _SyscallHandler = nullptr;

int FEXWasmCopyGuestPath(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t /*GuestPath*/,
                         char* /*HostPath*/, std::size_t /*MaxLength*/) noexcept {
  // The AT_EMPTY_PATH fast path must not call FEXWasmCopyGuestPath.
  assert(false && "FEXWasmCopyGuestPath should not be called for AT_EMPTY_PATH empty path");
  return EFAULT;
}

int ReadOverflowID(const char* /*Path*/, std::uint16_t* OutID) noexcept {
  if (OutID) *OutID = 65534;
  return 0;
}

uint64_t FileManager::Stat(const char*, void*) {
  assert(false && "FileManager::Stat should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
uint64_t FileManager::Lstat(const char*, void*) {
  assert(false && "FileManager::Lstat should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
uint64_t FileManager::NewFSStatAt(int, const char*, struct stat*, int) {
  assert(false && "FileManager::NewFSStatAt should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
} // namespace FEX::HLE

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  const int FD = ::open("/dev/null", O_RDONLY);
  assert(FD >= 0);

  struct stat Expected {};
  assert(::fstat(FD, &Expected) == 0);

  // 1. FEXWasmGuestNewFstatat with GuestPath == "" and AT_EMPTY_PATH
  struct stat ZeroHost {};
  FEX::HLE::x64::guest_stat Out64 {ZeroHost};
  const char EmptyStr[] = "";
  assert(FEXWasmGuestNewFstatat(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                                reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) == 0);
  assert(Out64.st_mode == Expected.st_mode);
  assert(Out64.st_rdev == Expected.st_rdev);

  // 2. FEXWasmGuestNewFstatat with GuestPath == 0 and AT_EMPTY_PATH
  Out64 = FEX::HLE::x64::guest_stat {ZeroHost};
  assert(FEXWasmGuestNewFstatat(&Frame, FD, 0, reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) == 0);
  assert(Out64.st_mode == Expected.st_mode);

  // 3. FEXWasmGuestFstatat64 with GuestPath == "" and AT_EMPTY_PATH
  alignas(8) std::uint8_t OutStat64[96] {};
  assert(FEXWasmGuestFstatat64(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                               reinterpret_cast<std::uintptr_t>(OutStat64), AT_EMPTY_PATH) == 0);

  // 4. Invalid FD returns -EBADF cleanly
  assert(FEXWasmGuestNewFstatat(&Frame, -1, reinterpret_cast<std::uintptr_t>(EmptyStr),
                                reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) ==
         static_cast<std::uint64_t>(-EBADF));

  ::close(FD);
  return 0;
}
