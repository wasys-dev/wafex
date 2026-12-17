// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// GuestWordBits selects the guest iovec ABI: 64-bit {base,len} pairs for x86-64
// or 32-bit {base,len} pairs for x32. Results follow the Linux syscall ABI,
// with negative errno values represented in the returned 64-bit word. Count
// is the 32-bit nr_segs value consumed by Linux import_iovec after syscall
// argument conversion.
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestReadv(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                  uint32_t GuestWordBits);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestWritev(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                   uint32_t GuestWordBits);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPreadv(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                   int64_t Offset, uint32_t GuestWordBits);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPwritev(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                    int64_t Offset, uint32_t GuestWordBits);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPreadv2(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                    int64_t Offset, uint32_t Flags, uint32_t GuestWordBits);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexGuestPwritev2(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t GuestIov, uint32_t Count,
                     int64_t Offset, uint32_t Flags, uint32_t GuestWordBits);

// Decode the raw x86 preadv/pwritev position arguments. x86-64 carries the
// complete signed offset in PosLow; x32 carries its low and high 32-bit halves.
// Returns zero on success or -EINVAL for an unsupported guest word size/null
// output pointer.
extern "C" FEX_DEFAULT_VISIBILITY int
WafexGuestVectorOffsetFromRaw(uint64_t PosLow, uint64_t PosHigh, uint32_t GuestWordBits, int64_t* Offset);
