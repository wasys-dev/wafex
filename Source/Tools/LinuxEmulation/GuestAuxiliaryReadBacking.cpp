// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAuxiliaryReadBacking.h"

#include "Tools/LinuxEmulation/SharedFileLeaseClient.h"
#include "Tools/LinuxEmulation/SharedMemoryAccess.h"

#include <cerrno>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

namespace FEXCore::CPU {
namespace {
  constexpr std::uint64_t GuestPageSize = 4096;

  bool IsSupportedAtomicWidth(std::uint32_t Width) noexcept {
    return Width == 1 || Width == 2 || Width == 4 || Width == 8;
  }

  int ErrnoFromResult(int Result) noexcept {
    if (Result >= 0) {
      return EIO;
    }
    const auto Error = -static_cast<std::int64_t>(Result);
    return Error > std::numeric_limits<int>::max() ? EIO : static_cast<int>(Error);
  }

  class LeaseReleaseGuard final {
  public:
    LeaseReleaseGuard(WasmSharedFileLeaseClient* Client, std::uint64_t Token) noexcept
      : Client {Client}
      , Token {Token}
      , Active {Client != nullptr && Token != 0} {}

    ~LeaseReleaseGuard() noexcept {
      if (Active) {
        const int SavedErrno = errno;
        (void)Client->Release(Token);
        errno = SavedErrno;
      }
    }

    LeaseReleaseGuard(const LeaseReleaseGuard&) = delete;
    LeaseReleaseGuard& operator=(const LeaseReleaseGuard&) = delete;

    void Dismiss() noexcept {
      Active = false;
    }

  private:
    WasmSharedFileLeaseClient* Client;
    std::uint64_t Token;
    bool Active;
  };

  class AuxiliaryReadBacking final : public WasmGuestAuxiliaryReadBacking {
  public:
    AuxiliaryReadBacking(std::shared_ptr<WasmSharedMemoryAccess> Memory,
                         std::shared_ptr<WasmSharedFileLeaseClient> Client, std::uint64_t Token,
                         std::uint64_t SharedOffset, bool Writable) noexcept
      : Memory {std::move(Memory)}
      , Client {std::move(Client)}
      , Token {Token}
      , SharedOffset {SharedOffset}
      , Writable {Writable} {}

    ~AuxiliaryReadBacking() noexcept override {
      const int SavedErrno = errno;
      (void)Client->Release(Token);
      errno = SavedErrno;
    }

    bool Contains(std::uint64_t Offset, std::uint64_t Length) const noexcept override {
      if (!Memory || Offset < SharedOffset) {
        return false;
      }

      const std::uint64_t PageOffset = Offset - SharedOffset;
      if (PageOffset > GuestPageSize || Length > GuestPageSize - PageOffset) {
        return false;
      }

      const std::uint64_t Capacity = Memory->Capacity();
      return Offset <= Capacity && Length <= Capacity - Offset;
    }

    int Read(std::uint64_t Offset, std::span<std::byte> Out) const noexcept override {
      if (!Contains(Offset, static_cast<std::uint64_t>(Out.size()))) {
        return -EFAULT;
      }
      if (Out.empty()) {
        return 0;
      }
      return Memory->Read(Offset, Out);
    }

    bool IsWritable() const noexcept override {
      return Writable;
    }

    int Write(std::uint64_t Offset, std::span<const std::byte> In) const noexcept override {
      if (!Writable) {
        return -EACCES;
      }
      if (!Contains(Offset, static_cast<std::uint64_t>(In.size()))) {
        return -EFAULT;
      }
      if (In.empty()) {
        return 0;
      }
      return Memory->Write(Offset, In);
    }

    int LoadAtomic(std::uint64_t Offset, std::uint32_t Width, std::uint64_t& Value) const noexcept override {
      if (!Writable) {
        return -EACCES;
      }
      if (!IsSupportedAtomicWidth(Width) || Offset % Width != 0) {
        return -EINVAL;
      }
      if (!Contains(Offset, Width)) {
        return -EFAULT;
      }

      std::uint64_t Loaded {};
      const int Result = Memory->LoadAtomic(Offset, Width, Loaded);
      if (Result != 0) {
        return Result;
      }
      Value = Loaded;
      return 0;
    }

    int CompareExchangeAtomic(std::uint64_t Offset, std::uint32_t Width, std::uint64_t Expected,
                              std::uint64_t Desired, std::uint64_t& Observed) const noexcept override {
      if (!Writable) {
        return -EACCES;
      }
      if (!IsSupportedAtomicWidth(Width) || Offset % Width != 0) {
        return -EINVAL;
      }
      if (!Contains(Offset, Width)) {
        return -EFAULT;
      }

      std::uint64_t Previous {};
      const int Result = Memory->CompareExchangeAtomic(Offset, Width, Expected, Desired, Previous);
      if (Result != 0) {
        return Result;
      }
      Observed = Previous;
      return 0;
    }

    int Flush() const noexcept override {
      if (!Writable) {
        return -EOPNOTSUPP;
      }
      return Client->Flush(Token);
    }

  private:
    std::shared_ptr<WasmSharedMemoryAccess> Memory;
    std::shared_ptr<WasmSharedFileLeaseClient> Client;
    std::uint64_t Token;
    std::uint64_t SharedOffset;
    bool Writable;
  };
} // namespace

std::shared_ptr<const WasmGuestAuxiliaryReadBacking> WasmGuestAuxiliaryReadBacking::Acquire(
  std::shared_ptr<WasmSharedMemoryAccess> Memory, std::shared_ptr<WasmSharedFileLeaseClient> Client, int FD,
  std::uint64_t FileOffset, std::uint64_t& SharedOffset, bool Writable) noexcept {
  if (!Memory || !Client) {
    errno = EINVAL;
    return {};
  }
  if (FD < 0) {
    errno = EBADF;
    return {};
  }

  WasmSharedFileLeaseClient::Lease Lease {};
  const int AcquireResult = Writable ? Client->AcquireWritable(FD, FileOffset, Lease) : Client->Acquire(FD, FileOffset, Lease);
  if (AcquireResult != 0) {
    errno = ErrnoFromResult(AcquireResult);
    return {};
  }

  LeaseReleaseGuard ReleaseOnFailure {Client.get(), Lease.Token};
  if (Lease.Token == 0 || Lease.ValidBytes == 0 || Lease.ValidBytes > GuestPageSize ||
      (Lease.SharedOffset & (GuestPageSize - 1)) != 0) {
    errno = EPROTO;
    return {};
  }
  if (Lease.SharedOffset > std::numeric_limits<std::uint64_t>::max() - GuestPageSize) {
    errno = EOVERFLOW;
    return {};
  }
  if (Lease.SharedOffset + GuestPageSize > Memory->Capacity()) {
    errno = EFAULT;
    return {};
  }

  std::shared_ptr<AuxiliaryReadBacking> Backing;
  try {
    Backing = std::make_shared<AuxiliaryReadBacking>(Memory, Client, Lease.Token, Lease.SharedOffset, Writable);
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  } catch (const std::length_error&) {
    errno = ENOMEM;
    return {};
  }

  std::shared_ptr<const WasmGuestAuxiliaryReadBacking> Result {std::move(Backing)};
  ReleaseOnFailure.Dismiss();
  SharedOffset = Lease.SharedOffset;
  return Result;
}

} // namespace FEXCore::CPU
