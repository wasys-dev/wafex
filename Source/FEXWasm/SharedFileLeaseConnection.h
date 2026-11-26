// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU {

class WasmSharedFileLeases;

// Serve one private shared-file lease protocol request for a single owner.
// The connection takes ownership of Socket and releases every lease for Owner
// when it closes, reaches EOF, or encounters a transport failure.
class WasmSharedFileLeaseConnection final {
public:
  WasmSharedFileLeaseConnection(WasmSharedFileLeases& Registry, std::uint64_t Owner, int Socket) noexcept;
  ~WasmSharedFileLeaseConnection();

  WasmSharedFileLeaseConnection(const WasmSharedFileLeaseConnection&) = delete;
  WasmSharedFileLeaseConnection& operator=(const WasmSharedFileLeaseConnection&) = delete;
  WasmSharedFileLeaseConnection(WasmSharedFileLeaseConnection&&) = delete;
  WasmSharedFileLeaseConnection& operator=(WasmSharedFileLeaseConnection&&) = delete;

  // Returns one after replying to a request, zero on peer EOF, or a negative
  // errno on transport failure. EOF and transport failures close the socket
  // and release the owner's leases immediately.
  [[nodiscard]] int ServeOne() noexcept;

  // The caller may use this descriptor in its poll loop. It becomes -1 once
  // the connection is closed.
  [[nodiscard]] int Socket() const noexcept;

private:
  void Close() noexcept;

  WasmSharedFileLeases* Registry;
  std::uint64_t Owner;
  int SocketFD;
};

} // namespace FEXCore::CPU
