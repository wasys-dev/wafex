// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedFileLeaseConnection.h"

#include "Tools/LinuxEmulation/SharedFileLeaseTransport.h"
#include "Tools/LinuxEmulation/SharedFileLeases.h"

#include <cerrno>
#include <cstdint>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {

class ReceivedFile final {
public:
  explicit ReceivedFile(int File) noexcept
    : FileFD {File} {}

  ~ReceivedFile() {
    Close();
  }

  ReceivedFile(const ReceivedFile&) = delete;
  ReceivedFile& operator=(const ReceivedFile&) = delete;

  [[nodiscard]] int Get() const noexcept {
    return FileFD;
  }

  void Close() noexcept {
    if (FileFD >= 0) {
      const int SavedErrno = errno;
      const int File = FileFD;
      FileFD = -1;
      (void)::close(File);
      errno = SavedErrno;
    }
  }

private:
  int FileFD;
};

std::int32_t ReplyStatus(int Result) noexcept {
  if (Result > 0) return -EPROTO;
  return static_cast<std::int32_t>(Result);
}

} // namespace

WasmSharedFileLeaseConnection::WasmSharedFileLeaseConnection(WasmSharedFileLeases& Registry_, std::uint64_t Owner_,
                                                             int Socket_) noexcept
  : Registry {&Registry_}
  , Owner {Owner_}
  , SocketFD {Socket_} {}

WasmSharedFileLeaseConnection::~WasmSharedFileLeaseConnection() {
  CloseSocket();
}

void WasmSharedFileLeaseConnection::CloseSocket() noexcept {
  if (SocketFD >= 0) {
    const int SavedErrno = errno;
    const int Socket = SocketFD;
    SocketFD = -1;
    (void)::close(Socket);
    errno = SavedErrno;
  }
}

int WasmSharedFileLeaseConnection::Socket() const noexcept {
  return SocketFD;
}

void WasmSharedFileLeaseConnection::ReclaimAfterOwnerExit() noexcept {
  CloseSocket();
  if (Registry) {
    Registry->ReleaseOwner(Owner);
  }
  Registry = nullptr;
}

int WasmSharedFileLeaseConnection::ServeOne() noexcept {
  if (!Registry || SocketFD < 0) {
    CloseSocket();
    return -ENOTCONN;
  }

  SharedFileRequest Request {};
  int File = -1;
  const int ReceiveResult = ReceiveSharedFileRequest(SocketFD, Request, File);
  ReceivedFile Received {File};
  if (ReceiveResult == 0) {
    CloseSocket();
    return 0;
  }
  if (ReceiveResult < 0) {
    CloseSocket();
    return ReceiveResult;
  }
  if (ReceiveResult != 1) {
    CloseSocket();
    return -EPROTO;
  }

  SharedFileReply Reply {};
  switch (Request.Operation) {
  case SharedFileBeginFileShrink: {
    if (Received.Get() < 0) {
      Reply.Status = -EBADF;
      break;
    }
    const int Result = Registry->BeginFileShrink(Owner, Received.Get(), Request.Value);
    Received.Close();
    Reply.Status = ReplyStatus(Result);
    break;
  }
  case SharedFileBeginFileWrite: {
    if (Received.Get() < 0) {
      Reply.Status = -EBADF;
      break;
    }
    const int Result = Registry->BeginFileWrite(Owner, Received.Get());
    Received.Close();
    Reply.Status = ReplyStatus(Result);
    break;
  }
  case SharedFileFlushFile: {
    if (Received.Get() < 0) {
      Reply.Status = -EBADF;
      break;
    }
    const int Result = Registry->FlushFile(Received.Get());
    Received.Close();
    Reply.Status = ReplyStatus(Result);
    break;
  }
  case SharedFileAcquire:
  case SharedFileAcquireWritable: {
    if (Received.Get() < 0) {
      Reply.Status = -EBADF;
      break;
    }
    WasmSharedFileLeases::Lease Lease {};
    const int Result = Request.Operation == SharedFileAcquireWritable ? Registry->AcquireWritable(Owner, Received.Get(), Request.Value, Lease)
                                                                     : Registry->Acquire(Owner, Received.Get(), Request.Value, Lease);
    // ReceiveSharedFileRequest transfers ownership of an acquired descriptor
    // to this connection handler. Close it after every registry result.
    Received.Close();
    Reply.Status = ReplyStatus(Result);
    if (Reply.Status == 0) {
      Reply.ValidBytes = Lease.ValidBytes;
      Reply.Token = Lease.Token;
      Reply.SharedOffset = Lease.SharedOffset;
    }
    break;
  }
  case SharedFileRelease:
  case SharedFileFlush:
    if (Received.Get() >= 0) {
      Received.Close();
      Reply.Status = -EPROTO;
      break;
    }
    Reply.Status = ReplyStatus(Request.Operation == SharedFileFlush ? Registry->Flush(Owner, Request.Value)
                                                                    : Registry->Release(Owner, Request.Value));
    break;
  case SharedFileEndFileWrite:
    if (Received.Get() >= 0) {
      Received.Close();
      Reply.Status = -EPROTO;
      break;
    }
    Reply.Status = ReplyStatus(Registry->EndFileWrite(Owner));
    break;
  default:
    // The transport parser rejects unknown operations before returning a
    // request, but retain a safe reply if that contract is ever widened.
    Received.Close();
    Reply.Status = -EINVAL;
    break;
  }

  const int SendResult = SendSharedFileReply(SocketFD, Reply);
  if (SendResult != 0) {
    CloseSocket();
    return SendResult < 0 ? SendResult : -EPROTO;
  }
  return 1;
}

} // namespace FEXCore::CPU
