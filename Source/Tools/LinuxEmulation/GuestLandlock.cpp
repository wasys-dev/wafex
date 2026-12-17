// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLandlock.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// The guest is x86-64 Linux, whose user-page limit for copy_min_struct_from_user
// is 4 KiB. The wasm kernel may use 64 KiB host pages; do not let that widen the
// guest syscall ABI.
constexpr std::size_t X86GuestPageSize = 4096;
constexpr std::size_t RulesetAttrMinSize = sizeof(std::uint64_t);

// Current pinned UAPI struct landlock_ruleset_attr (24 bytes). Extended
// versions are staged in the trailing bytes and passed with the guest size so
// copy_struct_from_user retains its zero-tail checks.
struct alignas(8) X86LandlockRulesetAttr {
  std::uint64_t HandledAccessFS;
  std::uint64_t HandledAccessNet;
  std::uint64_t Scoped;
};

struct alignas(8) X86LandlockRulesetAttrBuffer {
  X86LandlockRulesetAttr Attr;
  std::array<std::byte, X86GuestPageSize - sizeof(X86LandlockRulesetAttr)> Tail;
};

// The PATH_BENEATH UAPI record is packed to 12 bytes; parent_fd remains an
// integer and is never interpreted as a guest pointer.
struct X86LandlockPathBeneathAttr {
  std::uint64_t AllowedAccess;
  std::int32_t ParentFD;
} __attribute__((packed));

struct alignas(8) X86LandlockNetPortAttr {
  std::uint64_t AllowedAccess;
  std::uint64_t Port;
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(X86LandlockRulesetAttr) == 24);
static_assert(offsetof(X86LandlockRulesetAttr, HandledAccessFS) == 0);
static_assert(offsetof(X86LandlockRulesetAttr, HandledAccessNet) == 8);
static_assert(offsetof(X86LandlockRulesetAttr, Scoped) == 16);
static_assert(sizeof(X86LandlockRulesetAttrBuffer) == X86GuestPageSize);
static_assert(RulesetAttrMinSize == 8);
static_assert(sizeof(X86LandlockPathBeneathAttr) == 12);
static_assert(offsetof(X86LandlockPathBeneathAttr, ParentFD) == 8);
static_assert(sizeof(X86LandlockNetPortAttr) == 16);
static_assert(offsetof(X86LandlockNetPortAttr, Port) == 8);

// Linux UAPI landlock_rule_type values at the pinned kernel revision.
constexpr std::uint32_t LandlockRulePathBeneath = 1;
constexpr std::uint32_t LandlockRuleNetPort = 2;

#if !defined(SYS_landlock_create_ruleset) || !defined(SYS_landlock_add_rule)
#error "Wasm64 Landlock adapters require landlock_create_ruleset and landlock_add_rule syscalls"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

template<typename T>
T* InvalidHostPointer() noexcept {
  return reinterpret_cast<T*>(std::numeric_limits<std::uintptr_t>::max());
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

std::uint64_t HostPageSizeForOversize() noexcept {
  static const long CachedPageSize = []() noexcept -> long {
    const long Value = ::sysconf(_SC_PAGESIZE);
    return Value > 0 ? Value : 0;
  }();
  const long PageSize = CachedPageSize > 0 ? CachedPageSize : ::sysconf(_SC_PAGESIZE);
  constexpr std::uint64_t WasmHostPageSizeFallback = 64 * 1024;
  const std::uint64_t HostPageSize = PageSize > 0 ? static_cast<std::uint64_t>(PageSize) : WasmHostPageSizeFallback;
  return HostPageSize + 1;
}

long InvokeCreateRuleset(const void* Attr, std::uint64_t Size, std::uint32_t Flags) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_landlock_create_ruleset, HostAddress(Attr), static_cast<long>(Size), Flags);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestLandlockCreateRuleset64(FEXCore::Core::CpuStateFrame* Frame,
                                                                                   std::uint64_t GuestAttr, std::uint64_t Size,
                                                                                   std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86LandlockRulesetAttrBuffer Input {};
  const void* HostAttr = nullptr;
  std::uint64_t HostSize = Size;

  if (GuestAttr != 0) {
    HostAttr = &Input;
    if (Flags == 0 && Size >= RulesetAttrMinSize && Size <= X86GuestPageSize) {
      if (!CopyFromGuest(&Input, GuestAttr, static_cast<std::size_t>(Size))) {
        // Let is_initialized() and the kernel's size/content checks retain
        // precedence over this guest copy fault.
        HostAttr = InvalidHostPointer<const void>();
      }
    } else if (Flags == 0 && Size > X86GuestPageSize) {
      // The x86 guest ABI rejects sizes above 4 KiB. Force the host kernel's
      // copy_min_struct_from_user size guard while preserving its earlier
      // initialization check and avoiding a potentially huge guest read.
      HostAttr = InvalidHostPointer<const void>();
      HostSize = HostPageSizeForOversize();
    }
    // For nonzero flags or sizes below the minimum, the kernel rejects the
    // arguments before reading attr; a non-null local pointer preserves that
    // ordering without touching the guest buffer.
  }

  const long Result = InvokeCreateRuleset(HostAttr, HostSize, Flags);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestLandlockAddRule64(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t RulesetFD,
                                                                              std::uint32_t RuleType,
                                                                              std::uint64_t GuestRuleAttr,
                                                                              std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  alignas(8) std::array<std::byte, sizeof(X86LandlockNetPortAttr)> RuleBuffer {};
  const void* HostRuleAttr = nullptr;
  std::size_t RuleSize = 0;
  switch (RuleType) {
  case LandlockRulePathBeneath:
    RuleSize = sizeof(X86LandlockPathBeneathAttr);
    break;
  case LandlockRuleNetPort:
    RuleSize = sizeof(X86LandlockNetPortAttr);
    break;
  default:
    // The pinned kernel rejects unknown types after the ruleset fd checks and
    // never dereferences rule_attr for that case.
    break;
  }

  if (RuleSize != 0) {
    if (GuestRuleAttr == 0) {
      HostRuleAttr = nullptr;
    } else if (CopyFromGuest(RuleBuffer.data(), GuestRuleAttr, RuleSize)) {
      HostRuleAttr = RuleBuffer.data();
    } else {
      // Preserve the kernel's initialization, flags, ruleset-fd and rule-type
      // precedence before it reports EFAULT while copying the record.
      HostRuleAttr = InvalidHostPointer<const void>();
    }
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_landlock_add_rule, RulesetFD, RuleType, HostAddress(HostRuleAttr), Flags);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
