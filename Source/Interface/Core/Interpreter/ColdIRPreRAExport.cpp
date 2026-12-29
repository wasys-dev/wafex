// SPDX-License-Identifier: MIT
#include "ColdIRPreRAExport.h"

#include <FEXCore/Core/CoreState.h>
#include "Interface/Core/CPUBackend.h"
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace Wafex::ColdIR {
namespace {

constexpr uint32_t kGuestGPRCount = 16u;
constexpr uint8_t kGuestRspSlot = 4u;
constexpr uint64_t kCarryInvertMask = 0x2000'0000ULL;
static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.rip) == 24u);
static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]) == 32u);
static_assert(sizeof(FEXCore::Core::CPUState::gregs[0]) == 8u);
static_assert(kCir3TempSlotBase == 16u && kCir3MaxTempSlot == 63u);
static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data) == 448u);
static_assert(sizeof(FEXCore::Core::CpuStateFrame::State.xmm.sse.data) == 16u * 16u);
constexpr uint8_t kGuestXmmCount = 16u;
constexpr uint8_t kCir3VecTempBase = 16u;
static_assert(kCir3VecSlots == 24u);

constexpr uint32_t kMaxFastSSA = 512u;
constexpr uint32_t kMaxPreScanOps = 512u;
constexpr size_t kFastMapCap = 16u;
constexpr size_t kMaxCir3BufBytes = kCir3HeaderBytes + kCir3MaxRecords * kCir3RecordBytes;

struct StackWriter {
  uint8_t* Buf = nullptr;
  size_t Pos = 0u;
  void U8(uint8_t V) noexcept { Buf[Pos++] = V; }
  void U16LE(uint16_t V) noexcept {
    Buf[Pos++] = static_cast<uint8_t>(V & 0xffu);
    Buf[Pos++] = static_cast<uint8_t>((V >> 8) & 0xffu);
  }
  void U32LE(uint32_t V) noexcept {
    for (unsigned i = 0; i < 4u; ++i) Buf[Pos++] = static_cast<uint8_t>((V >> (i * 8u)) & 0xffu);
  }
  void U64LE(uint64_t V) noexcept {
    for (unsigned i = 0; i < 8u; ++i) Buf[Pos++] = static_cast<uint8_t>((V >> (i * 8u)) & 0xffu);
  }
};

struct RecordVec {
  Cir3Record Data[kCir3MaxRecords];
  size_t Count = 0u;
  [[nodiscard]] size_t size() const noexcept { return Count; }
  [[nodiscard]] bool empty() const noexcept { return Count == 0u; }
  Cir3Record& back() noexcept { return Data[Count - 1u]; }
  const Cir3Record& back() const noexcept { return Data[Count - 1u]; }
  Cir3Record& operator[](size_t i) noexcept { return Data[i]; }
  const Cir3Record& operator[](size_t i) const noexcept { return Data[i]; }
  void push_back(const Cir3Record& R) noexcept { Data[Count++] = R; }
  void pop_back() noexcept { --Count; }
};

template<typename V, size_t Cap>
struct SmallNodeMap {
  uint32_t Keys[Cap];
  V Vals[Cap];
  uint32_t Count = 0u;
  [[nodiscard]] const V* Find(uint32_t Key) const noexcept {
    for (uint32_t i = 0u; i < Count; ++i) {
      if (Keys[i] == Key) return &Vals[i];
    }
    return nullptr;
  }
  [[nodiscard]] bool Set(uint32_t Key, const V& Val) noexcept {
    for (uint32_t i = 0u; i < Count; ++i) {
      if (Keys[i] == Key) {
        Vals[i] = Val;
        return true;
      }
    }
    if (Count >= Cap) return false;
    Keys[Count] = Key;
    Vals[Count] = Val;
    ++Count;
    return true;
  }
};

[[nodiscard]] bool IsSupportedPreRAOp(FEXCore::IR::IROps Op) noexcept {
  switch (Op) {
  case FEXCore::IR::IROps::OP_DUMMY:
  case FEXCore::IR::IROps::OP_BEGINBLOCK:
  case FEXCore::IR::IROps::OP_ENDBLOCK:
  case FEXCore::IR::IROps::OP_CODEBLOCK:
  case FEXCore::IR::IROps::OP_INLINECONSTANT:
  case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
  case FEXCore::IR::IROps::OP_CONSTANT:
  case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
  case FEXCore::IR::IROps::OP_INVALIDATEFLAGS:
  case FEXCore::IR::IROps::OP_PREFETCH:
  case FEXCore::IR::IROps::OP_GUESTOPCODE:
  case FEXCore::IR::IROps::OP_LOADREGISTER:
  case FEXCore::IR::IROps::OP_LOADCONTEXT:
  case FEXCore::IR::IROps::OP_STOREREGISTER:
  case FEXCore::IR::IROps::OP_STORECONTEXT:
  case FEXCore::IR::IROps::OP_COPY:
  case FEXCore::IR::IROps::OP_SBFE:
  case FEXCore::IR::IROps::OP_BFE:
  case FEXCore::IR::IROps::OP_BFI:
  case FEXCore::IR::IROps::OP_NOT:
  case FEXCore::IR::IROps::OP_NEG:
  case FEXCore::IR::IROps::OP_LSHL:
  case FEXCore::IR::IROps::OP_LSHR:
  case FEXCore::IR::IROps::OP_ASHR:
  case FEXCore::IR::IROps::OP_NZCVSELECT:
  case FEXCore::IR::IROps::OP_SELECT:
  case FEXCore::IR::IROps::OP_LOADMEM:
  case FEXCore::IR::IROps::OP_LOADMEMTSO:
  case FEXCore::IR::IROps::OP_WASMLOADMEM:
  case FEXCore::IR::IROps::OP_WASMLOADMEMTSO:
  case FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT:
  case FEXCore::IR::IROps::OP_PUSH:
  case FEXCore::IR::IROps::OP_ALLOCATEGPR:
  case FEXCore::IR::IROps::OP_RMWHANDLE:
  case FEXCore::IR::IROps::OP_POP:
  case FEXCore::IR::IROps::OP_ADD:
  case FEXCore::IR::IROps::OP_SUB:
  case FEXCore::IR::IROps::OP_AND:
  case FEXCore::IR::IROps::OP_OR:
  case FEXCore::IR::IROps::OP_XOR:
  case FEXCore::IR::IROps::OP_ADDSHIFT:
  case FEXCore::IR::IROps::OP_SUBSHIFT:
  case FEXCore::IR::IROps::OP_MUL:
  case FEXCore::IR::IROps::OP_UMUL:
  case FEXCore::IR::IROps::OP_UMULH:
  case FEXCore::IR::IROps::OP_MULH:
  case FEXCore::IR::IROps::OP_UMULL:
  case FEXCore::IR::IROps::OP_SMULL:
  case FEXCore::IR::IROps::OP_REV:
  case FEXCore::IR::IROps::OP_FINDLSB:
  case FEXCore::IR::IROps::OP_FINDTRAILINGZEROES:
  case FEXCore::IR::IROps::OP_COUNTLEADINGZEROES:
  case FEXCore::IR::IROps::OP_FINDMSB:
  case FEXCore::IR::IROps::OP_POPCOUNT:
  case FEXCore::IR::IROps::OP_ROR:
  case FEXCore::IR::IROps::OP_EXTR:
  case FEXCore::IR::IROps::OP_STOREMEM:
  case FEXCore::IR::IROps::OP_STOREMEMTSO:
  case FEXCore::IR::IROps::OP_ADDWITHFLAGS:
  case FEXCore::IR::IROps::OP_SUBWITHFLAGS:
  case FEXCore::IR::IROps::OP_ANDWITHFLAGS:
  case FEXCore::IR::IROps::OP_ADC:
  case FEXCore::IR::IROps::OP_SBB:
  case FEXCore::IR::IROps::OP_ADCWITHFLAGS:
  case FEXCore::IR::IROps::OP_SBBWITHFLAGS:
  case FEXCore::IR::IROps::OP_ADDNZCV:
  case FEXCore::IR::IROps::OP_SUBNZCV:
  case FEXCore::IR::IROps::OP_TESTNZ:
  case FEXCore::IR::IROps::OP_CARRYINVERT:
  case FEXCore::IR::IROps::OP_LOADNZCV:
  case FEXCore::IR::IROps::OP_CONDSUBNZCV:
  case FEXCore::IR::IROps::OP_CONDADDNZCV:
  case FEXCore::IR::IROps::OP_SHIFTFLAGS:
  case FEXCore::IR::IROps::OP_RMIFNZCV:
  case FEXCore::IR::IROps::OP_ROTATEFLAGS:
  case FEXCore::IR::IROps::OP_STORENZCV:
  case FEXCore::IR::IROps::OP_STOREPF:
  case FEXCore::IR::IROps::OP_STOREAF:
  case FEXCore::IR::IROps::OP_LOADNAMEDVECTORCONSTANT:
  case FEXCore::IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT:
  case FEXCore::IR::IROps::OP_WASMVPSHUFB:
  case FEXCore::IR::IROps::OP_VTBL1:
  case FEXCore::IR::IROps::OP_VMOV:
  case FEXCore::IR::IROps::OP_VXOR:
  case FEXCore::IR::IROps::OP_VAND:
  case FEXCore::IR::IROps::OP_VOR:
  case FEXCore::IR::IROps::OP_VCASTFROMGPR:
  case FEXCore::IR::IROps::OP_VEXTRACTTOGPR:
  case FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR:
  case FEXCore::IR::IROps::OP_TESTZ:
  case FEXCore::IR::IROps::OP_ANDN:
  case FEXCore::IR::IROps::OP_ANDSHIFT:
  case FEXCore::IR::IROps::OP_XORSHIFT:
  case FEXCore::IR::IROps::OP_XORNSHIFT:
  case FEXCore::IR::IROps::OP_ORLSHL:
  case FEXCore::IR::IROps::OP_ORLSHR:
  case FEXCore::IR::IROps::OP_ORNROR:
  case FEXCore::IR::IROps::OP_ADCNZCV:
  case FEXCore::IR::IROps::OP_SBBNZCV:
  case FEXCore::IR::IROps::OP_ADCZERO:
  case FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS:
  case FEXCore::IR::IROps::OP_LOADPF:
  case FEXCore::IR::IROps::OP_LOADAF:
  case FEXCore::IR::IROps::OP_LOADDF:
  case FEXCore::IR::IROps::OP_PARITY:
  case FEXCore::IR::IROps::OP_VADD:
  case FEXCore::IR::IROps::OP_VSUB:
  case FEXCore::IR::IROps::OP_VANDN:
  case FEXCore::IR::IROps::OP_VORN:
  case FEXCore::IR::IROps::OP_VCMPEQ:
  case FEXCore::IR::IROps::OP_VCMPGT:
  case FEXCore::IR::IROps::OP_VCMPGTZ:
  case FEXCore::IR::IROps::OP_VCMPLTZ:
  case FEXCore::IR::IROps::OP_VINSGPR:
  case FEXCore::IR::IROps::OP_VZIP:
  case FEXCore::IR::IROps::OP_VZIP2:
  case FEXCore::IR::IROps::OP_VSIGNBITMASK:
  case FEXCore::IR::IROps::OP_CONDJUMP:
  case FEXCore::IR::IROps::OP_EXITFUNCTION:
    return true;
  default:
    return false;
  }
}

[[nodiscard]] bool IsCanonicalRIP(uint64_t RIP) noexcept {
  const uint64_t Top = RIP >> 47;
  return Top == 0u || Top == 0x1ffffu;
}

[[nodiscard]] uint64_t WidthMask(uint8_t W) noexcept {
  if (W == 1u) return 0xffULL;
  if (W == 2u) return 0xffffULL;
  if (W == 4u) return 0xffff'ffffULL;
  return ~0ULL;
}

[[nodiscard]] std::optional<uint8_t> AluSizeToWidth(FEXCore::IR::OpSize Size) noexcept {
  switch (Size) {
  case FEXCore::IR::OpSize::i32Bit: return uint8_t{4u};
  case FEXCore::IR::OpSize::i64Bit: return uint8_t{8u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint8_t> MemSizeToWidth(FEXCore::IR::OpSize Size) noexcept {
  switch (Size) {
  case FEXCore::IR::OpSize::i8Bit:  return uint8_t{1u};
  case FEXCore::IR::OpSize::i16Bit: return uint8_t{2u};
  case FEXCore::IR::OpSize::i32Bit: return uint8_t{4u};
  case FEXCore::IR::OpSize::i64Bit: return uint8_t{8u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint8_t> VecMemSizeToWidth(FEXCore::IR::OpSize Size) noexcept {
  switch (Size) {
  case FEXCore::IR::OpSize::i8Bit:   return uint8_t{1u};
  case FEXCore::IR::OpSize::i16Bit:  return uint8_t{2u};
  case FEXCore::IR::OpSize::i32Bit:  return uint8_t{4u};
  case FEXCore::IR::OpSize::i64Bit:  return uint8_t{8u};
  case FEXCore::IR::OpSize::i128Bit: return uint8_t{16u};
  default: return std::nullopt;
  }
}

[[nodiscard]] std::optional<uint8_t> GuestXmmFromCtxOffset(uint64_t Offset) noexcept {
  constexpr uint64_t kBase = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]);
  constexpr uint64_t kStride = sizeof(FEXCore::Core::CPUState::xmm.sse.data[0]);
  if (Offset < kBase) return std::nullopt;
  const uint64_t Rel = Offset - kBase;
  if ((Rel % kStride) != 0u) return std::nullopt;
  const uint64_t Idx = Rel / kStride;
  if (Idx >= kGuestXmmCount) return std::nullopt;
  return static_cast<uint8_t>(Idx);
}

[[nodiscard]] std::optional<uint8_t> GuestGprFromCtxOffset(uint64_t Offset) noexcept {
  constexpr uint64_t kBase = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  constexpr uint64_t kStride = sizeof(FEXCore::Core::CPUState::gregs[0]);
  if (Offset < kBase) return std::nullopt;
  const uint64_t Rel = Offset - kBase;
  if ((Rel % kStride) != 0u) return std::nullopt;
  const uint64_t Idx = Rel / kStride;
  if (Idx >= kGuestGPRCount) return std::nullopt;
  return static_cast<uint8_t>(Idx);
}

[[nodiscard]] ColdIR2BExportResult Reject(
    uint64_t EntryRIP,
    const char* Reason,
    std::string_view OpName = {}) {
  ColdIR2BExportResult Out;
  Out.Success = false;
  Out.EntryRIP = EntryRIP;
  Out.RejectReason = Reason ? Reason : "";
  if (!OpName.empty()) Out.RejectOpName.assign(OpName.data(), OpName.size());
  return Out;
}

struct ResolvedConst {
  uint64_t Value = 0u;
  bool IsEntrypointOffset = false;
  bool FullWidthEntry = false;
};

[[nodiscard]] std::optional<ResolvedConst> ResolveLiteral(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value,
    uint64_t EntryRIP) noexcept {
  if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
  const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
  if (!H) return std::nullopt;
  const auto W = AluSizeToWidth(H->Size);
  const uint64_t Mask = W ? WidthMask(*W) : ~0ULL;
  switch (H->Op) {
  case FEXCore::IR::IROps::OP_INLINECONSTANT:
    return ResolvedConst{static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineConstant>(Value)->Constant) & Mask, false};
  case FEXCore::IR::IROps::OP_CONSTANT:
    return ResolvedConst{static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_Constant>(Value)->Constant) & Mask, false};
  case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    return ResolvedConst{(EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineEntrypointOffset>(Value)->Offset)) & Mask,
                         true, H->Size == FEXCore::IR::OpSize::i64Bit};
  case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
    return ResolvedConst{(EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_EntrypointOffset>(Value)->Offset)) & Mask,
                         true, H->Size == FEXCore::IR::OpSize::i64Bit};
  default:
    return std::nullopt;
  }
}

[[nodiscard]] bool IsTempSlot(uint8_t Slot) noexcept {
  return Slot >= kCir3TempSlotBase && Slot <= kCir3MaxTempSlot;
}

[[nodiscard]] std::optional<uint8_t> MapCondClassToX86Jcc(FEXCore::IR::CondClass Cond) noexcept {
  switch (Cond) {
  case FEXCore::IR::CondClass::VS:  return uint8_t{0u};
  case FEXCore::IR::CondClass::VC:  return uint8_t{1u};
  case FEXCore::IR::CondClass::ULT: return uint8_t{2u};
  case FEXCore::IR::CondClass::UGE: return uint8_t{3u};
  case FEXCore::IR::CondClass::EQ:  return uint8_t{4u};
  case FEXCore::IR::CondClass::NEQ: return uint8_t{5u};
  case FEXCore::IR::CondClass::ULE: return uint8_t{6u};
  case FEXCore::IR::CondClass::UGT: return uint8_t{7u};
  case FEXCore::IR::CondClass::MI:  return uint8_t{8u};
  case FEXCore::IR::CondClass::PL:  return uint8_t{9u};
  case FEXCore::IR::CondClass::SLT: return uint8_t{12u};
  case FEXCore::IR::CondClass::SGE: return uint8_t{13u};
  case FEXCore::IR::CondClass::SLE: return uint8_t{14u};
  case FEXCore::IR::CondClass::SGT: return uint8_t{15u};
  default: return std::nullopt;
  }
}

struct BlockEntry { FEXCore::IR::Ref Node; uint32_t ID; };

[[nodiscard]] std::optional<uint64_t> TryParseExitStubBlock(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::Ref BlockNode,
    uint64_t EntryRIP,
    uint32_t& OutGuestOpcodes, bool& Relative) noexcept {
  std::optional<uint64_t> ExitRIP;
  for (auto [CodeNode, IROp] : IR.GetCode(BlockNode)) {
    if (!IROp) return std::nullopt;
    if (IROp->Op == FEXCore::IR::IROps::OP_DUMMY ||
        IROp->Op == FEXCore::IR::IROps::OP_BEGINBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_ENDBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_CODEBLOCK ||
        IROp->Op == FEXCore::IR::IROps::OP_INLINECONSTANT ||
        IROp->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET) continue;
    if (IROp->Op == FEXCore::IR::IROps::OP_GUESTOPCODE) { ++OutGuestOpcodes; continue; }
    if (IROp->Op == FEXCore::IR::IROps::OP_EXITFUNCTION && !ExitRIP.has_value()) {
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CodeNode);
      if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 ||
          !E->CallReturnAddress.IsInvalid() || !E->CallReturnBlock.IsInvalid() ||
          E->Hint != FEXCore::IR::BranchHint::None) return std::nullopt;
      const auto T = ResolveLiteral(IR, E->NewRIP, EntryRIP);
      if (!T || !IsCanonicalRIP(T->Value)) return std::nullopt;
      Relative = T->IsEntrypointOffset &&
                 IR.GetOp<FEXCore::IR::IROp_Header>(E->NewRIP)->Size == FEXCore::IR::OpSize::i64Bit;
      ExitRIP = T->Value;
      continue;
    }
    return std::nullopt;
  }
  return ExitRIP;
}

[[nodiscard]] bool IsPureFlagTailOp(const Cir3Record& R) noexcept {
  const auto OpK = static_cast<Cir3Op>(R.Op);
  return OpK == Cir3Op::StoreDf || OpK == Cir3Op::CarryInvert ||
         OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf || OpK == Cir3Op::LoadAf ||
         OpK == Cir3Op::StoreNzcv || OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf ||
         (OpK == Cir3Op::Xor && (R.FlagsMode & kCir3FlagImmMode) != 0u && R.Imm == kCarryInvertMask);
}

void DropRecordIndices(RecordVec& Records, bool* Relocatable, const size_t* DropIndices, size_t DropCount) noexcept {
  if (DropCount == 0u) return;
  uint8_t Dropped[kCir3MaxRecords]{};
  for (size_t i = 0u; i < DropCount; ++i) {
    if (DropIndices[i] < Records.Count) Dropped[DropIndices[i]] = 1u;
  }
  size_t W = 0u;
  for (size_t i = 0u; i < Records.Count; ++i) {
    if (!Dropped[i]) {
      Records.Data[W] = Records.Data[i];
      Relocatable[W++] = Relocatable[i];
    }
  }
  Records.Count = W;
}

struct PendingPushInfo {
  uint8_t PushDstSlot = 0u;
  uint8_t AddrSlot = 0u;
  bool IsCallRetAddr = false;
  bool ValIsRsp = false;
  uint64_t RetAddr = 0u;
  std::optional<size_t> PreStoreConstRecIdx;
  std::optional<size_t> RspCopyRecIdx;
  size_t StoreRecIdx = 0u;
  size_t SubRecIdx = 0u;
  bool FullWidthReturnEntry = false;
};

struct PendingPreSubPush {
  uint32_t OldRspNodeId = 0u;
  uint8_t OldRspSlot = 0u;
  bool IsCallRetAddr = false;
  bool ValIsRsp = false;
  uint64_t RetAddr = 0u;
  std::optional<size_t> PreStoreConstRecIdx;
  size_t StoreRecIdx = 0u;
  bool FullWidthReturnEntry = false;
};

struct RspDeltaInfo {
  uint8_t OldRspSlot = 0u;
  uint8_t NewRspSlot = 0u;
  size_t RecIdx = 0u;
};

struct PendingPopInfo {
  uint8_t OutSlot = 0u;
  uint8_t NewRspSlot = 0u;
  size_t LoadRecIdx = 0u;
  size_t AddRecIdx = 0u;
};

struct PendingPreAddPop {
  uint32_t OldRspNodeId = 0u;
  uint8_t OldRspSlot = 0u;
  uint8_t OutSlot = 0u;
  size_t LoadRecIdx = 0u;
};

} // namespace

ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input) {
  // Mandatory strict Pre-RA guard: NEVER accept or relabel Post-RA IR.
  if (IR.PostRA()) {
    return Reject(Input.EntryRIP, "expected_pre_ra_ir");
  }
  if (Input.EntryRIP == 0u || !IsCanonicalRIP(Input.EntryRIP)) {
    return Reject(Input.EntryRIP, "invalid_entry_rip");
  }
  if (Input.CodePageWritable) {
    return Reject(Input.EntryRIP, "writable_code_page");
  }
  if (Input.HasTrapFlag) {
    return Reject(Input.EntryRIP, "trap_flag_active");
  }

  // Keep relocation evidence out of the wire format. Track literal provenance
  // before arithmetic folding, including inline literals and narrow extracts.
  // A location-dependent body is never eligible for header-only relocation.
  bool BodyUsesEntry = false;
  bool BodyUsesUntrackedEntry = false;
  bool CallOnlyTrackedEntry = false;
  uint8_t HeaderRelocations = 0;
  uint8_t CallRelocations = 0;
  bool IndirectCallRelocation = false;
  // Only call this variant where the exact, unmodified literal is emitted
  // into a separately tracked CIR3 Const. All other resolutions fail closed.
  const auto TryResolveTrackedConst = [&BodyUsesEntry](const FEXCore::IR::IRListView& View,
                                                      FEXCore::IR::OrderedNodeWrapper Node,
                                                      uint64_t PC) noexcept {
    const auto Literal = ResolveLiteral(View, Node, PC);
    if (Literal && Literal->IsEntrypointOffset) BodyUsesEntry = true;
    return Literal;
  };
  const auto TryResolveConst = [&TryResolveTrackedConst, &BodyUsesUntrackedEntry](
      const FEXCore::IR::IRListView& View, FEXCore::IR::OrderedNodeWrapper Node, uint64_t PC) noexcept {
    const auto Literal = TryResolveTrackedConst(View, Node, PC);
    if (Literal && Literal->IsEntrypointOffset) BodyUsesUntrackedEntry = true;
    return Literal;
  };

  BlockEntry Blocks[3]{};
  size_t BlockCount = 0u;
  for (auto [BN, BH] : IR.GetBlocks()) {
    (void)BH;
    if (BlockCount >= 3u) {
      return Reject(Input.EntryRIP, "unsupported_block_count");
    }
    Blocks[BlockCount++] = {BN, IR.GetID(BN).Value};
  }
  if (BlockCount != 1u && BlockCount != 3u) {
    return Reject(Input.EntryRIP, "unsupported_block_count");
  }

  // Zero-allocation fast pre-scan: reject unsupported opcodes, RO stores,
  // over-budget ops/SSA IDs, or missing/malformed terminators before touching
  // any lowering state or heap memory.
  {
    uint32_t ScanOps = 0u;
    uint32_t ScanInsns = 0u;
    bool ScanSawTerm = false;
    for (auto [CN, IROp] : IR.GetCode(Blocks[0].Node)) {
      if (!IROp) return Reject(Input.EntryRIP, "null_ir_op");
      if (++ScanOps > kMaxPreScanOps) {
        return Reject(Input.EntryRIP, "ir_op_count_overflow");
      }
      const uint32_t Id = IR.GetID(CN).Value;
      if (Id >= kMaxFastSSA) {
        return Reject(Input.EntryRIP, "ssa_id_overflow");
      }
      const auto Op = IROp->Op;
      if (ScanSawTerm && Op != FEXCore::IR::IROps::OP_ENDBLOCK && Op != FEXCore::IR::IROps::OP_DUMMY) {
        return Reject(Input.EntryRIP, "op_after_terminator", FEXCore::IR::GetName(Op));
      }
      if (!IsSupportedPreRAOp(Op)) {
        return Reject(Input.EntryRIP, "unsupported_ir_op", FEXCore::IR::GetName(Op));
      }
      if (Op == FEXCore::IR::IROps::OP_GUESTOPCODE) {
        if (++ScanInsns > kCir3MaxGuestInsns) {
          return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
        }
      } else if (Input.ReadOnlyMemory) {
        if (Op == FEXCore::IR::IROps::OP_PUSH) {
          return Reject(Input.EntryRIP, "memory_write_unavailable", "Push");
        }
        if (Op == FEXCore::IR::IROps::OP_STOREMEM || Op == FEXCore::IR::IROps::OP_STOREMEMTSO) {
          return Reject(Input.EntryRIP, "memory_write_unavailable", "StoreMem");
        }
      }
      if (Op == FEXCore::IR::IROps::OP_CONDJUMP || Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
        ScanSawTerm = true;
      }
    }
    if (!ScanSawTerm) {
      return Reject(Input.EntryRIP, "missing_terminator");
    }
  }

  auto FindBlock = [&](uint32_t ID) -> std::optional<FEXCore::IR::Ref> {
    for (size_t i = 0u; i < BlockCount; ++i) if (Blocks[i].ID == ID) return Blocks[i].Node;
    return std::nullopt;
  };

  // Dedicated dynamic SSA temp-slot allocator strictly disjoint from guest GPRs 0..15.
  // All tracking structures live on the stack (zero heap allocations on decline).
  struct TlsBaseInfo { uint16_t SegSel = 0u; uint64_t Disp = 0u; };
  SmallNodeMap<TlsBaseInfo, kFastMapCap> NodeTlsInfo;
  SmallNodeMap<uint64_t, kFastMapCap> SsaEpOffset;
  // Only exact, full-width entry literals may enter this proof map.
  SmallNodeMap<uint64_t, kFastMapCap> SsaFullWidthEpOffset;
  SmallNodeMap<RspDeltaInfo, kFastMapCap> RspSub8Map;
  SmallNodeMap<RspDeltaInfo, kFastMapCap> RspAdd8Map;

  uint64_t SsaSlotValid[kMaxFastSSA / 64u]{};
  uint8_t SsaToSlot[kMaxFastSSA];
  uint64_t VecSlotValid[kMaxFastSSA / 64u]{};
  uint8_t VecToSlot[kMaxFastSSA];
  uint64_t RspDerivedNodeBits[kMaxFastSSA / 64u]{};
  // Full-width GPR copies may supply an indirect jump. Checked memory
  // loads require the separate proof below; other values remain excluded.
  uint64_t IndirectRegSlotMask = 0ULL;
  uint64_t IndirectAddrSlotMask = 0ULL;
  uint64_t IndirectMemSlotMask = 0ULL;
  std::optional<size_t> IndirectMemLoadRecord;
  bool IndirectMemUsesRelocatedAddress = false;
  auto IsIndirectRegSlot = [&](uint8_t Slot) noexcept -> bool {
    return Slot < 64u && (IndirectRegSlotMask & (1ULL << Slot)) != 0ULL;
  };
  auto IsIndirectAddrSlot = [&](uint8_t Slot) noexcept -> bool {
    return IsIndirectRegSlot(Slot) ||
        (Slot < 64u && (IndirectAddrSlotMask & (1ULL << Slot)) != 0ULL);
  };
  auto IsIndirectMemSlot = [&](uint8_t Slot) noexcept -> bool {
    return Slot < 64u && (IndirectMemSlotMask & (1ULL << Slot)) != 0ULL;
  };
  auto IsIndirectTargetSlot = [&](uint8_t Slot) noexcept -> bool {
    return IsIndirectRegSlot(Slot) || IsIndirectMemSlot(Slot);
  };
  auto IsPlainDisp64 = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> bool {
    if (Value.IsInvalid() || Value.IsImmediate()) return false;
    const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
    const auto C = ResolveLiteral(IR, Value, Input.EntryRIP);
    return H && H->Size == FEXCore::IR::OpSize::i64Bit && C && !C->IsEntrypointOffset;
  };
  uint64_t RspDerivedSlotMask = 0ULL;
  uint64_t RspCopySlotMask = 0ULL;
  uint16_t RspCopyBySlot[64u];

  auto SetSlot = [&](uint32_t Id, uint8_t Slot) noexcept {
    SsaSlotValid[Id >> 6] |= (1ULL << (Id & 63u));
    SsaToSlot[Id] = Slot;
  };
  auto HasSlot = [&](uint32_t Id) noexcept -> bool {
    return Id < kMaxFastSSA && ((SsaSlotValid[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL);
  };
  auto IsRspNodeId = [&](uint32_t Id) noexcept -> bool {
    return Id < kMaxFastSSA && ((RspDerivedNodeBits[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL);
  };

  uint8_t NextTempSlot = kCir3TempSlotBase;
  auto AllocRawTemp = [&]() noexcept -> std::optional<uint8_t> {
    if (NextTempSlot > kCir3MaxTempSlot) return std::nullopt;
    return NextTempSlot++;
  };
  auto AllocSsaTemp = [&](FEXCore::IR::Ref Node) noexcept -> std::optional<uint8_t> {
    const uint32_t Id = IR.GetID(Node).Value;
    if (Id >= kMaxFastSSA) return std::nullopt;
    if (HasSlot(Id)) return SsaToSlot[Id];
    const auto Slot = AllocRawTemp();
    if (!Slot) return std::nullopt;
    SetSlot(Id, *Slot);
    return Slot;
  };
  auto NodeIdOf = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint32_t> {
    if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
    return IR.GetID(IR.GetNode(Value)).Value;
  };
  auto ResolveSsaSlot = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint8_t> {
    const auto Id = NodeIdOf(Value);
    if (!Id || !HasSlot(*Id)) return std::nullopt;
    const uint8_t Slot = SsaToSlot[*Id];
    return IsTempSlot(Slot) ? std::optional<uint8_t>{Slot} : std::nullopt;
  };
  uint8_t NextVecTemp = kCir3VecTempBase;
  auto HasVecSlot = [&](uint32_t Id) noexcept -> bool {
    return Id < kMaxFastSSA && ((VecSlotValid[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL);
  };
  auto AllocVecTemp = [&](FEXCore::IR::Ref Node) noexcept -> std::optional<uint8_t> {
    const uint32_t Id = IR.GetID(Node).Value;
    if (Id >= kMaxFastSSA) return std::nullopt;
    if (HasVecSlot(Id)) return VecToSlot[Id];
    if (NextVecTemp >= kCir3VecSlots) return std::nullopt;
    const uint8_t Slot = NextVecTemp++;
    VecSlotValid[Id >> 6] |= (1ULL << (Id & 63u));
    VecToSlot[Id] = Slot;
    return Slot;
  };
  auto ResolveVecSlot = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint8_t> {
    const auto Id = NodeIdOf(Value);
    if (!Id || !HasVecSlot(*Id)) return std::nullopt;
    const uint8_t Slot = VecToSlot[*Id];
    return (Slot >= kCir3VecTempBase && Slot < kCir3VecSlots) ? std::optional<uint8_t>{Slot} : std::nullopt;
  };
  auto LookupEpOffset = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint64_t> {
    if (const auto C = TryResolveTrackedConst(IR, Value, Input.EntryRIP)) {
      // PUSH/STORE materialize this literal separately. Restrict this new
      // tracking to proven CALL exits rather than changing other proofs.
      if (C->IsEntrypointOffset) CallOnlyTrackedEntry = true;
      return C->IsEntrypointOffset ? std::optional<uint64_t>{C->Value} : std::nullopt;
    }
    const auto Id = NodeIdOf(Value);
    if (!Id) return std::nullopt;
    if (const uint64_t* V = SsaEpOffset.Find(*Id)) return *V;
    return std::nullopt;
  };
  auto LookupFullWidthEntry = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint64_t> {
    if (const auto C = ResolveLiteral(IR, Value, Input.EntryRIP)) {
      if (C->IsEntrypointOffset && C->FullWidthEntry && C->Value && IsCanonicalRIP(C->Value)) return C->Value;
      return std::nullopt;
    }
    const auto Id = NodeIdOf(Value);
    if (!Id) return std::nullopt;
    if (const uint64_t* V = SsaFullWidthEpOffset.Find(*Id)) return *V;
    return std::nullopt;
  };
  auto IsRspDerivedNode = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> bool {
    const auto Id = NodeIdOf(Value);
    return Id.has_value() && IsRspNodeId(*Id);
  };
  auto MarkRspDerived = [&](FEXCore::IR::Ref Node, uint8_t Slot) noexcept {
    const uint32_t Id = IR.GetID(Node).Value;
    if (Id < kMaxFastSSA) RspDerivedNodeBits[Id >> 6] |= (1ULL << (Id & 63u));
    if (Slot < 64u) RspDerivedSlotMask |= (1ULL << Slot);
  };

  RecordVec Records;
  bool RelocatableRecords[kCir3MaxRecords]{};
  auto Emit = [&](Cir3Op Op, uint8_t Width, uint8_t Dst, uint8_t Src, uint8_t Src2,
                  uint8_t FlagsMode, uint64_t Imm, uint16_t Reserved = 0u) noexcept -> const char* {
    if (Op == Cir3Op::Load || Op == Cir3Op::Store || Op == Cir3Op::LoadScaled ||
        Op == Cir3Op::StoreScaled || Op == Cir3Op::LoadTls || Op == Cir3Op::Bfe ||
        Op == Cir3Op::Bfi || Op == Cir3Op::SelectCc || Op == Cir3Op::Ctz ||
        Op == Cir3Op::Clz || Op == Cir3Op::RotateFlags || Op == Cir3Op::ShiftFlags ||
        Op == Cir3Op::CondSubNZCV || Op == Cir3Op::CondAddNZCV || Op == Cir3Op::AdcSbb) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_width";
    } else if (Op == Cir3Op::BitCount || Op == Cir3Op::Rev) {
      if (Width != 2u && Width != 4u && Width != 8u) return "invalid_width";
    } else if (Op == Cir3Op::LoadNzcv || Op == Cir3Op::StoreNzcv || Op == Cir3Op::CarryInvert) {
      if (Width != 4u) return "invalid_nzcv_width";
    } else if (Op == Cir3Op::LoadPf || Op == Cir3Op::LoadAf) {
      if (Width != 1u && Width != 4u && Width != 8u) return "invalid_flag_byte_width";
    } else if (Op == Cir3Op::StorePf || Op == Cir3Op::StoreAf || Op == Cir3Op::StoreDf) {
      if (Width != 1u) return "invalid_flag_byte_width";
    } else if (Op == Cir3Op::VecLoad || Op == Cir3Op::VecStore) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u && Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
               Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB) {
      if (Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::VecFromGpr || Op == Cir3Op::VecToGpr) {
      if (Width != 4u && Width != 8u) return "invalid_vec_gpr_width";
    } else if (Op == Cir3Op::VecExtractElem) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_elem_width";
    } else if (Op == Cir3Op::VecPmovmskb) {
      if (Width != 4u) return "invalid_vec_pmovmskb_width";
    } else if (Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI || Op == Cir3Op::VecInsertElem ||
               Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_vec_elem_width";
    } else if (Op == Cir3Op::VecAluExt) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u && Width != 16u) return "invalid_vec_width";
    } else if (Width != 4u && Width != 8u) {
      return "invalid_width";
    }
    if (Op == Cir3Op::VecLoad) {
      if (Dst >= kCir3VecSlots || Src > kCir3MaxTempSlot || Src2 != 0u) return "slot_oob";
    } else if (Op == Cir3Op::VecStore) {
      if (Dst != 0u || Src > kCir3MaxTempSlot || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
               Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::VecFromGpr) {
      if (Dst >= kCir3VecSlots || Src > kCir3MaxTempSlot || Src2 != 0u) return "slot_oob";
    } else if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
      if (Dst > kCir3MaxTempSlot || Src >= kCir3VecSlots || Src2 != 0u) return "slot_oob";
    } else if (Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI || Op == Cir3Op::VecAluExt ||
               Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::VecInsertElem) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 > kCir3MaxTempSlot) return "slot_oob";
    } else if (Dst > kCir3MaxTempSlot || Src > kCir3MaxTempSlot || Src2 > kCir3MaxTempSlot) {
      return "slot_oob";
    }
    if (Records.size() >= kCir3MaxRecords) return "record_count_overflow";
    RelocatableRecords[Records.size()] = false;
    Records.push_back(Cir3Record{static_cast<uint8_t>(Op), Width, Dst, Src, Src2, FlagsMode, Reserved, Imm});
    return nullptr;
  };

  auto MarkLastEntry = [&](const ResolvedConst& Literal, uint8_t Width) noexcept {
    if (!Literal.IsEntrypointOffset) return;
    // A truncated or non-user value cannot be relocated by adding a 64-bit
    // entry delta. Keep the old proof and the expanded proof disabled.
    if (!Literal.FullWidthEntry || Width != 8u || !Literal.Value ||
        !IsCanonicalRIP(Literal.Value) || Records.empty()) {
      BodyUsesUntrackedEntry = true;
      return;
    }
    RelocatableRecords[Records.size() - 1u] = true;
  };

  // Materialize an explicitly tracked full-width entry literal instead of
  // embedding it in a memory displacement, which has no relocation slot.
  // The same temporary holds the sum; the memory operation remains at its
  // original position and performs the normal checked access.
  auto CanMaterializeEntryOffset = [&](const std::optional<ResolvedConst>& C, uint16_t Scale) noexcept {
    return C && C->IsEntrypointOffset && C->FullWidthEntry &&
           C->Value && C->Value < (1ULL << 47) && Scale == 0u &&
           NextTempSlot <= kCir3MaxTempSlot && Records.size() + 3u <= kCir3MaxRecords;
  };
  auto EmitEntryAddress = [&](uint8_t Base, const ResolvedConst& Offset, uint8_t& Address) noexcept -> const char* {
    const auto Tmp = AllocRawTemp();
    if (!Tmp) return "temp_slot_overflow";
    BodyUsesEntry = true;
    if (const char* E = Emit(Cir3Op::Const, 8u, *Tmp, 0u, 0u, kCir3FlagImmMode, Offset.Value); E) return E;
    MarkLastEntry(Offset, 8u);
    if (const char* E = Emit(Cir3Op::Add, 8u, *Tmp, Base, *Tmp, 0u, 0u); E) return E;
    Address = *Tmp;
    return nullptr;
  };

  std::optional<size_t> LastFlagRecIdx;
  std::optional<uint8_t> LastFlagDstSlot;
  std::optional<PendingPushInfo> LastPush;
  std::optional<PendingPreSubPush> PendingPush;
  std::optional<PendingPopInfo> LastPop;
  std::optional<PendingPreAddPop> PendingPop;
  uint32_t TotalStores = 0u;

  auto InvalidateStackTracking = [&]() noexcept {
    LastPush.reset();
    PendingPush.reset();
    LastPop.reset();
    PendingPop.reset();
    RspCopySlotMask = 0ULL;
  };

  auto EmitBinaryAlu = [&](FEXCore::IR::Ref CN, const FEXCore::IR::IROp_Header* IROp, Cir3Op Op,
                           FEXCore::IR::OrderedNodeWrapper S1,
                           FEXCore::IR::OrderedNodeWrapper S2,
                           bool SetsFlag = false,
                           uint8_t ExtraFlags = 0u) noexcept -> const char* {
    const auto W = AluSizeToWidth(IROp->Size);
    if (!W) return "unsupported_alu_width";
    const auto Dst = AllocSsaTemp(CN);
    if (!Dst) return "temp_slot_overflow";
    const uint8_t BaseFlags = static_cast<uint8_t>((SetsFlag ? kCir3FlagWriteNZCV : uint8_t{0u}) | ExtraFlags);
    const bool Commutative = (Op == Cir3Op::Add || Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor);
    const auto C1 = TryResolveTrackedConst(IR, S1, Input.EntryRIP);
    const auto C2 = TryResolveTrackedConst(IR, S2, Input.EntryRIP);
    const char* Err = nullptr;
    if (C1 && C2 && !SetsFlag && Op != Cir3Op::AdcSbb) {
      const uint64_t A = C1->Value & WidthMask(*W);
      const uint64_t B = C2->Value & WidthMask(*W);
      uint64_t Folded = 0u;
      switch (Op) {
      case Cir3Op::Add: Folded = A + B; break;
      case Cir3Op::Sub: Folded = A - B; break;
      case Cir3Op::And: Folded = A & B; break;
      case Cir3Op::Or:  Folded = A | B; break;
      case Cir3Op::Xor: Folded = A ^ B; break;
      default: return "unsupported_alu_op";
      }
      // Only an affine, full-width expression with exactly one entry
      // literal has coefficient one under a PC change. Preserve that proof
      // on the emitted constant. In particular, plain - entry and
      // entry + entry cannot be rebased by adding the entry delta.
      if (*W == 8u && (Op == Cir3Op::Add || Op == Cir3Op::Sub) &&
          C1->IsEntrypointOffset != C2->IsEntrypointOffset &&
          (Op == Cir3Op::Add || C1->IsEntrypointOffset)) {
        const auto& Entry = C1->IsEntrypointOffset ? *C1 : *C2;
        const uint64_t Disp = C1->IsEntrypointOffset ? B : A;
        const bool SignedDisp32 = Disp <= 0x7fffffffULL || Disp >= 0xffffffff80000000ULL;
        if (Entry.FullWidthEntry && Entry.Value && Entry.Value < (1ULL << 47) &&
            SignedDisp32 && Folded && Folded < (1ULL << 47)) {
          if (const char* E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, Folded); E) return E;
          MarkLastEntry(ResolvedConst{Folded, true, true}, 8u);
          return nullptr;
        }
      }
      if (C1->IsEntrypointOffset || C2->IsEntrypointOffset) BodyUsesUntrackedEntry = true;
      return Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, Folded & WidthMask(*W));
    }
    // Other ALU forms still embed or transform the literal without an
    // independent fixup. Keep their expanded relocation proof disabled.
    if ((C1 && C1->IsEntrypointOffset) || (C2 && C2->IsEntrypointOffset)) BodyUsesUntrackedEntry = true;
    if (C2) {
      if (C1) {
        const auto Scratch = AllocRawTemp();
        if (!Scratch) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, *W, *Scratch, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) return E;
        Err = Emit(Op, *W, *Dst, *Scratch, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C2->Value & WidthMask(*W));
      } else {
        const auto Src1 = ResolveSsaSlot(S1);
        if (!Src1) return "undef_ssa_operand";
        Err = Emit(Op, *W, *Dst, *Src1, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C2->Value & WidthMask(*W));
      }
    } else if (C1) {
      const auto Src2 = ResolveSsaSlot(S2);
      if (!Src2) return "undef_ssa_operand";
      if (Commutative) {
        Err = Emit(Op, *W, *Dst, *Src2, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C1->Value & WidthMask(*W));
      } else {
        const auto Scratch = AllocRawTemp();
        if (!Scratch) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, *W, *Scratch, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) return E;
        Err = Emit(Op, *W, *Dst, *Scratch, *Src2, BaseFlags, 0u);
      }
    } else {
      const auto Src1 = ResolveSsaSlot(S1);
      const auto Src2 = ResolveSsaSlot(S2);
      if (!Src1 || !Src2) return "undef_ssa_operand";
      Err = Emit(Op, *W, *Dst, *Src1, *Src2, BaseFlags, 0u);
    }
    if (Err) return Err;
    const size_t OpRecIdx = Records.size() - 1u;
    if (SetsFlag) {
      LastFlagRecIdx = OpRecIdx;
      LastFlagDstSlot = *Dst;
      if (Op == Cir3Op::Add || Op == Cir3Op::And) {
        if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) return E;
      }
    }
    // Track TLS base + constant displacement for LoadTls fusion.
    if (*W == 8u && !SetsFlag && Op == Cir3Op::Add) {
      if (C2 && !C2->IsEntrypointOffset) {
        if (const auto Id1 = NodeIdOf(S1)) {
          if (const TlsBaseInfo* It = NodeTlsInfo.Find(*Id1)) {
            (void)NodeTlsInfo.Set(IR.GetID(CN).Value, TlsBaseInfo{It->SegSel, It->Disp + C2->Value});
          }
        }
      } else if (C1 && !C1->IsEntrypointOffset) {
        if (const auto Id2 = NodeIdOf(S2)) {
          if (const TlsBaseInfo* It = NodeTlsInfo.Find(*Id2)) {
            (void)NodeTlsInfo.Set(IR.GetID(CN).Value, TlsBaseInfo{It->SegSel, It->Disp + C1->Value});
          }
        }
      }
    }
    // Track RSP - 8 / RSP + 8 patterns for Pre-RA CallRel / Ret lowering.
    if (*W == 8u && !SetsFlag && C2 && !C2->IsEntrypointOffset && C2->Value == 8ULL && IsRspDerivedNode(S1)) {
      const auto Src1 = ResolveSsaSlot(S1);
      if (Src1) {
        if (Op == Cir3Op::Sub) {
          MarkRspDerived(CN, *Dst);
          (void)RspSub8Map.Set(IR.GetID(CN).Value, RspDeltaInfo{*Src1, *Dst, OpRecIdx});
          if (PendingPush && NodeIdOf(S1) == PendingPush->OldRspNodeId) {
            LastPush = PendingPushInfo{
                *Dst, *Src1, PendingPush->IsCallRetAddr, PendingPush->ValIsRsp,
                PendingPush->RetAddr, PendingPush->PreStoreConstRecIdx, std::nullopt,
                PendingPush->StoreRecIdx, OpRecIdx, PendingPush->FullWidthReturnEntry};
            PendingPush.reset();
          }
        } else if (Op == Cir3Op::Add) {
          MarkRspDerived(CN, *Dst);
          (void)RspAdd8Map.Set(IR.GetID(CN).Value, RspDeltaInfo{*Src1, *Dst, OpRecIdx});
          if (PendingPop && NodeIdOf(S1) == PendingPop->OldRspNodeId) {
            LastPop = PendingPopInfo{PendingPop->OutSlot, *Dst, PendingPop->LoadRecIdx, OpRecIdx};
            PendingPop.reset();
          }
        }
      }
    }
    return nullptr;
  };

  auto EmitSelectImpl = [&](FEXCore::IR::Ref CN,
                            uint8_t OutW,
                            FEXCore::IR::CondClass Cond,
                            FEXCore::IR::OrderedNodeWrapper TrueVal,
                            FEXCore::IR::OrderedNodeWrapper FalseVal) noexcept -> const char* {
    const auto Jcc = MapCondClassToX86Jcc(Cond);
    if (!Jcc) return "unsupported_select_cond";
    const auto Dst = AllocSsaTemp(CN);
    if (!Dst) return "temp_slot_overflow";
    const uint8_t ConstW = (OutW < 4u) ? uint8_t{4u} : OutW;
    if (OutW < 4u) {
      // Narrow SelectCc=27: fm=(cc<<4)|imm_mode, src=false_val, src2/imm=true_val.
      std::optional<uint8_t> FalseSlot = ResolveSsaSlot(FalseVal);
      if (!FalseSlot) {
        const auto C = TryResolveConst(IR, FalseVal, Input.EntryRIP);
        if (!C) return "undef_ssa_operand";
        FalseSlot = AllocRawTemp();
        if (!FalseSlot) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, ConstW, *FalseSlot, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(OutW)); E) {
          return E;
        }
      }
      if (const auto TrueImm = TryResolveConst(IR, TrueVal, Input.EntryRIP)) {
        const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 4) | kCir3FlagImmMode);
        if (const char* E = Emit(Cir3Op::SelectCc, OutW, *Dst, *FalseSlot, 0u, Fm, TrueImm->Value & WidthMask(OutW)); E) {
          return E;
        }
      } else {
        const auto TrueSlot = ResolveSsaSlot(TrueVal);
        if (!TrueSlot) return "undef_ssa_operand";
        const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 4);
        if (const char* E = Emit(Cir3Op::SelectCc, OutW, *Dst, *FalseSlot, *TrueSlot, Fm, 0u); E) {
          return E;
        }
      }
    } else {
      // Select=14: fm=(cc<<1)|imm_mode, src=true_val, src2/imm=false_val.
      std::optional<uint8_t> TrueSlot = ResolveSsaSlot(TrueVal);
      if (!TrueSlot) {
        const auto C = TryResolveConst(IR, TrueVal, Input.EntryRIP);
        if (!C) return "undef_ssa_operand";
        TrueSlot = AllocRawTemp();
        if (!TrueSlot) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, ConstW, *TrueSlot, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(OutW)); E) {
          return E;
        }
      }
      if (const auto FalseImm = TryResolveConst(IR, FalseVal, Input.EntryRIP)) {
        const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 1) | kCir3FlagImmMode);
        if (const char* E = Emit(Cir3Op::Select, OutW, *Dst, *TrueSlot, 0u, Fm, FalseImm->Value & WidthMask(OutW)); E) {
          return E;
        }
      } else {
        const auto FalseSlot = ResolveSsaSlot(FalseVal);
        if (!FalseSlot) return "undef_ssa_operand";
        const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 1);
        if (const char* E = Emit(Cir3Op::Select, OutW, *Dst, *TrueSlot, *FalseSlot, Fm, 0u); E) {
          return E;
        }
      }
    }
    LastFlagRecIdx.reset();
    LastFlagDstSlot.reset();
    return nullptr;
  };

  uint32_t GuestInsns = 0u;
  bool SawTerm = false;
  uint8_t TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
  uint8_t CondKind = 0u;
  uint64_t FallthroughRIP = 0u;
  uint64_t TakenRIP = 0u;
  std::optional<uint64_t> PendingStoreRip;
  std::optional<uint8_t> PendingStoreRipSlot;

  for (auto [CN, IROp] : IR.GetCode(Blocks[0].Node)) {
    if (!IROp) return Reject(Input.EntryRIP, "null_ir_op");
    if (SawTerm && IROp->Op != FEXCore::IR::IROps::OP_ENDBLOCK && IROp->Op != FEXCore::IR::IROps::OP_DUMMY) {
      return Reject(Input.EntryRIP, "op_after_terminator", FEXCore::IR::GetName(IROp->Op));
    }

    switch (IROp->Op) {
    case FEXCore::IR::IROps::OP_DUMMY:
    case FEXCore::IR::IROps::OP_BEGINBLOCK:
    case FEXCore::IR::IROps::OP_ENDBLOCK:
    case FEXCore::IR::IROps::OP_CODEBLOCK:
    case FEXCore::IR::IROps::OP_INLINECONSTANT:
    case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    case FEXCore::IR::IROps::OP_CONSTANT:
    case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET:
    case FEXCore::IR::IROps::OP_INVALIDATEFLAGS:
    case FEXCore::IR::IROps::OP_PREFETCH:
      break;

    case FEXCore::IR::IROps::OP_GUESTOPCODE:
      if (++GuestInsns > kCir3MaxGuestInsns) {
        return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
      }
      break;

    case FEXCore::IR::IROps::OP_LOADREGISTER: {
      const auto* Load = IR.GetOp<FEXCore::IR::IROp_LoadRegister>(CN);
      if (Load->Class == FEXCore::IR::RegClass::FPR) {
        if (IROp->Size != FEXCore::IR::OpSize::i128Bit || Load->Reg >= kGuestXmmCount) {
          return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
        }
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadRegister");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, static_cast<uint8_t>(Load->Reg), 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadRegister");
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || Load->Class != FEXCore::IR::RegClass::GPR || Load->Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadRegister");
      if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, static_cast<uint8_t>(Load->Reg), 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadRegister");
      }
      if (*W == 8u) IndirectRegSlotMask |= 1ULL << *Dst;
      if (Load->Reg == kGuestRspSlot && *W == 8u) {
        MarkRspDerived(CN, *Dst);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADCONTEXT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContext>(CN);
      if (P->Class == FEXCore::IR::RegClass::FPR && IROp->Size == FEXCore::IR::OpSize::i128Bit) {
        const auto XmmIdx = GuestXmmFromCtxOffset(static_cast<uint64_t>(P->Offset));
        if (!XmmIdx) return Reject(Input.EntryRIP, "unsupported_loadctx", "LoadContext");
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadContext");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, *XmmIdx, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadContext");
        }
        break;
      }
      if (P->Class == FEXCore::IR::RegClass::GPR && IROp->Size == FEXCore::IR::OpSize::i64Bit) {
        constexpr int64_t kFsOff = static_cast<int64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached));
        constexpr int64_t kGsOff = static_cast<int64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.gs_cached));
        if (static_cast<int64_t>(P->Offset) == kFsOff || static_cast<int64_t>(P->Offset) == kGsOff) {
          const bool IsGs = (static_cast<int64_t>(P->Offset) == kGsOff);
          const auto Dst = AllocSsaTemp(CN);
          if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadContext");
          if (const char* E = Emit(Cir3Op::LoadCtxField, 8u, *Dst, 0u, 0u, IsGs ? 2u : 1u, 0u); E) {
            return Reject(Input.EntryRIP, E, "LoadContext");
          }
          (void)NodeTlsInfo.Set(IR.GetID(CN).Value, TlsBaseInfo{IsGs ? uint16_t{1u} : uint16_t{0u}, 0u});
          break;
        }
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto GprIdx = GuestGprFromCtxOffset(static_cast<uint64_t>(P->Offset));
      if (!W || P->Class != FEXCore::IR::RegClass::GPR || !GprIdx) {
        return Reject(Input.EntryRIP, "unsupported_loadctx", "LoadContext");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadContext");
      if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, *GprIdx, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadContext");
      }
      if (*W == 8u) IndirectRegSlotMask |= 1ULL << *Dst;
      if (*GprIdx == kGuestRspSlot && *W == 8u) {
        MarkRspDerived(CN, *Dst);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREREGISTER: {
      const FEXCore::IR::PhysicalRegister DPR(CN);
      const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreRegister>(CN);
      if (DPR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed) {
        if (IROp->Size != FEXCore::IR::OpSize::i128Bit || DPR.Reg >= kGuestXmmCount) {
          return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
        }
        const auto Src = ResolveVecSlot(St->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "StoreRegister");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, static_cast<uint8_t>(DPR.Reg), *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreRegister");
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || DPR.AsRegClass() != FEXCore::IR::RegClass::GPRFixed || DPR.Reg >= kGuestGPRCount) {
        return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
      }
      const uint8_t ArchDst = static_cast<uint8_t>(DPR.Reg);
      if (const auto C = TryResolveTrackedConst(IR, St->Value, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Const, *W, ArchDst, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "StoreRegister");
        }
        MarkLastEntry(*C, *W);
        if (ArchDst == kGuestRspSlot) InvalidateStackTracking();
      } else {
        const auto Src = ResolveSsaSlot(St->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreRegister");
        if (const char* E = Emit(Cir3Op::Copy, *W, ArchDst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreRegister");
        }
        if (ArchDst == kGuestRspSlot) {
          const bool MatchesPush = LastPush && *W == 8u && *Src == LastPush->PushDstSlot;
          const bool MatchesPop = LastPop && *W == 8u && *Src == LastPop->NewRspSlot;
          RspCopySlotMask = 0ULL;
          if (*W == 8u && *Src < 64u && (RspDerivedSlotMask & (1ULL << *Src)) != 0ULL) {
            RspCopySlotMask |= (1ULL << *Src);
            RspCopyBySlot[*Src] = static_cast<uint16_t>(Records.size() - 1u);
            if (MatchesPush) LastPush->RspCopyRecIdx = Records.size() - 1u;
          }
          if (!MatchesPush) { LastPush.reset(); PendingPush.reset(); }
          if (!MatchesPop) { LastPop.reset(); PendingPop.reset(); }
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STORECONTEXT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
      constexpr uint64_t kDfOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]);
      if (IROp->Size == FEXCore::IR::OpSize::i8Bit && static_cast<uint64_t>(P->Offset) == kDfOffset) {
        const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (C) {
          const uint8_t Low = static_cast<uint8_t>(C->Value & 0xffu);
          if (Low == 0x01u || Low == 0xffu) {
            if (const char* E = Emit(Cir3Op::StoreDf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, (Low == 0xffu) ? 1u : 0u); E) {
              return Reject(Input.EntryRIP, E, "StoreDF");
            }
            break;
          }
        }
        return Reject(Input.EntryRIP, "unsupported_store_df", "StoreContext");
      }
      if (P->Class == FEXCore::IR::RegClass::FPR && IROp->Size == FEXCore::IR::OpSize::i128Bit) {
        const auto XmmIdx = GuestXmmFromCtxOffset(static_cast<uint64_t>(P->Offset));
        if (!XmmIdx) return Reject(Input.EntryRIP, "unsupported_ir_op", "StoreContext");
        const auto Src = ResolveVecSlot(P->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "StoreContext");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *XmmIdx, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreContext");
        }
        break;
      }
      constexpr uint64_t kRipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit &&
          P->Class == FEXCore::IR::RegClass::GPR &&
          static_cast<uint64_t>(P->Offset) == kRipOffset) {
        const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (C) {
          if (!IsCanonicalRIP(C->Value) || PendingStoreRipSlot) {
            return Reject(Input.EntryRIP, "unsupported_store_rip", "StoreContext");
          }
          PendingStoreRip = C->Value;
        } else {
          const auto Slot = ResolveSsaSlot(P->Value);
          if (!Slot || !IsIndirectTargetSlot(*Slot) || PendingStoreRip || PendingStoreRipSlot) {
            return Reject(Input.EntryRIP, "unsupported_store_rip", "StoreContext");
          }
          PendingStoreRipSlot = *Slot;
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto GprIdx = GuestGprFromCtxOffset(static_cast<uint64_t>(P->Offset));
      if (!W || P->Class != FEXCore::IR::RegClass::GPR || !GprIdx) {
        return Reject(Input.EntryRIP, "unsupported_ir_op", "StoreContext");
      }
      if (const auto C = TryResolveTrackedConst(IR, P->Value, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Const, *W, *GprIdx, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "StoreContext");
        }
        MarkLastEntry(*C, *W);
        if (*GprIdx == kGuestRspSlot) InvalidateStackTracking();
      } else {
        const auto Src = ResolveSsaSlot(P->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreContext");
        if (const char* E = Emit(Cir3Op::Copy, *W, *GprIdx, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreContext");
        }
        if (*GprIdx == kGuestRspSlot) {
          const bool MatchesPush = LastPush && *W == 8u && *Src == LastPush->PushDstSlot;
          const bool MatchesPop = LastPop && *W == 8u && *Src == LastPop->NewRspSlot;
          RspCopySlotMask = 0ULL;
          if (*W == 8u && *Src < 64u && (RspDerivedSlotMask & (1ULL << *Src)) != 0ULL) {
            RspCopySlotMask |= (1ULL << *Src);
            RspCopyBySlot[*Src] = static_cast<uint16_t>(Records.size() - 1u);
            if (MatchesPush) LastPush->RspCopyRecIdx = Records.size() - 1u;
          }
          if (!MatchesPush) { LastPush.reset(); PendingPush.reset(); }
          if (!MatchesPop) { LastPop.reset(); PendingPop.reset(); }
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_COPY: {
      const auto* Cp = IR.GetOp<FEXCore::IR::IROp_Copy>(CN);
      if (IROp->Size == FEXCore::IR::OpSize::i128Bit) {
        const auto Src = ResolveVecSlot(Cp->Source);
        if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "Copy");
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "Copy");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Copy");
        }
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_copy_width", "Copy");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Copy");
      if (const auto C = TryResolveTrackedConst(IR, Cp->Source, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Copy");
        }
        MarkLastEntry(*C, *W);
        if (C->IsEntrypointOffset) (void)SsaEpOffset.Set(IR.GetID(CN).Value, C->Value);
        if (*W == 8u && C->IsEntrypointOffset && C->FullWidthEntry &&
            C->Value && IsCanonicalRIP(C->Value)) {
          (void)SsaFullWidthEpOffset.Set(IR.GetID(CN).Value, C->Value);
        }
      } else {
        const auto Src = ResolveSsaSlot(Cp->Source);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Copy");
        if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Copy");
        }
        if (*W == 8u) {
          if (IsIndirectRegSlot(*Src)) IndirectRegSlotMask |= 1ULL << *Dst;
          else if (IsIndirectAddrSlot(*Src)) IndirectAddrSlotMask |= 1ULL << *Dst;
          if (IsIndirectMemSlot(*Src)) IndirectMemSlotMask |= 1ULL << *Dst;
        }
        if (const auto SrcId = NodeIdOf(Cp->Source)) {
          if (const uint64_t* It = SsaEpOffset.Find(*SrcId)) {
            (void)SsaEpOffset.Set(IR.GetID(CN).Value, *It);
          }
          if (*W == 8u) {
            if (const uint64_t* It = SsaFullWidthEpOffset.Find(*SrcId)) {
              (void)SsaFullWidthEpOffset.Set(IR.GetID(CN).Value, *It);
            }
          }
          if (IsRspNodeId(*SrcId) && *W == 8u) MarkRspDerived(CN, *Dst);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_SBFE: {
      const auto* Sb = IR.GetOp<FEXCore::IR::IROp_Sbfe>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Src = ResolveSsaSlot(Sb->Src);
      if (!W || !Src || static_cast<uint32_t>(Sb->Width) + static_cast<uint32_t>(Sb->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_sbfe", "Sbfe");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Sbfe");
      const uint64_t Imm = static_cast<uint64_t>(Sb->Width) | (static_cast<uint64_t>(Sb->lsb) << 8);
      if (const char* E = Emit(Cir3Op::Bfe, *W, *Dst, *Src, 0u,
                        static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), Imm); E) {
        return Reject(Input.EntryRIP, E, "Sbfe");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFE: {
      const auto* Bfe = IR.GetOp<FEXCore::IR::IROp_Bfe>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || Bfe->Width == 0u || static_cast<uint32_t>(Bfe->Width) + static_cast<uint32_t>(Bfe->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_bfe", "Bfe");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfe");
      const auto Src = ResolveSsaSlot(Bfe->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfe");
      if (*W == 8u && Bfe->lsb == 0u && Bfe->Width == 32u) {
        if (const char* E = Emit(Cir3Op::Copy, 4u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Bfe");
        }
      } else {
        const uint64_t Imm = static_cast<uint64_t>(Bfe->Width) | (static_cast<uint64_t>(Bfe->lsb) << 8);
        if (const char* E = Emit(Cir3Op::Bfe, *W, *Dst, *Src, 0u, kCir3FlagImmMode, Imm); E) {
          return Reject(Input.EntryRIP, E, "Bfe");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFI: {
      const auto* Bfi = IR.GetOp<FEXCore::IR::IROp_Bfi>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W || static_cast<uint32_t>(Bfi->Width) + static_cast<uint32_t>(Bfi->lsb) > static_cast<uint32_t>(*W) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_bfi", "Bfi");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
      const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Base = ResolveSsaSlot(Bfi->Dest);
      if (!Base) {
        const auto C = TryResolveConst(IR, Bfi->Dest, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfi");
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
        if (const char* E = Emit(Cir3Op::Const, CW, *Base, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(CW)); E) {
          return Reject(Input.EntryRIP, E, "Bfi");
        }
      }
      std::optional<uint8_t> Ins = ResolveSsaSlot(Bfi->Src);
      if (!Ins) {
        const auto C = TryResolveConst(IR, Bfi->Src, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "Bfi");
        Ins = AllocRawTemp();
        if (!Ins) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfi");
        if (const char* E = Emit(Cir3Op::Const, CW, *Ins, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(CW)); E) {
          return Reject(Input.EntryRIP, E, "Bfi");
        }
      }
      const uint64_t Imm = static_cast<uint64_t>(Bfi->Width) | (static_cast<uint64_t>(Bfi->lsb) << 8);
      if (const char* E = Emit(Cir3Op::Bfi, *W, *Dst, *Base, *Ins, kCir3FlagImmMode, Imm); E) {
        return Reject(Input.EntryRIP, E, "Bfi");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NOT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Not>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_not_width", "Not");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Not");
      const auto Src = ResolveSsaSlot(P->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Not");
      if (const char* E = Emit(Cir3Op::Not, *W, *Dst, *Src, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Not");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NEG: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Neg>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || P->Cond != FEXCore::IR::CondClass::AL) {
        return Reject(Input.EntryRIP, "unsupported_neg", "Neg");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Neg");
      const auto Src = ResolveSsaSlot(P->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Neg");
      const auto Zero = AllocRawTemp();
      if (!Zero) return Reject(Input.EntryRIP, "temp_slot_overflow", "Neg");
      if (const char* E = Emit(Cir3Op::Const, *W, *Zero, 0u, 0u, kCir3FlagImmMode, 0u); E) {
        return Reject(Input.EntryRIP, E, "Neg");
      }
      if (const char* E = Emit(Cir3Op::Sub, *W, *Dst, *Zero, *Src, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Neg");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LSHL:
    case FEXCore::IR::IROps::OP_LSHR:
    case FEXCore::IR::IROps::OP_ASHR: {
      Cir3Op ShOp = Cir3Op::Shl;
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      const char* OpName = "Lshl";
      if (IROp->Op == FEXCore::IR::IROps::OP_LSHL) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Lshl>(CN);
        ShOp = Cir3Op::Shl; S1 = P->Src1; S2 = P->Src2; OpName = "Lshl";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_LSHR) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Lshr>(CN);
        ShOp = Cir3Op::Shr; S1 = P->Src1; S2 = P->Src2; OpName = "Lshr";
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Ashr>(CN);
        ShOp = Cir3Op::Sar; S1 = P->Src1; S2 = P->Src2; OpName = "Ashr";
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_shift_width", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const uint64_t ShiftMask = static_cast<uint64_t>(*W) * 8u - 1u;
      if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
        if (const char* E = Emit(ShOp, *W, *Dst, *Src1, 0u, kCir3FlagImmMode, C2->Value & ShiftMask); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        const auto Src2 = ResolveSsaSlot(S2);
        if (!Src2) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        if (const char* E = Emit(ShOp, *W, *Dst, *Src1, *Src2, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NZCVSELECT: {
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelect>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_nzcvselect", "NZCVSelect");
      if (const char* E = EmitSelectImpl(CN, *W, Sel->Cond, Sel->TrueVal, Sel->FalseVal); E) {
        return Reject(Input.EntryRIP, E, "NZCVSelect");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_SELECT: {
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_Select>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto CW = MemSizeToWidth(Sel->CompareSize);
      if (!W || !CW) return Reject(Input.EntryRIP, "unsupported_select", "Select");
      const uint8_t ConstCW = (*CW < 4u) ? uint8_t{4u} : *CW;
      std::optional<uint8_t> Cmp1 = ResolveSsaSlot(Sel->Cmp1);
      if (!Cmp1) {
        const auto C = TryResolveConst(IR, Sel->Cmp1, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_select_cmp", "Select");
        Cmp1 = AllocRawTemp();
        if (!Cmp1) return Reject(Input.EntryRIP, "temp_slot_overflow", "Select");
        if (const char* E = Emit(Cir3Op::Const, ConstCW, *Cmp1, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*CW)); E) {
          return Reject(Input.EntryRIP, E, "Select");
        }
      }
      const uint8_t SubFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      if (const auto Cmp2Imm = TryResolveConst(IR, Sel->Cmp2, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Sub, *CW, 0u, *Cmp1, 0u, static_cast<uint8_t>(SubFlags | kCir3FlagImmMode),
                          Cmp2Imm->Value & WidthMask(*CW)); E) {
          return Reject(Input.EntryRIP, E, "Select");
        }
      } else {
        const auto Cmp2 = ResolveSsaSlot(Sel->Cmp2);
        if (!Cmp2) return Reject(Input.EntryRIP, "unsupported_select_cmp", "Select");
        if (const char* E = Emit(Cir3Op::Sub, *CW, 0u, *Cmp1, *Cmp2, SubFlags, 0u); E) {
          return Reject(Input.EntryRIP, E, "Select");
        }
      }
      if (const char* E = EmitSelectImpl(CN, *W, Sel->Cond, Sel->TrueVal, Sel->FalseVal); E) {
        return Reject(Input.EntryRIP, E, "Select");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmCheckAlignment>(CN);
      if (P->Addr.IsInvalid() || P->Addr.IsImmediate()) {
        return Reject(Input.EntryRIP, "invalid_align_addr", "WasmCheckAlignment");
      }
      if (P->Alignment == 0u || (P->Alignment & (P->Alignment - 1u)) != 0u) {
        return Reject(Input.EntryRIP, "invalid_align_check", "WasmCheckAlignment");
      }
      const auto* AddrOp = IR.GetOp<FEXCore::IR::IROp_Header>(P->Addr);
      const auto W = AddrOp ? AluSizeToWidth(AddrOp->Size) : std::nullopt;
      if (!W) return Reject(Input.EntryRIP, "unsupported_align_addr", "WasmCheckAlignment");
      if (P->Alignment == 1u) break;

      const uint64_t Mask = static_cast<uint64_t>(P->Alignment) - 1ULL;
      if (const auto C = TryResolveConst(IR, P->Addr, Input.EntryRIP)) {
        // Entry-relative literals are deliberately marked untracked by
        // TryResolveConst: folding their check cannot authorize relocation.
        if ((C->Value & Mask) == 0ULL) break;
        return Reject(Input.EntryRIP, "misaligned_const_addr", "WasmCheckAlignment");
      }
      const auto Slot = ResolveSsaSlot(P->Addr);
      if (!Slot) return Reject(Input.EntryRIP, "unsupported_align_addr", "WasmCheckAlignment");
      // Preserve the check at its original IR position. CIR failure leaves
      // the frame and pending stores uncommitted for the normal JIT retry.
      if (const char* E = Emit(Cir3Op::CheckAlign, *W, 0u, *Slot, 0u, 0u, P->Alignment); E) {
        return Reject(Input.EntryRIP, E, "WasmCheckAlignment");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADMEM:
    case FEXCore::IR::IROps::OP_LOADMEMTSO:
    case FEXCore::IR::IROps::OP_WASMLOADMEM:
    case FEXCore::IR::IROps::OP_WASMLOADMEMTSO: {
      const bool IsTso = (IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO ||
                          IROp->Op == FEXCore::IR::IROps::OP_WASMLOADMEMTSO);
      const bool IsGeneric = (IROp->Op == FEXCore::IR::IROps::OP_LOADMEM ||
                              IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO);
      const char* OpName = IsGeneric ? (IsTso ? "LoadMemTSO" : "LoadMem")
                                     : (IsTso ? "WasmLoadMemTSO" : "WasmLoadMem");
      FEXCore::IR::RegClass LoadClass {};
      FEXCore::IR::OrderedNodeWrapper LoadAddr {}, LoadOffset {};
      FEXCore::IR::MemOffsetType LoadOffsetType = FEXCore::IR::MemOffsetType::SXTX;
      uint8_t LoadOffsetScale = 0u;
      if (IROp->Op == FEXCore::IR::IROps::OP_LOADMEMTSO) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMemTSO>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_LOADMEM) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadMem>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset;
        LoadOffsetType = L->OffsetType; LoadOffsetScale = L->OffsetScale;
      } else if (IsTso) {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_WasmLoadMemTSO>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset; LoadOffsetScale = L->OffsetScale;
      } else {
        const auto* L = IR.GetOp<FEXCore::IR::IROp_WasmLoadMem>(CN);
        LoadClass = L->Class; LoadAddr = L->Addr; LoadOffset = L->Offset; LoadOffsetScale = L->OffsetScale;
      }
      if (LoadClass == FEXCore::IR::RegClass::FPR) {
        const auto VW = VecMemSizeToWidth(IROp->Size);
        if (!VW) return Reject(Input.EntryRIP, "unsupported_vec_load_width", OpName);
        uint16_t ScaleLog2 = 0u;
        if (!LoadOffset.IsInvalid()) {
          if (LoadOffsetType != FEXCore::IR::MemOffsetType::SXTX) {
            return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
          }
          if (LoadOffsetScale == 1u) ScaleLog2 = 0u;
          else if (LoadOffsetScale == 2u) ScaleLog2 = 1u;
          else if (LoadOffsetScale == 4u) ScaleLog2 = 2u;
          else if (LoadOffsetScale == 8u) ScaleLog2 = 3u;
          else return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
        }
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
        std::optional<uint8_t> Base = ResolveSsaSlot(LoadAddr);
        if (!Base) {
          const auto AddrC = TryResolveTrackedConst(IR, LoadAddr, Input.EntryRIP);
          if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
          Base = AllocRawTemp();
          if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
          if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          MarkLastEntry(*AddrC, 8u);
        }
        if (!LoadOffset.IsInvalid()) {
          if (const auto OffC = TryResolveConst(IR, LoadOffset, Input.EntryRIP)) {
            const uint64_t Disp = OffC->Value << ScaleLog2;
            if (const char* E = Emit(Cir3Op::VecLoad, *VW, *Dst, *Base, 0u, kCir3FlagImmMode, Disp); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            const auto Idx = ResolveSsaSlot(LoadOffset);
            if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
            uint8_t OffSlot = *Idx;
            if (ScaleLog2 != 0u) {
              const auto ShT = AllocRawTemp();
              if (!ShT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
              if (const char* E = Emit(Cir3Op::Shl, 8u, *ShT, *Idx, 0u, kCir3FlagImmMode, ScaleLog2); E) {
                return Reject(Input.EntryRIP, E, OpName);
              }
              OffSlot = *ShT;
            }
            const auto EaT = AllocRawTemp();
            if (!EaT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
            if (const char* E = Emit(Cir3Op::Add, 8u, *EaT, *Base, OffSlot, 0u, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            if (const char* E = Emit(Cir3Op::VecLoad, *VW, *Dst, *EaT, 0u, 0u, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
        } else {
          if (const char* E = Emit(Cir3Op::VecLoad, *VW, *Dst, *Base, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        break;
      }
      if (LoadClass != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_load", OpName);
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_load_width", OpName);
      uint16_t ScaleLog2 = 0u;
      if (!LoadOffset.IsInvalid()) {
        if (LoadOffsetType != FEXCore::IR::MemOffsetType::SXTX) {
          return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
        }
        if (LoadOffsetScale == 1u) ScaleLog2 = 0u;
        else if (LoadOffsetScale == 2u) ScaleLog2 = 1u;
        else if (LoadOffsetScale == 4u) ScaleLog2 = 2u;
        else if (LoadOffsetScale == 8u) ScaleLog2 = 3u;
        else return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
      }
      std::optional<uint8_t> Base = ResolveSsaSlot(LoadAddr);
      if (!Base) {
        const auto AddrC = TryResolveTrackedConst(IR, LoadAddr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        MarkLastEntry(*AddrC, 8u);
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      size_t LoadRecIdx = Records.size();
      std::optional<ResolvedConst> OffC = LoadOffset.IsInvalid() ? std::optional<ResolvedConst>{} :
          TryResolveTrackedConst(IR, LoadOffset, Input.EntryRIP);
      bool IsScaledDynamic = false;
      const bool CanRelocateOffset = CanMaterializeEntryOffset(OffC, ScaleLog2);
      const auto TlsAddrId = CanRelocateOffset ? NodeIdOf(LoadAddr) : std::optional<uint32_t>{};
      const bool IsTlsBase = TlsAddrId && NodeTlsInfo.Find(*TlsAddrId);
      if (CanRelocateOffset && !IsTlsBase) {
        uint8_t Address = 0u;
        if (const char* E = EmitEntryAddress(*Base, *OffC, Address); E) return Reject(Input.EntryRIP, E, OpName);
        LoadRecIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Load, *W, *Dst, Address, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else if (!LoadOffset.IsInvalid()) {
        if (OffC && OffC->IsEntrypointOffset) BodyUsesUntrackedEntry = true;
        if (OffC) {
          const uint64_t Disp = OffC->Value << ScaleLog2;
          bool EmittedTls = false;
          if (const auto AddrId = NodeIdOf(LoadAddr)) {
            if (const TlsBaseInfo* It = NodeTlsInfo.Find(*AddrId)) {
              const uint64_t EffDisp = It->Disp + Disp;
              const uint8_t Fm = (EffDisp != 0u) ? kCir3FlagImmMode : 0u;
              if (const char* E = Emit(Cir3Op::LoadTls, *W, *Dst, 0u, 0u, Fm, EffDisp, It->SegSel); E) {
                return Reject(Input.EntryRIP, E, OpName);
              }
              EmittedTls = true;
            }
          }
          if (!EmittedTls) {
            if (const char* E = Emit(Cir3Op::Load, *W, *Dst, *Base, 0u, kCir3FlagImmMode, Disp); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
        } else {
          const auto Idx = ResolveSsaSlot(LoadOffset);
          if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
          if (const char* E = Emit(Cir3Op::LoadScaled, *W, *Dst, *Base, *Idx, 0u, 0u, ScaleLog2); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          IsScaledDynamic = true;
        }
      } else {
        bool EmittedTls = false;
        if (const auto AddrId = NodeIdOf(LoadAddr)) {
          if (const TlsBaseInfo* It = NodeTlsInfo.Find(*AddrId)) {
            const uint64_t EffDisp = It->Disp;
            const uint8_t Fm = (EffDisp != 0u) ? kCir3FlagImmMode : 0u;
            if (const char* E = Emit(Cir3Op::LoadTls, *W, *Dst, 0u, 0u, Fm, EffDisp, It->SegSel); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            EmittedTls = true;
          }
        }
        if (!EmittedTls) {
          if (const char* E = Emit(Cir3Op::Load, *W, *Dst, *Base, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
      }
      // A single guest instruction can use this checked load as its
      // indirect target. In the RIP-relative case, trace the address back to
      // exactly one full-width entry literal. The load itself remains a
      // runtime memory read; its result is never a relocation.
      const auto AddrSlot = ResolveSsaSlot(LoadAddr);
      const bool PlainOffset = LoadOffset.IsInvalid() ||
          (LoadOffsetScale == 1u && IsPlainDisp64(LoadOffset));
      bool RipAddress = false;
      if (*W == 8u && GuestInsns == 1u && Input.GuestCodeBytes > 0u &&
          Input.GuestCodeBytes <= 15u && Input.EntryRIP > 0u &&
          Input.EntryRIP < (1ULL << 47) && BodyUsesEntry &&
          !BodyUsesUntrackedEntry && PlainOffset) {
        // Accept only a sign-extended x86 disp32. Never reinterpret an
        // arbitrary constant, truncated entry offset, or register as RIP.
        const auto SignedDisp32 = [](uint64_t V) noexcept -> std::optional<int64_t> {
          if (V <= 0x7fffffffULL) return static_cast<int64_t>(V);
          if (V >= 0xffffffff80000000ULL) return -1 - static_cast<int64_t>(~V);
          return std::nullopt;
        };
        const auto Offset = OffC ? SignedDisp32(OffC->Value) : std::optional<int64_t>{0};
        uint8_t Slot = *Base;
        size_t Before = LoadRecIdx;
        int64_t Bias = 0;
        std::optional<size_t> Root;
        // Only full-width copies and adds of signed immediates preserve the
        // provenance of an explicitly relocated entry literal.
        while (Before && Slot >= kCir3TempSlotBase) {
          const size_t At = --Before;
          const auto& R = Records[At];
          if (R.Dst != Slot) continue;
          if (R.Width != 8u) break;
          if (R.Op == static_cast<uint8_t>(Cir3Op::Copy) &&
              R.FlagsMode == 0u && R.Src2 == 0u && R.Imm == 0u) {
            Slot = R.Src;
            continue;
          }
          if (R.Op == static_cast<uint8_t>(Cir3Op::Add) &&
              R.FlagsMode == kCir3FlagImmMode && R.Src2 == 0u) {
            const auto Disp = SignedDisp32(R.Imm);
            if (!Disp) break;
            Bias += *Disp; // At most kCir3MaxRecords signed 32-bit terms.
            Slot = R.Src;
            continue;
          }
          if (R.Op == static_cast<uint8_t>(Cir3Op::Const) &&
              R.FlagsMode == kCir3FlagImmMode && RelocatableRecords[At]) Root = At;
          break;
        }
        if (Root && Offset) {
          bool UniqueRoot = true;
          for (size_t I = 0u; I < LoadRecIdx; ++I) {
            if (RelocatableRecords[I] && I != *Root) { UniqueRoot = false; break; }
          }
          const uint64_t Literal = Records[*Root].Imm;
          if (UniqueRoot && Literal > 0u && Literal < (1ULL << 47)) {
            const int64_t Effective = static_cast<int64_t>(Literal) + Bias + *Offset;
            const int64_t Disp = Effective - static_cast<int64_t>(Input.EntryRIP) -
                                 static_cast<int64_t>(Input.GuestCodeBytes);
            RipAddress = Effective > 0 && Effective < (1LL << 47) &&
                         Disp >= -0x80000000LL && Disp <= 0x7fffffffLL;
          }
        }
      }
      const bool RegAddress = AddrSlot && IsIndirectAddrSlot(*AddrSlot) &&
                              !BodyUsesEntry && !BodyUsesUntrackedEntry;
      if (*W == 8u && (RegAddress || RipAddress) && PlainOffset &&
          TotalStores == 0u && Records.size() == LoadRecIdx + 1u &&
          Records[LoadRecIdx].Op == static_cast<uint8_t>(Cir3Op::Load)) {
        bool PurePrefix = true;
        for (size_t I = 0; I < LoadRecIdx; ++I) {
          const auto& R = Records[I];
          const auto Op = static_cast<Cir3Op>(R.Op);
          if (R.Width != 8u || R.Dst < kCir3TempSlotBase ||
              (R.FlagsMode != 0u && R.FlagsMode != kCir3FlagImmMode) ||
              (Op != Cir3Op::Copy && Op != Cir3Op::Const && Op != Cir3Op::Add)) {
            PurePrefix = false;
            break;
          }
        }
        if (PurePrefix) {
          IndirectMemLoadRecord = LoadRecIdx;
          IndirectMemUsesRelocatedAddress = RipAddress;
          IndirectMemSlotMask |= 1ULL << *Dst;
        }
      }
      LastPush.reset();
      PendingPush.reset();
      if (!IsScaledDynamic && *W == 8u && (!OffC || (OffC->Value == 0u && !OffC->IsEntrypointOffset)) && IsRspDerivedNode(LoadAddr)) {
        if (const auto AddrId = NodeIdOf(LoadAddr)) {
          PendingPop = PendingPreAddPop{*AddrId, *Base, *Dst, LoadRecIdx};
        }
      } else {
        PendingPop.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_PUSH: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "Push");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Push>(CN);
      if (P->ValueSize != FEXCore::IR::OpSize::i64Bit || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_push_width", "Push");
      }
      if (TotalStores >= kCir3MaxStores) {
        return Reject(Input.EntryRIP, "store_count_overflow", "Push");
      }
      const auto Addr = ResolveSsaSlot(P->Addr);
      if (!Addr) return Reject(Input.EntryRIP, "undef_ssa_operand", "Push");
      std::optional<size_t> PreStoreConstIdx;
      std::optional<uint8_t> Val = ResolveSsaSlot(P->Value);
      std::optional<uint64_t> ValEp = LookupEpOffset(P->Value);
      const auto FullWidthVal = LookupFullWidthEntry(P->Value);
      const bool ValIsRsp = IsRspDerivedNode(P->Value);
      if (!Val) {
        const auto CVal = TryResolveTrackedConst(IR, P->Value, Input.EntryRIP);
        if (!CVal) return Reject(Input.EntryRIP, "undef_ssa_operand", "Push");
        Val = AllocRawTemp();
        if (!Val) return Reject(Input.EntryRIP, "temp_slot_overflow", "Push");
        PreStoreConstIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Const, 8u, *Val, 0u, 0u, kCir3FlagImmMode, CVal->Value); E) {
          return Reject(Input.EntryRIP, E, "Push");
        }
        MarkLastEntry(*CVal, 8u);
        if (CVal->IsEntrypointOffset) ValEp = CVal->Value;
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Push");
      const size_t StoreIdx = Records.size();
      if (const char* E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *Val, kCir3FlagImmMode, static_cast<uint64_t>(-8LL)); E) {
        return Reject(Input.EntryRIP, E, "Push");
      }
      ++TotalStores;
      const size_t SubIdx = Records.size();
      if (const char* E = Emit(Cir3Op::Sub, 8u, *Dst, *Addr, 0u, kCir3FlagImmMode, 8ULL); E) {
        return Reject(Input.EntryRIP, E, "Push");
      }
      LastPop.reset();
      PendingPop.reset();
      PendingPush.reset();
      if (IsRspDerivedNode(P->Addr)) {
        MarkRspDerived(CN, *Dst);
        (void)RspSub8Map.Set(IR.GetID(CN).Value, RspDeltaInfo{*Addr, *Dst, SubIdx});
        if (ValEp.has_value() && !ValIsRsp) {
          LastPush = PendingPushInfo{*Dst, *Addr, true, false, *ValEp, PreStoreConstIdx,
              std::nullopt, StoreIdx, SubIdx, FullWidthVal && *FullWidthVal == *ValEp};
        } else {
          LastPush.reset();
        }
      } else {
        LastPush.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ALLOCATEGPR: {
      if (!AllocSsaTemp(CN)) return Reject(Input.EntryRIP, "temp_slot_overflow", "AllocateGPR");
      break;
    }

    case FEXCore::IR::IROps::OP_RMWHANDLE: {
      const auto* H = IR.GetOp<FEXCore::IR::IROp_RMWHandle>(CN);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "RMWHandle");
      if (H->Value.IsInvalid()) break;
      if (const auto C = TryResolveConst(IR, H->Value, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, C->Value); E) {
          return Reject(Input.EntryRIP, E, "RMWHandle");
        }
        if (C->IsEntrypointOffset) (void)SsaEpOffset.Set(IR.GetID(CN).Value, C->Value);
      } else {
        const auto Src = ResolveSsaSlot(H->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "RMWHandle");
        if (const char* E = Emit(Cir3Op::Copy, 8u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "RMWHandle");
        }
        if (const auto SrcId = NodeIdOf(H->Value)) {
          if (const uint64_t* It = SsaEpOffset.Find(*SrcId)) {
            (void)SsaEpOffset.Set(IR.GetID(CN).Value, *It);
          }
          if (IsRspNodeId(*SrcId)) MarkRspDerived(CN, *Dst);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_POP: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Pop>(CN);
      if (P->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_pop_width", "Pop");
      }
      const auto Addr = ResolveSsaSlot(P->InoutAddr);
      if (!Addr) return Reject(Input.EntryRIP, "undef_ssa_operand", "Pop");
      std::optional<uint8_t> ValDst;
      if (!P->OutValue.IsInvalid() && !P->OutValue.IsImmediate()) {
        ValDst = AllocSsaTemp(IR.GetNode(P->OutValue));
      } else {
        ValDst = AllocSsaTemp(CN);
      }
      if (!ValDst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Pop");
      SetSlot(IR.GetID(CN).Value, *ValDst);
      // Match MemoryOps.cpp:3301-3302: load [InoutAddr] into OutValue, then
      // increment InoutAddr in-place by 8 (safe because InoutAddr is a private
      // RMWHandle temp slot in Pre-RA IR).
      const size_t LoadIdx = Records.size();
      if (const char* E = Emit(Cir3Op::Load, 8u, *ValDst, *Addr, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Pop");
      }
      if (LastFlagDstSlot && (*ValDst == *LastFlagDstSlot || *Addr == *LastFlagDstSlot)) {
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
      }
      LastPush.reset();
      PendingPush.reset();
      PendingPop.reset();
      // Match ColdIR2BExport.cpp:1675: for `pop %rsp` (OutValue == InoutAddr),
      // do NOT increment RSP after overwriting it with the popped value.
      if (*ValDst != *Addr) {
        const size_t AddIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Add, 8u, *Addr, *Addr, 0u, kCir3FlagImmMode, 8ULL); E) {
          return Reject(Input.EntryRIP, E, "Pop");
        }
        if (IsRspDerivedNode(P->InoutAddr)) {
          LastPop = PendingPopInfo{*ValDst, *Addr, LoadIdx, AddIdx};
        } else {
          LastPop.reset();
        }
      } else {
        LastPop.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADD: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Add>(CN);
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Add, P->Src1, P->Src2); E) {
        return Reject(Input.EntryRIP, E, "Add");
      }
      // Recognize only a full-width GPR plus a plain, non-PC-relative
      // displacement. This proof is used for memory addresses, not targets.
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit) {
        const auto A = ResolveSsaSlot(P->Src1);
        const auto B = ResolveSsaSlot(P->Src2);
        if ((A && IsIndirectRegSlot(*A) && IsPlainDisp64(P->Src2)) ||
            (B && IsIndirectRegSlot(*B) && IsPlainDisp64(P->Src1))) {
          IndirectAddrSlotMask |= 1ULL << SsaToSlot[IR.GetID(CN).Value];
        }
      }
      break;
    }
    case FEXCore::IR::IROps::OP_SUB:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Sub,
                                 IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Sub>(CN)->Src2); E) {
        return Reject(Input.EntryRIP, E, "Sub");
      }
      break;
    case FEXCore::IR::IROps::OP_AND:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::And,
                                 IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_And>(CN)->Src2); E) {
        return Reject(Input.EntryRIP, E, "And");
      }
      break;
    case FEXCore::IR::IROps::OP_OR:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Or,
                                 IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Or>(CN)->Src2); E) {
        return Reject(Input.EntryRIP, E, "Or");
      }
      break;
    case FEXCore::IR::IROps::OP_XOR:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Xor,
                                 IR.GetOp<FEXCore::IR::IROp_Xor>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Xor>(CN)->Src2); E) {
        return Reject(Input.EntryRIP, E, "Xor");
      }
      break;

    case FEXCore::IR::IROps::OP_ADDSHIFT:
    case FEXCore::IR::IROps::OP_SUBSHIFT: {
      const bool IsAdd = (IROp->Op == FEXCore::IR::IROps::OP_ADDSHIFT);
      const char* OpName = IsAdd ? "AddShift" : "SubShift";
      const auto W = AluSizeToWidth(IROp->Size);
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      FEXCore::IR::ShiftType ShiftKind = FEXCore::IR::ShiftType::LSL;
      uint8_t ShiftAmt = 0u;
      if (IsAdd) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AddShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShiftKind = P->Shift; ShiftAmt = P->ShiftAmount;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_SubShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShiftKind = P->Shift; ShiftAmt = P->ShiftAmount;
      }
      if (!W || ShiftAmt >= static_cast<uint8_t>((*W) * 8u)) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", OpName);
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_alu_operand", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const auto Src2 = ResolveSsaSlot(S2);
      if (!Src2) return Reject(Input.EntryRIP, "unsupported_alu_operand", OpName);
      uint8_t Rhs = *Src2;
      if (ShiftAmt != 0u) {
        Cir3Op ShOp = Cir3Op::Shl;
        switch (ShiftKind) {
        case FEXCore::IR::ShiftType::LSL: ShOp = Cir3Op::Shl; break;
        case FEXCore::IR::ShiftType::LSR: ShOp = Cir3Op::Shr; break;
        case FEXCore::IR::ShiftType::ASR: ShOp = Cir3Op::Sar; break;
        case FEXCore::IR::ShiftType::ROR: ShOp = Cir3Op::Ror; break;
        default: return Reject(Input.EntryRIP, "unsupported_shift_type", OpName);
        }
        const auto ShTmp = AllocRawTemp();
        if (!ShTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(ShOp, *W, *ShTmp, *Src2, 0u, kCir3FlagImmMode, ShiftAmt); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        Rhs = *ShTmp;
      }
      if (const char* E = Emit(IsAdd ? Cir3Op::Add : Cir3Op::Sub, *W, *Dst, *Src1, Rhs, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_MUL:
    case FEXCore::IR::IROps::OP_UMUL: {
      const bool IsUMul = (IROp->Op == FEXCore::IR::IROps::OP_UMUL);
      const char* OpName = IsUMul ? "UMul" : "Mul";
      const auto S1 = IsUMul ? IR.GetOp<FEXCore::IR::IROp_UMul>(CN)->Src1 : IR.GetOp<FEXCore::IR::IROp_Mul>(CN)->Src1;
      const auto S2 = IsUMul ? IR.GetOp<FEXCore::IR::IROp_UMul>(CN)->Src2 : IR.GetOp<FEXCore::IR::IROp_Mul>(CN)->Src2;
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_mul_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_mul_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      std::optional<uint8_t> Src2 = ResolveSsaSlot(S2);
      if (!Src2) {
        const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_mul_src2", OpName);
        Src2 = AllocRawTemp();
        if (!Src2) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src2, 0u, 0u, kCir3FlagImmMode, C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      if (const char* E = Emit(Cir3Op::Mul, *W, *Dst, *Src1, *Src2, 0x00u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_UMULH:
    case FEXCore::IR::IROps::OP_MULH: {
      const bool IsUMulH = (IROp->Op == FEXCore::IR::IROps::OP_UMULH);
      const char* OpName = IsUMulH ? "UMulH" : "MulH";
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_mulh_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      const auto S1 = IsUMulH ? IR.GetOp<FEXCore::IR::IROp_UMulH>(CN)->Src1 : IR.GetOp<FEXCore::IR::IROp_MulH>(CN)->Src1;
      const auto S2 = IsUMulH ? IR.GetOp<FEXCore::IR::IROp_UMulH>(CN)->Src2 : IR.GetOp<FEXCore::IR::IROp_MulH>(CN)->Src2;
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_mulh_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const uint8_t SignBit = IsUMulH ? 0x00u : 0x20u;
      if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Mulh, *W, *Dst, *Src1, 0u, static_cast<uint8_t>(SignBit | kCir3FlagImmMode), C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        const auto Src2 = ResolveSsaSlot(S2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_mulh_src2", OpName);
        if (const char* E = Emit(Cir3Op::Mulh, *W, *Dst, *Src1, *Src2, SignBit, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_UMULL:
    case FEXCore::IR::IROps::OP_SMULL: {
      const bool IsSigned = (IROp->Op == FEXCore::IR::IROps::OP_SMULL);
      const char* OpName = IsSigned ? "SMull" : "UMull";
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit) return Reject(Input.EntryRIP, "unsupported_mull_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      const auto S1 = IsSigned ? IR.GetOp<FEXCore::IR::IROp_SMull>(CN)->Src1 : IR.GetOp<FEXCore::IR::IROp_UMull>(CN)->Src1;
      const auto S2 = IsSigned ? IR.GetOp<FEXCore::IR::IROp_SMull>(CN)->Src2 : IR.GetOp<FEXCore::IR::IROp_UMull>(CN)->Src2;
      auto EmitExt32 = [&](FEXCore::IR::OrderedNodeWrapper Node) noexcept -> std::optional<uint8_t> {
        const auto T = AllocRawTemp();
        if (!T) return std::nullopt;
        if (const auto R = ResolveSsaSlot(Node)) {
          const char* E = IsSigned
              ? Emit(Cir3Op::Bfe, 8u, *T, *R, 0u, static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), 32u)
              : Emit(Cir3Op::Copy, 4u, *T, *R, 0u, 0u, 0u);
          return !E ? T : std::nullopt;
        }
        if (const auto C = TryResolveConst(IR, Node, Input.EntryRIP)) {
          const uint64_t Ext = IsSigned
              ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(C->Value))))
              : (C->Value & 0xffffffffULL);
          return !Emit(Cir3Op::Const, 8u, *T, 0u, 0u, kCir3FlagImmMode, Ext) ? T : std::nullopt;
        }
        return std::nullopt;
      };
      const auto E1 = EmitExt32(S1);
      const auto E2 = EmitExt32(S2);
      if (!E1 || !E2) return Reject(Input.EntryRIP, "unsupported_mull_src", OpName);
      if (const char* E = Emit(Cir3Op::Mul, 8u, *Dst, *E1, *E2, 0x00u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_REV: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Rev>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Src = ResolveSsaSlot(P->Src);
      if (!W || *W < 2u || !Src) return Reject(Input.EntryRIP, "unsupported_rev_operand", "Rev");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Rev");
      if (const char* E = Emit(Cir3Op::Rev, *W, *Dst, *Src, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Rev");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_FINDLSB:
    case FEXCore::IR::IROps::OP_FINDTRAILINGZEROES: {
      const bool IsLsb = (IROp->Op == FEXCore::IR::IROps::OP_FINDLSB);
      const char* OpName = IsLsb ? "FindLSB" : "FindTrailingZeroes";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto SrcNode = IsLsb ? IR.GetOp<FEXCore::IR::IROp_FindLSB>(CN)->Src
                                 : IR.GetOp<FEXCore::IR::IROp_FindTrailingZeroes>(CN)->Src;
      const auto Src = ResolveSsaSlot(SrcNode);
      if (!W || !Src) return Reject(Input.EntryRIP, "unsupported_ctz_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (const char* E = Emit(Cir3Op::Ctz, *W, *Dst, *Src, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_COUNTLEADINGZEROES:
    case FEXCore::IR::IROps::OP_FINDMSB: {
      const bool IsMsb = (IROp->Op == FEXCore::IR::IROps::OP_FINDMSB);
      const char* OpName = IsMsb ? "FindMSB" : "CountLeadingZeroes";
      const auto W = MemSizeToWidth(IROp->Size);
      const auto SrcNode = IsMsb ? IR.GetOp<FEXCore::IR::IROp_FindMSB>(CN)->Src
                                 : IR.GetOp<FEXCore::IR::IROp_CountLeadingZeroes>(CN)->Src;
      const auto Src = ResolveSsaSlot(SrcNode);
      if (!W || !Src) return Reject(Input.EntryRIP, "unsupported_clz_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (const char* E = Emit(Cir3Op::Clz, *W, *Dst, *Src, 0u, IsMsb ? 0x02u : 0x00u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_POPCOUNT: {
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Src = ResolveSsaSlot(IR.GetOp<FEXCore::IR::IROp_Popcount>(CN)->Src);
      if (!W || *W < 2u || !Src) return Reject(Input.EntryRIP, "unsupported_popcount", "Popcount");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Popcount");
      if (const char* E = Emit(Cir3Op::BitCount, *W, *Dst, *Src, 0u, 0x00u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Popcount");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ROR: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Ror>(CN);
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Ror, P->Src1, P->Src2); E) {
        return Reject(Input.EntryRIP, E, "Ror");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_EXTR: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Extr>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Lo = ResolveSsaSlot(P->Lower);
      const auto Hi = ResolveSsaSlot(P->Upper);
      if (!W || !Lo || !Hi) return Reject(Input.EntryRIP, "unsupported_extr_operand", "Extr");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Extr");
      const uint32_t Lsb = static_cast<uint32_t>(P->LSB) & (static_cast<uint32_t>(*W) * 8u - 1u);
      if (const char* E = Emit(Cir3Op::Extr, *W, *Dst, *Lo, *Hi, static_cast<uint8_t>(Lsb << 2), 0u); E) {
        return Reject(Input.EntryRIP, E, "Extr");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREMEM:
    case FEXCore::IR::IROps::OP_STOREMEMTSO: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "StoreMem");
      }
      const bool IsTso = (IROp->Op == FEXCore::IR::IROps::OP_STOREMEMTSO);
      const char* OpName = IsTso ? "StoreMemTSO" : "StoreMem";
      FEXCore::IR::RegClass SClass = FEXCore::IR::RegClass::Invalid;
      FEXCore::IR::OrderedNodeWrapper SAddr {}, SValue {}, SOffset {};
      FEXCore::IR::MemOffsetType SOffsetType = FEXCore::IR::MemOffsetType::SXTX;
      uint8_t SOffsetScale = 0u;
      if (IsTso) {
        const auto* S = IR.GetOp<FEXCore::IR::IROp_StoreMemTSO>(CN);
        SClass = S->Class; SAddr = S->Addr; SValue = S->Value; SOffset = S->Offset;
        SOffsetType = S->OffsetType; SOffsetScale = S->OffsetScale;
      } else {
        const auto* S = IR.GetOp<FEXCore::IR::IROp_StoreMem>(CN);
        SClass = S->Class; SAddr = S->Addr; SValue = S->Value; SOffset = S->Offset;
        SOffsetType = S->OffsetType; SOffsetScale = S->OffsetScale;
      }
      if (SClass == FEXCore::IR::RegClass::FPR) {
        const auto VW = VecMemSizeToWidth(IROp->Size);
        if (!VW) return Reject(Input.EntryRIP, "unsupported_vec_store_width", OpName);
        const uint32_t NParts = (*VW == 16u) ? 2u : 1u;
        if (TotalStores + NParts > kCir3MaxStores) {
          return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName);
        }
        uint16_t ScaleLog2 = 0u;
        if (!SOffset.IsInvalid()) {
          if (SOffsetType != FEXCore::IR::MemOffsetType::SXTX) {
            return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
          }
          if (SOffsetScale == 1u) ScaleLog2 = 0u;
          else if (SOffsetScale == 2u) ScaleLog2 = 1u;
          else if (SOffsetScale == 4u) ScaleLog2 = 2u;
          else if (SOffsetScale == 8u) ScaleLog2 = 3u;
          else return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
        }
        const auto XmmSrc = ResolveVecSlot(SValue);
        if (!XmmSrc) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
        std::optional<uint8_t> Base = ResolveSsaSlot(SAddr);
        if (!Base) {
          const auto AddrC = TryResolveTrackedConst(IR, SAddr, Input.EntryRIP);
          if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
          Base = AllocRawTemp();
          if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
          if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          MarkLastEntry(*AddrC, 8u);
        }
        if (!SOffset.IsInvalid()) {
          if (const auto OffC = TryResolveConst(IR, SOffset, Input.EntryRIP)) {
            const uint64_t Disp = OffC->Value << ScaleLog2;
            if (const char* E = Emit(Cir3Op::VecStore, *VW, 0u, *Base, *XmmSrc, kCir3FlagImmMode, Disp); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            const auto Idx = ResolveSsaSlot(SOffset);
            if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
            uint8_t OffSlot = *Idx;
            if (ScaleLog2 != 0u) {
              const auto ShT = AllocRawTemp();
              if (!ShT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
              if (const char* E = Emit(Cir3Op::Shl, 8u, *ShT, *Idx, 0u, kCir3FlagImmMode, ScaleLog2); E) {
                return Reject(Input.EntryRIP, E, OpName);
              }
              OffSlot = *ShT;
            }
            const auto EaT = AllocRawTemp();
            if (!EaT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
            if (const char* E = Emit(Cir3Op::Add, 8u, *EaT, *Base, OffSlot, 0u, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            if (const char* E = Emit(Cir3Op::VecStore, *VW, 0u, *EaT, *XmmSrc, 0u, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
        } else {
          if (const char* E = Emit(Cir3Op::VecStore, *VW, 0u, *Base, *XmmSrc, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        TotalStores += NParts;
        LastPush.reset();
        PendingPush.reset();
        LastPop.reset();
        PendingPop.reset();
        break;
      }
      if (SClass != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_store", OpName);
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_store_width", OpName);
      uint16_t ScaleLog2 = 0u;
      if (!SOffset.IsInvalid()) {
        if (SOffsetType != FEXCore::IR::MemOffsetType::SXTX) {
          return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
        }
        if (SOffsetScale == 1u) ScaleLog2 = 0u;
        else if (SOffsetScale == 2u) ScaleLog2 = 1u;
        else if (SOffsetScale == 4u) ScaleLog2 = 2u;
        else if (SOffsetScale == 8u) ScaleLog2 = 3u;
        else return Reject(Input.EntryRIP, "unsupported_mem_offset_mode", OpName);
      }
      std::optional<uint8_t> Base = ResolveSsaSlot(SAddr);
      if (!Base) {
        const auto AddrC = TryResolveTrackedConst(IR, SAddr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        MarkLastEntry(*AddrC, 8u);
      }
      std::optional<size_t> PreStoreConstIdx;
      std::optional<uint8_t> Val = ResolveSsaSlot(SValue);
      std::optional<uint64_t> ValEp = LookupEpOffset(SValue);
      const auto FullWidthVal = LookupFullWidthEntry(SValue);
      const bool ValIsRsp = IsRspDerivedNode(SValue);
      if (!Val) {
        const auto CVal = TryResolveTrackedConst(IR, SValue, Input.EntryRIP);
        if (!CVal) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Val = AllocRawTemp();
        if (!Val) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        PreStoreConstIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Const, CW, *Val, 0u, 0u, kCir3FlagImmMode, CVal->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        MarkLastEntry(*CVal, CW);
        if (CVal->IsEntrypointOffset) ValEp = CVal->Value;
      }
      if (TotalStores >= kCir3MaxStores) {
        return Reject(Input.EntryRIP, "store_count_overflow", OpName);
      }
      std::optional<ResolvedConst> OffC = SOffset.IsInvalid() ? std::optional<ResolvedConst>{} :
          TryResolveTrackedConst(IR, SOffset, Input.EntryRIP);
      bool IsScaledDynamic = false;
      size_t StoreIdx = Records.size();
      if (CanMaterializeEntryOffset(OffC, ScaleLog2)) {
        uint8_t Address = 0u;
        if (const char* E = EmitEntryAddress(*Base, *OffC, Address); E) return Reject(Input.EntryRIP, E, OpName);
        StoreIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Store, *W, 0u, Address, *Val, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else if (!SOffset.IsInvalid()) {
        if (OffC && OffC->IsEntrypointOffset) BodyUsesUntrackedEntry = true;
        if (OffC) {
          if (const char* E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val, kCir3FlagImmMode, OffC->Value << ScaleLog2); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        } else {
          const auto Idx = ResolveSsaSlot(SOffset);
          if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
          if (const char* E = Emit(Cir3Op::StoreScaled, *W, *Val, *Base, *Idx, 0u, 0u, ScaleLog2); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          IsScaledDynamic = true;
        }
      } else {
        if (const char* E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      ++TotalStores;
      LastPop.reset();
      PendingPop.reset();
      const auto AddrId = NodeIdOf(SAddr);
      const bool ZeroOff = (!IsScaledDynamic && (!OffC || (OffC->Value == 0u && !OffC->IsEntrypointOffset)));
      const bool Neg8Off = (!IsScaledDynamic && ScaleLog2 == 0u && OffC && !OffC->IsEntrypointOffset && OffC->Value == static_cast<uint64_t>(-8LL));
      if (*W == 8u && ValEp.has_value() && !ValIsRsp && AddrId && ZeroOff) {
        if (const RspDeltaInfo* It = RspSub8Map.Find(*AddrId)) {
          std::optional<size_t> PriorRspCopy;
          if (It->NewRspSlot < 64u && (RspCopySlotMask & (1ULL << It->NewRspSlot)) != 0ULL) {
            PriorRspCopy = static_cast<size_t>(RspCopyBySlot[It->NewRspSlot]);
          }
          LastPush = PendingPushInfo{
              It->NewRspSlot, It->OldRspSlot, true, false,
              *ValEp, PreStoreConstIdx, PriorRspCopy, StoreIdx, It->RecIdx, FullWidthVal && *FullWidthVal == *ValEp};
          PendingPush.reset();
        } else {
          LastPush.reset();
          PendingPush.reset();
        }
      } else if (*W == 8u && ValEp.has_value() && !ValIsRsp && AddrId && Neg8Off && IsRspDerivedNode(SAddr)) {
        PendingPush = PendingPreSubPush{*AddrId, *Base, true, false, *ValEp, PreStoreConstIdx,
            StoreIdx, FullWidthVal && *FullWidthVal == *ValEp};
        LastPush.reset();
      } else {
        LastPush.reset();
        PendingPush.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADDWITHFLAGS:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Add,
                                 IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src2, true); E) {
        return Reject(Input.EntryRIP, E, "AddWithFlags");
      }
      break;
    case FEXCore::IR::IROps::OP_SUBWITHFLAGS:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Sub,
                                 IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src2, true); E) {
        return Reject(Input.EntryRIP, E, "SubWithFlags");
      }
      break;
    case FEXCore::IR::IROps::OP_ANDWITHFLAGS: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_AndWithFlags>(CN);
      const auto NW = MemSizeToWidth(IROp->Size);
      if (NW && *NW < 4u) {
        const uint8_t Shift = static_cast<uint8_t>(32u - (*NW) * 8u);
        const uint64_t NMask = WidthMask(*NW);
        const auto Dst = AllocSsaTemp(CN);
        const auto ShT = AllocRawTemp();
        if (!Dst || !ShT) return Reject(Input.EntryRIP, "temp_slot_overflow", "AndWithFlags");
        std::optional<uint8_t> Src1 = ResolveSsaSlot(P->Src1);
        if (!Src1) {
          const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
          if (!C1) return Reject(Input.EntryRIP, "undef_ssa_operand", "AndWithFlags");
          Src1 = AllocRawTemp();
          if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "AndWithFlags");
          if (const char* E = Emit(Cir3Op::Const, 4u, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & NMask); E) {
            return Reject(Input.EntryRIP, E, "AndWithFlags");
          }
        }
        if (const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
          if (const char* E = Emit(Cir3Op::And, 4u, *Dst, *Src1, 0u, kCir3FlagImmMode, C2->Value & NMask); E) {
            return Reject(Input.EntryRIP, E, "AndWithFlags");
          }
        } else {
          const auto Src2 = ResolveSsaSlot(P->Src2);
          if (!Src2) return Reject(Input.EntryRIP, "undef_ssa_operand", "AndWithFlags");
          if (const char* E = Emit(Cir3Op::And, 4u, *Dst, *Src1, *Src2, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "AndWithFlags");
          }
          if (const char* E = Emit(Cir3Op::And, 4u, *Dst, *Dst, 0u, kCir3FlagImmMode, NMask); E) {
            return Reject(Input.EntryRIP, E, "AndWithFlags");
          }
        }
        if (const char* E = Emit(Cir3Op::Shl, 4u, *ShT, *Dst, 0u, kCir3FlagImmMode, Shift); E) {
          return Reject(Input.EntryRIP, E, "AndWithFlags");
        }
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        if (const char* E = Emit(Cir3Op::And, 4u, 0u, *ShT, *ShT, BaseFlags, 0u); E) {
          return Reject(Input.EntryRIP, E, "AndWithFlags");
        }
        if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "AndWithFlags");
        }
        // Leave LastFlagRecIdx/LastFlagDstSlot cleared so OP_STOREPF stores unshifted Dst & 0xff.
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
        break;
      }
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::And, P->Src1, P->Src2, true); E) {
        return Reject(Input.EntryRIP, E, "AndWithFlags");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADC:
      if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Adc");
      }
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::AdcSbb,
                                 IR.GetOp<FEXCore::IR::IROp_Adc>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Adc>(CN)->Src2, false, 0u); E) {
        return Reject(Input.EntryRIP, E, "Adc");
      }
      if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Adc");
      }
      break;
    case FEXCore::IR::IROps::OP_SBB:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::AdcSbb,
                                 IR.GetOp<FEXCore::IR::IROp_Sbb>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Sbb>(CN)->Src2, false, 0x20u); E) {
        return Reject(Input.EntryRIP, E, "Sbb");
      }
      break;
    case FEXCore::IR::IROps::OP_ADCWITHFLAGS:
      if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
        Records.pop_back();
      } else if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "AdcWithFlags");
      }
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::AdcSbb,
                                 IR.GetOp<FEXCore::IR::IROp_AdcWithFlags>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_AdcWithFlags>(CN)->Src2, true, 0u); E) {
        return Reject(Input.EntryRIP, E, "AdcWithFlags");
      }
      if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "AdcWithFlags");
      }
      break;
    case FEXCore::IR::IROps::OP_SBBWITHFLAGS:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::AdcSbb,
                                 IR.GetOp<FEXCore::IR::IROp_SbbWithFlags>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_SbbWithFlags>(CN)->Src2, true, 0x20u); E) {
        return Reject(Input.EntryRIP, E, "SbbWithFlags");
      }
      break;

    case FEXCore::IR::IROps::OP_ADDNZCV:
    case FEXCore::IR::IROps::OP_SUBNZCV:
    case FEXCore::IR::IROps::OP_TESTNZ: {
      const bool IsAdd = (IROp->Op == FEXCore::IR::IROps::OP_ADDNZCV);
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_SUBNZCV);
      const char* OpName = IsAdd ? "AddNZCV" : (IsSub ? "SubNZCV" : "TestNZ");
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_flag_cmp_width", OpName);
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      if (IsAdd) { const auto* P = IR.GetOp<FEXCore::IR::IROp_AddNZCV>(CN); S1 = P->Src1; S2 = P->Src2; }
      else if (IsSub) { const auto* P = IR.GetOp<FEXCore::IR::IROp_SubNZCV>(CN); S1 = P->Src1; S2 = P->Src2; }
      else { const auto* P = IR.GetOp<FEXCore::IR::IROp_TestNZ>(CN); S1 = P->Src1; S2 = P->Src2; }
      if (*W < 4u) {
        if (IsAdd) return Reject(Input.EntryRIP, "unsupported_flag_cmp_width", OpName);
        const uint8_t Shift = static_cast<uint8_t>(32u - (*W) * 8u);
        const uint64_t NMask = WidthMask(*W);
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        std::optional<uint8_t> S1Slot = ResolveSsaSlot(S1);
        const auto C1 = S1Slot ? std::nullopt : TryResolveConst(IR, S1, Input.EntryRIP);
        if (!S1Slot && !C1) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src1", OpName);
        const auto TmpA = AllocRawTemp();
        if (!TmpA) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (IsSub) {
          if (S1Slot) {
            if (const char* E = Emit(Cir3Op::Shl, 4u, *TmpA, *S1Slot, 0u, kCir3FlagImmMode, Shift); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            if (const char* E = Emit(Cir3Op::Const, 4u, *TmpA, 0u, 0u, kCir3FlagImmMode, (C1->Value & NMask) << Shift); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
          if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
            if (const char* E = Emit(Cir3Op::Sub, 4u, 0u, *TmpA, 0u,
                                     static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode),
                                     (C2->Value & NMask) << Shift); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            const auto S2Slot = ResolveSsaSlot(S2);
            const auto TmpB = AllocRawTemp();
            if (!S2Slot || !TmpB) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
            if (const char* E = Emit(Cir3Op::Shl, 4u, *TmpB, *S2Slot, 0u, kCir3FlagImmMode, Shift); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            if (const char* E = Emit(Cir3Op::Sub, 4u, 0u, *TmpA, *TmpB, BaseFlags, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
        } else {
          uint8_t A = 0u;
          if (S1Slot) {
            A = *S1Slot;
          } else {
            if (const char* E = Emit(Cir3Op::Const, 4u, *TmpA, 0u, 0u, kCir3FlagImmMode, C1->Value & NMask); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            A = *TmpA;
          }
          if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
            if (const char* E = Emit(Cir3Op::And, 4u, *TmpA, A, 0u, kCir3FlagImmMode, C2->Value & NMask); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            const auto S2Slot = ResolveSsaSlot(S2);
            if (!S2Slot) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
            if (const char* E = Emit(Cir3Op::And, 4u, *TmpA, A, *S2Slot, 0u, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
          if (const char* E = Emit(Cir3Op::Shl, 4u, *TmpA, *TmpA, 0u, kCir3FlagImmMode, Shift); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          if (const char* E = Emit(Cir3Op::And, 4u, 0u, *TmpA, *TmpA, BaseFlags, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
        break;
      }
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      const Cir3Op Op = IsAdd ? Cir3Op::Add : (IsSub ? Cir3Op::Sub : Cir3Op::And);
      if (const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP)) {
        if (const char* E = Emit(Op, *W, 0u, *Src1, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode),
                          C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        const auto Src2 = ResolveSsaSlot(S2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src2", OpName);
        if (const char* E = Emit(Op, *W, 0u, *Src1, *Src2, BaseFlags, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      LastFlagRecIdx = Records.size() - 1u;
      LastFlagDstSlot.reset();
      if (!IsSub) {
        if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_CARRYINVERT: {
      if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
        Records.pop_back();
      } else if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "CarryInvert");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADNZCV: {
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadNZCV");
      if (const char* E = Emit(Cir3Op::LoadNzcv, 4u, *Dst, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadNZCV");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_CONDSUBNZCV:
    case FEXCore::IR::IROps::OP_CONDADDNZCV: {
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_CONDSUBNZCV);
      const char* OpName = IsSub ? "CondSubNZCV" : "CondAddNZCV";
      FEXCore::IR::OrderedNodeWrapper Src1W {}, Src2W {};
      FEXCore::IR::CondClass CondC = FEXCore::IR::CondClass::EQ;
      uint8_t FalseN = 0u;
      if (IsSub) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_CondSubNZCV>(CN);
        Src1W = P->Src1; Src2W = P->Src2; CondC = P->Cond; FalseN = P->FalseNZCV;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_CondAddNZCV>(CN);
        Src1W = P->Src1; Src2W = P->Src2; CondC = P->Cond; FalseN = P->FalseNZCV;
      }
      const auto W = MemSizeToWidth(IROp->Size);
      const auto Jcc = MapCondClassToX86Jcc(CondC);
      if (!W || !Jcc || *Jcc == 10u || *Jcc == 11u) {
        return Reject(Input.EntryRIP, "unsupported_cond_addsub_nzcv", OpName);
      }
      const uint8_t ConstW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Src1 = ResolveSsaSlot(Src1W);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, Src1W, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_cond_addsub_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, ConstW, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      uint8_t Fm = static_cast<uint8_t>((*Jcc) << 4);
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto C2 = TryResolveConst(IR, Src2W, Input.EntryRIP)) {
        Fm |= kCir3FlagImmMode;
        ImmVal = C2->Value & WidthMask(*W);
      } else {
        const auto S2 = ResolveSsaSlot(Src2W);
        if (!S2) return Reject(Input.EntryRIP, "unsupported_cond_addsub_src2", OpName);
        Src2Slot = *S2;
      }
      if (const char* E = Emit(IsSub ? Cir3Op::CondSubNZCV : Cir3Op::CondAddNZCV, *W, 0u, *Src1, Src2Slot,
                        Fm, ImmVal, static_cast<uint16_t>(FalseN & 0x0fu)); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_SHIFTFLAGS: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_ShiftFlags>(CN);
      const auto W = MemSizeToWidth(P->Size);
      if (!W || IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_shiftflags", "ShiftFlags");
      }
      uint8_t KindFm = 0x00u;
      switch (P->Shift) {
      case FEXCore::IR::ShiftType::LSL: KindFm = 0x00u; break;
      case FEXCore::IR::ShiftType::LSR: KindFm = 0x20u; break;
      case FEXCore::IR::ShiftType::ASR: KindFm = 0x40u; break;
      default: return Reject(Input.EntryRIP, "unsupported_shiftflags_type", "ShiftFlags");
      }
      const uint8_t ConstW = (*W < 4u) ? uint8_t{4u} : *W;
      std::optional<uint8_t> Src1 = ResolveSsaSlot(P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_shiftflags_src1", "ShiftFlags");
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "ShiftFlags");
        if (const char* E = Emit(Cir3Op::Const, ConstW, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "ShiftFlags");
        }
      }
      std::optional<uint8_t> PfSlot = ResolveSsaSlot(P->PFInput);
      if (!PfSlot) {
        const auto CPf = TryResolveConst(IR, P->PFInput, Input.EntryRIP);
        if (!CPf) return Reject(Input.EntryRIP, "unsupported_shiftflags_pf", "ShiftFlags");
        PfSlot = AllocRawTemp();
        if (!PfSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "ShiftFlags");
        if (const char* E = Emit(Cir3Op::Const, 8u, *PfSlot, 0u, 0u, kCir3FlagImmMode, CPf->Value); E) {
          return Reject(Input.EntryRIP, E, "ShiftFlags");
        }
      }
      const auto ResSlot = ResolveSsaSlot(P->Result);
      if (!ResSlot) return Reject(Input.EntryRIP, "unsupported_shiftflags_result", "ShiftFlags");
      uint8_t Fm = static_cast<uint8_t>(KindFm | (P->InvertCF ? 0x02u : 0x00u));
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto ImmCnt = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
        Fm |= kCir3FlagImmMode;
        ImmVal = ImmCnt->Value & ((*W == 8u) ? 63ULL : 31ULL);
      } else {
        const auto CntSlot = ResolveSsaSlot(P->Src2);
        if (!CntSlot) return Reject(Input.EntryRIP, "unsupported_shiftflags_count", "ShiftFlags");
        Src2Slot = *CntSlot;
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "ShiftFlags");
      const uint16_t Rsv = static_cast<uint16_t>((static_cast<uint16_t>(*ResSlot) << 8) | static_cast<uint16_t>(*PfSlot));
      if (const char* E = Emit(Cir3Op::ShiftFlags, *W, *Dst, *Src1, Src2Slot, Fm, ImmVal, Rsv); E) {
        return Reject(Input.EntryRIP, E, "ShiftFlags");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_RMIFNZCV: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_RmifNZCV>(CN);
      const uint8_t Mask4 = static_cast<uint8_t>(P->Mask & 0x0fu);
      if (Mask4 == 0u) break;
      const uint8_t Rot = static_cast<uint8_t>(P->Rotate & 63u);
      const uint8_t BaseFm = static_cast<uint8_t>(Mask4 << 4);
      if (P->Src.IsInvalid()) {
        if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, Rot, static_cast<uint8_t>(BaseFm | kCir3FlagImmMode), 0u); E) {
          return Reject(Input.EntryRIP, E, "RmifNZCV");
        }
        break;
      }
      if (const auto C = TryResolveConst(IR, P->Src, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, Rot, static_cast<uint8_t>(BaseFm | kCir3FlagImmMode), C->Value); E) {
          return Reject(Input.EntryRIP, E, "RmifNZCV");
        }
        break;
      }
      const auto Src = ResolveSsaSlot(P->Src);
      if (!Src) return Reject(Input.EntryRIP, "unsupported_rmif_src", "RmifNZCV");
      if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *Src, Rot, BaseFm, 0u); E) {
        return Reject(Input.EntryRIP, E, "RmifNZCV");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ROTATEFLAGS: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_RotateFlags>(CN);
      const auto W = MemSizeToWidth(P->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_rotateflags_width", "RotateFlags");
      const uint64_t CntMask = (*W == 8u) ? 63ULL : 31ULL;
      uint8_t Fm = P->Left ? 0x00u : 0x20u;
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto CntC = TryResolveConst(IR, P->Shift, Input.EntryRIP)) {
        const uint64_t Masked = CntC->Value & CntMask;
        if (Masked == 0u) break;
        Fm |= kCir3FlagImmMode;
        ImmVal = Masked;
      } else {
        const auto CntSlot = ResolveSsaSlot(P->Shift);
        if (!CntSlot) return Reject(Input.EntryRIP, "unsupported_rotateflags_count", "RotateFlags");
        Src2Slot = *CntSlot;
      }
      std::optional<uint8_t> ResSlot = ResolveSsaSlot(P->Result);
      if (!ResSlot) {
        const auto CR = TryResolveConst(IR, P->Result, Input.EntryRIP);
        if (!CR) return Reject(Input.EntryRIP, "unsupported_rotateflags_result", "RotateFlags");
        ResSlot = AllocRawTemp();
        if (!ResSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "RotateFlags");
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (const char* E = Emit(Cir3Op::Const, CW, *ResSlot, 0u, 0u, kCir3FlagImmMode, CR->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "RotateFlags");
        }
      }
      if (const char* E = Emit(Cir3Op::RotateFlags, *W, 0u, *ResSlot, Src2Slot, Fm, ImmVal); E) {
        return Reject(Input.EntryRIP, E, "RotateFlags");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_STORENZCV: {
      const auto ValNode = IR.GetOp<FEXCore::IR::IROp_StoreNZCV>(CN)->Value;
      if (const auto C = TryResolveConst(IR, ValNode, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::StoreNzcv, 4u, 0u, 0u, 0u, kCir3FlagImmMode, C->Value & 0xffffffffULL); E) {
          return Reject(Input.EntryRIP, E, "StoreNZCV");
        }
      } else if (const auto ValSlot = ResolveSsaSlot(ValNode)) {
        if (const char* E = Emit(Cir3Op::StoreNzcv, 4u, 0u, *ValSlot, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreNZCV");
        }
      } else {
        return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreNZCV");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREPF: {
      const auto PfNode = IR.GetOp<FEXCore::IR::IROp_StorePF>(CN)->Value;
      const auto ValSlot = ResolveSsaSlot(PfNode);
      if (LastFlagRecIdx && ValSlot) {
        if (LastFlagDstSlot && *ValSlot == *LastFlagDstSlot) {
          Records[*LastFlagRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
        if (Records[*LastFlagRecIdx].Op == static_cast<uint8_t>(Cir3Op::Sub) &&
            (Records[*LastFlagRecIdx].FlagsMode & kCir3FlagImmMode) != 0u &&
            Records[*LastFlagRecIdx].Imm == 0ULL &&
            Records[*LastFlagRecIdx].Src == *ValSlot) {
          Records[*LastFlagRecIdx].FlagsMode |= kCir3FlagWritePF;
          break;
        }
      }
      if (const auto C = TryResolveConst(IR, PfNode, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::StorePf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, C->Value & 0xffu); E) {
          return Reject(Input.EntryRIP, E, "StorePF");
        }
      } else if (ValSlot) {
        if (const char* E = Emit(Cir3Op::StorePf, 1u, 0u, *ValSlot, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StorePF");
        }
      } else {
        return Reject(Input.EntryRIP, "undef_ssa_operand", "StorePF");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_STOREAF: {
      const auto AfNode = IR.GetOp<FEXCore::IR::IROp_StoreAF>(CN)->Value;
      if (const auto C = TryResolveConst(IR, AfNode, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::StoreAf, 1u, 0u, 0u, 0u, kCir3FlagImmMode, C->Value & 0x10u); E) {
          return Reject(Input.EntryRIP, E, "StoreAF");
        }
      } else if (const auto ValSlot = ResolveSsaSlot(AfNode)) {
        if (const char* E = Emit(Cir3Op::StoreAf, 1u, 0u, *ValSlot, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreAF");
        }
      } else {
        return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreAF");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT: {
      const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadNamedVectorIndexedConstant>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit && IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_indexed_vec_const", "LoadNamedVectorIndexedConstant");
      }
      const auto Table = FEXCore::CPU::CPUBackend::GetIndexedVectorConstantData(L->Constant);
      const size_t RegBytes = static_cast<uint8_t>(IROp->Size);
      if (L->Index % RegBytes != 0u || L->Index > Table.size() || RegBytes > Table.size() - L->Index) {
        return Reject(Input.EntryRIP, "oob_indexed_vec_const", "LoadNamedVectorIndexedConstant");
      }
      uint64_t Lo = 0u, Hi = 0u;
      std::memcpy(&Lo, Table.data() + L->Index, 8u);
      if (RegBytes == 16u) {
        std::memcpy(&Hi, Table.data() + L->Index + 8u, 8u);
      }
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadNamedVectorIndexedConstant");
      if (Lo == 0u && Hi == 0u) {
        if (const char* E = Emit(Cir3Op::VecXor, 16u, *Dst, *Dst, *Dst, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadNamedVectorIndexedConstant");
        }
      } else {
        if (const char* E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 90u, Lo); E) {
          return Reject(Input.EntryRIP, E, "LoadNamedVectorIndexedConstant");
        }
        if (Hi != 0u) {
          if (const char* E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 91u, Hi); E) {
            return Reject(Input.EntryRIP, E, "LoadNamedVectorIndexedConstant");
          }
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMVPSHUFB:
    case FEXCore::IR::IROps::OP_VTBL1: {
      const bool IsPShufB = (IROp->Op == FEXCore::IR::IROps::OP_WASMVPSHUFB);
      const char* OpName = IsPShufB ? "WasmVPShufB" : "VTBL1";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_shufb", OpName);
      }
      const auto Tbl = IsPShufB ? IR.GetOp<FEXCore::IR::IROp_WasmVPShufB>(CN)->VectorTable
                                : IR.GetOp<FEXCore::IR::IROp_VTBL1>(CN)->VectorTable;
      const auto Idx = IsPShufB ? IR.GetOp<FEXCore::IR::IROp_WasmVPShufB>(CN)->VectorIndices
                                : IR.GetOp<FEXCore::IR::IROp_VTBL1>(CN)->VectorIndices;
      const auto Src1 = ResolveVecSlot(Tbl);
      const auto Src2 = ResolveVecSlot(Idx);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, IsPShufB ? 27u : 28u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADNAMEDVECTORCONSTANT: {
      const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadNamedVectorConstant>(CN);
      if (L->Constant != FEXCore::IR::NamedVectorConstant::NAMED_VECTOR_ZERO ||
          (IROp->Size != FEXCore::IR::OpSize::i128Bit &&
           IROp->Size != FEXCore::IR::OpSize::i64Bit &&
           IROp->Size != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_named_vec_const", "LoadNamedVectorConstant");
      }
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadNamedVectorConstant");
      if (const char* E = Emit(Cir3Op::VecXor, 16u, *Dst, *Dst, *Dst, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadNamedVectorConstant");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VMOV: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VMov");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VMov>(CN);
      const auto Src = ResolveVecSlot(V->Source);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VMov");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VMov");
      if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, *Src, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VMov");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VXOR:
    case FEXCore::IR::IROps::OP_VAND:
    case FEXCore::IR::IROps::OP_VOR: {
      const char* OpName = (IROp->Op == FEXCore::IR::IROps::OP_VXOR) ? "VXor"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VAND) ? "VAnd" : "VOr";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", OpName);
      }
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      Cir3Op OutOp = Cir3Op::VecXor;
      if (IROp->Op == FEXCore::IR::IROps::OP_VXOR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VXor>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecXor;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VAND) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VAnd>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecAnd;
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VOr>(CN);
        V1 = V->Vector1; V2 = V->Vector2; OutOp = Cir3Op::VecOr;
      }
      const auto Src1 = ResolveVecSlot(V1);
      const auto Src2 = ResolveVecSlot(V2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(OutOp, 16u, *Dst, *Src1, *Src2, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VCASTFROMGPR: {
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u}
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (EW == 0u || (IROp->Size != FEXCore::IR::OpSize::i128Bit &&
                       IROp->Size != FEXCore::IR::OpSize::i64Bit &&
                       IROp->Size != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_vec_cast_width", "VCastFromGPR");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCastFromGPR>(CN);
      const auto Src = ResolveSsaSlot(V->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "VCastFromGPR");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VCastFromGPR");
      if (const char* E = Emit(Cir3Op::VecFromGpr, EW, *Dst, *Src, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VCastFromGPR");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VEXTRACTTOGPR:
    case FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR: {
      const bool IsWasmExt = (IROp->Op == FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR);
      const char* OpName = IsWasmExt ? "WasmVExtractToGPR" : "VExtractToGPR";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      const FEXCore::IR::OpSize VecSz = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->VectorSize
                                                  : IROp->Size;
      const uint8_t Idx = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->Index
                                    : IR.GetOp<FEXCore::IR::IROp_VExtractToGPR>(CN)->Index;
      const auto VecNode = IsWasmExt ? IR.GetOp<FEXCore::IR::IROp_WasmVExtractToGPR>(CN)->Vector
                                     : IR.GetOp<FEXCore::IR::IROp_VExtractToGPR>(CN)->Vector;
      if (!EW || *EW == 16u || Idx >= (16u / *EW) ||
          (VecSz != FEXCore::IR::OpSize::i128Bit &&
           VecSz != FEXCore::IR::OpSize::i64Bit &&
           VecSz != FEXCore::IR::OpSize::i32Bit)) {
        return Reject(Input.EntryRIP, "unsupported_vec_extract", OpName);
      }
      const auto Src = ResolveVecSlot(VecNode);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (Idx == 0u && (*EW == 4u || *EW == 8u)) {
        if (const char* E = Emit(Cir3Op::VecToGpr, *EW, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        if (const char* E = Emit(Cir3Op::VecExtractElem, *EW, *Dst, *Src, 0u, 0u, Idx); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VCMPEQ: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpeq", "VCmpEq");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPEQ>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VCmpEq");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VCmpEq");
      if (*EW == 1u) {
        if (const char* E = Emit(Cir3Op::VecCmpEqB, 16u, *Dst, *Src1, *Src2, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VCmpEq");
        }
      } else {
        if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 7u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VCmpEq");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSIGNBITMASK: {
      const auto* M = IR.GetOp<FEXCore::IR::IROp_VSignBitMask>(CN);
      uint8_t Fm = 0xffu;
      if (M->LaneSize == FEXCore::IR::OpSize::i8Bit) Fm = 0u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i16Bit) Fm = 1u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i32Bit) Fm = 2u;
      else if (M->LaneSize == FEXCore::IR::OpSize::i64Bit) Fm = 3u;
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit ||
          M->VectorSize != FEXCore::IR::OpSize::i128Bit || Fm == 0xffu) {
        return Reject(Input.EntryRIP, "unsupported_vec_signbitmask", "VSignBitMask");
      }
      const auto Src = ResolveVecSlot(M->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VSignBitMask");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "VSignBitMask");
      if (const char* E = Emit(Cir3Op::VecPmovmskb, 4u, *Dst, *Src, 0u, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, "VSignBitMask");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_TESTZ: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_TestZ>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_testz_width", "TestZ");
      const uint8_t TestW = (*W < 4u) ? uint8_t{4u} : *W;
      const uint64_t WMask = WidthMask(*W);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_testz_src1", "TestZ");
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "TestZ");
        if (const char* E = Emit(Cir3Op::Const, TestW, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WMask); E) {
          return Reject(Input.EntryRIP, E, "TestZ");
        }
      }
      const auto AndT = AllocRawTemp();
      if (!AndT) return Reject(Input.EntryRIP, "temp_slot_overflow", "TestZ");
      if (const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::And, TestW, *AndT, *Src1, 0u, kCir3FlagImmMode, C2->Value & WMask); E) {
          return Reject(Input.EntryRIP, E, "TestZ");
        }
      } else {
        const auto Src2 = ResolveSsaSlot(P->Src2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_testz_src2", "TestZ");
        if (const char* E = Emit(Cir3Op::And, TestW, *AndT, *Src1, *Src2, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "TestZ");
        }
        if (*W < 4u) {
          if (const char* E = Emit(Cir3Op::And, 4u, *AndT, *AndT, 0u, kCir3FlagImmMode, WMask); E) {
            return Reject(Input.EntryRIP, E, "TestZ");
          }
        }
      }
      const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
      if (const char* E = Emit(Cir3Op::And, TestW, 0u, *AndT, *AndT, BaseFlags, 0u); E) {
        return Reject(Input.EntryRIP, E, "TestZ");
      }
      if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, 0u, 0x81u, 0u); E) {
        return Reject(Input.EntryRIP, E, "TestZ");
      }
      if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "TestZ");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_ANDN: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Andn>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_andn", "Andn");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Andn");
      std::optional<uint8_t> Src1 = ResolveSsaSlot(P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_andn_src1", "Andn");
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "Andn");
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Andn");
        }
      }
      if (const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
        const uint64_t Inv = (~C2->Value) & WidthMask(*W);
        if (const char* E = Emit(Cir3Op::And, *W, *Dst, *Src1, 0u, kCir3FlagImmMode, Inv); E) {
          return Reject(Input.EntryRIP, E, "Andn");
        }
      } else {
        const auto Src2 = ResolveSsaSlot(P->Src2);
        if (!Src2) return Reject(Input.EntryRIP, "unsupported_andn_src2", "Andn");
        const auto NotT = AllocRawTemp();
        if (!NotT) return Reject(Input.EntryRIP, "temp_slot_overflow", "Andn");
        if (const char* E = Emit(Cir3Op::Not, *W, *NotT, *Src2, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Andn");
        }
        if (const char* E = Emit(Cir3Op::And, *W, *Dst, *Src1, *NotT, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Andn");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ANDSHIFT:
    case FEXCore::IR::IROps::OP_XORSHIFT:
    case FEXCore::IR::IROps::OP_XORNSHIFT: {
      const bool IsAnd = (IROp->Op == FEXCore::IR::IROps::OP_ANDSHIFT);
      const bool IsXorNot = (IROp->Op == FEXCore::IR::IROps::OP_XORNSHIFT);
      const char* OpName = IsAnd ? "AndShift" : (IsXorNot ? "XornShift" : "XorShift");
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_logshift_operand", OpName);
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      FEXCore::IR::ShiftType ShType = FEXCore::IR::ShiftType::LSL;
      uint8_t ShiftAmt = 0u;
      if (IsAnd) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AndShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      } else if (IsXorNot) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_XornShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_XorShift>(CN);
        S1 = P->Src1; S2 = P->Src2; ShType = P->Shift; ShiftAmt = P->ShiftAmount;
      }
      if (ShiftAmt >= static_cast<uint8_t>((*W) * 8u)) {
        return Reject(Input.EntryRIP, "unsupported_logshift_amount", OpName);
      }
      Cir3Op ShOp = Cir3Op::Shl;
      switch (ShType) {
      case FEXCore::IR::ShiftType::LSL: ShOp = Cir3Op::Shl; break;
      case FEXCore::IR::ShiftType::LSR: ShOp = Cir3Op::Shr; break;
      case FEXCore::IR::ShiftType::ASR: ShOp = Cir3Op::Sar; break;
      case FEXCore::IR::ShiftType::ROR: ShOp = Cir3Op::Ror; break;
      default: return Reject(Input.EntryRIP, "unsupported_logshift_type", OpName);
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_logshift_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      std::optional<uint8_t> Src2 = ResolveSsaSlot(S2);
      if (!Src2) {
        const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_logshift_src2", OpName);
        Src2 = AllocRawTemp();
        if (!Src2) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src2, 0u, 0u, kCir3FlagImmMode, C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      uint8_t Rhs = *Src2;
      if (ShiftAmt != 0u) {
        const auto ShT = AllocRawTemp();
        if (!ShT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(ShOp, *W, *ShT, *Src2, 0u, kCir3FlagImmMode, ShiftAmt); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        Rhs = *ShT;
      }
      if (IsXorNot) {
        const auto NT = AllocRawTemp();
        if (!NT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Not, *W, *NT, Rhs, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        Rhs = *NT;
      }
      if (const char* E = Emit(IsAnd ? Cir3Op::And : Cir3Op::Xor, *W, *Dst, *Src1, Rhs, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ORLSHL:
    case FEXCore::IR::IROps::OP_ORLSHR:
    case FEXCore::IR::IROps::OP_ORNROR: {
      const bool IsShl = (IROp->Op == FEXCore::IR::IROps::OP_ORLSHL);
      const bool IsShr = (IROp->Op == FEXCore::IR::IROps::OP_ORLSHR);
      const char* OpName = IsShl ? "OrLshl" : (IsShr ? "OrLshr" : "OrnRor");
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_fused_or_operand", OpName);
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      uint8_t BitShift = 0u;
      if (IsShl) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Orlshl>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      } else if (IsShr) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Orlshr>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_Ornror>(CN);
        S1 = P->Src1; S2 = P->Src2; BitShift = P->BitShift;
      }
      if (BitShift >= static_cast<uint8_t>((*W) * 8u)) {
        return Reject(Input.EntryRIP, "unsupported_fused_or_shift", OpName);
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_fused_or_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      std::optional<uint8_t> Src2 = ResolveSsaSlot(S2);
      if (!Src2) {
        const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_fused_or_src2", OpName);
        Src2 = AllocRawTemp();
        if (!Src2) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, *W, *Src2, 0u, 0u, kCir3FlagImmMode, C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      uint8_t Rhs = *Src2;
      if (BitShift != 0u) {
        const auto ShT = AllocRawTemp();
        if (!ShT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        const Cir3Op ShOp = IsShl ? Cir3Op::Shl : (IsShr ? Cir3Op::Shr : Cir3Op::Ror);
        if (const char* E = Emit(ShOp, *W, *ShT, *Src2, 0u, kCir3FlagImmMode, BitShift); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        Rhs = *ShT;
      }
      if (!IsShl && !IsShr) {
        const auto NT = AllocRawTemp();
        if (!NT) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Not, *W, *NT, Rhs, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        Rhs = *NT;
      }
      if (const char* E = Emit(Cir3Op::Or, *W, *Dst, *Src1, Rhs, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADCNZCV:
    case FEXCore::IR::IROps::OP_SBBNZCV: {
      const bool IsSbb = (IROp->Op == FEXCore::IR::IROps::OP_SBBNZCV);
      const char* OpName = IsSbb ? "SbbNZCV" : "AdcNZCV";
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_width", OpName);
      FEXCore::IR::OrderedNodeWrapper S1 {}, S2 {};
      if (IsSbb) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_SbbNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_AdcNZCV>(CN); S1 = P->Src1; S2 = P->Src2;
      }
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (const char* E = Emit(Cir3Op::Const, CW, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
      const auto Src2 = C2 ? std::optional<uint8_t>{} : ResolveSsaSlot(S2);
      if (!C2 && !Src2) return Reject(Input.EntryRIP, "unsupported_carry_nzcv_src2", OpName);
      if (!IsSbb) {
        if (!Records.empty() && Records.back().Op == static_cast<uint8_t>(Cir3Op::CarryInvert)) {
          Records.pop_back();
        } else if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const uint8_t Fm = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst | (IsSbb ? 0x20u : 0x00u));
      if (C2) {
        if (const char* E = Emit(Cir3Op::AdcSbb, *W, 0u, *Src1, 0u,
                                 static_cast<uint8_t>(Fm | kCir3FlagImmMode), C2->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        if (const char* E = Emit(Cir3Op::AdcSbb, *W, 0u, *Src1, *Src2, Fm, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      if (!IsSbb) {
        if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_ADCZERO:
    case FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS: {
      const bool WithFlags = (IROp->Op == FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS);
      const char* OpName = WithFlags ? "AdcZeroWithFlags" : "AdcZero";
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_adczero_operand", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      const auto S1Node = WithFlags ? IR.GetOp<FEXCore::IR::IROp_AdcZeroWithFlags>(CN)->Src1
                                    : IR.GetOp<FEXCore::IR::IROp_AdcZero>(CN)->Src1;
      std::optional<uint8_t> Src1 = ResolveSsaSlot(S1Node);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, S1Node, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_adczero_src1", OpName);
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (const char* E = Emit(Cir3Op::Const, CW, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const uint8_t Fm = static_cast<uint8_t>(kCir3FlagImmMode | (WithFlags ? kCir3FlagWriteNZCV : 0u));
      if (const char* E = Emit(Cir3Op::AdcSbb, *W, *Dst, *Src1, 0u, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      if (WithFlags) {
        if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADPF:
    case FEXCore::IR::IROps::OP_LOADAF: {
      const bool IsPf = (IROp->Op == FEXCore::IR::IROps::OP_LOADPF);
      const char* OpName = IsPf ? "LoadPF" : "LoadAF";
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W || *W == 2u) return Reject(Input.EntryRIP, "unsupported_load_pf_af", OpName);
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (const char* E = Emit(IsPf ? Cir3Op::LoadPf : Cir3Op::LoadAf, *W, *Dst, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_PARITY: {
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit) {
        return Reject(Input.EntryRIP, "unsupported_parity_width", "Parity");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Parity>(CN);
      const auto Dst = AllocSsaTemp(CN);
      const auto Tmp = AllocRawTemp();
      if (!Dst || !Tmp) return Reject(Input.EntryRIP, "temp_slot_overflow", "Parity");
      std::optional<uint8_t> Src = ResolveSsaSlot(P->Raw);
      if (!Src) {
        const auto C = TryResolveConst(IR, P->Raw, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "Parity");
        if (const char* E = Emit(Cir3Op::Const, 4u, *Tmp, 0u, 0u, kCir3FlagImmMode, C->Value & 0xffffffffULL); E) {
          return Reject(Input.EntryRIP, E, "Parity");
        }
        Src = *Tmp;
      }
      if (P->Mask) {
        if (const char* E = Emit(Cir3Op::And, 4u, *Tmp, *Src, 0u, kCir3FlagImmMode, 0xffu); E) {
          return Reject(Input.EntryRIP, E, "Parity");
        }
        if (const char* E = Emit(Cir3Op::BitCount, 4u, *Dst, *Tmp, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Parity");
        }
        if (P->Invert) {
          if (const char* E = Emit(Cir3Op::Xor, 4u, *Dst, *Dst, 0u, kCir3FlagImmMode, 1u); E) {
            return Reject(Input.EntryRIP, E, "Parity");
          }
        }
        if (const char* E = Emit(Cir3Op::And, 4u, *Dst, *Dst, 0u, kCir3FlagImmMode, 1u); E) {
          return Reject(Input.EntryRIP, E, "Parity");
        }
      } else {
        if (const char* E = Emit(Cir3Op::Copy, 4u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Parity");
        }
        for (uint64_t Shift : {4ULL, 2ULL, 1ULL}) {
          if (const char* E = Emit(Cir3Op::Shr, 4u, *Tmp, *Dst, 0u, kCir3FlagImmMode, Shift); E) {
            return Reject(Input.EntryRIP, E, "Parity");
          }
          if (const char* E = Emit(Cir3Op::Xor, 4u, *Dst, *Dst, *Tmp, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "Parity");
          }
        }
        if (P->Invert) {
          if (const char* E = Emit(Cir3Op::Not, 4u, *Dst, *Dst, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "Parity");
          }
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_LOADDF: {
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_loaddf_width", "LoadDF");
      }
      const auto Dst = AllocSsaTemp(CN);
      const auto DfT = AllocRawTemp();
      if (!Dst || !DfT) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadDF");
      if (const char* E = Emit(Cir3Op::LoadCtxField, 8u, *DfT, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadDF");
      }
      if (const char* E = Emit(Cir3Op::Shl, 8u, *DfT, *DfT, 0u, kCir3FlagImmMode, 1u); E) {
        return Reject(Input.EntryRIP, E, "LoadDF");
      }
      if (const char* E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, 1u); E) {
        return Reject(Input.EntryRIP, E, "LoadDF");
      }
      if (const char* E = Emit(Cir3Op::Sub, 8u, *Dst, *Dst, *DfT, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadDF");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VADD:
    case FEXCore::IR::IROps::OP_VSUB: {
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_VSUB);
      const char* OpName = IsSub ? "VSub" : "VAdd";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_arith", OpName);
      }
      const auto Vec1 = IsSub ? IR.GetOp<FEXCore::IR::IROp_VSub>(CN)->Vector1
                              : IR.GetOp<FEXCore::IR::IROp_VAdd>(CN)->Vector1;
      const auto Vec2 = IsSub ? IR.GetOp<FEXCore::IR::IROp_VSub>(CN)->Vector2
                              : IR.GetOp<FEXCore::IR::IROp_VAdd>(CN)->Vector2;
      const auto Src1 = ResolveVecSlot(Vec1);
      const auto Src2 = ResolveVecSlot(Vec2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(IsSub ? Cir3Op::VecSubI : Cir3Op::VecAddI, *EW, *Dst, *Src1, *Src2, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VANDN:
    case FEXCore::IR::IROps::OP_VORN: {
      const bool IsAndn = (IROp->Op == FEXCore::IR::IROps::OP_VANDN);
      const char* OpName = IsAndn ? "VAndn" : "VOrn";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", OpName);
      }
      const auto Vec1 = IsAndn ? IR.GetOp<FEXCore::IR::IROp_VAndn>(CN)->Vector1
                               : IR.GetOp<FEXCore::IR::IROp_VOrn>(CN)->Vector1;
      const auto Vec2 = IsAndn ? IR.GetOp<FEXCore::IR::IROp_VAndn>(CN)->Vector2
                               : IR.GetOp<FEXCore::IR::IROp_VOrn>(CN)->Vector2;
      const auto Src1 = ResolveVecSlot(Vec1);
      const auto Src2 = ResolveVecSlot(Vec2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, IsAndn ? 0u : 11u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VCMPGT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpgt", "VCmpGt");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPGT>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VCmpGt");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VCmpGt");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 8u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VCmpGt");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VCMPGTZ:
    case FEXCore::IR::IROps::OP_VCMPLTZ: {
      const bool IsGt = (IROp->Op == FEXCore::IR::IROps::OP_VCMPGTZ);
      const char* OpName = IsGt ? "VCmpGtZ" : "VCmpLtZ";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpz", OpName);
      }
      const auto Vec = IsGt ? IR.GetOp<FEXCore::IR::IROp_VCMPGTZ>(CN)->Vector
                            : IR.GetOp<FEXCore::IR::IROp_VCMPLTZ>(CN)->Vector;
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, IsGt ? 9u : 10u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VINSGPR: {
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VInsGPR>(CN);
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (!EW || *EW == 16u || IROp->Size != FEXCore::IR::OpSize::i128Bit || V->DestIdx >= (16u / *EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_insert", "VInsGPR");
      }
      const auto SrcVec = ResolveVecSlot(V->DestVector);
      const auto SrcGpr = ResolveSsaSlot(V->Src);
      if (!SrcVec || !SrcGpr) return Reject(Input.EntryRIP, "undef_vec_operand", "VInsGPR");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VInsGPR");
      if (const char* E = Emit(Cir3Op::VecInsertElem, *EW, *Dst, *SrcVec, *SrcGpr, 0u, V->DestIdx); E) {
        return Reject(Input.EntryRIP, E, "VInsGPR");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VZIP:
    case FEXCore::IR::IROps::OP_VZIP2: {
      const bool IsHi = (IROp->Op == FEXCore::IR::IROps::OP_VZIP2);
      const char* OpName = IsHi ? "VZip2" : "VZip";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_zip", OpName);
      }
      const auto VecLo = IsHi ? IR.GetOp<FEXCore::IR::IROp_VZip2>(CN)->VectorLower
                              : IR.GetOp<FEXCore::IR::IROp_VZip>(CN)->VectorLower;
      const auto VecHi = IsHi ? IR.GetOp<FEXCore::IR::IROp_VZip2>(CN)->VectorUpper
                              : IR.GetOp<FEXCore::IR::IROp_VZip>(CN)->VectorUpper;
      const auto Src1 = ResolveVecSlot(VecLo);
      const auto Src2 = ResolveVecSlot(VecHi);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(IsHi ? Cir3Op::VecZipHi : Cir3Op::VecZipLo, *EW, *Dst, *Src1, *Src2, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_CONDJUMP: {
      if (BlockCount != 3u) return Reject(Input.EntryRIP, "condjump_bad_block_count", "CondJump");
      const auto* CJ = IR.GetOp<FEXCore::IR::IROp_CondJump>(CN);
      std::optional<uint8_t> Jcc;
      if (CJ->FromNZCV && CJ->Cmp1.IsInvalid() && CJ->Cmp2.IsInvalid()) {
        Jcc = MapCondClassToX86Jcc(CJ->Cond);
      } else {
        // CIR3 has no kCir4EdgeTempPred flag; emitting And/Sub with WriteNZCV
        // would clobber live architectural NZCV/PF/AF on jrcxz/jecxz/cbz/tbz.
        return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
      }
      if (!Jcc) return Reject(Input.EntryRIP, "condjump_bad_cond", "CondJump");
      if (CJ->TrueBlock.IsInvalid() || CJ->FalseBlock.IsInvalid()) {
        return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
      }
      const auto TN = FindBlock(CJ->TrueBlock.ID().Value);
      const auto FN = FindBlock(CJ->FalseBlock.ID().Value);
      if (!TN || !FN || *TN == Blocks[0].Node || *FN == Blocks[0].Node) {
        return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
      }
      bool TakenRelative = false, FallthroughRelative = false;
      const auto TR = TryParseExitStubBlock(IR, *TN, Input.EntryRIP, GuestInsns, TakenRelative);
      const auto FR = TryParseExitStubBlock(IR, *FN, Input.EntryRIP, GuestInsns, FallthroughRelative);
      if (!TR || !FR) return Reject(Input.EntryRIP, "condjump_non_stub_target", "CondJump");
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJcc);
      CondKind = *Jcc;
      if (TakenRelative && FallthroughRelative) HeaderRelocations = 7u;
      TakenRIP = *TR;
      FallthroughRIP = *FR;
      SawTerm = true;
      break;
    }

    case FEXCore::IR::IROps::OP_EXITFUNCTION: {
      if (BlockCount != 1u) return Reject(Input.EntryRIP, "exit_in_multiblock", "ExitFunction");
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
      if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 || !E->CallReturnBlock.IsInvalid()) {
        return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
      }
      if (E->Hint != FEXCore::IR::BranchHint::Call && !E->CallReturnAddress.IsInvalid()) {
        return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
      }

      if (PendingStoreRipSlot && E->Hint != FEXCore::IR::BranchHint::None &&
          E->Hint != FEXCore::IR::BranchHint::Call) {
        return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
      }

      if (E->Hint == FEXCore::IR::BranchHint::Call) {
        if (Input.ReadOnlyMemory) {
          return Reject(Input.EntryRIP, "memory_write_unavailable", "ExitFunction");
        }
        const auto Target = TryResolveTrackedConst(IR, E->NewRIP, Input.EntryRIP);
        if (!Target) {
          // CIR3 has no dynamic CALL terminator. Keep the verified push in the
          // record stream and use IndirectJmp only after proving its target,
          // stack update and return literal. The executor checks the target
          // before committing the shadow store or register changes.
          const auto Slot = ResolveSsaSlot(E->NewRIP);
          if (!Slot || !IsIndirectTargetSlot(*Slot) ||
              IR.GetOp<FEXCore::IR::IROp_Header>(E->NewRIP)->Size != FEXCore::IR::OpSize::i64Bit ||
              !LastPush || !LastPush->IsCallRetAddr || LastPush->ValIsRsp ||
              !LastPush->FullWidthReturnEntry || !IsCanonicalRIP(LastPush->RetAddr) ||
              !Input.GuestCodeBytes || LastPush->RetAddr < Input.EntryRIP ||
              LastPush->RetAddr - Input.EntryRIP != Input.GuestCodeBytes ||
              TotalStores != 1u || !LastPush->RspCopyRecIdx ||
              LastPush->StoreRecIdx >= Records.size() || LastPush->SubRecIdx >= Records.size() ||
              *LastPush->RspCopyRecIdx >= Records.size() || PendingStoreRip ||
              (PendingStoreRipSlot && *PendingStoreRipSlot != *Slot)) {
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
          const auto& Push = *LastPush;
          if (!E->CallReturnAddress.IsInvalid()) {
            const auto Ret = TryResolveTrackedConst(IR, E->CallReturnAddress, Input.EntryRIP);
            if (!Ret || Ret->Value != Push.RetAddr || !Ret->IsEntrypointOffset || !Ret->FullWidthEntry) {
              return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
            }
          }
          const size_t StoreIdx = Push.StoreRecIdx;
          const size_t SubIdx = Push.SubRecIdx;
          const size_t RspIdx = *Push.RspCopyRecIdx;
          const size_t First = std::min(StoreIdx, std::min(SubIdx, RspIdx));
          const auto& Store = Records[StoreIdx];
          const auto& Sub = Records[SubIdx];
          const auto& Rsp = Records[RspIdx];
          const bool StoreAtNew = Store.Src == Push.PushDstSlot && Store.FlagsMode == 0u && Store.Imm == 0u;
          const bool StoreAtOld = Store.Src == Push.AddrSlot &&
              Store.FlagsMode == kCir3FlagImmMode && Store.Imm == static_cast<uint64_t>(-8LL);
          if (Store.Op != static_cast<uint8_t>(Cir3Op::Store) || Store.Width != 8u ||
              (!StoreAtNew && !StoreAtOld) || (StoreAtNew && SubIdx >= StoreIdx) ||
              Sub.Op != static_cast<uint8_t>(Cir3Op::Sub) || Sub.Width != 8u ||
              Sub.Dst != Push.PushDstSlot || Sub.Src != Push.AddrSlot ||
              Sub.FlagsMode != kCir3FlagImmMode || Sub.Imm != 8u ||
              Rsp.Op != static_cast<uint8_t>(Cir3Op::Copy) || Rsp.Width != 8u ||
              Rsp.Dst != kGuestRspSlot || Rsp.Src != Push.PushDstSlot ||
              Rsp.FlagsMode != 0u || SubIdx >= RspIdx || Store.Src2 < kCir3TempSlotBase) {
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
          // After the push begins, only its exact store/RSP update and
          // effect-free scalar copies or constants may occur. In particular,
          // no load can be replayed after the return address is staged.
          for (size_t I = First; I < Records.size(); ++I) {
            if (I == StoreIdx || I == SubIdx || I == RspIdx) continue;
            const auto& R = Records[I];
            const auto Op = static_cast<Cir3Op>(R.Op);
            if (R.Width != 8u || R.Dst < kCir3TempSlotBase ||
                (R.FlagsMode != 0u && R.FlagsMode != kCir3FlagImmMode) ||
                (Op != Cir3Op::Copy && Op != Cir3Op::Const)) {
              return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
            }
          }
          // Trace copies backwards to the actual capture. A register read
          // after the push/RSP write is never proof of the old target. A
          // memory target must be the one already checked load, not a reload.
          const bool MemoryTarget = IsIndirectMemSlot(*Slot);
          auto TraceCapture = [&](uint8_t Value, size_t Before, bool StackValue,
                                  bool Memory) noexcept -> std::optional<size_t> {
            while (Before && Value >= kCir3TempSlotBase) {
              const size_t I = --Before;
              const auto& R = Records[I];
              if (R.Dst != Value) continue;
              if (R.Width != 8u) return std::nullopt;
              if (R.Op == static_cast<uint8_t>(Cir3Op::Copy) && R.FlagsMode == 0u) {
                if (R.Src < kGuestGPRCount) {
                  if (I >= First || Memory || (StackValue && R.Src != kGuestRspSlot)) return std::nullopt;
                  return I;
                }
                Value = R.Src;
                continue;
              }
              if (Memory && IndirectMemLoadRecord && I == *IndirectMemLoadRecord &&
                  I < First && R.Op == static_cast<uint8_t>(Cir3Op::Load)) return I;
              return std::nullopt;
            }
            return std::nullopt;
          };
          const auto TargetCapture = TraceCapture(*Slot, Records.size(), false, MemoryTarget);
          const auto StackCapture = TraceCapture(Push.AddrSlot, SubIdx, true, false);
          if (!TargetCapture || !StackCapture) {
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
          for (size_t I = *StackCapture + 1u; I < RspIdx; ++I) {
            if (Records[I].Dst == kGuestRspSlot) {
              return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
            }
          }
          // The pushed value must be the exact full-width, relocatable
          // next-PC literal, not merely a matching integer in a temp.
          uint8_t ReturnSlot = Store.Src2;
          bool ReturnProven = false;
          for (size_t I = StoreIdx; I > 0u && ReturnSlot >= kCir3TempSlotBase;) {
            const size_t At = --I;
            const auto& R = Records[At];
            if (R.Dst != ReturnSlot) continue;
            if (R.Width != 8u) break;
            if (R.Op == static_cast<uint8_t>(Cir3Op::Copy) && R.FlagsMode == 0u) {
              ReturnSlot = R.Src;
              continue;
            }
            ReturnProven = R.Op == static_cast<uint8_t>(Cir3Op::Const) &&
                R.FlagsMode == kCir3FlagImmMode && R.Imm == Push.RetAddr && RelocatableRecords[At];
            break;
          }
          if (!ReturnProven) return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          PendingStoreRipSlot.reset();
          HeaderRelocations = 1u;
          IndirectCallRelocation = true;
          TermKind = static_cast<uint8_t>(Cir3TermKind::IndirectJmp);
          CondKind = *Slot;
          FallthroughRIP = 0u;
          TakenRIP = 0u;
          SawTerm = true;
          break;
        }
        if (PendingStoreRipSlot || !IsCanonicalRIP(Target->Value) || !LastPush || !LastPush->IsCallRetAddr ||
            LastPush->ValIsRsp || !IsCanonicalRIP(LastPush->RetAddr) ||
            TotalStores == 0u || TotalStores > kCir3MaxStores ||
            LastPush->StoreRecIdx >= Records.size() || LastPush->SubRecIdx >= Records.size()) {
          return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        }
        bool ExactReturnEntry = false;
        if (!E->CallReturnAddress.IsInvalid()) {
          const auto ExplicitRet = TryResolveTrackedConst(IR, E->CallReturnAddress, Input.EntryRIP);
          if (!ExplicitRet || ExplicitRet->Value != LastPush->RetAddr) {
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
          ExactReturnEntry = ExplicitRet->IsEntrypointOffset && ExplicitRet->FullWidthEntry &&
              LastPush->FullWidthReturnEntry && ExplicitRet->Value != 0u &&
              LastPush->RetAddr >= Input.EntryRIP && Input.GuestCodeBytes != 0u &&
              LastPush->RetAddr - Input.EntryRIP == Input.GuestCodeBytes;
        }
        const size_t TailStart = std::max(LastPush->StoreRecIdx, LastPush->SubRecIdx) + 1u;
        size_t DropIdxs[4]{};
        size_t DropCount = 0u;
        DropIdxs[DropCount++] = LastPush->StoreRecIdx;
        if (LastPush->PreStoreConstRecIdx && *LastPush->PreStoreConstRecIdx < Records.size()) {
          DropIdxs[DropCount++] = *LastPush->PreStoreConstRecIdx;
        }
        bool TailOk = true;
        bool SawRspCopy = false;
        if (LastPush->RspCopyRecIdx && *LastPush->RspCopyRecIdx < Records.size()) {
          DropIdxs[DropCount++] = *LastPush->RspCopyRecIdx;
          SawRspCopy = true;
        }
        for (size_t k = TailStart; k < Records.size(); ++k) {
          if (LastPush->RspCopyRecIdx && k == *LastPush->RspCopyRecIdx) continue;
          const Cir3Record& R = Records[k];
          const auto OpK = static_cast<Cir3Op>(R.Op);
          if (OpK == Cir3Op::Copy && R.Width == 8u &&
              R.Dst == kGuestRspSlot && R.Src == LastPush->PushDstSlot && !SawRspCopy) {
            SawRspCopy = true;
            DropIdxs[DropCount++] = k;
            continue;
          }
          if (IsPureFlagTailOp(R)) {
            const bool WritesGpr = (OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf ||
                                    OpK == Cir3Op::LoadAf || OpK == Cir3Op::Xor);
            if (WritesGpr && R.Dst == kGuestRspSlot) { TailOk = false; break; }
            continue;
          }
          if ((OpK == Cir3Op::Copy || OpK == Cir3Op::Const) &&
              R.Dst < kGuestGPRCount && R.Dst != kGuestRspSlot) {
            if (OpK == Cir3Op::Copy && (R.Src == kGuestRspSlot || R.Src == LastPush->PushDstSlot)) {
              TailOk = false;
              break;
            }
            continue;
          }
          TailOk = false;
          break;
        }
        if (!TailOk) return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        if (PendingStoreRip) {
          if (*PendingStoreRip != Target->Value) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
          PendingStoreRip.reset();
        }
        DropRecordIndices(Records, RelocatableRecords, DropIdxs, DropCount);
        // Slot 10 remains header-only. The separate expanded proof requires
        // both the target and the exact pushed return to be 64-bit entry
        // offsets. Dropped records have been removed from the fixup map too.
        if (ExactReturnEntry && Target->IsEntrypointOffset && Target->FullWidthEntry &&
            Target->Value != 0u) {
          CallRelocations = 7u;
        }
        TermKind = static_cast<uint8_t>(Cir3TermKind::CallRel);
        FallthroughRIP = LastPush->RetAddr;
        TakenRIP = Target->Value;
        SawTerm = true;
        break;
      }

      if (E->Hint == FEXCore::IR::BranchHint::Return) {
        const auto RipSlot = ResolveSsaSlot(E->NewRIP);
        if (!RipSlot || !LastPop || *RipSlot != LastPop->OutSlot ||
            LastPop->LoadRecIdx >= Records.size() || LastPop->AddRecIdx >= Records.size()) {
          return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
        }
        const size_t TailStart = std::max(LastPop->LoadRecIdx, LastPop->AddRecIdx) + 1u;
        size_t DropIdxs[2]{};
        size_t DropCount = 0u;
        DropIdxs[DropCount++] = LastPop->LoadRecIdx;
        bool TailOk = true;
        bool SawRspCopy = false;
        for (size_t k = TailStart; k < Records.size(); ++k) {
          const Cir3Record& R = Records[k];
          const auto OpK = static_cast<Cir3Op>(R.Op);
          if (OpK == Cir3Op::Copy && R.Width == 8u &&
              R.Dst == kGuestRspSlot && R.Src == LastPop->NewRspSlot && !SawRspCopy) {
            SawRspCopy = true;
            DropIdxs[DropCount++] = k;
            continue;
          }
          if (IsPureFlagTailOp(R)) {
            const bool WritesGpr = (OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf ||
                                    OpK == Cir3Op::LoadAf || OpK == Cir3Op::Xor);
            if (WritesGpr && (R.Dst == kGuestRspSlot || R.Dst == *RipSlot)) { TailOk = false; break; }
            continue;
          }
          if ((OpK == Cir3Op::Copy || OpK == Cir3Op::Const) &&
              R.Dst < kGuestGPRCount && R.Dst != kGuestRspSlot) {
            if (OpK == Cir3Op::Copy &&
                (R.Src == kGuestRspSlot || R.Src == LastPop->NewRspSlot || R.Src == *RipSlot)) {
              TailOk = false;
              break;
            }
            continue;
          }
          TailOk = false;
          break;
        }
        if (!TailOk) return Reject(Input.EntryRIP, "unsupported_ret_exit", "ExitFunction");
        if (PendingStoreRip) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        DropRecordIndices(Records, RelocatableRecords, DropIdxs, DropCount);
        HeaderRelocations = 1u;
        TermKind = static_cast<uint8_t>(Cir3TermKind::Ret);
        FallthroughRIP = 0u;
        TakenRIP = 0u;
        SawTerm = true;
        break;
      }

      if (E->Hint != FEXCore::IR::BranchHint::None) {
        return Reject(Input.EntryRIP, "unsupported_exit_hint", "ExitFunction");
      }
      const auto Target = ResolveLiteral(IR, E->NewRIP, Input.EntryRIP);
      if (!Target) {
        // The terminator reads the captured SSA value, never the current
        // architectural register. Memory targets require the single checked
        // load and an otherwise effect-free instruction.
        const auto Slot = ResolveSsaSlot(E->NewRIP);
        if (!Slot || !IsIndirectTargetSlot(*Slot) ||
            IR.GetOp<FEXCore::IR::IROp_Header>(E->NewRIP)->Size != FEXCore::IR::OpSize::i64Bit) {
          return Reject(Input.EntryRIP, "indirect_exit_unsupported", "ExitFunction");
        }
        if (IsIndirectMemSlot(*Slot)) {
          if (GuestInsns != 1u || TotalStores != 0u ||
              (BodyUsesEntry && !IndirectMemUsesRelocatedAddress) ||
              BodyUsesUntrackedEntry || !IndirectMemLoadRecord) {
            return Reject(Input.EntryRIP, "indirect_memory_exit_unsupported", "ExitFunction");
          }
          // No architectural write, additional memory access, or flag update
          // may follow the load. On a read fault or noncanonical target the
          // executor leaves the frame untouched for the normal JIT retry.
          for (size_t I = *IndirectMemLoadRecord + 1u; I < Records.size(); ++I) {
            const auto& R = Records[I];
            if (R.Op != static_cast<uint8_t>(Cir3Op::Copy) || R.Width != 8u ||
                R.Dst < kCir3TempSlotBase || R.FlagsMode != 0u || !IsIndirectMemSlot(R.Src)) {
              return Reject(Input.EntryRIP, "indirect_memory_exit_unsupported", "ExitFunction");
            }
          }
        }
        if (PendingStoreRip || (PendingStoreRipSlot && *PendingStoreRipSlot != *Slot)) {
          return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        }
        PendingStoreRipSlot.reset();
        // Only the header entry is a literal here. The target slot contains
        // no PC constant; existing body relocation tracking still applies.
        HeaderRelocations = 1u;
        TermKind = static_cast<uint8_t>(Cir3TermKind::IndirectJmp);
        CondKind = *Slot;
        FallthroughRIP = 0u;
        TakenRIP = 0u;
        SawTerm = true;
        break;
      }
      if (PendingStoreRipSlot) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
      if (Target->IsEntrypointOffset &&
          IR.GetOp<FEXCore::IR::IROp_Header>(E->NewRIP)->Size == FEXCore::IR::OpSize::i64Bit) {
        HeaderRelocations = 5u;
      }
      if (!IsCanonicalRIP(Target->Value)) return Reject(Input.EntryRIP, "non_canonical_exit_rip", "ExitFunction");
      if (PendingStoreRip) {
        if (*PendingStoreRip != Target->Value) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        PendingStoreRip.reset();
      }
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
      TakenRIP = Target->Value;
      SawTerm = true;
      break;
    }

    default:
      return Reject(Input.EntryRIP, "unsupported_ir_op", FEXCore::IR::GetName(IROp->Op));
    }
  }

  if (PendingStoreRip || PendingStoreRipSlot) return Reject(Input.EntryRIP, "dangling_store_rip");
  if (!SawTerm) return Reject(Input.EntryRIP, "missing_terminator");
  const uint32_t EffInsns = (Input.ExpectedGuestInsns > 0u) ? Input.ExpectedGuestInsns : GuestInsns;
  if (EffInsns < kCir3MinGuestInsns || EffInsns > kCir3MaxGuestInsns) {
    return Reject(Input.EntryRIP, "guest_insn_count_invalid");
  }

  const uint32_t RecCount = static_cast<uint32_t>(Records.size());
  const uint32_t TotalBytes = static_cast<uint32_t>(kCir3HeaderBytes + kCir3RecordBytes * RecCount);
  uint8_t Cir3StackBuf[kMaxCir3BufBytes];
  StackWriter W{Cir3StackBuf, 0u};
  for (uint8_t M : kCir3Magic) W.U8(M);
  W.U32LE(TotalBytes);
  W.U64LE(Input.EntryRIP);
  W.U64LE(FallthroughRIP);
  W.U64LE(TakenRIP);
  W.U8(TermKind);
  W.U8(CondKind);
  W.U16LE(static_cast<uint16_t>(EffInsns));
  W.U32LE(RecCount);
  for (size_t i = 0u; i < RecCount; ++i) {
    const auto& R = Records.Data[i];
    W.U8(R.Op);
    W.U8(R.Width);
    W.U8(R.Dst);
    W.U8(R.Src);
    W.U8(R.Src2);
    W.U8(R.FlagsMode);
    W.U16LE(R.Reserved);
    W.U64LE(R.Imm);
  }

  ColdIR2BExportResult Out;
  Out.Success = true;
  Out.EntryRIP = Input.EntryRIP;
  Out.FallthroughRIP = FallthroughRIP;
  Out.TakenRIP = TakenRIP;
  Out.TermKind = TermKind;
  Out.CondKind = CondKind;
  Out.GuestInsns = static_cast<uint16_t>(EffInsns);
  Out.HeaderRelocations = BodyUsesEntry ? 0u : HeaderRelocations;
  // This proof is independent of the legacy header-only proof. Only explicit
  // 64-bit entry literals marked at their emission sites may be patched. The
  // records may have moved or been removed by stack/return folding above.
  const uint8_t ExpandedRelocations = HeaderRelocations ? HeaderRelocations : CallRelocations;
  if (ExpandedRelocations && !BodyUsesUntrackedEntry &&
      (!CallOnlyTrackedEntry || CallRelocations || IndirectCallRelocation)) {
    bool Valid = true;
    for (size_t I = 0u; I < RecCount; ++I) {
      if (!RelocatableRecords[I]) continue;
      const auto& R = Records.Data[I];
      const size_t Offset = kCir3HeaderBytes + I * kCir3RecordBytes + 8u;
      auto& Fixups = Out.BodyRelocations;
      if (R.Op != static_cast<uint8_t>(Cir3Op::Const) || R.Width != 8u ||
          R.FlagsMode != kCir3FlagImmMode || !R.Imm || !IsCanonicalRIP(R.Imm) ||
          Offset > UINT16_MAX || Offset + 8u > TotalBytes ||
          Fixups.Count >= kMaxCir3BodyRelocations) {
        Valid = false;
        break;
      }
      Fixups.Entries[Fixups.Count++] = {static_cast<uint16_t>(Offset), 8u};
    }
    if (Valid) Out.ExpandedHeaderRelocations = ExpandedRelocations;
    else Out.BodyRelocations = {};
  }
  Out.RecordCount = RecCount;
  Out.Cir3Bytes.assign(Cir3StackBuf, Cir3StackBuf + TotalBytes);
  return Out;
}

} // namespace Wafex::ColdIR
