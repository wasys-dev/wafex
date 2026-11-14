// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/Thunks.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/CompilerDefs.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmThunk(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Args, std::uint64_t Hash0,
                                                    std::uint64_t Hash1, std::uint64_t Hash2, std::uint64_t Hash3);

namespace FEXCore::CPU::WasmThunkDetail {
// Shared by the C ABI entry and its host-side contract probe.
inline bool LookupAndInvoke(FEXCore::ThunkHandler& Handler, std::uint64_t Args, std::uint64_t Hash0, std::uint64_t Hash1,
                            std::uint64_t Hash2, std::uint64_t Hash3) {
  const std::array<std::uint64_t, 4> HashWords {Hash0, Hash1, Hash2, Hash3};
  FEXCore::IR::SHA256Sum Hash {};
  static_assert(sizeof(Hash.data) == sizeof(HashWords));

  for (std::size_t Word = 0; Word < HashWords.size(); ++Word) {
    for (std::size_t Byte = 0; Byte < sizeof(HashWords[Word]); ++Byte) {
      Hash.data[Word * sizeof(HashWords[Word]) + Byte] = static_cast<std::uint8_t>(HashWords[Word] >> (Byte * 8));
    }
  }

  FEXCore::ThunkedFunction* Thunk = Handler.LookupThunk(Hash);
  if (Thunk == nullptr) {
    return false;
  }

  Thunk(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Args)));
  return true;
}
} // namespace FEXCore::CPU::WasmThunkDetail
