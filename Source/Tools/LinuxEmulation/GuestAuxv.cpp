// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestAuxv.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "CodeLoader.h"
#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm guest addresses require 64-bit pointers");

namespace {
constexpr std::size_t CopyChunkSize = 256;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

void* GuestWritablePointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

bool GuestRangeOverflows(std::uint64_t Address, std::uint64_t Size) noexcept {
  return Size > std::numeric_limits<std::uint64_t>::max() - Address;
}

bool CopyAuxvRange(std::uint64_t GuestSource, std::uint64_t GuestTarget, std::uint64_t Size) noexcept {
  std::array<std::byte, CopyChunkSize> Buffer {};

  // If the ranges overlap like memmove, copy from the end so an earlier
  // destination chunk cannot overwrite source bytes that have not been read.
  const bool CopyBackward = GuestTarget > GuestSource && GuestTarget - GuestSource < Size;
  if (CopyBackward) {
    std::uint64_t Remaining = Size;
    while (Remaining != 0) {
      const std::size_t Chunk = static_cast<std::size_t>(std::min<std::uint64_t>(Remaining, Buffer.size()));
      const std::uint64_t Offset = Remaining - Chunk;
      if (Wasm64CopyFromUser(Buffer.data(), GuestPointer(GuestSource + Offset), Chunk) != 0 ||
          Wasm64CopyToUser(GuestWritablePointer(GuestTarget + Offset), Buffer.data(), Chunk) != 0) {
        return false;
      }
      Remaining = Offset;
    }
    return true;
  }

  std::uint64_t Offset {};
  while (Offset < Size) {
    const std::size_t Chunk = static_cast<std::size_t>(std::min<std::uint64_t>(Size - Offset, Buffer.size()));
    if (Wasm64CopyFromUser(Buffer.data(), GuestPointer(GuestSource + Offset), Chunk) != 0 ||
        Wasm64CopyToUser(GuestWritablePointer(GuestTarget + Offset), Buffer.data(), Chunk) != 0) {
      return false;
    }
    Offset += Chunk;
  }
  return true;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestGetAuxv64(FEXCore::Core::CpuStateFrame* Frame,
                                                                       std::uint64_t GuestTarget,
                                                                       std::uint64_t UserSize,
                                                                       std::uint64_t Arg4,
                                                                       std::uint64_t Arg5) {
  // Match the existing PR_GET_AUXV argument validation order.
  if (Arg4 != 0 || Arg5 != 0) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr || FEX::HLE::_SyscallHandler == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  FEX::CodeLoader* CodeLoader = FEX::HLE::_SyscallHandler->GetCodeLoader();
  if (CodeLoader == nullptr) {
    return ErrorResult(EFAULT);
  }

  const FEX::CodeLoader::AuxvResult Auxv = CodeLoader->GetAuxv();
  const std::uint64_t CopySize = std::min(Auxv.size, UserSize);
  if (CopySize == 0) {
    // Linux permits a zero-sized query without touching either guest address.
    return Auxv.size;
  }
  if (Auxv.address == 0 || GuestTarget == 0 || GuestRangeOverflows(Auxv.address, CopySize) ||
      GuestRangeOverflows(GuestTarget, CopySize)) {
    return ErrorResult(EFAULT);
  }

  if (!CopyAuxvRange(Auxv.address, GuestTarget, CopySize)) {
    return ErrorResult(EFAULT);
  }
  return Auxv.size;
}
