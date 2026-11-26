// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestNetworkIoctl.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <linux/ethtool.h>
#include <linux/if_tun.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct alignas(8) X64Ifreq {
  std::array<std::byte, 16> Name;
  std::array<std::byte, 24> Union;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(int) == 4);
static_assert(sizeof(short) == 2);
static_assert(SIOCGIFNAME == 0x8910);
static_assert(SIOCGIFINDEX == 0x8933);
static_assert(sizeof(X64Ifreq) == 40);
static_assert(sizeof(struct ifreq) == sizeof(X64Ifreq));
static_assert(offsetof(X64Ifreq, Name) == 0);
static_assert(offsetof(X64Ifreq, Union) == 16);
static_assert(IFNAMSIZ == 16);
static_assert(TUNSETIFF == 0x400454caU);
static_assert(TUNSETPERSIST == 0x400454cbU);
static_assert(TUNSETOWNER == 0x400454ccU);
static_assert(TUNSETGROUP == 0x400454ceU);
static_assert(TUNGETFEATURES == 0x800454cfU);
static_assert(TUNGETIFF == 0x800454d2U);
static_assert(TUNGETSNDBUF == 0x800454d3U);
static_assert(TUNSETSNDBUF == 0x400454d4U);
static_assert(TUNGETVNETHDRSZ == 0x800454d7U);
static_assert(TUNSETVNETHDRSZ == 0x400454d8U);
static_assert(TUNSETQUEUE == 0x400454d9U);

struct X32Ifreq {
  std::array<std::byte, 16> Name;
  std::array<std::byte, 16> Union;
};

static_assert(sizeof(X32Ifreq) == 32);
static_assert(offsetof(X32Ifreq, Name) == 0);
static_assert(offsetof(X32Ifreq, Union) == 16);

constexpr std::size_t MaxEttoolLinkModeWords =
  static_cast<std::size_t>(std::numeric_limits<std::int8_t>::max());
constexpr std::size_t EttoolLinkSettingsMaxSize = sizeof(struct ethtool_link_settings) +
  3 * MaxEttoolLinkModeWords * sizeof(std::uint32_t);
// The pinned kernel stores netdev_features_t in u64 and asserts that its
// feature-word count fits that type. The returned base size tells us the
// actual block count; this is the maximum backing storage the kernel can use.
constexpr std::size_t MaxEttoolFeatureWords = sizeof(std::uint64_t) / sizeof(std::uint32_t);
constexpr std::size_t EttoolGFeaturesMaxSize = sizeof(struct ethtool_gfeatures) +
  MaxEttoolFeatureWords * sizeof(struct ethtool_get_features_block);

struct alignas(8) EttoolQueryBuffer {
  std::array<std::byte, EttoolLinkSettingsMaxSize> Bytes {};
};

static_assert(alignof(EttoolQueryBuffer) == 8);
static_assert(offsetof(EttoolQueryBuffer, Bytes) == 0);
static_assert(sizeof(struct ethtool_link_settings) == 48);
static_assert(offsetof(struct ethtool_link_settings, link_mode_masks_nwords) == 15);
static_assert(offsetof(struct ethtool_link_settings, link_mode_masks) == sizeof(struct ethtool_link_settings));
static_assert(EttoolLinkSettingsMaxSize == 48 + 3 * 127 * sizeof(std::uint32_t));
static_assert(sizeof(struct ethtool_gfeatures) == 8);
static_assert(sizeof(struct ethtool_get_features_block) == 16);
static_assert(MaxEttoolFeatureWords == 2);
static_assert(EttoolGFeaturesMaxSize <= EttoolLinkSettingsMaxSize);
static_assert(sizeof(struct ethtool_value) == 8);
static_assert(sizeof(struct ethtool_cmd) == 44);
static_assert(sizeof(struct ethtool_drvinfo) == 196);
static_assert(sizeof(struct ethtool_coalesce) == 23 * sizeof(std::uint32_t));
static_assert(sizeof(struct ethtool_ringparam) == 9 * sizeof(std::uint32_t));
static_assert(sizeof(struct ethtool_channels) == 9 * sizeof(std::uint32_t));
static_assert(sizeof(struct ethtool_ts_info) == 44);
static_assert(sizeof(struct ethtool_drvinfo) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_cmd) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_value) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_coalesce) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_ringparam) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_channels) <= sizeof(EttoolQueryBuffer::Bytes));
static_assert(sizeof(struct ethtool_ts_info) <= sizeof(EttoolQueryBuffer::Bytes));

#if !defined(SYS_ioctl)
#error "Wasm64 network interface ioctl support requires SYS_ioctl"
#endif

std::uint64_t NegativeErrno(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

void* InvalidHostPointer() noexcept {
  return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
}

bool IsGetterCommand(std::uint32_t Command) noexcept {
  switch (Command) {
  case SIOCGIFNAME:
  case SIOCGIFINDEX:
  case SIOCGIFFLAGS:
  case SIOCGIFMTU:
  case SIOCGIFMETRIC:
  case SIOCGIFTXQLEN:
  case SIOCGIFHWADDR:
  case SIOCGIFADDR:
  case SIOCGIFDSTADDR:
  case SIOCGIFBRDADDR:
  case SIOCGIFNETMASK: return true;
  default: return false;
  }
}

bool IsSetterCommand(std::uint32_t Command) noexcept {
  switch (Command) {
  case SIOCSIFFLAGS:
  case SIOCSIFMTU:
  case SIOCSIFMETRIC:
  case SIOCSIFTXQLEN:
  case SIOCSIFHWADDR:
  case SIOCSIFADDR:
  case SIOCSIFDSTADDR:
  case SIOCSIFBRDADDR:
  case SIOCSIFNETMASK: return true;
  default: return false;
  }
}

bool IsSupportedCommand(std::uint32_t Command) noexcept {
  return IsGetterCommand(Command) || IsSetterCommand(Command);
}

bool IsTunScalarCommand(std::uint32_t Command) noexcept {
  return Command == TUNSETPERSIST || Command == TUNSETOWNER || Command == TUNSETGROUP;
}

bool IsTunIntPointerCommand(std::uint32_t Command) noexcept {
  return Command == TUNGETSNDBUF || Command == TUNSETSNDBUF || Command == TUNGETVNETHDRSZ || Command == TUNSETVNETHDRSZ;
}

bool IsTunCommand(std::uint32_t Command) noexcept {
  return Command == TUNSETIFF || Command == TUNGETIFF || Command == TUNSETQUEUE || Command == TUNGETFEATURES ||
         IsTunIntPointerCommand(Command) || IsTunScalarCommand(Command);
}

enum class EttoolQueryInitStatus {
  Ready,
  Unsupported,
  InvalidNestedPointer,
};

EttoolQueryInitStatus InitializeEttoolQuery(std::uint32_t Command, std::uintptr_t GuestEttoolAddress,
                                             EttoolQueryBuffer& Buffer, std::size_t& Size,
                                             std::int8_t& RequestedLinkModeWords,
                                             std::uint32_t& RequestedFeatureWords) noexcept {
  RequestedLinkModeWords = 0;
  RequestedFeatureWords = 0;
  if (Command == ETHTOOL_GFEATURES) {
    struct ethtool_gfeatures Base {};
    if (FEXWasmCopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }

    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    RequestedFeatureWords = Base.size;
    Size = sizeof(Base);
    return EttoolQueryInitStatus::Ready;
  }

  if (Command == ETHTOOL_GLINKSETTINGS) {
    struct ethtool_link_settings Base {};
    if (FEXWasmCopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }

    // Preserve the originally observed command while retaining the base fields
    // (especially link_mode_masks_nwords) required by the two-phase handshake.
    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    RequestedLinkModeWords = Base.link_mode_masks_nwords;
    Size = sizeof(Base);
    return EttoolQueryInitStatus::Ready;
  }

  switch (Command) {
  case ETHTOOL_GDRVINFO: Size = sizeof(struct ethtool_drvinfo); break;
  case ETHTOOL_GSET: Size = sizeof(struct ethtool_cmd); break;
  case ETHTOOL_GLINK: Size = sizeof(struct ethtool_value); break;
  case ETHTOOL_GCOALESCE: Size = sizeof(struct ethtool_coalesce); break;
  case ETHTOOL_GRINGPARAM: Size = sizeof(struct ethtool_ringparam); break;
  case ETHTOOL_GCHANNELS: Size = sizeof(struct ethtool_channels); break;
  case ETHTOOL_GET_TS_INFO: Size = sizeof(struct ethtool_ts_info); break;
  default: return EttoolQueryInitStatus::Unsupported;
  }
  std::memcpy(Buffer.Bytes.data(), &Command, sizeof(Command));
  return EttoolQueryInitStatus::Ready;
}

bool FinalizeEttoolQuery(std::uint32_t Command, const EttoolQueryBuffer& Buffer,
                         std::int8_t RequestedLinkModeWords, std::uint32_t RequestedFeatureWords,
                         std::size_t& Size) noexcept {
  if (Command == ETHTOOL_GFEATURES) {
    struct ethtool_gfeatures Base {};
    std::memcpy(&Base, Buffer.Bytes.data(), sizeof(Base));
    if (Base.cmd != ETHTOOL_GFEATURES || Base.size == 0 || Base.size > MaxEttoolFeatureWords) {
      return false;
    }

    const std::uint32_t CopiedWords = RequestedFeatureWords < Base.size ? RequestedFeatureWords : Base.size;
    const std::size_t FeaturePayloadBytes = static_cast<std::size_t>(CopiedWords) * sizeof(struct ethtool_get_features_block);
    Size = sizeof(Base) + FeaturePayloadBytes;
    return Size <= Buffer.Bytes.size();
  }

  if (Command != ETHTOOL_GLINKSETTINGS) {
    return true;
  }

  std::uint32_t ReturnedCommand {};
  std::int8_t ReturnedLinkModeWords {};
  std::memcpy(&ReturnedCommand, Buffer.Bytes.data(), sizeof(ReturnedCommand));
  std::memcpy(&ReturnedLinkModeWords,
              Buffer.Bytes.data() + offsetof(struct ethtool_link_settings, link_mode_masks_nwords),
              sizeof(ReturnedLinkModeWords));
  if (ReturnedCommand != ETHTOOL_GLINKSETTINGS) {
    return false;
  }

  if (ReturnedLinkModeWords < 0) {
    if (ReturnedLinkModeWords == std::numeric_limits<std::int8_t>::min()) {
      return false;
    }
    const auto RequiredWords = static_cast<std::size_t>(-static_cast<int>(ReturnedLinkModeWords));
    if (RequiredWords == 0 || RequiredWords > MaxEttoolLinkModeWords ||
        (RequestedLinkModeWords > 0 && RequiredWords == static_cast<std::size_t>(RequestedLinkModeWords))) {
      return false;
    }
    Size = sizeof(struct ethtool_link_settings);
    return true;
  }

  if (ReturnedLinkModeWords == 0 || ReturnedLinkModeWords > static_cast<int>(MaxEttoolLinkModeWords) ||
      RequestedLinkModeWords <= 0 || ReturnedLinkModeWords != RequestedLinkModeWords) {
    return false;
  }

  Size = sizeof(struct ethtool_link_settings) + 3 * static_cast<std::size_t>(ReturnedLinkModeWords) * sizeof(std::uint32_t);
  return Size <= Buffer.Bytes.size();
}

int CopyEttoolQueryToGuest(std::uint32_t Command, std::uintptr_t GuestEttoolAddress,
                           const EttoolQueryBuffer& Buffer, std::size_t Size) noexcept {
  if (Command != ETHTOOL_GFEATURES) {
    return FEXWasmCopyToUser(reinterpret_cast<void*>(GuestEttoolAddress), Buffer.Bytes.data(), Size);
  }

  const std::size_t BaseSize = sizeof(struct ethtool_gfeatures);
  if (Size < BaseSize) {
    return EFAULT;
  }
  const std::size_t FeaturePayloadBytes = Size - BaseSize;
  if (FEXWasmCopyToUserPartial(reinterpret_cast<void*>(GuestEttoolAddress), Buffer.Bytes.data(), BaseSize) != 0) {
    return EFAULT;
  }
  if (FeaturePayloadBytes == 0) {
    return 0;
  }

  if (GuestEttoolAddress > std::numeric_limits<std::uintptr_t>::max() - BaseSize) {
    return EFAULT;
  }
  auto* GuestFeatureAddress = reinterpret_cast<void*>(GuestEttoolAddress + BaseSize);
  const auto* HostFeatureData = Buffer.Bytes.data() + BaseSize;
  return FEXWasmCopyToUserPartial(GuestFeatureAddress, HostFeatureData, FeaturePayloadBytes) == 0 ? 0 : EFAULT;
}

long RawIoctl(std::int32_t FD, std::uint32_t Command, std::uintptr_t Argument) noexcept {
  errno = 0;
  return FEXWasm::HostSyscall(SYS_ioctl, FD, Command, static_cast<long>(Argument));
}

long RawIoctl(std::int32_t FD, std::uint32_t Command, void* Argument) noexcept {
  return RawIoctl(FD, Command, reinterpret_cast<std::uintptr_t>(Argument));
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return NegativeErrno(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

template<typename GuestIfreq>
std::uint64_t RunTunIoctl(std::int32_t FD, std::uint32_t Command, std::uintptr_t GuestArgument) noexcept {
  if (IsTunScalarCommand(Command)) {
    // Linux consumes the third word directly for these _IOW requests.
    // The i386 entry passes its unsigned 32-bit argument, zero-extended here.
    return FinishSyscall(RawIoctl(FD, Command, GuestArgument));
  }

  auto* GuestPointer = reinterpret_cast<void*>(GuestArgument);
  if (Command == TUNGETFEATURES) {
    unsigned int Features {};
    const long Result = RawIoctl(FD, Command, &Features);
    if (Result != 0) {
      return FinishSyscall(Result);
    }
    return FEXWasmCopyToUser(GuestPointer, &Features, sizeof(Features)) == 0 ? 0 : NegativeErrno(EFAULT);
  }

  if (IsTunIntPointerCommand(Command)) {
    const bool IsSetter = Command == TUNSETSNDBUF || Command == TUNSETVNETHDRSZ;
    std::int32_t Value {};
    void* HostArgument = &Value;
    if (IsSetter && FEXWasmCopyFromUser(&Value, GuestPointer, sizeof(Value)) != 0) {
      // The kernel checks that the file is attached before reading the size.
      HostArgument = InvalidHostPointer();
    }
    const long Result = RawIoctl(FD, Command, HostArgument);
    if (Result != 0 || IsSetter) {
      return FinishSyscall(Result);
    }
    // TUNGETSNDBUF uses copy_to_user. TUNGETVNETHDRSZ uses put_user.
    if (Command == TUNGETSNDBUF) {
      return FEXWasmCopyToUserPartial(GuestPointer, &Value, sizeof(Value)) == 0 ? 0 : NegativeErrno(EFAULT);
    }
    return FEXWasmCopyToUser(GuestPointer, &Value, sizeof(Value)) == 0 ? 0 : NegativeErrno(EFAULT);
  }

  // These commands encode a four-byte argument but use the entire ifreq.
  // The i386 prefix has identical layout for the fields used by TUN.
  const bool CopyIn = Command == TUNSETIFF || Command == TUNSETQUEUE;
  X64Ifreq Ifreq {};
  void* HostArgument = &Ifreq;
  if (CopyIn && FEXWasmCopyFromUser(&Ifreq, GuestPointer, sizeof(GuestIfreq)) != 0) {
    // Retain the kernel's fd and ioctl validation order on a bad input.
    HostArgument = InvalidHostPointer();
  }
  const long Result = RawIoctl(FD, Command, HostArgument);
  if (Result != 0 || Command == TUNSETQUEUE) {
    return FinishSyscall(Result);
  }
  // SETIFF returns the assigned name after successfully attaching the file.
  // GETIFF never reads the guest object. For both commands Linux uses
  // copy_to_user, so a fault can leave an already-copied prefix in place.
  return FEXWasmCopyToUserPartial(GuestPointer, &Ifreq, sizeof(GuestIfreq)) == 0 ? 0 : NegativeErrno(EFAULT);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNetworkIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (IsTunCommand(Command)) {
    return RunTunIoctl<X64Ifreq>(FD, Command, GuestArgument);
  }

  X64Ifreq Ifreq {};
  void* HostArgument = InvalidHostPointer();
  // Linux socket ioctls copy the complete x64 ifreq, including the unused
  // union bytes. Keep that shape for both input faults and getter copyout.
  const bool IsEttoolCommand = Command == SIOCETHTOOL;
  if ((IsSupportedCommand(Command) || IsEttoolCommand) &&
      FEXWasmCopyFromUser(&Ifreq, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Ifreq)) == 0) {
    HostArgument = &Ifreq;
  }

  EttoolQueryBuffer EttoolBuffer {};
  std::array<std::byte, sizeof(std::uint64_t)> OriginalEttoolPointer {};
  std::uint64_t GuestEttoolAddress = 0;
  std::uint32_t EttoolCommand = 0;
  std::int8_t RequestedLinkModeWords = 0;
  std::uint32_t RequestedFeatureWords = 0;
  std::size_t EttoolSize = 0;
  bool HasEttoolQuery = false;
  const bool IfreqWasCopied = HostArgument == &Ifreq;
  if (IsEttoolCommand && IfreqWasCopied) {
    std::memcpy(OriginalEttoolPointer.data(), Ifreq.Union.data(), OriginalEttoolPointer.size());
    std::memcpy(&GuestEttoolAddress, OriginalEttoolPointer.data(), sizeof(GuestEttoolAddress));

    if (FEXWasmCopyFromUser(&EttoolCommand, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEttoolAddress)),
                            sizeof(EttoolCommand)) == 0) {
      const auto InitStatus = InitializeEttoolQuery(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                    EttoolBuffer, EttoolSize, RequestedLinkModeWords, RequestedFeatureWords);
      if (InitStatus == EttoolQueryInitStatus::Unsupported) {
        return NegativeErrno(EOPNOTSUPP);
      }
      if (InitStatus == EttoolQueryInitStatus::Ready) {
        const auto HostEttoolPointer = reinterpret_cast<std::uintptr_t>(EttoolBuffer.Bytes.data());
        std::memcpy(Ifreq.Union.data(), &HostEttoolPointer, sizeof(HostEttoolPointer));
        HasEttoolQuery = true;
      } else {
        const auto InvalidPointer = reinterpret_cast<std::uintptr_t>(InvalidHostPointer());
        std::memcpy(Ifreq.Union.data(), &InvalidPointer, sizeof(InvalidPointer));
      }
    } else {
      const auto InvalidPointer = reinterpret_cast<std::uintptr_t>(InvalidHostPointer());
      std::memcpy(Ifreq.Union.data(), &InvalidPointer, sizeof(InvalidPointer));
    }
  }

  const auto Result = RawIoctl(FD, Command, HostArgument);
  const auto GuestResult = FinishSyscall(Result);
  if (Result != 0) {
    return GuestResult;
  }

  if (HasEttoolQuery) {
    if (!FinalizeEttoolQuery(EttoolCommand, EttoolBuffer, RequestedLinkModeWords, RequestedFeatureWords,
                             EttoolSize)) {
      return NegativeErrno(EIO);
    }
    const int EttoolCopyError = CopyEttoolQueryToGuest(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                       EttoolBuffer, EttoolSize);
    if (EttoolCopyError != 0) {
      return NegativeErrno(EFAULT);
    }
    std::memcpy(Ifreq.Union.data(), OriginalEttoolPointer.data(), OriginalEttoolPointer.size());
  } else if (!IsGetterCommand(Command)) {
    return GuestResult;
  }

  const int CopyError = FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Ifreq, sizeof(Ifreq));
  return CopyError == 0 ? GuestResult : NegativeErrno(EFAULT);
}


extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestNetworkIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint32_t GuestArgument) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  const bool IsEttoolCommand = Command == SIOCETHTOOL;
  const bool TunCommand = IsTunCommand(Command);
  if (!IsSupportedCommand(Command) && !IsEttoolCommand && !TunCommand) {
    return NegativeErrno(ENOTTY);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (TunCommand) {
    return RunTunIoctl<X32Ifreq>(FD, Command, GuestArgument);
  }

  X32Ifreq GuestIfreq {};
  X64Ifreq HostIfreq {};
  void* HostArgument = InvalidHostPointer();
  if (FEXWasmCopyFromUser(&GuestIfreq, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(GuestIfreq)) == 0) {
    // Both ABIs place the 16-byte interface name and 16-byte ioctl union at
    // offsets 0 and 16. Zero the host-only union tail and copy the full i386
    // wire object so unused guest bytes survive the kernel round trip.
    std::memcpy(&HostIfreq, &GuestIfreq, sizeof(GuestIfreq));
    HostArgument = &HostIfreq;
  }

  std::uint32_t GuestEttoolAddress = 0;
  std::uint32_t EttoolCommand = 0;
  std::int8_t RequestedLinkModeWords = 0;
  std::uint32_t RequestedFeatureWords = 0;
  EttoolQueryBuffer EttoolBuffer {};
  std::size_t EttoolSize = 0;
  bool HasEttoolQuery = false;
  const bool IfreqWasCopied = HostArgument == &HostIfreq;
  if (IsEttoolCommand && IfreqWasCopied) {
    std::memcpy(&GuestEttoolAddress, GuestIfreq.Union.data(), sizeof(GuestEttoolAddress));

    if (FEXWasmCopyFromUser(&EttoolCommand, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEttoolAddress)),
                            sizeof(EttoolCommand)) == 0) {
      const auto InitStatus = InitializeEttoolQuery(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                    EttoolBuffer, EttoolSize, RequestedLinkModeWords, RequestedFeatureWords);
      if (InitStatus == EttoolQueryInitStatus::Unsupported) {
        return NegativeErrno(EOPNOTSUPP);
      }
      if (InitStatus == EttoolQueryInitStatus::Ready) {
        const auto HostEttoolPointer = reinterpret_cast<std::uintptr_t>(EttoolBuffer.Bytes.data());
        std::memcpy(HostIfreq.Union.data(), &HostEttoolPointer, sizeof(HostEttoolPointer));
        HasEttoolQuery = true;
      } else {
        const auto InvalidPointer = reinterpret_cast<std::uintptr_t>(InvalidHostPointer());
        std::memcpy(HostIfreq.Union.data(), &InvalidPointer, sizeof(InvalidPointer));
      }
    } else {
      const auto InvalidPointer = reinterpret_cast<std::uintptr_t>(InvalidHostPointer());
      std::memcpy(HostIfreq.Union.data(), &InvalidPointer, sizeof(InvalidPointer));
    }
  }

  const auto Result = RawIoctl(FD, Command, HostArgument);
  const auto GuestResult = FinishSyscall(Result);
  if (Result != 0) {
    return GuestResult;
  }

  if (HasEttoolQuery) {
    if (!FinalizeEttoolQuery(EttoolCommand, EttoolBuffer, RequestedLinkModeWords, RequestedFeatureWords,
                             EttoolSize)) {
      return NegativeErrno(EIO);
    }
    const int EttoolCopyError = CopyEttoolQueryToGuest(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                       EttoolBuffer, EttoolSize);
    if (EttoolCopyError != 0) {
      return NegativeErrno(EFAULT);
    }
    // The host ioctl saw an eight-byte host pointer in the union. Restore the
    // complete guest union before copying the 32-byte ifreq back, including
    // bytes beyond the i386 pointer field.
    std::memcpy(HostIfreq.Union.data(), GuestIfreq.Union.data(), GuestIfreq.Union.size());
  } else if (!IsGetterCommand(Command)) {
    return GuestResult;
  }

  // Setters consume the converted host ifreq but do not copy it back to the
  // guest. Getters return the fixed 32-byte i386 wire layout.
  if (!IsGetterCommand(Command)) {
    return GuestResult;
  }

  const int CopyError = FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &HostIfreq, sizeof(GuestIfreq));
  return CopyError == 0 ? GuestResult : NegativeErrno(EFAULT);
}
