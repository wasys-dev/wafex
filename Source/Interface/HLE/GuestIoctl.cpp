// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "FEXWasm/GuestIoctl.h"

#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/FileVerity.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <asm/termbits.h>
#include <asm/ioctls.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(int) == 4);
static_assert(sizeof(struct winsize) == 8);
static_assert(offsetof(struct winsize, ws_row) == 0);
static_assert(offsetof(struct winsize, ws_col) == 2);
static_assert(offsetof(struct winsize, ws_xpixel) == 4);
static_assert(offsetof(struct winsize, ws_ypixel) == 6);

// These requests are part of the x86-64 Linux ABI. This also guards the
// Wasm-host libc headers used to issue the corresponding host ioctl.
static_assert(FIONREAD == 0x541B);
static_assert(FIONBIO == 0x5421);
static_assert(FIOASYNC == 0x5452);
static_assert(FIOQSIZE == 0x5460);
static_assert(TIOCGWINSZ == 0x5413);
static_assert(TIOCSWINSZ == 0x5414);
static_assert(FIOCLEX == 0x5451);
static_assert(FIONCLEX == 0x5450);
static_assert(TCGETS == 0x5401);
static_assert(TCSETS == 0x5402);
static_assert(TCSETSW == 0x5403);
static_assert(TCSETSF == 0x5404);
static_assert(TCGETA == 0x5405);
static_assert(TCSETA == 0x5406);
static_assert(TCSETAW == 0x5407);
static_assert(TCSETAF == 0x5408);
static_assert(TCGETS2 == 0x802C542A);
static_assert(TCSETS2 == 0x402C542B);
static_assert(TCSETSW2 == 0x402C542C);
static_assert(TCSETSF2 == 0x402C542D);
static_assert(TIOCGPTN == 0x80045430);
static_assert(TIOCSPTLCK == 0x40045431);
static_assert(TIOCGPTLCK == 0x80045439);
static_assert(TIOCGPTPEER == 0x5441);

// Fixed Linux UAPI value from include/uapi/linux/nsfs.h.
// Keep numeric here so this leaf adapter does not depend on the host SDK
// having Linux 6.8+ nsfs.h headers.
constexpr std::uint32_t RequestNSGetMntnsID = 0x8008b705;
static_assert(RequestNSGetMntnsID == _IOR(0xb7, 0x5, std::uint64_t));

// Fixed Linux UAPI values and layouts from include/uapi/linux/watch_queue.h.
// Keep the wire structs local so this leaf adapter does not depend on the
// host libc's watch_queue header version.
constexpr std::uint32_t IOC_WATCH_QUEUE_SET_SIZE = 0x5760;
constexpr std::uint32_t IOC_WATCH_QUEUE_SET_FILTER = 0x5761;
static_assert(IOC_WATCH_QUEUE_SET_SIZE == _IO('W', 0x60));
static_assert(IOC_WATCH_QUEUE_SET_FILTER == _IO('W', 0x61));

using FEXCore::CPU::FsVerityDigestBufferWire;
using FEXCore::CPU::FsVerityDigestHeaderWire;
using FEXCore::CPU::FsVerityHashAlgSha256;
using FEXCore::CPU::FsVerityHashAlgSha512;
using FEXCore::CPU::FsVerityMaxDigestSize;
using FEXCore::CPU::IOC_FS_MEASURE_VERITY;

struct WatchNotificationFilterHeaderWire {
  std::uint32_t NumFilters;
  std::uint32_t Reserved;
};
static_assert(sizeof(WatchNotificationFilterHeaderWire) == 8);
static_assert(offsetof(WatchNotificationFilterHeaderWire, NumFilters) == 0);
static_assert(offsetof(WatchNotificationFilterHeaderWire, Reserved) == 4);

struct WatchNotificationTypeFilterWire {
  std::uint32_t Type;
  std::uint32_t InfoFilter;
  std::uint32_t InfoMask;
  std::uint32_t SubtypeFilter[8];
};
static_assert(sizeof(WatchNotificationTypeFilterWire) == 44);
static_assert(offsetof(WatchNotificationTypeFilterWire, Type) == 0);
static_assert(offsetof(WatchNotificationTypeFilterWire, InfoFilter) == 4);
static_assert(offsetof(WatchNotificationTypeFilterWire, InfoMask) == 8);
static_assert(offsetof(WatchNotificationTypeFilterWire, SubtypeFilter) == 12);

struct WatchNotificationFilterWire {
  WatchNotificationFilterHeaderWire Header;
  WatchNotificationTypeFilterWire Filters[16];
};
static_assert(offsetof(WatchNotificationFilterWire, Filters) == 8);
static_assert(sizeof(WatchNotificationFilterWire) == 712);

static_assert(sizeof(struct termios2) == 44);
static_assert(offsetof(struct termios2, c_iflag) == 0);
static_assert(offsetof(struct termios2, c_oflag) == 4);
static_assert(offsetof(struct termios2, c_cflag) == 8);
static_assert(offsetof(struct termios2, c_lflag) == 12);
static_assert(offsetof(struct termios2, c_line) == 16);
static_assert(offsetof(struct termios2, c_cc) == 17);
static_assert(offsetof(struct termios2, c_ispeed) == 36);
static_assert(offsetof(struct termios2, c_ospeed) == 40);

// Linux x86-64 TCGETS/TCSETS use the kernel termios wire format from
// asm-generic/termbits.h: four u32 flags, one line byte, and 19 control bytes.
// Do not use libc's larger struct termios here.
struct X64KernelTermios {
  std::uint32_t IFlag;
  std::uint32_t OFlag;
  std::uint32_t CFlag;
  std::uint32_t LFlag;
  std::uint8_t Line;
  std::uint8_t Control[19];
};
static_assert(sizeof(X64KernelTermios) == 36);
static_assert(offsetof(X64KernelTermios, IFlag) == 0);
static_assert(offsetof(X64KernelTermios, OFlag) == 4);
static_assert(offsetof(X64KernelTermios, CFlag) == 8);
static_assert(offsetof(X64KernelTermios, LFlag) == 12);
static_assert(offsetof(X64KernelTermios, Line) == 16);
static_assert(offsetof(X64KernelTermios, Control) == 17);

// x86-64 TCGETS2/TCSETS2 use the asm-generic termios2 wire layout. Keep this
// separate from libc's struct termios and verify it against the SDK UAPI.
struct X64KernelTermios2 {
  std::uint32_t IFlag;
  std::uint32_t OFlag;
  std::uint32_t CFlag;
  std::uint32_t LFlag;
  std::uint8_t Line;
  std::uint8_t Control[19];
  std::uint32_t InputSpeed;
  std::uint32_t OutputSpeed;
};
static_assert(sizeof(X64KernelTermios2) == 44);
static_assert(offsetof(X64KernelTermios2, IFlag) == 0);
static_assert(offsetof(X64KernelTermios2, OFlag) == 4);
static_assert(offsetof(X64KernelTermios2, CFlag) == 8);
static_assert(offsetof(X64KernelTermios2, LFlag) == 12);
static_assert(offsetof(X64KernelTermios2, Line) == 16);
static_assert(offsetof(X64KernelTermios2, Control) == 17);
static_assert(offsetof(X64KernelTermios2, InputSpeed) == 36);
static_assert(offsetof(X64KernelTermios2, OutputSpeed) == 40);

// x86-64 and i386 Linux share the legacy termio ioctl wire format: four
// u16 flags, one line byte, eight control bytes, and the ABI's trailing pad.
// Keep the final byte explicit so this remains an 18-byte syscall buffer.
struct X86KernelTermio {
  std::uint16_t IFlag;
  std::uint16_t OFlag;
  std::uint16_t CFlag;
  std::uint16_t LFlag;
  std::uint8_t Line;
  std::uint8_t Control[8];
  std::uint8_t Padding;
};
static_assert(sizeof(X86KernelTermio) == 18);
static_assert(offsetof(X86KernelTermio, IFlag) == 0);
static_assert(offsetof(X86KernelTermio, OFlag) == 2);
static_assert(offsetof(X86KernelTermio, CFlag) == 4);
static_assert(offsetof(X86KernelTermio, LFlag) == 6);
static_assert(offsetof(X86KernelTermio, Line) == 8);
static_assert(offsetof(X86KernelTermio, Control) == 9);
static_assert(offsetof(X86KernelTermio, Padding) == 17);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool ValidateGuestRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::size_t Size,
                        std::uint32_t Protection) noexcept {
  if (Size == 0) {
    return true;
  }
  return Address <= UINTPTR_MAX && FEXWasmValidateGuestRange(Frame, Address, Size, Protection) == 0;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, void* HostDestination,
                   std::size_t Size) noexcept {
  return ValidateGuestRange(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Read) &&
         FEXWasmCopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, const void* HostSource,
                 std::size_t Size) noexcept {
  return ValidateGuestRange(Frame, Address, Size, FEXCore::CPU::WasmGuestAddressSpace::Write) &&
         FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address)), HostSource, Size) == 0;
}

std::uint64_t IoctlResult(int Result) noexcept {
  if (Result == -1) {
    return ErrorResult(errno);
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t IoctlSyscallResult(long Result) noexcept {
  if (Result == -1) {
    return ErrorResult(errno);
  }
  return static_cast<std::uint64_t>(Result);
}

long HostPointerWord(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

class ScopedDuplicateFD final {
public:
  explicit ScopedDuplicateFD(int SourceFD) noexcept
    : FD {SourceFD} {}

  ~ScopedDuplicateFD() {
    if (FD >= 0) {
      (void)::close(FD);
    }
  }

  int Get() const noexcept {
    return FD;
  }

private:
  int FD;
};

std::uint64_t SetWatchQueueFilter(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                 std::uint64_t GuestArgument) {
  errno = 0;
  const int Duplicate = ::fcntl(FD, F_DUPFD_CLOEXEC, 0);
  if (Duplicate == -1) {
    return ErrorResult(errno);
  }
  // This stable duplicate prevents descriptor reuse between the read-only
  // preflight, guest capture, and final ioctl. It adds an EMFILE/ENFILE failure
  // point that a single native ioctl does not have.
  const ScopedDuplicateFD StableFD {Duplicate};

  // A null filter is the kernel's explicit remove-filter operation. Never
  // probe it with NULL on a live queue: that would remove the current filter.
  if (GuestArgument == 0) {
    errno = 0;
    return IoctlResult(::ioctl(StableFD.Get(), IOC_WATCH_QUEUE_SET_FILTER, nullptr));
  }

  // Validate FD and watch-queue type before touching the guest pointer. For a
  // watch queue, the kernel checks this non-null inaccessible pointer only
  // after confirming that a queue is attached, and returns EFAULT without
  // changing the current filter.
  const void* const Inaccessible = reinterpret_cast<const void*>(UINTPTR_MAX);
  errno = 0;
  const int Probe = ::ioctl(StableFD.Get(), IOC_WATCH_QUEUE_SET_FILTER, Inaccessible);
  if (Probe == 0 || errno != EFAULT) {
    return Probe == -1 ? ErrorResult(errno) : static_cast<std::uint64_t>(Probe);
  }

  WatchNotificationFilterHeaderWire Header {};
  if (GuestArgument > UINT64_MAX - sizeof(Header) ||
      !CopyFromGuest(Frame, GuestArgument, &Header, sizeof(Header))) {
    return ErrorResult(EFAULT);
  }

  // The kernel rejects malformed headers before it reads the flexible array.
  // Submit the owned header alone to preserve that exact error ordering.
  if (Header.NumFilters == 0 || Header.NumFilters > 16 || Header.Reserved != 0) {
    errno = 0;
    return IoctlResult(::ioctl(StableFD.Get(), IOC_WATCH_QUEUE_SET_FILTER, &Header));
  }

  WatchNotificationFilterWire Captured {};
  Captured.Header = Header;
  const auto FilterBytes = static_cast<std::size_t>(Header.NumFilters) * sizeof(WatchNotificationTypeFilterWire);
  const auto FilterAddress = GuestArgument + sizeof(Header);
  if (!CopyFromGuest(Frame, FilterAddress, Captured.Filters, FilterBytes)) {
    return ErrorResult(EFAULT);
  }

  errno = 0;
  return IoctlResult(::ioctl(StableFD.Get(), IOC_WATCH_QUEUE_SET_FILTER, &Captured));
}

std::uint64_t MeasureVerity(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                            std::uint64_t GuestArgument) {
  // Linux checks the file/inode before reading digest_size. Read only that
  // input field; if it is inaccessible, use a zero-capacity local request so
  // ENODATA, ENOTTY, and EBADF still take precedence over EFAULT.
  std::uint16_t InputCapacity {};
  bool CapacityReadable = false;
  constexpr std::uint64_t CapacityOffset = offsetof(FsVerityDigestHeaderWire, DigestSize);
  if (GuestArgument <= UINT64_MAX - CapacityOffset - sizeof(InputCapacity)) {
    CapacityReadable = CopyFromGuest(Frame, GuestArgument + CapacityOffset, &InputCapacity, sizeof(InputCapacity));
  }

  FsVerityDigestBufferWire Digest {};
  Digest.Header.DigestSize = CapacityReadable ? std::min(InputCapacity, FsVerityMaxDigestSize) : 0;
  errno = 0;
  if (::ioctl(FD, IOC_FS_MEASURE_VERITY, &Digest) == -1) {
    if (!CapacityReadable && errno == EOVERFLOW) {
      // The zero-capacity local call reached a verity-enabled inode, so the
      // kernel's next failure would be its get_user(digest_size) fault.
      return ErrorResult(EFAULT);
    }
    return ErrorResult(errno);
  }
  if (!CapacityReadable) {
    return ErrorResult(EFAULT);
  }

  const std::size_t ExpectedDigestSize =
    Digest.Header.DigestAlgorithm == FsVerityHashAlgSha256 ? 32
    : Digest.Header.DigestAlgorithm == FsVerityHashAlgSha512 ? 64
                                                             : 0;
  if (ExpectedDigestSize == 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (Digest.Header.DigestSize != ExpectedDigestSize || Digest.Header.DigestSize > FsVerityMaxDigestSize) {
    return ErrorResult(EIO);
  }
  if (Digest.Header.DigestSize > InputCapacity) {
    return ErrorResult(EOVERFLOW);
  }

  // The kernel writes the output header before the digest. Keep those writes
  // separate so an inaccessible payload preserves the kernel's partial-write
  // behavior instead of suppressing an already successful header copy.
  const FsVerityDigestHeaderWire OutputHeader = Digest.Header;
  if (!CopyToGuest(Frame, GuestArgument, &OutputHeader, sizeof(OutputHeader))) {
    return ErrorResult(EFAULT);
  }
  const std::uint64_t DigestAddress = GuestArgument + sizeof(OutputHeader);
  if (Digest.Header.DigestSize > UINT64_MAX - DigestAddress ||
      !CopyToGuest(Frame, DigestAddress, Digest.Digest, Digest.Header.DigestSize)) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t GuestIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                         std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case IOC_WATCH_QUEUE_SET_SIZE: {
    // The UAPI argument is an unsigned long; watch_queue_set_size() consumes
    // its low unsigned-int value. Let the kernel perform that conversion.
    errno = 0;
    return IoctlResult(::ioctl(FD, Command, static_cast<unsigned long>(GuestArgument)));
  }
  case IOC_WATCH_QUEUE_SET_FILTER: return SetWatchQueueFilter(Frame, FD, GuestArgument);
  case IOC_FS_MEASURE_VERITY: return MeasureVerity(Frame, FD, GuestArgument);
  case FIONREAD: {
    int AvailableBytes {};
    const int Result = ::ioctl(FD, Command, &AvailableBytes);
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &AvailableBytes, sizeof(AvailableBytes))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case FIONBIO: {
    errno = 0;
    if (::fcntl(FD, F_GETFD) == -1) {
      return ErrorResult(errno);
    }
    int NonBlocking {};
    if (!CopyFromGuest(Frame, GuestArgument, &NonBlocking, sizeof(NonBlocking))) {
      return ErrorResult(EFAULT);
    }
    return IoctlResult(::ioctl(FD, Command, &NonBlocking));
  }
  case FIOASYNC: {
    errno = 0;
    if (::fcntl(FD, F_GETFD) == -1) {
      return ErrorResult(errno);
    }
    int Async {};
    if (!CopyFromGuest(Frame, GuestArgument, &Async, sizeof(Async))) {
      return ErrorResult(EFAULT);
    }
    return IoctlResult(::ioctl(FD, Command, &Async));
  }
  case FIOQSIZE: {
    static_assert(sizeof(std::int64_t) == 8);
    std::int64_t FileBytes {};
    errno = 0;
    const int Result = ::ioctl(FD, Command, &FileBytes);
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &FileBytes, sizeof(FileBytes))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TIOCGWINSZ: {
    struct winsize WindowSize {};
    const int Result = ::ioctl(FD, Command, &WindowSize);
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &WindowSize, sizeof(WindowSize))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TIOCSWINSZ: {
    struct winsize WindowSize {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (CopyFromGuest(Frame, GuestArgument, &WindowSize, sizeof(WindowSize))) {
      Argument = &WindowSize;
    }
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(Argument));
    return IoctlSyscallResult(Result);
  }
  case TCGETS: {
    X64KernelTermios Termios {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(&Termios));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &Termios, sizeof(Termios))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TCSETS:
  case TCSETSW:
  case TCSETSF: {
    X64KernelTermios Termios {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (CopyFromGuest(Frame, GuestArgument, &Termios, sizeof(Termios))) {
      Argument = &Termios;
    }
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(Argument));
    return IoctlSyscallResult(Result);
  }
  case TCGETA: {
    X86KernelTermio Termio {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(&Termio));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (FEXWasmCopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Termio,
                                 sizeof(Termio)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TCSETA:
  case TCSETAW:
  case TCSETAF: {
    X86KernelTermio Termio {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (CopyFromGuest(Frame, GuestArgument, &Termio, sizeof(Termio))) {
      Argument = &Termio;
    }
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(Argument));
    return IoctlSyscallResult(Result);
  }
  case TCGETS2: {
    X64KernelTermios2 Termios {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(&Termios));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &Termios, sizeof(Termios))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TCSETS2:
  case TCSETSW2:
  case TCSETSF2: {
    X64KernelTermios2 Termios {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (CopyFromGuest(Frame, GuestArgument, &Termios, sizeof(Termios))) {
      Argument = &Termios;
    }
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(Argument));
    return IoctlSyscallResult(Result);
  }
  case TIOCGPTN: {
    std::uint32_t PTYNumber {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(&PTYNumber));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &PTYNumber, sizeof(PTYNumber))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TIOCSPTLCK: {
    std::int32_t Lock {};
    const void* Argument = reinterpret_cast<const void*>(UINTPTR_MAX);
    if (CopyFromGuest(Frame, GuestArgument, &Lock, sizeof(Lock))) {
      Argument = &Lock;
    }
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(Argument));
    return IoctlSyscallResult(Result);
  }
  case TIOCGPTLCK: {
    std::int32_t Lock {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), HostPointerWord(&Lock));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &Lock, sizeof(Lock))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case TIOCGPTPEER: {
    // This request takes open(2) flags as a scalar. Its ioctl encoding does
    // not carry a pointer size, so explicitly retain the guest ABI's 32-bit
    // flag word before passing it as the host syscall's machine word.
    const auto OpenFlags = static_cast<unsigned long>(static_cast<std::uint32_t>(GuestArgument));
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command), OpenFlags);
    return IoctlSyscallResult(Result);
  }
  case RequestNSGetMntnsID: {
    std::uint64_t MntNsId {};
    errno = 0;
    const long Result = FEXWasm::HostSyscall(SYS_ioctl, static_cast<long>(FD), static_cast<long>(Command),
                                             HostPointerWord(&MntNsId));
    if (Result == -1) {
      return ErrorResult(errno);
    }
    if (!CopyToGuest(Frame, GuestArgument, &MntNsId, sizeof(MntNsId))) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case FIOCLEX:
  case FIONCLEX: return IoctlResult(::ioctl(FD, Command, 0L));
  default: return ErrorResult(ENOTTY);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestIoctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                  std::uint64_t GuestArgument) {
  return GuestIoctl(Frame, FD, Command, GuestArgument);
}
