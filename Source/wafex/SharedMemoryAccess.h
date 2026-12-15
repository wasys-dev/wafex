// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace FEXCore::CPU {

// Private bridge to a trusted side module backed by auxiliary Wasm memory.
// Callers own the mapping lifetime and must pass valid primary-memory spans.
class WasmSharedMemoryAccess final {
public:
  [[nodiscard]] static std::unique_ptr<WasmSharedMemoryAccess> Open(const char* Path) noexcept;

  ~WasmSharedMemoryAccess() noexcept;

  WasmSharedMemoryAccess(const WasmSharedMemoryAccess&) = delete;
  WasmSharedMemoryAccess& operator=(const WasmSharedMemoryAccess&) = delete;
  WasmSharedMemoryAccess(WasmSharedMemoryAccess&&) = delete;
  WasmSharedMemoryAccess& operator=(WasmSharedMemoryAccess&&) = delete;

  [[nodiscard]] int Read(uint64_t SharedOffset, std::span<std::byte> Out) const noexcept;
  [[nodiscard]] int Write(uint64_t SharedOffset, std::span<const std::byte> In) const noexcept;
  [[nodiscard]] int LoadU64(uint64_t Address, uint64_t& Value) const noexcept;
  [[nodiscard]] int CompareExchangeU64(uint64_t Address, uint64_t Expected, uint64_t Replacement,
                                       uint64_t& Previous) const noexcept;
  [[nodiscard]] int LoadAtomic(uint64_t Address, uint32_t Width, uint64_t& Value) const noexcept;
  [[nodiscard]] int CompareExchangeAtomic(uint64_t Address, uint32_t Width, uint64_t Expected,
                                          uint64_t Replacement, uint64_t& Previous) const noexcept;
  [[nodiscard]] uint64_t Capacity() const noexcept;

private:
  using ReadFunction = void (*)(uint64_t PrimaryDestination, uint64_t SharedSource, uint64_t Length);
  using WriteFunction = void (*)(uint64_t SharedDestination, uint64_t PrimarySource, uint64_t Length);
  using LoadU64Function = uint64_t (*)(uint64_t Address);
  using CompareExchangeU64Function = uint64_t (*)(uint64_t Address, uint64_t Expected, uint64_t Replacement);
  using AtomicLoadFunction = uint64_t (*)(uint64_t Address, uint32_t Width);
  using CompareExchangeAtomicFunction = uint64_t (*)(uint64_t Address, uint32_t Width, uint64_t Expected,
                                                      uint64_t Replacement);
  using CapacityFunction = uint64_t (*)();

  WasmSharedMemoryAccess(void* Handle, ReadFunction Read, WriteFunction Write, LoadU64Function LoadU64,
                         CompareExchangeU64Function CompareExchangeU64, AtomicLoadFunction AtomicLoad,
                         CompareExchangeAtomicFunction CompareExchangeAtomic, CapacityFunction Capacity) noexcept;

  void* Handle {};
  ReadFunction ReadFunctionPtr {};
  WriteFunction WriteFunctionPtr {};
  LoadU64Function LoadU64FunctionPtr {};
  CompareExchangeU64Function CompareExchangeU64FunctionPtr {};
  AtomicLoadFunction AtomicLoadFunctionPtr {};
  CompareExchangeAtomicFunction CompareExchangeAtomicFunctionPtr {};
  CapacityFunction CapacityFunctionPtr {};
};

} // namespace FEXCore::CPU
