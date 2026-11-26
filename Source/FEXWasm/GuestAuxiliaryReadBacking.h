// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace FEXCore::CPU {
class WasmSharedFileLeaseClient;
class WasmSharedMemoryAccess;

// A typed view of one 4 KiB auxiliary-memory page. Contains, Read, and Write
// take absolute auxiliary-memory offsets; the zero-filled tail after the
// file's ValidBytes is readable through the end of that page. These methods
// may run while WasmGuestMemoryGuard is held, so they must not allocate, block,
// acquire that guard, or reenter guest/syscall execution. Their memory bridge
// may only query the auxiliary memory size and copy bytes.
class FEX_DEFAULT_VISIBILITY WasmGuestAuxiliaryReadBacking {
public:
  virtual ~WasmGuestAuxiliaryReadBacking() noexcept = default;

  [[nodiscard]] virtual bool Contains(std::uint64_t Offset, std::uint64_t Length) const noexcept = 0;
  [[nodiscard]] virtual int Read(std::uint64_t Offset, std::span<std::byte> Out) const noexcept = 0;
  [[nodiscard]] virtual bool IsWritable() const noexcept {
    return false;
  }
  [[nodiscard]] virtual int Write(std::uint64_t Offset, std::span<const std::byte> In) const noexcept {
    (void)Offset;
    (void)In;
    return -EACCES;
  }
  // Flush may block on the broker socket and must be called outside
  // WasmGuestMemoryGuard.
  [[nodiscard]] virtual int Flush() const noexcept {
    return -EOPNOTSUPP;
  }

  // Acquisition performs socket I/O and allocation. It and destruction of the
  // last shared reference (which releases the lease) must happen outside
  // WasmGuestMemoryGuard. sharedOffset is written only after complete success.
  [[nodiscard]] static std::shared_ptr<const WasmGuestAuxiliaryReadBacking>
  Acquire(std::shared_ptr<WasmSharedMemoryAccess> Memory, std::shared_ptr<WasmSharedFileLeaseClient> Client,
          int FD, std::uint64_t FileOffset, std::uint64_t& SharedOffset, bool Writable = false) noexcept;

protected:
  WasmGuestAuxiliaryReadBacking() = default;
};

} // namespace FEXCore::CPU
