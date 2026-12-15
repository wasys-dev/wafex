// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <mutex>
#include <sys/types.h>

namespace FEXCore::CPU {

// Process-owned endpoint: fork children cannot transact on or shut down the
// owner's connection. A CLONE_VM borrower may use the owner-held shared_ptr
// but must not destroy the shared object from the borrowed process. Child
// launch code owns inherited-descriptor cleanup; this object leaves the
// foreign process's descriptor table untouched.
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
  int AcquireWritable(int FD, std::uint64_t AlignedFileOffset, Lease& Out) noexcept;
  int Release(std::uint64_t Token) noexcept;
  int Flush(std::uint64_t Token) noexcept;
  int FlushFile(int FD) noexcept;
  int BeginFileWrite(int FD) noexcept;
  int BeginFileShrink(int FD, std::uint64_t ExpectedSize) noexcept;
  int EndFileWrite() noexcept;

private:
  // Held across complete request/reply transactions and every SocketFD change.
  std::mutex Mutex;
  void CloseOnFailure() noexcept;
  int AcquireTransaction(std::uint32_t Operation, int FD, std::uint64_t AlignedFileOffset, Lease& Out) noexcept;
  int TokenTransaction(std::uint32_t Operation, std::uint64_t Token) noexcept;
  int StatusTransaction(std::uint32_t Operation, int FD, std::uint64_t Value = 0) noexcept;

  const pid_t OwnerPID;
  int SocketFD {-1};
};

} // namespace FEXCore::CPU
