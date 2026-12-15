// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendTo(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                              uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint32_t Addrlen);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvFrom(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                                uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketPair(FEXCore::Core::CpuStateFrame* Frame, int32_t Domain, int32_t Type,
                                                                  int32_t Protocol, uint64_t GuestFDs);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestGetSockName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestGetPeerName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestAccept4(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                               uint64_t AddrlenPointer, int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestBind(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestConnect(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen);
