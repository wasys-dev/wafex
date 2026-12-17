// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedFileLeaseClient.h"

#include "Tools/LinuxEmulation/SharedFileLeaseTransport.h"

#include <cerrno>
#include <limits>
#include <sys/socket.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {
  constexpr std::uint32_t GuestPageSize = 4096;

  bool HasLeaseFields(const SharedFileReply& Reply) noexcept {
    return Reply.ValidBytes != 0 || Reply.Token != 0 || Reply.SharedOffset != 0;
  }

  int ReceiveReply(int Socket, SharedFileReply& Reply) noexcept {
    const int Result = ReceiveSharedFileReply(Socket, Reply);
    if (Result == 1) {
      return 0;
    }
    return Result < 0 ? Result : -ECONNRESET;
  }
} // namespace

WasmSharedFileLeaseClient::WasmSharedFileLeaseClient(int Socket) noexcept
  : OwnerPID {::getpid()}
  , SocketFD {Socket} {}

WasmSharedFileLeaseClient::~WasmSharedFileLeaseClient() {
  if (::getpid() != OwnerPID) {
    // Do not lock or touch an inherited descriptor: it may have been recycled
    // in a copied table or may be shared by CLONE_FILES. The child launcher
    // handles descriptor-table cleanup; process exit closes untouched copies.
    return;
  }

  std::lock_guard Lock {Mutex};
  if (SocketFD >= 0) {
    const int SavedErrno = errno;
    const int Socket = SocketFD;
    SocketFD = -1;
    (void)::close(Socket);
    errno = SavedErrno;
  }
}

void WasmSharedFileLeaseClient::CloseOnFailure() noexcept {
  // Acquire and token transactions hold Mutex across the complete request/reply.
  if (SocketFD < 0) {
    return;
  }
  const int Socket = SocketFD;
  SocketFD = -1;
  (void)::shutdown(Socket, SHUT_RDWR);
  (void)::close(Socket);
}

int WasmSharedFileLeaseClient::Acquire(int FD, std::uint64_t AlignedFileOffset, Lease& Out) noexcept {
  return AcquireTransaction(SharedFileAcquire, FD, AlignedFileOffset, Out);
}

int WasmSharedFileLeaseClient::AcquireWritable(int FD, std::uint64_t AlignedFileOffset, Lease& Out) noexcept {
  return AcquireTransaction(SharedFileAcquireWritable, FD, AlignedFileOffset, Out);
}

int WasmSharedFileLeaseClient::AcquireTransaction(std::uint32_t Operation, int FD,
                                                  std::uint64_t AlignedFileOffset, Lease& Out) noexcept {
  if (::getpid() != OwnerPID) {
    return -ENOTCONN;
  }
  std::lock_guard Lock {Mutex};
  if (SocketFD < 0) {
    return -ENOTCONN;
  }
  if (FD < 0) {
    return -EBADF;
  }
  if ((AlignedFileOffset & (GuestPageSize - 1)) != 0) {
    return -EINVAL;
  }

  const SharedFileRequest Request {Operation, 0, AlignedFileOffset};
  const int SendResult = SendSharedFileRequest(SocketFD, Request, FD);
  if (SendResult != 0) {
    CloseOnFailure();
    return SendResult < 0 ? SendResult : -EPROTO;
  }

  SharedFileReply Reply {};
  const int ReceiveResult = ReceiveReply(SocketFD, Reply);
  if (ReceiveResult != 0) {
    CloseOnFailure();
    return ReceiveResult;
  }
  if (Reply.Status > 0) {
    CloseOnFailure();
    return -EPROTO;
  }
  if (Reply.Status < 0) {
    if (HasLeaseFields(Reply)) {
      CloseOnFailure();
      return -EPROTO;
    }
    return Reply.Status;
  }
  if (Reply.ValidBytes == 0 || Reply.ValidBytes > GuestPageSize || Reply.Token == 0 ||
      (Reply.SharedOffset & (GuestPageSize - 1)) != 0) {
    CloseOnFailure();
    return -EPROTO;
  }

  const Lease Acquired {Reply.Token, Reply.SharedOffset, Reply.ValidBytes};
  Out = Acquired;
  return 0;
}

int WasmSharedFileLeaseClient::Release(std::uint64_t Token) noexcept {
  return TokenTransaction(SharedFileRelease, Token);
}

int WasmSharedFileLeaseClient::Flush(std::uint64_t Token) noexcept {
  return TokenTransaction(SharedFileFlush, Token);
}

int WasmSharedFileLeaseClient::FlushFile(int FD) noexcept {
  return StatusTransaction(SharedFileFlushFile, FD);
}

int WasmSharedFileLeaseClient::BeginFileWrite(int FD) noexcept {
  return StatusTransaction(SharedFileBeginFileWrite, FD);
}

int WasmSharedFileLeaseClient::BeginFileShrink(int FD, std::uint64_t ExpectedSize) noexcept {
  return StatusTransaction(SharedFileBeginFileShrink, FD, ExpectedSize);
}

int WasmSharedFileLeaseClient::EndFileWrite() noexcept {
  return StatusTransaction(SharedFileEndFileWrite, -1);
}

int WasmSharedFileLeaseClient::StatusTransaction(std::uint32_t Operation, int FD, std::uint64_t Value) noexcept {
  if (::getpid() != OwnerPID) {
    return -ENOTCONN;
  }
  std::lock_guard Lock {Mutex};
  if (SocketFD < 0) {
    return -ENOTCONN;
  }
  const bool SendsFile = Operation == SharedFileFlushFile || Operation == SharedFileBeginFileWrite;
  const bool BeginsFileShrink = Operation == SharedFileBeginFileShrink;
  const bool EndsFileWrite = Operation == SharedFileEndFileWrite;
  if (!SendsFile && !BeginsFileShrink && !EndsFileWrite) {
    return -EINVAL;
  }
  if ((SendsFile || BeginsFileShrink) && FD < 0) {
    return -EBADF;
  }
  if (EndsFileWrite && FD != -1) {
    return -EINVAL;
  }
  if (BeginsFileShrink &&
      (Value == 0 || Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
    return -EINVAL;
  }

  const SharedFileRequest Request {Operation, 0, Value};
  const int SendResult = SendSharedFileRequest(SocketFD, Request, (SendsFile || BeginsFileShrink) ? FD : -1);
  if (SendResult != 0) {
    CloseOnFailure();
    return SendResult < 0 ? SendResult : -EPROTO;
  }

  SharedFileReply Reply {};
  const int ReceiveResult = ReceiveReply(SocketFD, Reply);
  if (ReceiveResult != 0) {
    CloseOnFailure();
    return ReceiveResult;
  }
  if (Reply.Status > 0 || HasLeaseFields(Reply)) {
    CloseOnFailure();
    return -EPROTO;
  }
  return Reply.Status;
}

int WasmSharedFileLeaseClient::TokenTransaction(std::uint32_t Operation, std::uint64_t Token) noexcept {
  if (::getpid() != OwnerPID) {
    return -ENOTCONN;
  }
  std::lock_guard Lock {Mutex};
  if (SocketFD < 0) {
    return -ENOTCONN;
  }
  if (Token == 0) {
    return -EINVAL;
  }

  const SharedFileRequest Request {Operation, 0, Token};
  const int SendResult = SendSharedFileRequest(SocketFD, Request);
  if (SendResult != 0) {
    CloseOnFailure();
    return SendResult < 0 ? SendResult : -EPROTO;
  }

  SharedFileReply Reply {};
  const int ReceiveResult = ReceiveReply(SocketFD, Reply);
  if (ReceiveResult != 0) {
    CloseOnFailure();
    return ReceiveResult;
  }
  if (Reply.Status > 0 || HasLeaseFields(Reply)) {
    CloseOnFailure();
    return -EPROTO;
  }
  return Reply.Status;
}

} // namespace FEXCore::CPU
