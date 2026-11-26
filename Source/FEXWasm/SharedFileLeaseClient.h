// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <mutex>

namespace FEXCore::CPU {

class WasmSharedFileLeaseClient final {
public:
  struct Lease {
    std::uint64_t Token {};
    std::uint64_t SharedOffset {};
    std::uint32_t ValidBytes {};
  };

  explicit WasmSharedFileLeaseClient(int Socket) noexcept;
  ~WasmSharedFileLeaseClient();

  WasmSharedFileLeaseClient(WasmSharedFileLeaseClient const&) = delete;
  WasmSharedFileLeaseClient& operator=(WasmSharedFileLeaseClient const&) = delete;
  WasmSharedFileLeaseClient(WasmSharedFileLeaseClient&&) = delete;
  WasmSharedFileLeaseClient& operator=(WasmSharedFileLeaseClient&&) = delete;

  int Acquire(int FD, std::uint64_t AlignedFileOffset, Lease& Out) noexcept;
  int Release(std::uint64_t Token) noexcept;

private:
  // Held across complete request/reply transactions and every SocketFD change.
  std::mutex Mutex;
  void CloseOnFailure() noexcept;

  int SocketFD {-1};
};

} // namespace FEXCore::CPU
