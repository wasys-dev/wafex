// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestThreadArea.h"
#include "FEXWasm/GuestThreadSegments.h"
#include "FEXWasm/SignalFrame64.h"
#include "FEXWasm/UserMemory.h"

#include <ArchHelpers/UContext.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>
#include <LinuxSyscalls/ThreadManager.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <sys/mman.h>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame*) noexcept {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() = default;
} // namespace FEXCore::CPU

namespace FEXCore::Allocator {
void aligned_free(void* Ptr) {
  std::free(Ptr);
}
} // namespace FEXCore::Allocator

namespace LogMan::Throw {
void MFmtImpl(DebugLevels, const char*, const fmt::v12::basic_format_args<fmt::v12::context>&) {
  std::abort();
}
} // namespace LogMan::Throw

extern "C" int FEXWasmCopyFromUser(void* Dst, const void* Src, std::size_t Size) {
  if (Dst == nullptr || Src == nullptr) {
    return EFAULT;
  }
  std::memcpy(Dst, Src, Size);
  return 0;
}

extern "C" int FEXWasmCopyToUser(void* Dst, const void* Src, std::size_t Size) {
  if (Dst == nullptr || Src == nullptr) {
    return EFAULT;
  }
  std::memcpy(Dst, Src, Size);
  return 0;
}

namespace {
constexpr std::uint64_t AlignDown(std::uint64_t Value, std::size_t Alignment) noexcept {
  return Value & ~(static_cast<std::uint64_t>(Alignment) - 1);
}

struct UserDesc32 {
  std::uint32_t EntryNumber;
  std::uint32_t BaseAddress;
  std::uint32_t Limit;
  std::uint32_t Flags;
};

void TestSignalFrame64OffsetsAndContents() {
  static_assert(offsetof(FEXCore::x86_64::ucontext_t, uc_mcontext) == 40);
  static_assert(FEXCore::x86_64::FEX_REG_RAX == 13);
  static_assert(FEXCore::x86_64::FEX_REG_RSP == 15);
  static_assert(FEXCore::x86_64::FEX_REG_RIP == 16);
  static_assert(FEXCore::x86_64::FEX_REG_ERR == 19);
  static_assert(FEXCore::x86_64::FEX_REG_CR2 == 22);

  alignas(64) std::array<std::uint8_t, 8192> GuestStack {};
  const auto StackBase = reinterpret_cast<std::uint64_t>(GuestStack.data());
  const std::uint64_t OriginalSP = StackBase + GuestStack.size();

  std::uint64_t Cursor = OriginalSP - 128;
  Cursor -= sizeof(std::uint64_t);
  Cursor = AlignDown(Cursor, alignof(std::uint64_t));
  const std::uint64_t HostStackLocation = Cursor;

  Cursor -= sizeof(FEXCore::x86_64::xstate);
  Cursor = AlignDown(Cursor, std::max<std::size_t>(alignof(FEXCore::x86_64::xstate), 64));
  const std::uint64_t FPStateLocation = Cursor;

  Cursor -= sizeof(siginfo_t);
  Cursor = AlignDown(Cursor, alignof(siginfo_t));
  const std::uint64_t SigInfoLocation = Cursor;

  Cursor -= sizeof(FEXCore::x86_64::ucontext_t);
  Cursor = AlignDown(Cursor, std::max<std::size_t>(alignof(FEXCore::x86_64::ucontext_t), 16));
  const std::uint64_t UContextLocation = Cursor;

  const std::uint64_t FrameStart = UContextLocation - sizeof(std::uint64_t);
  const std::uint64_t FrameEnd = HostStackLocation + sizeof(std::uint64_t);

  const FEX::HLE::WasmSignalFrame64Layout Layout {
    .GuestStackLowerBound = StackBase,
    .OriginalGuestSP = OriginalSP,
    .FrameStart = FrameStart,
    .FrameEnd = FrameEnd,
    .RestorerLocation = FrameStart,
    .RestorerValue = 0x7ff000001234ULL,
    .UContextLocation = UContextLocation,
    .SigInfoLocation = SigInfoLocation,
    .FPStateLocation = FPStateLocation,
    .HostStackLocation = HostStackLocation,
  };

  alignas(16) FEXCore::x86_64::ucontext_t UContext {};
  UContext.uc_flags = FEXCore::x86_64::UC_FP_XSTATE | FEXCore::x86_64::UC_SIGCONTEXT_SS | FEXCore::x86_64::UC_STRICT_RESTORE_SS;
  UContext.uc_mcontext.fpregs = reinterpret_cast<FEXCore::x86_64::_libc_fpstate*>(FPStateLocation);
  UContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RIP] = 0x00007ff612345678ULL;
  UContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RAX] = 0xCAFEBABE11223344ULL;
  UContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RSP] = OriginalSP;
  UContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_ERR] = 0x7ULL; // present + write + user
  UContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_CR2] = 0x00000000DEAD0010ULL;

  siginfo_t SigInfo {};
  SigInfo.si_signo = SIGSEGV;
  SigInfo.si_code = SEGV_ACCERR;
  SigInfo.si_addr = reinterpret_cast<void*>(0x00000000DEAD0010ULL);

  alignas(64) FEXCore::x86_64::xstate XState {};
  FEXCore::Core::CpuStateFrame Frame {};

  CHECK(FEXWasmCommitSignalFrame64(&Frame, &Layout, &UContext, sizeof(UContext), &SigInfo, sizeof(SigInfo), &XState, sizeof(XState)) == 0);

  std::uint64_t CommittedRestorer {};
  std::memcpy(&CommittedRestorer, reinterpret_cast<const void*>(FrameStart), sizeof(CommittedRestorer));
  CHECK(CommittedRestorer == Layout.RestorerValue);

  FEXCore::x86_64::ucontext_t CommittedUContext {};
  std::memcpy(&CommittedUContext, reinterpret_cast<const void*>(UContextLocation), sizeof(CommittedUContext));
  CHECK(CommittedUContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RIP] == 0x00007ff612345678ULL);
  CHECK(CommittedUContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RAX] == 0xCAFEBABE11223344ULL);
  CHECK(CommittedUContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_RSP] == OriginalSP);
  CHECK(CommittedUContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_ERR] == 0x7ULL);
  CHECK(CommittedUContext.uc_mcontext.gregs[FEXCore::x86_64::FEX_REG_CR2] == 0x00000000DEAD0010ULL);

  siginfo_t CommittedSigInfo {};
  std::memcpy(&CommittedSigInfo, reinterpret_cast<const void*>(SigInfoLocation), sizeof(CommittedSigInfo));
  CHECK(CommittedSigInfo.si_signo == SIGSEGV);
  CHECK(CommittedSigInfo.si_code == SEGV_ACCERR);
  CHECK(CommittedSigInfo.si_addr == reinterpret_cast<void*>(0x00000000DEAD0010ULL));

  FEXCore::x86_64::xstate CommittedXState {};
  std::memcpy(&CommittedXState, reinterpret_cast<const void*>(FPStateLocation), sizeof(CommittedXState));
  CHECK(CommittedXState.fpstate.sw_reserved.magic1 == FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_1);
  CHECK(CommittedXState.magic2.pad == FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_2);

  std::uint64_t CommittedHostStackSlot = 123;
  std::memcpy(&CommittedHostStackSlot, reinterpret_cast<const void*>(HostStackLocation), sizeof(CommittedHostStackSlot));
  CHECK(CommittedHostStackSlot == 0);
}

void TestThreadAreaAndSignalEntrySegments() {
  FEX::HLE::ThreadStateObject Thread {};
  FEXCore::Core::CpuStateFrame Frame {};
  Thread.Thread = reinterpret_cast<FEXCore::Core::InternalThreadState*>(&Frame); // unused by tested helpers
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Thread.gdt;
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = nullptr;

  FEX::HLE::FEXWasmInitializeThreadSegments(&Frame, &Thread, false, true);
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(Frame.State.ss_idx == 0x2b);

  // Set TEB-like 64-bit FS/GS bases, plus a 32-bit TLS slot via GuestThreadArea.
  constexpr std::uint64_t TebFsBase = 0x00007ff000112000ULL;
  constexpr std::uint64_t TebGsBase = 0x00007ff000224000ULL;
  Frame.State.fs_idx = 0;
  Frame.State.gs_idx = 0;
  Frame.State.fs_cached = TebFsBase;
  Frame.State.gs_cached = TebGsBase;

  // Allocate TLS entry 12 via FEXWasmGuestSetThreadArea32 and verify fs/gs preservation.
  UserDesc32 Desc {
    .EntryNumber = UINT32_MAX,
    .BaseAddress = 0x12345000U,
    .Limit = 0xFFFFFU,
    .Flags = (1U << 0) | (1U << 4) | (1U << 6), // seg_32bit | limit_in_pages | useable
  };
  CHECK(FEXWasmGuestSetThreadArea32(&Frame, reinterpret_cast<std::uint64_t>(&Desc)) == 0);
  CHECK(Desc.EntryNumber == 12);

  UserDesc32 ReadBack {
    .EntryNumber = 12,
  };
  CHECK(FEXWasmGuestGetThreadArea32(&Frame, reinterpret_cast<std::uint64_t>(&ReadBack)) == 0);
  CHECK(ReadBack.BaseAddress == 0x12345000U);
  CHECK(Frame.State.fs_cached == TebFsBase);
  CHECK(Frame.State.gs_cached == TebGsBase);

  // 64-bit signal entry must set CS=0x33, fix invalid SS to 0x2b, and retain FS/GS bases.
  Frame.State.cs_idx = 0;
  Frame.State.ss_idx = 0;
  FEX::HLE::FEXWasmSetSignalEntrySegments(&Frame, &Thread, true);
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(Frame.State.ss_idx == 0x2b);
  CHECK(Frame.State.fs_cached == TebFsBase);
  CHECK(Frame.State.gs_cached == TebGsBase);

  // 32-bit signal entry must set CS=0x23, SS/DS/ES=0x2b, and retain FS/GS bases & selectors.
  Frame.State.fs_idx = static_cast<std::uint16_t>((12U << 3) | 3U);
  Frame.State.fs_cached = 0x12345000ULL;
  FEX::HLE::FEXWasmSetSignalEntrySegments(&Frame, &Thread, false);
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(Frame.State.ss_idx == 0x2b);
  CHECK(Frame.State.ds_idx == 0x2b);
  CHECK(Frame.State.es_idx == 0x2b);
  CHECK(Frame.State.fs_idx == static_cast<std::uint16_t>((12U << 3) | 3U));
  CHECK(Frame.State.fs_cached == 0x12345000ULL);
  CHECK(Frame.State.gs_cached == TebGsBase);

  // Wave 274: 64-bit mode (CS=0x33) set_thread_area (int 0x80 alloc_fs_sel) with inherited
  // fs_idx=0x63 must update GDT[12] without clobbering 64-bit fs_cached (glibc TLS).
  Frame.State.cs_idx = 0x33;
  Frame.State.fs_idx = static_cast<std::uint16_t>((12U << 3) | 3U);
  Frame.State.fs_cached = TebFsBase;
  Frame.State.gs_cached = TebGsBase;
  UserDesc32 Wow64ChildDesc {
    .EntryNumber = 12,
    .BaseAddress = 0x7FFB2000U,
    .Limit = 0xFFFFFU,
    .Flags = (1U << 0) | (1U << 4) | (1U << 6),
  };
  CHECK(FEXWasmGuestSetThreadArea32(&Frame, reinterpret_cast<std::uint64_t>(&Wow64ChildDesc)) == 0);
  CHECK(Frame.State.fs_cached == TebFsBase);
  CHECK(Frame.State.gs_cached == TebGsBase);
  UserDesc32 Wow64ReadBack {.EntryNumber = 12};
  CHECK(FEXWasmGuestGetThreadArea32(&Frame, reinterpret_cast<std::uint64_t>(&Wow64ReadBack)) == 0);
  CHECK(Wow64ReadBack.BaseAddress == 0x7FFB2000U);

  // In 32-bit compat mode (CS=0x23), updating active GDT[12] updates fs_cached.
  Frame.State.cs_idx = 0x23;
  Wow64ChildDesc.BaseAddress = 0x7FFB4000U;
  CHECK(FEXWasmGuestSetThreadArea32(&Frame, reinterpret_cast<std::uint64_t>(&Wow64ChildDesc)) == 0);
  CHECK(Frame.State.fs_cached == 0x7FFB4000ULL);
}

void TestCompat32WoW64SegmentTracking() {
  CHECK(FEX::HLE::FEXWasmIsCompat32CodeSelector(0x23));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(0x33));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(0x2b));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(0x0));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(static_cast<std::uint16_t>((4U << 3) | 7U)));

  FEXCore::Core::CpuStateFrame Frame {};
  FEX::HLE::ThreadStateObject Thread {};
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Thread.gdt;
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = nullptr;
  FEX::HLE::FEXWasmInitializeThreadSegments(&Frame, &Thread, false, true);
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(!FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, false));

  // Simulate wow64cpu.dll switching CS to 0x23 (32-bit compatibility mode).
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x23, 0x1'0040'1234ULL));
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(Frame.State.cs_cached == 0);
  CHECK(Frame.State.rip == 0x0040'1234ULL);
  CHECK(!FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));

  // Null or non-code (e.g. data 0x2b) selectors must be rejected without mutating cs_idx or rip.
  CHECK(!FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x0, 0xdeadbeefULL));
  CHECK(!FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x2b, 0xdeadbeefULL));
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(Frame.State.rip == 0x0040'1234ULL);
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, 0x7fff'0040'1234ULL) == 0x0040'1234ULL);

  // Far return back to 64-bit mode (CS=0x33) preserves full 64-bit RIP.
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x33, 0x7fff'1234'5678ULL));
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(Frame.State.rip == 0x7fff'1234'5678ULL);
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, 0x7fff'1234'5678ULL) == 0x7fff'1234'5678ULL);

  // 64-bit signal entry from compat32 (CS=0x23) switches to CS=0x33, and
  // signal return restores CS=0x23 with 32-bit RIP masking and cs_cached=0.
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x23, 0x0000'0000'0041'2000ULL));
  const std::uint16_t SavedCS = Frame.State.cs_idx;
  const std::uint64_t SavedRIP = Frame.State.rip;
  FEX::HLE::FEXWasmSetSignalEntrySegments(&Frame, &Thread, true);
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, SavedCS, SavedRIP));
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(Frame.State.cs_cached == 0);
  CHECK(Frame.State.rip == 0x0041'2000ULL);
  CHECK(!FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(nullptr, true));

  // Wave 201: WoW64 0x33 <-> 0x23 transitions preserve FS/GS TLS bases, reject non-present/system descriptors,
  // and match GDT index 4 (0x20..0x23) while excluding LDT (0x24..0x27).
  CHECK(FEX::HLE::FEXWasmIsCompat32CodeSelector(0x20));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(0x24));
  CHECK(!FEX::HLE::FEXWasmIsCompat32CodeSelector(0x27));
  Frame.State.fs_idx = 0x53;
  Frame.State.fs_cached = 0x7ffe'1000ULL;
  Frame.State.gs_idx = 0x2b;
  Frame.State.gs_cached = 0x7fff'fe00'0000ULL;
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x33, 0x7fff'9000'1234ULL));
  CHECK(Frame.State.fs_idx == 0x53 && Frame.State.fs_cached == 0x7ffe'1000ULL);
  CHECK(Frame.State.gs_idx == 0x2b && Frame.State.gs_cached == 0x7fff'fe00'0000ULL);
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x23, 0xffff'0000'0042'0000ULL));
  CHECK(Frame.State.rip == 0x0042'0000ULL);
  CHECK(Frame.State.fs_idx == 0x53 && Frame.State.fs_cached == 0x7ffe'1000ULL);
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x33, 0x7fff'9000'5678ULL));

  // Non-present (P=0) or system (S=0) descriptor at GDT[7] (selector 0x3b) must be rejected.
  Thread.gdt[7] = Thread.gdt[4];
  Thread.gdt[7].P = 0;
  CHECK(!FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x3b, 0x1234ULL));
  Thread.gdt[7].P = 1;
  Thread.gdt[7].S = 0;
  CHECK(!FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x3b, 0x1234ULL));
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(Frame.State.rip == 0x7fff'9000'5678ULL);
}

void TestWow64CpuTransitionSequence() {
  FEXCore::Core::CpuStateFrame Frame {};
  FEX::HLE::ThreadStateObject Thread {};
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Thread.gdt;
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = nullptr;
  FEX::HLE::FEXWasmInitializeThreadSegments(&Frame, &Thread, false, true);
  Frame.State.gregs[FEXCore::X86State::REG_RSP] = 0x0000'0000'0010'0000ULL;
  Frame.State.fs_idx = 0x00;

  // 1. wow64cpu.dll: mov fs, reg (0x53 -> TEB32)
  Frame.State.fs_idx = 0x53;
  Frame.State.fs_cached = 0x7ffd'f000ULL;
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));

  // 2. wow64cpu.dll: iretq to CS=0x23 compat32 entry (32-bit RIP, 32-bit RSP, SS=0x2b)
  struct alignas(8) IretqFrame64 {
    uint64_t Rip;
    uint64_t Cs;
    uint64_t Rflags;
    uint64_t Rsp;
    uint64_t Ss;
  };
  const IretqFrame64 IretFrame {
    .Rip = 0xffff'0000'0045'1000ULL,
    .Cs = 0x23ULL,
    .Rflags = 0x202ULL,
    .Rsp = 0x0000'0000'0019'ff00ULL,
    .Ss = 0x2bULL,
  };
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, static_cast<uint16_t>(IretFrame.Cs), IretFrame.Rip));
  Frame.State.ss_idx = static_cast<uint16_t>(IretFrame.Ss);
  Frame.State.gregs[FEXCore::X86State::REG_RSP] = IretFrame.Rsp;
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(Frame.State.cs_cached == 0);
  CHECK(!FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, Frame.State.rip) == 0x0045'1000ULL);
  CHECK(Frame.State.fs_idx == 0x53 && Frame.State.fs_cached == 0x7ffd'f000ULL);

  // 3. 32-bit compat execution -> FF 2D [disp32] (ljmp *[disp32]) back to CS=0x33
  const uint8_t LjmpInsn[6] = {0xff, 0x2d, 0x10, 0x20, 0x45, 0x00};
  CHECK(LjmpInsn[0] == 0xff && LjmpInsn[1] == 0x2d);
  struct __attribute__((packed)) FarPtr32 {
    uint32_t Offset32;
    uint16_t Selector;
  };
  const FarPtr32 Target64 {
    .Offset32 = 0x7ff0'1234U,
    .Selector = 0x33U,
  };
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, Target64.Selector, Target64.Offset32));
  CHECK(Frame.State.cs_idx == 0x33);
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, Frame.State.rip) == 0x7ff0'1234ULL);
  CHECK(Frame.State.fs_idx == 0x53 && Frame.State.fs_cached == 0x7ffd'f000ULL);
}

void TestInt80In64BitSyscallDispatch() {
  FEXCore::Core::CPUState::gdt_segment GDT[32] {};
  FEXCore::Core::CpuStateFrame Frame {};
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;

  const uint8_t SyscallInsn[2] = {0x0f, 0x05};
  const uint8_t Int80Insn[2] = {0xcd, 0x80};
  uint64_t OutResult = 12345;

  CHECK(!FEXWasmTryInt80In64BitSyscall(&Frame, reinterpret_cast<uintptr_t>(SyscallInsn), &OutResult));

  struct UserDesc32Local {
    uint32_t EntryNumber;
    uint32_t BaseAddress;
    uint32_t Limit;
    uint32_t Flags;
  };
  void* LowPage = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
  CHECK(LowPage != MAP_FAILED);
  auto* Desc = reinterpret_cast<UserDesc32Local*>(LowPage);
  *Desc = UserDesc32Local {
    .EntryNumber = UINT32_MAX,
    .BaseAddress = 0x7ffd'f000U,
    .Limit = 0xfffffU,
    .Flags = 0x51U, // Seg32Bit | LimitInPages | Useable
  };
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = 243; // ia32 set_thread_area
  Frame.State.gregs[FEXCore::X86State::REG_RBX] = reinterpret_cast<uintptr_t>(Desc);
  CHECK(FEXWasmTryInt80In64BitSyscall(&Frame, reinterpret_cast<uintptr_t>(Int80Insn), &OutResult));
  CHECK(OutResult == 0);
  CHECK(Desc->EntryNumber >= 12 && Desc->EntryNumber <= 14);

  auto* ReadBack = Desc + 1;
  *ReadBack = UserDesc32Local {.EntryNumber = Desc->EntryNumber};
  Frame.State.gregs[FEXCore::X86State::REG_RAX] = 244; // ia32 get_thread_area
  Frame.State.gregs[FEXCore::X86State::REG_RBX] = reinterpret_cast<uintptr_t>(ReadBack);
  CHECK(FEXWasmTryInt80In64BitSyscall(&Frame, reinterpret_cast<uintptr_t>(Int80Insn), &OutResult));
  CHECK(OutResult == 0);
  CHECK(ReadBack->BaseAddress == 0x7ffd'f000U);
  ::munmap(LowPage, 4096);

  Frame.State.gregs[FEXCore::X86State::REG_RAX] = 999; // unsupported ia32 sys
  CHECK(FEXWasmTryInt80In64BitSyscall(&Frame, reinterpret_cast<uintptr_t>(Int80Insn), &OutResult));
  CHECK(static_cast<int64_t>(OutResult) == -ENOSYS);
}
} // namespace

int main() {
  TestSignalFrame64OffsetsAndContents();
  TestThreadAreaAndSignalEntrySegments();
  TestCompat32WoW64SegmentTracking();
  TestWow64CpuTransitionSequence();
  TestInt80In64BitSyscallDispatch();
  std::printf("TestWineSehContext: all checks passed\n");
  return 0;
}
