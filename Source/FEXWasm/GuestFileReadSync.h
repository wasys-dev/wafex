// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
class SyscallHandler;

// Prepare a current-position read whose regular-file source may have
// guest-dirty shared mappings. The helper conservatively synchronizes the
// file's entire valid range without inspecting or changing its file offset.
// On success, StableFD is either a stable duplicate to use for the real read
// or -1 when synchronization was inactive. A nonzero result is a Linux
// negative errno encoded in uint64_t. The caller owns and must close StableFD
// when it is nonnegative.
std::uint64_t FEXWasmPrepareRegularFileReadSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                               std::uint64_t Count, int& StableFD) noexcept;

// Prepare an explicit pread operation whose regular-file source may have
// guest-dirty shared mappings. On success, StableFD is either a stable
// duplicate to use for the real pread or -1 when synchronization was inactive.
// A nonzero result is a Linux negative errno encoded in uint64_t. The caller
// owns and must close StableFD when it is nonnegative.
std::uint64_t FEXWasmPreparePreadInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t FD,
                                           std::int64_t Offset, std::uint64_t Count, int& StableFD) noexcept;

// Prepare a sendfile operation whose input may have guest-dirty shared file
// mappings. On success, StableInFD is either a stable duplicate to use for the
// real syscall or -1 when software mapping synchronization is inactive. A
// nonzero result is a Linux negative errno encoded in uint64_t. The caller
// owns and must close StableInFD when it is nonnegative.
std::uint64_t FEXWasmPrepareSendfileInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t OutFD,
                                              std::int32_t InFD, const std::int64_t* InputOffset, std::uint64_t Count,
                                              int& StableInFD) noexcept;

// Prepare a file-to-pipe splice whose regular-file source may have guest-dirty
// shared mappings. On success, StableInFD is either a stable duplicate to use
// for the real syscall or -1 when no synchronization was needed. A nonzero
// result is a Linux negative errno encoded in uint64_t. The caller owns and
// must close StableInFD when it is nonnegative.
std::uint64_t FEXWasmPrepareSpliceInputSync(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, std::int32_t InFD,
                                            std::int32_t OutFD, const std::int64_t* InputOffset, bool OutputOffsetPresent,
                                            std::uint64_t Length, int& StableInFD) noexcept;
} // namespace FEX::HLE
