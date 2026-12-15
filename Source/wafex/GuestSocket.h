// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSendTo(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                              uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint32_t Addrlen);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestRecvFrom(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                                uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSocketPair(FEXCore::Core::CpuStateFrame* Frame, int32_t Domain, int32_t Type,
                                                                  int32_t Protocol, uint64_t GuestFDs);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetSockName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetPeerName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestAccept4(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                               uint64_t AddrlenPointer, int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestBind(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestConnect(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen);
