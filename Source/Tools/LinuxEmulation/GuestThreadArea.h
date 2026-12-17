// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetThreadArea32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestUserDesc);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetThreadArea32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestUserDesc);
// Clone snapshots this 16-byte descriptor before creating a thread. Unlike
// set_thread_area, the clone form requires an existing TLS entry and must not
// allocate an entry or write one back to guest memory.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSnapshotThreadArea32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestUserDesc, std::uint32_t* Snapshot);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestInstallThreadArea32(FEXCore::Core::CpuStateFrame* Frame, const std::uint32_t* Snapshot);
extern "C" FEX_DEFAULT_VISIBILITY bool
WafexTryInt80In64BitSyscall(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP, std::uint64_t* OutResult);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexHandleInt80In64BitSyscall(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP);
