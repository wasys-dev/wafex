// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Handles supported x86-64 futex operations. Private and private-VMA shared
// keys are address-space-local; shared regular-file mappings use a stable
// same-address-space device/inode/file-offset key. PI commands are bridged to
// the host kernel only for private, non-aliased anonymous mappings (readable
// source and writable target words for PI requeue). PI requeue uses the host
// kernel's real waiter queue and rtmutex. Cross-process futex sharing, aliased
// PI words, and mixing the software normal-waiter queue with host PI waiters
// are not provided by this helper.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation,
                                                             uint32_t Value, uint64_t TimeoutOrValue2, uint64_t GuestAddress2, uint32_t Value3);

// 32-bit x86 futex ABI: WAIT, WAIT_BITSET, and WAIT_REQUEUE_PI carry a time32
// timeout, while the fourth argument remains a scalar for requeue operations
// and WAKE_OP.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestFutex32(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Operation,
                                                               uint32_t Value, uint64_t TimeoutOrValue2, uint64_t GuestAddress2, uint32_t Value3);

// Waits on an x86-64 futex_waitv array. Entry addresses are interpreted as
// guest virtual addresses and the result is a selected entry index or a Linux
// negative errno value.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmGuestFutexWaitv64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Count, uint32_t Flags,
                         uint64_t GuestTimeout, int32_t ClockID);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmGuestFutex2Wait64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t Value, uint64_t Mask,
                         uint32_t Flags, uint64_t GuestTimeout, int32_t ClockID);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmGuestFutex2Wake64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t Mask,
                         int32_t WakeCount, uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmGuestFutex2Requeue64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestWaiters, uint32_t Flags,
                            int32_t WakeCount, int32_t RequeueCount);

// Wakes waiters in this runtime's private guest futex queue. This is not a
// replacement for Linux's shared-futex clear_child_tid wake operation.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmWakeGuestPrivateFutex(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t Count);
