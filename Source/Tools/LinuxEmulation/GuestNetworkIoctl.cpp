// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestNetworkIoctl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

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
constexpr std::size_t MaxEttoolFeatureStrings = MaxEttoolFeatureWords * 32;
constexpr std::size_t EttoolSSetInfoMaxSize = sizeof(struct ethtool_sset_info) + 64 * sizeof(std::uint32_t);
constexpr std::size_t EttoolGStringsMaxSize = sizeof(struct ethtool_gstrings) + MaxEttoolFeatureStrings * ETH_GSTRING_LEN;
constexpr std::size_t EttoolQueryMaxSize = EttoolLinkSettingsMaxSize > EttoolGStringsMaxSize ?
  EttoolLinkSettingsMaxSize : EttoolGStringsMaxSize;

struct alignas(8) EttoolQueryBuffer {
  std::array<std::byte, EttoolQueryMaxSize> Bytes {};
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
static_assert(sizeof(struct ethtool_sset_info) == 16);
static_assert(offsetof(struct ethtool_sset_info, data) == sizeof(struct ethtool_sset_info));
static_assert(sizeof(struct ethtool_gstrings) == 12);
static_assert(offsetof(struct ethtool_gstrings, data) == sizeof(struct ethtool_gstrings));
static_assert(ETH_GSTRING_LEN == 32);
static_assert(EttoolSSetInfoMaxSize <= EttoolQueryMaxSize);
static_assert(EttoolGStringsMaxSize <= EttoolQueryMaxSize);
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

bool GuestRangeFits(std::uintptr_t Address, std::size_t Size) noexcept {
  return Address != 0 && Size <= std::numeric_limits<std::uintptr_t>::max() - Address;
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

struct EttoolQueryInput {
  std::int8_t RequestedLinkModeWords {};
  std::uint32_t RequestedFeatureWords {};
  std::uint64_t RequestedStringSetMask {};
};

EttoolQueryInitStatus InitializeEttoolQuery(std::uint32_t Command, std::uintptr_t GuestEttoolAddress,
                                             EttoolQueryBuffer& Buffer, std::size_t& Size,
                                             EttoolQueryInput& Input) noexcept {
  Input = {};
  if (Command == ETHTOOL_GSSET_INFO) {
    struct ethtool_sset_info Base {};
    if (Wasm64CopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }

    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    Input.RequestedStringSetMask = Base.sset_mask;
    Size = sizeof(Base);
    return EttoolQueryInitStatus::Ready;
  }

  if (Command == ETHTOOL_GSTRINGS) {
    struct ethtool_gstrings Base {};
    if (Wasm64CopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }
    if (Base.string_set != ETH_SS_FEATURES) {
      return EttoolQueryInitStatus::Unsupported;
    }

    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    Size = sizeof(Base);
    return EttoolQueryInitStatus::Ready;
  }

  if (Command == ETHTOOL_GFEATURES) {
    struct ethtool_gfeatures Base {};
    if (Wasm64CopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }

    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    Input.RequestedFeatureWords = Base.size;
    Size = sizeof(Base);
    return EttoolQueryInitStatus::Ready;
  }

  if (Command == ETHTOOL_GLINKSETTINGS) {
    struct ethtool_link_settings Base {};
    if (Wasm64CopyFromUser(&Base, reinterpret_cast<const void*>(GuestEttoolAddress), sizeof(Base)) != 0) {
      return EttoolQueryInitStatus::InvalidNestedPointer;
    }

    // Preserve the originally observed command while retaining the base fields
    // (especially link_mode_masks_nwords) required by the two-phase handshake.
    Base.cmd = Command;
    std::memcpy(Buffer.Bytes.data(), &Base, sizeof(Base));
    Input.RequestedLinkModeWords = Base.link_mode_masks_nwords;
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
                         const EttoolQueryInput& Input, std::size_t& Size) noexcept {
  if (Command == ETHTOOL_GSSET_INFO) {
    struct ethtool_sset_info Base {};
    std::memcpy(&Base, Buffer.Bytes.data(), sizeof(Base));
    if (Input.RequestedStringSetMask == 0) {
      // The kernel returns without copying anything when the input mask is zero.
      Size = 0;
      return true;
    }
    if (Base.cmd != ETHTOOL_GSSET_INFO || (Base.sset_mask & ~Input.RequestedStringSetMask) != 0) {
      return false;
    }

    const auto SupportedSetCount = static_cast<std::size_t>(__builtin_popcountll(Base.sset_mask));
    Size = sizeof(Base) + SupportedSetCount * sizeof(std::uint32_t);
    return Size <= Buffer.Bytes.size();
  }

  if (Command == ETHTOOL_GSTRINGS) {
    struct ethtool_gstrings Base {};
    std::memcpy(&Base, Buffer.Bytes.data(), sizeof(Base));
    if (Base.cmd != ETHTOOL_GSTRINGS || Base.string_set != ETH_SS_FEATURES ||
        Base.len > MaxEttoolFeatureStrings) {
      return false;
    }

    Size = sizeof(Base) + static_cast<std::size_t>(Base.len) * ETH_GSTRING_LEN;
    return Size <= Buffer.Bytes.size();
  }

  if (Command == ETHTOOL_GFEATURES) {
    struct ethtool_gfeatures Base {};
    std::memcpy(&Base, Buffer.Bytes.data(), sizeof(Base));
    if (Base.cmd != ETHTOOL_GFEATURES || Base.size == 0 || Base.size > MaxEttoolFeatureWords) {
      return false;
    }

    const std::uint32_t CopiedWords = Input.RequestedFeatureWords < Base.size ? Input.RequestedFeatureWords : Base.size;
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
        (Input.RequestedLinkModeWords > 0 && RequiredWords == static_cast<std::size_t>(Input.RequestedLinkModeWords))) {
      return false;
    }
    Size = sizeof(struct ethtool_link_settings);
    return true;
  }

  if (ReturnedLinkModeWords == 0 || ReturnedLinkModeWords > static_cast<int>(MaxEttoolLinkModeWords) ||
      Input.RequestedLinkModeWords <= 0 || ReturnedLinkModeWords != Input.RequestedLinkModeWords) {
    return false;
  }

  Size = sizeof(struct ethtool_link_settings) + 3 * static_cast<std::size_t>(ReturnedLinkModeWords) * sizeof(std::uint32_t);
  return Size <= Buffer.Bytes.size();
}

int CopyEttoolQueryToGuest(std::uint32_t Command, std::uintptr_t GuestEttoolAddress,
                           const EttoolQueryBuffer& Buffer, std::size_t Size) noexcept {
  std::size_t BaseSize = 0;
  if (Command == ETHTOOL_GFEATURES) {
    BaseSize = sizeof(struct ethtool_gfeatures);
  } else if (Command == ETHTOOL_GSSET_INFO) {
    BaseSize = sizeof(struct ethtool_sset_info);
  } else if (Command == ETHTOOL_GSTRINGS) {
    BaseSize = sizeof(struct ethtool_gstrings);
  } else {
    if (!GuestRangeFits(GuestEttoolAddress, Size)) {
      return EFAULT;
    }
    return Wasm64CopyToUser(reinterpret_cast<void*>(GuestEttoolAddress), Buffer.Bytes.data(), Size);
  }

  if (Size == 0) {
    return 0;
  }
  if (Size < BaseSize) {
    return EFAULT;
  }
  if (!GuestRangeFits(GuestEttoolAddress, Size) ||
      Wasm64CopyToUserPartial(reinterpret_cast<void*>(GuestEttoolAddress), Buffer.Bytes.data(), BaseSize) != 0) {
    return EFAULT;
  }
  const std::size_t PayloadBytes = Size - BaseSize;
  if (PayloadBytes == 0) {
    return 0;
  }

  if (GuestEttoolAddress > std::numeric_limits<std::uintptr_t>::max() - BaseSize) {
    return EFAULT;
  }
  auto* GuestPayloadAddress = reinterpret_cast<void*>(GuestEttoolAddress + BaseSize);
  const auto* HostPayload = Buffer.Bytes.data() + BaseSize;
  return Wasm64CopyToUserPartial(GuestPayloadAddress, HostPayload, PayloadBytes) == 0 ? 0 : EFAULT;
}

long RawIoctl(std::int32_t FD, std::uint32_t Command, std::uintptr_t Argument) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_ioctl, FD, Command, static_cast<long>(Argument));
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
  if (FD < 0) {
    return NegativeErrno(EBADF);
  }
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
    return GuestRangeFits(GuestArgument, sizeof(Features)) &&
               Wasm64CopyToUser(GuestPointer, &Features, sizeof(Features)) == 0
             ? 0
             : NegativeErrno(EFAULT);
  }

  if (IsTunIntPointerCommand(Command)) {
    const bool IsSetter = Command == TUNSETSNDBUF || Command == TUNSETVNETHDRSZ;
    std::int32_t Value {};
    void* HostArgument = &Value;
    if (IsSetter && (!GuestRangeFits(GuestArgument, sizeof(Value)) ||
                     Wasm64CopyFromUser(&Value, GuestPointer, sizeof(Value)) != 0)) {
      // The kernel checks that the file is attached before reading the size.
      HostArgument = InvalidHostPointer();
    }
    const long Result = RawIoctl(FD, Command, HostArgument);
    if (Result != 0 || IsSetter) {
      return FinishSyscall(Result);
    }
    if (!GuestRangeFits(GuestArgument, sizeof(Value))) {
      return NegativeErrno(EFAULT);
    }
    // TUNGETSNDBUF uses copy_to_user. TUNGETVNETHDRSZ uses put_user.
    if (Command == TUNGETSNDBUF) {
      return Wasm64CopyToUserPartial(GuestPointer, &Value, sizeof(Value)) == 0 ? 0 : NegativeErrno(EFAULT);
    }
    return Wasm64CopyToUser(GuestPointer, &Value, sizeof(Value)) == 0 ? 0 : NegativeErrno(EFAULT);
  }

  // These commands encode a four-byte argument but use the entire ifreq.
  // The i386 prefix has identical layout for the fields used by TUN.
  const bool CopyIn = Command == TUNSETIFF || Command == TUNSETQUEUE;
  X64Ifreq Ifreq {};
  void* HostArgument = &Ifreq;
  if (CopyIn && (!GuestRangeFits(GuestArgument, sizeof(GuestIfreq)) ||
                 Wasm64CopyFromUser(&Ifreq, GuestPointer, sizeof(GuestIfreq)) != 0)) {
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
  return GuestRangeFits(GuestArgument, sizeof(GuestIfreq)) &&
             Wasm64CopyToUserPartial(GuestPointer, &Ifreq, sizeof(GuestIfreq)) == 0
           ? 0
           : NegativeErrno(EFAULT);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestNetworkIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint64_t GuestArgument) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  if (FD < 0) {
    return NegativeErrno(EBADF);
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
      GuestArgument <= std::numeric_limits<std::uintptr_t>::max() &&
      GuestRangeFits(static_cast<std::uintptr_t>(GuestArgument), sizeof(Ifreq)) &&
      Wasm64CopyFromUser(&Ifreq, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(Ifreq)) == 0) {
    HostArgument = &Ifreq;
  }

  EttoolQueryBuffer EttoolBuffer {};
  std::array<std::byte, sizeof(std::uint64_t)> OriginalEttoolPointer {};
  std::uint64_t GuestEttoolAddress = 0;
  std::uint32_t EttoolCommand = 0;
  EttoolQueryInput EttoolInput {};
  std::size_t EttoolSize = 0;
  bool HasEttoolQuery = false;
  const bool IfreqWasCopied = HostArgument == &Ifreq;
  if (IsEttoolCommand && IfreqWasCopied) {
    std::memcpy(OriginalEttoolPointer.data(), Ifreq.Union.data(), OriginalEttoolPointer.size());
    std::memcpy(&GuestEttoolAddress, OriginalEttoolPointer.data(), sizeof(GuestEttoolAddress));

    if (Wasm64CopyFromUser(&EttoolCommand, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEttoolAddress)),
                            sizeof(EttoolCommand)) == 0) {
      const auto InitStatus = InitializeEttoolQuery(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                    EttoolBuffer, EttoolSize, EttoolInput);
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
    if (!FinalizeEttoolQuery(EttoolCommand, EttoolBuffer, EttoolInput, EttoolSize)) {
      return NegativeErrno(EIO);
    }
    if (EttoolCommand == ETHTOOL_GSSET_INFO && EttoolSize == 0) {
      return GuestResult;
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

  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &Ifreq, sizeof(Ifreq));
  return CopyError == 0 ? GuestResult : NegativeErrno(EFAULT);
}


extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestNetworkIoctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command, std::uint32_t GuestArgument) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  const bool IsEttoolCommand = Command == SIOCETHTOOL;
  const bool TunCommand = IsTunCommand(Command);
  if (!IsSupportedCommand(Command) && !IsEttoolCommand && !TunCommand) {
    return NegativeErrno(ENOTTY);
  }
  if (FD < 0) {
    return NegativeErrno(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (TunCommand) {
    return RunTunIoctl<X32Ifreq>(FD, Command, GuestArgument);
  }

  X32Ifreq GuestIfreq {};
  X64Ifreq HostIfreq {};
  void* HostArgument = InvalidHostPointer();
  if (Wasm64CopyFromUser(&GuestIfreq, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArgument)), sizeof(GuestIfreq)) == 0) {
    // Both ABIs place the 16-byte interface name and 16-byte ioctl union at
    // offsets 0 and 16. Zero the host-only union tail and copy the full i386
    // wire object so unused guest bytes survive the kernel round trip.
    std::memcpy(&HostIfreq, &GuestIfreq, sizeof(GuestIfreq));
    HostArgument = &HostIfreq;
  }

  std::uint32_t GuestEttoolAddress = 0;
  std::uint32_t EttoolCommand = 0;
  EttoolQueryInput EttoolInput {};
  EttoolQueryBuffer EttoolBuffer {};
  std::size_t EttoolSize = 0;
  bool HasEttoolQuery = false;
  const bool IfreqWasCopied = HostArgument == &HostIfreq;
  if (IsEttoolCommand && IfreqWasCopied) {
    std::memcpy(&GuestEttoolAddress, GuestIfreq.Union.data(), sizeof(GuestEttoolAddress));

    if (Wasm64CopyFromUser(&EttoolCommand, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEttoolAddress)),
                            sizeof(EttoolCommand)) == 0) {
      const auto InitStatus = InitializeEttoolQuery(EttoolCommand, static_cast<std::uintptr_t>(GuestEttoolAddress),
                                                    EttoolBuffer, EttoolSize, EttoolInput);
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
    if (!FinalizeEttoolQuery(EttoolCommand, EttoolBuffer, EttoolInput, EttoolSize)) {
      return NegativeErrno(EIO);
    }
    if (EttoolCommand == ETHTOOL_GSSET_INFO && EttoolSize == 0) {
      return GuestResult;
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

  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestArgument)), &HostIfreq, sizeof(GuestIfreq));
  return CopyError == 0 ? GuestResult : NegativeErrno(EFAULT);
}
