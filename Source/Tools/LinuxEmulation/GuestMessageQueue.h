// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// POSIX message queue syscall adapters for x86 guest layouts. Guest buffers
// are copied through Wasm guest-memory helpers before reaching host syscalls.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqOpen64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName,
                                                                     std::int32_t Flags, std::uint32_t Mode, std::uint64_t GuestAttr);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedsend64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                          std::uint64_t GuestMessage, std::uint64_t MessageLength,
                                                                          std::uint32_t Priority, std::uint64_t GuestTimeout);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedreceive64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint64_t GuestMessage, std::uint64_t MessageCapacity,
                                                                             std::uint64_t GuestPriority, std::uint64_t GuestTimeout);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqOpen32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName,
                                                                     std::int32_t Flags, std::uint32_t Mode, std::uint64_t GuestAttr);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedsend32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                          std::uint64_t GuestMessage, std::uint32_t MessageLength,
                                                                          std::uint32_t Priority, std::uint64_t GuestTimeout);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedreceive32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint64_t GuestMessage, std::uint32_t MessageCapacity,
                                                                             std::uint64_t GuestPriority, std::uint64_t GuestTimeout);

// Raw x86-64 mq_unlink is also adapted so fixtures and applications can clean
// up guest-backed names without passing them to the host kernel.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqUnlink64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName);
