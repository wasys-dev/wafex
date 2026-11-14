// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 sendmsg adapter. The guest msghdr/iovec and all referenced input
// buffers are copied into host-owned storage before the host syscall.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMsg(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdr, int32_t Flags);

// x86-64 recvmsg adapter. The guest receive buffers are bounce-copied and the
// syscall's output fields are copied back using the x86-64 msghdr layout.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMsg(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdr, int32_t Flags);

// i386-layout sendmsg/recvmsg adapters. Pointers are zero-extended guest
// addresses; msghdr, iovec, and ancillary records use the 32-bit Linux ABI.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMsghdr,
                                                                 int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMsghdr,
                                                                 int32_t Flags);

// socketcall's sendmsg/recvmsg argument vector contains three 32-bit words:
// fd, guest msghdr address, and flags.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallSendMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallRecvMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments);

// x86-64 sendmmsg adapter for the 64-byte mmsghdr stride.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMMsg64(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMessages,
                                                                  uint32_t VLen, int32_t Flags);

// x86-64 recvmmsg adapter for the 64-byte mmsghdr stride. Each message is
// backed by host-owned bounce buffers and submitted in one raw syscall.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMMsg64(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMessages,
                                                                  uint32_t VLen, int32_t Flags, uint64_t GuestTimeout);

// i386-layout mmsg adapters. recvmmsg time32 and time64 have distinct
// timeout wire formats even though both use the same 32-bit mmsghdr array.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMessages,
                                                                  uint32_t VLen, int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMMsg32Time32(
  FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMessages, uint32_t VLen, int32_t Flags, uint32_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMMsg32Time64(
  FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMessages, uint32_t VLen, int32_t Flags, uint32_t GuestTimeout);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallSendMMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallRecvMMsg32Time32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments);
