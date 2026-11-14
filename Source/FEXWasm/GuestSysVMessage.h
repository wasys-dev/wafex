// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgsnd64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint64_t GuestMessage, std::uint64_t MessageSize, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgrcv64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                     std::uint64_t GuestMessage, std::uint64_t MessageSize,
                                                                     std::int64_t MessageType, std::int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgsnd32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint32_t GuestMessage, std::uint32_t MessageSize, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgrcv32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                     std::uint32_t GuestMessage, std::uint32_t MessageSize,
                                                                     std::int32_t MessageType, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestIPCMsgRcv32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint32_t MessageSize, std::int32_t Flags,
                        std::uint32_t GuestMessageOrKludge, std::int32_t MessageType, std::uint32_t Version);
