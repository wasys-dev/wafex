// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <sys/types.h>

struct stat;

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class SyscallHandler;

struct GuestReadFileClassification {
  bool HasMode {false};
  mode_t Mode {0};
  bool HasDirectIO {false};
  bool IsDirectIO {false};
};

// Rechecks a borrowed descriptor immediately before the real read. Descriptor
// or access-mode errors are delegated to the host syscall to preserve its
// ordinary EBADF behavior; a valid descriptor which no longer matches the
// active managed-file scope is Stale.
[[nodiscard]] bool FEXWasmBorrowedReadFDIsStale(int FD) noexcept;

// Prepare a current-position read whose regular-file source may have
// guest-dirty shared mappings. The helper conservatively synchronizes the
// file's entire valid range without inspecting or changing its file offset.
// On success, StableFD is either a stable duplicate, a borrowed original
// descriptor, or -1 when synchronization was inactive. Borrowed is true only
// for the original descriptor; the caller must not close it. A nonzero result
// is a Linux negative errno encoded in uint64_t. The caller owns and must
// close a nonnegative StableFD only when Borrowed is false.
std::uint64_t FEXWasmPrepareRegularFileReadSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                               std::uint64_t Count, int& StableFD, bool& Borrowed,
                                               GuestReadFileClassification* Classification = nullptr) noexcept;

// Prepare an explicit pread operation whose regular-file source may have
// guest-dirty shared mappings. On success, StableFD is either a stable
// duplicate, borrowed original, or -1 when synchronization was inactive.
// Borrowed is true only for the original descriptor; the caller must not close
// it. A nonzero result is a Linux negative errno encoded in uint64_t. The
// caller owns and must close a nonnegative StableFD only when Borrowed is false.
std::uint64_t FEXWasmPreparePreadInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                           std::int64_t Offset, std::uint64_t Count, int& StableFD, bool& Borrowed,
                                           GuestReadFileClassification* Classification = nullptr,
                                           const struct stat* PreStatus = nullptr) noexcept;

// Prepare a sendfile operation whose input may have guest-dirty shared file
// mappings. On success, StableInFD is either a stable duplicate, a borrowed
// original descriptor, or -1 when software mapping synchronization is
// inactive. Borrowed is true only for the original descriptor; the caller
// must not close it. A nonzero result is a Linux negative errno encoded in
// uint64_t. The caller owns and must close a nonnegative StableInFD only when
// Borrowed is false.
std::uint64_t FEXWasmPrepareSendfileInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t OutFD,
                                              std::int32_t InFD, const std::int64_t* InputOffset, std::uint64_t Count,
                                              int& StableInFD, bool& Borrowed) noexcept;

// Prepare a file-to-pipe splice whose regular-file source may have guest-dirty
// shared mappings. On success, StableInFD is either a stable duplicate, a
// borrowed original descriptor, or -1 when no synchronization was needed.
// Borrowed is true only for the original descriptor; the caller must not close
// it. A nonzero result is a Linux negative errno encoded in uint64_t. The
// caller owns and must close a nonnegative StableInFD only when Borrowed is
// false.
std::uint64_t FEXWasmPrepareSpliceInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t InFD,
                                            std::int32_t OutFD, const std::int64_t* InputOffset, bool OutputOffsetPresent,
                                            std::uint64_t Length, int& StableInFD, bool& Borrowed) noexcept;
} // namespace FEX::HLE
