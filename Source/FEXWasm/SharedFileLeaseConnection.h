// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU {

class WasmSharedFileLeases;

// Serve one private shared-file lease protocol request for a single owner.
// The connection takes ownership of Socket, but socket lifetime does not
// control lease lifetime: guest mappings may still read leased offsets after
// EOF, a protocol failure, or destruction of this connection.
// The caller serializes ServeOne and reclaim operations for the shared registry.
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
  // immediately without releasing the owner's leases.
  [[nodiscard]] int ServeOne() noexcept;

  // The caller may use this descriptor in its poll loop. It becomes -1 once
  // the connection is closed.
  [[nodiscard]] int Socket() const noexcept;

  // Call after the owner has stopped all execution which could read the
  // auxiliary offsets. It is safe after EOF/protocol failure and idempotent.
  // The caller serializes this with ServeOne and other registry operations.
  void ReclaimAfterOwnerExit() noexcept;

private:
  void CloseSocket() noexcept;

  WasmSharedFileLeases* Registry;
  std::uint64_t Owner;
  int SocketFD;
};

} // namespace FEXCore::CPU
