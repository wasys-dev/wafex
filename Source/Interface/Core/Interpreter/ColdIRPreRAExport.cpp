// SPDX-License-Identifier: MIT
#include "ColdIRPreRAExport.h"

#include <FEXCore/Core/CoreState.h>
#include "Interface/Core/CPUBackend.h"
#include "Interface/IR/IR.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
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

constexpr uint32_t kMaxFastSSA = 1024u;
constexpr uint32_t kMaxPreScanOps = 512u;
constexpr size_t kFastMapCap = 16u;
constexpr size_t kMaxCir3BufBytes = kCir3HeaderBytes + kCir3MaxRecords * kCir3RecordBytes;

struct StackWriter {
  uint8_t* Buf = nullptr;
  size_t Pos = 0u;
  void U8(uint8_t V) noexcept { Buf[Pos++] = V; }
  void U16LE(uint16_t V) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
      std::memcpy(Buf + Pos, &V, 2u);
      Pos += 2u;
    } else {
      Buf[Pos++] = static_cast<uint8_t>(V & 0xffu);
      Buf[Pos++] = static_cast<uint8_t>((V >> 8) & 0xffu);
    }
  }
  void U32LE(uint32_t V) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
      std::memcpy(Buf + Pos, &V, 4u);
      Pos += 4u;
    } else {
      for (unsigned i = 0; i < 4u; ++i) Buf[Pos++] = static_cast<uint8_t>((V >> (i * 8u)) & 0xffu);
    }
  }
  void U64LE(uint64_t V) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
      std::memcpy(Buf + Pos, &V, 8u);
      Pos += 8u;
    } else {
      for (unsigned i = 0; i < 8u; ++i) Buf[Pos++] = static_cast<uint8_t>((V >> (i * 8u)) & 0xffu);
    }
  }
  void Records(const Cir3Record* Data, size_t Count) noexcept {
    static_assert(sizeof(Cir3Record) == 16u);
    static_assert(offsetof(Cir3Record, Op) == 0u);
    static_assert(offsetof(Cir3Record, Width) == 1u);
    static_assert(offsetof(Cir3Record, Dst) == 2u);
    static_assert(offsetof(Cir3Record, Src) == 3u);
    static_assert(offsetof(Cir3Record, Src2) == 4u);
    static_assert(offsetof(Cir3Record, FlagsMode) == 5u);
    static_assert(offsetof(Cir3Record, Reserved) == 6u);
    static_assert(offsetof(Cir3Record, Imm) == 8u);
    if constexpr (std::endian::native == std::endian::little) {
      if (Count > 0u) {
        std::memcpy(Buf + Pos, Data, Count * sizeof(Cir3Record));
        Pos += Count * sizeof(Cir3Record);
      }
    } else {
      for (size_t i = 0u; i < Count; ++i) {
        const auto& R = Data[i];
        U8(R.Op); U8(R.Width); U8(R.Dst); U8(R.Src); U8(R.Src2); U8(R.FlagsMode);
        U16LE(R.Reserved); U64LE(R.Imm);
      }
    }
  }
};

constexpr size_t kCir3PreCompactCap = kCir3MaxRecords * 2u;

struct RecordVec {
  Cir3Record Data[kCir3PreCompactCap];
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
    if (Count == 0u) return nullptr;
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

constexpr size_t kPreRAOpBitWords = 8u; // 512 IROps (64 B = 1 cache line)
inline constexpr FEXCore::IR::IROps kPreRASupportedOps[] = {
  FEXCore::IR::IROps::OP_DUMMY,
  FEXCore::IR::IROps::OP_BEGINBLOCK,
  FEXCore::IR::IROps::OP_ENDBLOCK,
  FEXCore::IR::IROps::OP_CODEBLOCK,
  FEXCore::IR::IROps::OP_INLINECONSTANT,
  FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET,
  FEXCore::IR::IROps::OP_CONSTANT,
  FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET,
  FEXCore::IR::IROps::OP_INVALIDATEFLAGS,
  FEXCore::IR::IROps::OP_PREFETCH,
  FEXCore::IR::IROps::OP_GUESTOPCODE,
  FEXCore::IR::IROps::OP_LOADREGISTER,
  FEXCore::IR::IROps::OP_LOADCONTEXT,
  FEXCore::IR::IROps::OP_STOREREGISTER,
  FEXCore::IR::IROps::OP_STORECONTEXT,
  FEXCore::IR::IROps::OP_COPY,
  FEXCore::IR::IROps::OP_SBFE,
  FEXCore::IR::IROps::OP_BFE,
  FEXCore::IR::IROps::OP_BFI,
  FEXCore::IR::IROps::OP_NOT,
  FEXCore::IR::IROps::OP_NEG,
  FEXCore::IR::IROps::OP_LSHL,
  FEXCore::IR::IROps::OP_LSHR,
  FEXCore::IR::IROps::OP_ASHR,
  FEXCore::IR::IROps::OP_NZCVSELECT,
  FEXCore::IR::IROps::OP_SELECT,
  FEXCore::IR::IROps::OP_LOADMEM,
  FEXCore::IR::IROps::OP_LOADMEMTSO,
  FEXCore::IR::IROps::OP_WASMLOADMEM,
  FEXCore::IR::IROps::OP_WASMLOADMEMTSO,
  FEXCore::IR::IROps::OP_PUSH,
  FEXCore::IR::IROps::OP_ALLOCATEGPR,
  FEXCore::IR::IROps::OP_ALLOCATEGPRAFTER,
  FEXCore::IR::IROps::OP_RMWHANDLE,
  FEXCore::IR::IROps::OP_POP,
  FEXCore::IR::IROps::OP_ADD,
  FEXCore::IR::IROps::OP_SUB,
  FEXCore::IR::IROps::OP_AND,
  FEXCore::IR::IROps::OP_OR,
  FEXCore::IR::IROps::OP_XOR,
  FEXCore::IR::IROps::OP_WASMEXTENDALU,
  FEXCore::IR::IROps::OP_ADDSHIFT,
  FEXCore::IR::IROps::OP_SUBSHIFT,
  FEXCore::IR::IROps::OP_MUL,
  FEXCore::IR::IROps::OP_UMUL,
  FEXCore::IR::IROps::OP_UMULH,
  FEXCore::IR::IROps::OP_MULH,
  FEXCore::IR::IROps::OP_UMULL,
  FEXCore::IR::IROps::OP_SMULL,
  FEXCore::IR::IROps::OP_REV,
  FEXCore::IR::IROps::OP_FINDLSB,
  FEXCore::IR::IROps::OP_FINDTRAILINGZEROES,
  FEXCore::IR::IROps::OP_COUNTLEADINGZEROES,
  FEXCore::IR::IROps::OP_FINDMSB,
  FEXCore::IR::IROps::OP_POPCOUNT,
  FEXCore::IR::IROps::OP_ROR,
  FEXCore::IR::IROps::OP_EXTR,
  FEXCore::IR::IROps::OP_STOREMEM,
  FEXCore::IR::IROps::OP_STOREMEMTSO,
  FEXCore::IR::IROps::OP_ADDWITHFLAGS,
  FEXCore::IR::IROps::OP_SUBWITHFLAGS,
  FEXCore::IR::IROps::OP_ANDWITHFLAGS,
  FEXCore::IR::IROps::OP_ADC,
  FEXCore::IR::IROps::OP_SBB,
  FEXCore::IR::IROps::OP_ADCWITHFLAGS,
  FEXCore::IR::IROps::OP_SBBWITHFLAGS,
  FEXCore::IR::IROps::OP_ADDNZCV,
  FEXCore::IR::IROps::OP_SUBNZCV,
  FEXCore::IR::IROps::OP_TESTNZ,
  FEXCore::IR::IROps::OP_CARRYINVERT,
  FEXCore::IR::IROps::OP_CMPPAIRZ,
  FEXCore::IR::IROps::OP_SETSMALLNZV,
  FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT,
  FEXCore::IR::IROps::OP_LOADNZCV,
  FEXCore::IR::IROps::OP_CONDSUBNZCV,
  FEXCore::IR::IROps::OP_CONDADDNZCV,
  FEXCore::IR::IROps::OP_SHIFTFLAGS,
  FEXCore::IR::IROps::OP_RMIFNZCV,
  FEXCore::IR::IROps::OP_ROTATEFLAGS,
  FEXCore::IR::IROps::OP_STORENZCV,
  FEXCore::IR::IROps::OP_STOREPF,
  FEXCore::IR::IROps::OP_STOREAF,
  FEXCore::IR::IROps::OP_LOADNAMEDVECTORCONSTANT,
  FEXCore::IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT,
  FEXCore::IR::IROps::OP_VMOV,
  FEXCore::IR::IROps::OP_VXOR,
  FEXCore::IR::IROps::OP_VAND,
  FEXCore::IR::IROps::OP_VOR,
  FEXCore::IR::IROps::OP_VCASTFROMGPR,
  FEXCore::IR::IROps::OP_VEXTRACTTOGPR,
  FEXCore::IR::IROps::OP_WASMVEXTRACTTOGPR,
  FEXCore::IR::IROps::OP_TESTZ,
  FEXCore::IR::IROps::OP_ANDN,
  FEXCore::IR::IROps::OP_ANDSHIFT,
  FEXCore::IR::IROps::OP_XORSHIFT,
  FEXCore::IR::IROps::OP_XORNSHIFT,
  FEXCore::IR::IROps::OP_ORLSHL,
  FEXCore::IR::IROps::OP_ORLSHR,
  FEXCore::IR::IROps::OP_ORNROR,
  FEXCore::IR::IROps::OP_ADCNZCV,
  FEXCore::IR::IROps::OP_SBBNZCV,
  FEXCore::IR::IROps::OP_ADCZERO,
  FEXCore::IR::IROps::OP_ADCZEROWITHFLAGS,
  FEXCore::IR::IROps::OP_LOADPF,
  FEXCore::IR::IROps::OP_LOADAF,
  FEXCore::IR::IROps::OP_LOADDF,
  FEXCore::IR::IROps::OP_PARITY,
  FEXCore::IR::IROps::OP_VADD,
  FEXCore::IR::IROps::OP_VSUB,
  FEXCore::IR::IROps::OP_VANDN,
  FEXCore::IR::IROps::OP_VORN,
  FEXCore::IR::IROps::OP_VCMPEQ,
  FEXCore::IR::IROps::OP_VCMPGT,
  FEXCore::IR::IROps::OP_VCMPGTZ,
  FEXCore::IR::IROps::OP_VCMPLTZ,
  FEXCore::IR::IROps::OP_VINSGPR,
  FEXCore::IR::IROps::OP_VZIP,
  FEXCore::IR::IROps::OP_VZIP2,
  FEXCore::IR::IROps::OP_VNOT,
  FEXCore::IR::IROps::OP_VNEG,
  FEXCore::IR::IROps::OP_VABS,
  FEXCore::IR::IROps::OP_VBSL,
  FEXCore::IR::IROps::OP_VUMIN,
  FEXCore::IR::IROps::OP_VUMAX,
  FEXCore::IR::IROps::OP_VSMIN,
  FEXCore::IR::IROps::OP_VSMAX,
  FEXCore::IR::IROps::OP_VCMPEQZ,
  FEXCore::IR::IROps::OP_VDUPFROMGPR,
  FEXCore::IR::IROps::OP_VSHLI,
  FEXCore::IR::IROps::OP_VUSHRI,
  FEXCore::IR::IROps::OP_VSSHRI,
  FEXCore::IR::IROps::OP_VEXTR,
  FEXCore::IR::IROps::OP_RBIT,
  FEXCore::IR::IROps::OP_BFXIL,
  FEXCore::IR::IROps::OP_NZCVSELECTINCREMENT,
  FEXCore::IR::IROps::OP_VUNZIP,
  FEXCore::IR::IROps::OP_VUNZIP2,
  FEXCore::IR::IROps::OP_VTRN,
  FEXCore::IR::IROps::OP_VTRN2,
  FEXCore::IR::IROps::OP_VMUL,
  FEXCore::IR::IROps::OP_VUQADD,
  FEXCore::IR::IROps::OP_VUQSUB,
  FEXCore::IR::IROps::OP_VSQADD,
  FEXCore::IR::IROps::OP_VSQSUB,
  FEXCore::IR::IROps::OP_VUSHL,
  FEXCore::IR::IROps::OP_VUSHR,
  FEXCore::IR::IROps::OP_VSSHR,
  FEXCore::IR::IROps::OP_VUSHLSWIDE,
  FEXCore::IR::IROps::OP_VUSHRSWIDE,
  FEXCore::IR::IROps::OP_VSSHRSWIDE,
  FEXCore::IR::IROps::OP_VDUPELEMENT,
  FEXCore::IR::IROps::OP_VINSELEMENT,
  FEXCore::IR::IROps::OP_VSIGNBITMASK,
  FEXCore::IR::IROps::OP_MASKGENERATEFROMBITWIDTH,
  FEXCore::IR::IROps::OP_CRC32,
  FEXCore::IR::IROps::OP_WASMVPSHUFB,
  FEXCore::IR::IROps::OP_VTBL1,
  FEXCore::IR::IROps::OP_VSQXTNPAIR,
  FEXCore::IR::IROps::OP_VSQXTUNPAIR,
  FEXCore::IR::IROps::OP_VUQXTNPAIR,
  FEXCore::IR::IROps::OP_VSMULH,
  FEXCore::IR::IROps::OP_VUMULH,
  FEXCore::IR::IROps::OP_VURAVG,
  FEXCore::IR::IROps::OP_VREV32,
  FEXCore::IR::IROps::OP_VREV64,
  FEXCore::IR::IROps::OP_VSXTL,
  FEXCore::IR::IROps::OP_VSXTL2,
  FEXCore::IR::IROps::OP_VUXTL,
  FEXCore::IR::IROps::OP_VUXTL2,
  FEXCore::IR::IROps::OP_VSMULL,
  FEXCore::IR::IROps::OP_VSMULL2,
  FEXCore::IR::IROps::OP_VUMULL,
  FEXCore::IR::IROps::OP_VUMULL2,
  FEXCore::IR::IROps::OP_VUABDL,
  FEXCore::IR::IROps::OP_VUABDL2,
  FEXCore::IR::IROps::OP_VUCMPGT,
  FEXCore::IR::IROps::OP_VADDV,
  FEXCore::IR::IROps::OP_VUMINV,
  FEXCore::IR::IROps::OP_VUMAXV,
  FEXCore::IR::IROps::OP_VPOPCOUNT,
  FEXCore::IR::IROps::OP_VADDP,
  FEXCore::IR::IROps::OP_PCLMUL,
  FEXCore::IR::IROps::OP_NZCVSELECTV,
  FEXCore::IR::IROps::OP_VECTORIMM,
  FEXCore::IR::IROps::OP_WASMVPMULHRSW,
  FEXCore::IR::IROps::OP_WASMVHORIZONTALSATWORD,
  FEXCore::IR::IROps::OP_VSQXTN,
  FEXCore::IR::IROps::OP_VBROADCASTFROMMEM,
  FEXCore::IR::IROps::OP_WASMVBROADCASTFROMMEM,
  FEXCore::IR::IROps::OP_VSADDLP,
  FEXCore::IR::IROps::OP_VSADALP,
  FEXCore::IR::IROps::OP_VUADALP,
  FEXCore::IR::IROps::OP_VUSHRNI,
  FEXCore::IR::IROps::OP_VRSHRN,
  FEXCore::IR::IROps::OP_VUSHRNI2,
  FEXCore::IR::IROps::OP_VRSHRNPAIR,
  FEXCore::IR::IROps::OP_VSRSHR,
  FEXCore::IR::IROps::OP_VSQSHL,
  FEXCore::IR::IROps::OP_VSSHLL,
  FEXCore::IR::IROps::OP_VSSHLL2,
  FEXCore::IR::IROps::OP_FENCE,
  FEXCore::IR::IROps::OP_WASMSHIFTALU,
  FEXCore::IR::IROps::OP_WASMMASKALU,
  FEXCore::IR::IROps::OP_ATOMICSWAP,
  FEXCore::IR::IROps::OP_ATOMICFETCHADD,
  FEXCore::IR::IROps::OP_ATOMICFETCHSUB,
  FEXCore::IR::IROps::OP_ATOMICFETCHAND,
  FEXCore::IR::IROps::OP_ATOMICFETCHOR,
  FEXCore::IR::IROps::OP_ATOMICFETCHXOR,
  FEXCore::IR::IROps::OP_ATOMICFETCHCLR,
  FEXCore::IR::IROps::OP_ATOMICFETCHNEG,
  FEXCore::IR::IROps::OP_CAS,
  FEXCore::IR::IROps::OP_DIV,
  FEXCore::IR::IROps::OP_UDIV,
  FEXCore::IR::IROps::OP_CASPAIR,
  FEXCore::IR::IROps::OP_LOADMEMPAIR,
  FEXCore::IR::IROps::OP_STOREMEMPAIR,
  FEXCore::IR::IROps::OP_PUSHTWO,
  FEXCore::IR::IROps::OP_POPTWO,
  FEXCore::IR::IROps::OP_VSDOT4,
  FEXCore::IR::IROps::OP_VUSDOT4,
  FEXCore::IR::IROps::OP_VLOADNONTEMPORAL,
  FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL,
  FEXCore::IR::IROps::OP_VSTORENONTEMPORAL,
  FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR,
  FEXCore::IR::IROps::OP_WASMVLOADCONTEXTELEMENT,
  FEXCore::IR::IROps::OP_VLOADVECTORELEMENT,
  FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT,
  FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT,
  FEXCore::IR::IROps::OP_VTBL2,
  FEXCore::IR::IROps::OP_VTBX1,
  FEXCore::IR::IROps::OP_VLOADTWOGPRS,
  FEXCore::IR::IROps::OP_VAESDEC,
  FEXCore::IR::IROps::OP_VAESDECLAST,
  FEXCore::IR::IROps::OP_VAESENC,
  FEXCore::IR::IROps::OP_VAESENCLAST,
  FEXCore::IR::IROps::OP_VAESIMC,
  FEXCore::IR::IROps::OP_VAESKEYGENASSIST,
  FEXCore::IR::IROps::OP_VSHA1C,
  FEXCore::IR::IROps::OP_VSHA1H,
  FEXCore::IR::IROps::OP_VSHA1M,
  FEXCore::IR::IROps::OP_VSHA1P,
  FEXCore::IR::IROps::OP_VSHA1SU1,
  FEXCore::IR::IROps::OP_VSHA256H,
  FEXCore::IR::IROps::OP_VSHA256H2,
  FEXCore::IR::IROps::OP_VSHA256U0,
  FEXCore::IR::IROps::OP_VSHA256U1,
  FEXCore::IR::IROps::OP_WASMSHA256RNDS2,
  FEXCore::IR::IROps::OP_FCMP,
  FEXCore::IR::IROps::OP_VFADDSCALARINSERT,
  FEXCore::IR::IROps::OP_VFSUBSCALARINSERT,
  FEXCore::IR::IROps::OP_VFMULSCALARINSERT,
  FEXCore::IR::IROps::OP_VFDIVSCALARINSERT,
  FEXCore::IR::IROps::OP_VFMINSCALARINSERT,
  FEXCore::IR::IROps::OP_VFMAXSCALARINSERT,
  FEXCore::IR::IROps::OP_VFSQRTSCALARINSERT,
  FEXCore::IR::IROps::OP_VFADD,
  FEXCore::IR::IROps::OP_VFSUB,
  FEXCore::IR::IROps::OP_VFMUL,
  FEXCore::IR::IROps::OP_VFDIV,
  FEXCore::IR::IROps::OP_VFMIN,
  FEXCore::IR::IROps::OP_VFMAX,
  FEXCore::IR::IROps::OP_VFCMPEQ,
  FEXCore::IR::IROps::OP_VFCMPNEQ,
  FEXCore::IR::IROps::OP_VFCMPLT,
  FEXCore::IR::IROps::OP_VFCMPLE,
  FEXCore::IR::IROps::OP_VFCMPGT,
  FEXCore::IR::IROps::OP_VFCMPORD,
  FEXCore::IR::IROps::OP_VFCMPUNO,
  FEXCore::IR::IROps::OP_AXFLAG,
  FEXCore::IR::IROps::OP_FLOAT_TOGPR_ZS,
  FEXCore::IR::IROps::OP_VFTOFSCALARINSERT,
  FEXCore::IR::IROps::OP_VSTOFGPRINSERT,
  FEXCore::IR::IROps::OP_VFCMPSCALARINSERT,
  FEXCore::IR::IROps::OP_JUMP,
  FEXCore::IR::IROps::OP_CONDJUMP,
  FEXCore::IR::IROps::OP_EXITFUNCTION,
};

constexpr bool ValidatePreRASupportedOps() noexcept {
  for (size_t i = 0u; i < std::size(kPreRASupportedOps); ++i) {
    const uint32_t V = static_cast<uint32_t>(kPreRASupportedOps[i]);
    if (V >= kPreRAOpBitWords * 64u) return false;
    for (size_t j = i + 1u; j < std::size(kPreRASupportedOps); ++j) {
      if (kPreRASupportedOps[i] == kPreRASupportedOps[j]) return false;
    }
  }
  return true;
}
static_assert(ValidatePreRASupportedOps(), "kPreRASupportedOps exceeds bitset or contains duplicates");

constexpr std::array<uint64_t, kPreRAOpBitWords> BuildPreRASupportedOpBits() noexcept {
  std::array<uint64_t, kPreRAOpBitWords> Bits{};
  for (FEXCore::IR::IROps Op : kPreRASupportedOps) {
    const uint32_t V = static_cast<uint32_t>(Op);
    Bits[V >> 6] |= (1ULL << (V & 63u));
  }
  return Bits;
}
inline constexpr std::array<uint64_t, kPreRAOpBitWords> kPreRASupportedOpBits = BuildPreRASupportedOpBits();

inline constexpr std::array<uint64_t, kPreRAOpBitWords> kPreRAWriteOpBits = []() constexpr noexcept {
  std::array<uint64_t, kPreRAOpBitWords> Bits{};
  const FEXCore::IR::IROps Ops[] = {
    FEXCore::IR::IROps::OP_STOREREGISTER,
    FEXCore::IR::IROps::OP_STORECONTEXT,
    FEXCore::IR::IROps::OP_PUSH,
    FEXCore::IR::IROps::OP_POP,
    FEXCore::IR::IROps::OP_PUSHTWO,
    FEXCore::IR::IROps::OP_POPTWO,
    FEXCore::IR::IROps::OP_RMWHANDLE,
  };
  for (const auto Op : Ops) {
    const uint32_t Idx = static_cast<uint32_t>(Op);
    Bits[Idx >> 6] |= (1ULL << (Idx & 63u));
  }
  return Bits;
}();

inline constexpr uint8_t kPreRAOF_Supported   = 0x01u;
inline constexpr uint8_t kPreRAOF_Write       = 0x02u;
inline constexpr uint8_t kPreRAOF_Term        = 0x04u;
inline constexpr uint8_t kPreRAOF_SkipScan    = 0x08u;
inline constexpr uint8_t kPreRAOF_GuestOpcode = 0x10u;
// bits 5..7 encode raw store weight (0, 1, 2, 4) for branchless RawStoreOps tracking.
inline constexpr uint8_t kPreRAOF_StoreShift  = 5u;

inline constexpr std::array<uint8_t, kPreRAOpBitWords * 64u> kPreRAOpFlags = []() constexpr noexcept {
  std::array<uint8_t, kPreRAOpBitWords * 64u> F{};
  for (const auto Op : kPreRASupportedOps) {
    F[static_cast<uint32_t>(Op)] |= kPreRAOF_Supported;
  }
  const FEXCore::IR::IROps WriteOps[] = {
    FEXCore::IR::IROps::OP_STOREREGISTER,
    FEXCore::IR::IROps::OP_STORECONTEXT,
    FEXCore::IR::IROps::OP_PUSH,
    FEXCore::IR::IROps::OP_POP,
    FEXCore::IR::IROps::OP_PUSHTWO,
    FEXCore::IR::IROps::OP_POPTWO,
    FEXCore::IR::IROps::OP_RMWHANDLE,
  };
  for (const auto Op : WriteOps) {
    F[static_cast<uint32_t>(Op)] |= kPreRAOF_Write;
  }
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_JUMP)]         |= kPreRAOF_Term;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_CONDJUMP)]     |= kPreRAOF_Term;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_EXITFUNCTION)] |= kPreRAOF_Term;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_BEGINBLOCK)]              |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_ENDBLOCK)]                |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_DUMMY)]                   |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_CODEBLOCK)]               |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INLINECONSTANT)]          |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET)]  |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_CONSTANT)]                |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET)]        |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INVALIDATEFLAGS)]         |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_LOADREGISTER)]            |= kPreRAOF_SkipScan;
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_GUESTOPCODE)]             |= (kPreRAOF_GuestOpcode | kPreRAOF_SkipScan);
  const FEXCore::IR::IROps Store1Ops[] = {
    FEXCore::IR::IROps::OP_STOREMEM,
    FEXCore::IR::IROps::OP_STOREMEMTSO,
    FEXCore::IR::IROps::OP_PUSH,
    FEXCore::IR::IROps::OP_ATOMICSWAP,
    FEXCore::IR::IROps::OP_ATOMICFETCHADD,
    FEXCore::IR::IROps::OP_ATOMICFETCHSUB,
    FEXCore::IR::IROps::OP_ATOMICFETCHAND,
    FEXCore::IR::IROps::OP_ATOMICFETCHOR,
    FEXCore::IR::IROps::OP_ATOMICFETCHXOR,
    FEXCore::IR::IROps::OP_ATOMICFETCHCLR,
    FEXCore::IR::IROps::OP_ATOMICFETCHNEG,
    FEXCore::IR::IROps::OP_CAS,
    FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT,
  };
  for (const auto Op : Store1Ops) {
    F[static_cast<uint32_t>(Op)] |= static_cast<uint8_t>(1u << kPreRAOF_StoreShift);
  }
  const FEXCore::IR::IROps Store2Ops[] = {
    FEXCore::IR::IROps::OP_CASPAIR,
    FEXCore::IR::IROps::OP_STOREMEMPAIR,
    FEXCore::IR::IROps::OP_PUSHTWO,
    FEXCore::IR::IROps::OP_VSTORENONTEMPORAL,
  };
  for (const auto Op : Store2Ops) {
    F[static_cast<uint32_t>(Op)] |= static_cast<uint8_t>(2u << kPreRAOF_StoreShift);
  }
  F[static_cast<uint32_t>(FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR)] |=
      static_cast<uint8_t>(4u << kPreRAOF_StoreShift);
  return F;
}();

// Fast-path Pass 1 dispatch class (covers 73.0% of all 699,456 IR ops before giant switch):
//   0=general switch, 1=OP_DUMMY/OP_ENDBLOCK (valid even after SawTerm),
//   2=other pure no-op/const/marker, 3=OP_GUESTOPCODE,
//   4=OP_LOADREGISTER (16.9%), 5=OP_STOREREGISTER (14.0%, never allocates/sweeps).
inline constexpr std::array<uint8_t, kPreRAOpBitWords * 64u> kPreRAP1Class = []() constexpr noexcept {
  std::array<uint8_t, kPreRAOpBitWords * 64u> C{};
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_DUMMY)]                 = 1u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_ENDBLOCK)]              = 1u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_BEGINBLOCK)]            = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_CODEBLOCK)]             = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INLINECONSTANT)]        = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET)]= 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_CONSTANT)]              = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET)]      = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_INVALIDATEFLAGS)]       = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_PREFETCH)]              = 2u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_GUESTOPCODE)]           = 3u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_LOADREGISTER)]          = 4u;
  C[static_cast<uint32_t>(FEXCore::IR::IROps::OP_STOREREGISTER)]         = 5u;
  return C;
}();

[[nodiscard]] constexpr bool IsSupportedPreRAOp(FEXCore::IR::IROps Op) noexcept {
  const uint32_t Idx = static_cast<uint32_t>(Op);
  return Idx < (kPreRAOpBitWords * 64u) && (kPreRAOpFlags[Idx] & kPreRAOF_Supported) != 0u;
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
};

[[nodiscard]] inline std::optional<ResolvedConst> TryResolveConst(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::OrderedNodeWrapper Value,
    uint64_t EntryRIP) noexcept {
  if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
  const auto* H = IR.GetOp<FEXCore::IR::IROp_Header>(Value);
  if (!H) return std::nullopt;
  switch (H->Op) {
  case FEXCore::IR::IROps::OP_INLINECONSTANT: {
    const uint64_t Mask = (H->Size == FEXCore::IR::OpSize::i32Bit) ? 0xffff'ffffULL : ~0ULL;
    return ResolvedConst{static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineConstant>(Value)->Constant) & Mask, false};
  }
  case FEXCore::IR::IROps::OP_CONSTANT: {
    const uint64_t Mask = (H->Size == FEXCore::IR::OpSize::i32Bit) ? 0xffff'ffffULL : ~0ULL;
    return ResolvedConst{static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_Constant>(Value)->Constant) & Mask, false};
  }
  case FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET: {
    const uint64_t Mask = (H->Size == FEXCore::IR::OpSize::i32Bit) ? 0xffff'ffffULL : ~0ULL;
    return ResolvedConst{(EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_InlineEntrypointOffset>(Value)->Offset)) & Mask, true};
  }
  case FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET: {
    const uint64_t Mask = (H->Size == FEXCore::IR::OpSize::i32Bit) ? 0xffff'ffffULL : ~0ULL;
    return ResolvedConst{(EntryRIP + static_cast<uint64_t>(IR.GetOp<FEXCore::IR::IROp_EntrypointOffset>(Value)->Offset)) & Mask, true};
  }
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
  case FEXCore::IR::CondClass::FU:   return uint8_t{0u};
  case FEXCore::IR::CondClass::FNU:  return uint8_t{1u};
  case FEXCore::IR::CondClass::FLU:  return uint8_t{12u};
  case FEXCore::IR::CondClass::FGE:  return uint8_t{13u};
  case FEXCore::IR::CondClass::FLEU: return uint8_t{14u};
  case FEXCore::IR::CondClass::FGT:  return uint8_t{15u};
  default: return std::nullopt;
  }
}

struct BlockEntry {
  FEXCore::IR::Ref Node;
  uint32_t ID;
  uint32_t GuestEntryOffset;
  bool GuestBlockBoundary;
};

struct RecordSlice {
  Cir3Record* Data = nullptr;
  size_t Count = 0u;
  size_t Cap = 0u;
  [[nodiscard]] size_t size() const noexcept { return Count; }
  [[nodiscard]] bool empty() const noexcept { return Count == 0u; }
};

struct Cir4BlockOut {
  RecordSlice Records;
  uint8_t TermKind = 0u;
  uint8_t CondKind = 0u;
  uint8_t EdgeFlags = 0u;
  uint32_t GuestInsns = 0u;
  uint32_t StoreCount = 0u;
  bool SawStore = false;
  uint64_t FtTarget = 0u;
  uint64_t TkTarget = 0u;
  uint64_t LocalDefMask = 0ULL;
  uint64_t UpwardUseMask = 0ULL;
  bool HasVecUpwardUse = false;
  bool HasAnyVecRec = false;
  bool HasTempDst = false;
  bool HasTempSrcCopyOrVecMov = false;
  uint8_t VecLocalDefMask = 0u;
  uint8_t VecUpwardUseMask = 0u;
};

struct Cir4SharedState {
  uint64_t SsaSlotValid[kMaxFastSSA / 64u];
  uint8_t SsaToSlot[kMaxFastSSA];
  uint64_t VecSlotValid[kMaxFastSSA / 64u];
  uint8_t VecToSlot[kMaxFastSSA];
  uint64_t RspDerivedNodeBits[kMaxFastSSA / 64u];
  uint64_t RspDerivedSlotMask;
  uint64_t FreeGprTempMask;
  uint8_t FreeVecTempMask;
  uint8_t GprSlotRefCount[64u];
  uint8_t GprSlotPinned[64u];
  struct TlsBaseInfo { uint16_t SegSel = 0u; uint64_t Disp = 0u; };
  struct SignExtInfo { uint8_t SrcSlot = 0u; uint8_t Width = 0u; };
  SmallNodeMap<TlsBaseInfo, kFastMapCap> NodeTlsInfo;
  SmallNodeMap<uint64_t, kFastMapCap> SsaEpOffset;
  SmallNodeMap<SignExtInfo, kFastMapCap> NodeSignExt;
  SmallNodeMap<uint8_t, kFastMapCap> NodeBaseGpr;
  const uint64_t* CrossBlkUseBitsPtr = nullptr;
  bool HasCrossBlkUseBits = false;
  void InitFor(uint32_t MaxScanSsaId) noexcept {
    const size_t Words = std::min<size_t>(kMaxFastSSA / 64u, (static_cast<size_t>(MaxScanSsaId) >> 6) + 1u);
    std::memset(SsaSlotValid, 0, Words * sizeof(uint64_t));
    std::memset(VecSlotValid, 0, Words * sizeof(uint64_t));
    std::memset(RspDerivedNodeBits, 0, Words * sizeof(uint64_t));
    RspDerivedSlotMask = 0ULL;
    FreeGprTempMask = ~0x0000'0000'0000'ffffULL;
    FreeVecTempMask = 0xffu;
    NodeTlsInfo.Count = 0u;
    SsaEpOffset.Count = 0u;
    NodeSignExt.Count = 0u;
    NodeBaseGpr.Count = 0u;
    HasCrossBlkUseBits = false;
  }
};

struct SingleBlockPreScan {
  uint64_t LastUseValid[kMaxFastSSA / 64u];
  uint16_t LastUseOpIdx[kMaxFastSSA];
  uint16_t FirstGprWriteOpIdx[kGuestGPRCount];
  uint16_t FirstVecWriteOpIdx[kGuestXmmCount];
};

struct Cir4RegionPreScan {
  uint64_t LastUseValid[kMaxFastSSA / 64u];
  uint16_t LastUseOpIdx[kMaxFastSSA];
  uint16_t FirstGprWriteOpIdx[kCir4MaxBlocks][kGuestGPRCount];
  uint16_t FirstVecWriteOpIdx[kCir4MaxBlocks][kGuestXmmCount];
  uint64_t CrossBlkUseBits[kMaxFastSSA / 64u];
  uint32_t MaxScanId = 0u;
  bool Ready = false;
};

static inline uint64_t ProfNowNs(const PreRAExportSplitNs* Prof) noexcept {
  if (__builtin_expect(Prof == nullptr, 1)) return 0u;
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

[[nodiscard]] std::optional<uint64_t> TryParseExitStubBlock(
    const FEXCore::IR::IRListView& IR,
    FEXCore::IR::Ref BlockNode,
    uint64_t EntryRIP,
    uint32_t& OutGuestOpcodes) noexcept {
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
      const auto T = TryResolveConst(IR, E->NewRIP, EntryRIP);
      if (!T || !IsCanonicalRIP(T->Value)) return std::nullopt;
      ExitRIP = T->Value;
      continue;
    }
    return std::nullopt;
  }
  return ExitRIP;
}

[[nodiscard]] bool IsPureFlagTailOp(const Cir3Record& R) noexcept {
  const auto OpK = static_cast<Cir3Op>(R.Op);
  return OpK == Cir3Op::StoreDf || OpK == Cir3Op::CarryInvert || OpK == Cir3Op::AxFlag ||
         OpK == Cir3Op::LoadNzcv || OpK == Cir3Op::LoadPf || OpK == Cir3Op::LoadAf ||
         OpK == Cir3Op::StoreNzcv || OpK == Cir3Op::StorePf || OpK == Cir3Op::StoreAf ||
         (OpK == Cir3Op::Xor && (R.FlagsMode & kCir3FlagImmMode) != 0u && R.Imm == kCarryInvertMask);
}

void DropRecordIndices(RecordVec& Records, const size_t* DropIndices, size_t DropCount) noexcept {
  if (DropCount == 0u) return;
  uint8_t Dropped[kCir3PreCompactCap];
  std::memset(Dropped, 0, Records.Count);
  for (size_t i = 0u; i < DropCount; ++i) {
    if (DropIndices[i] < Records.Count) Dropped[DropIndices[i]] = 1u;
  }
  size_t W = 0u;
  for (size_t i = 0u; i < Records.Count; ++i) {
    if (!Dropped[i]) Records.Data[W++] = Records.Data[i];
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
};

struct PendingPreSubPush {
  uint32_t OldRspNodeId = 0u;
  uint8_t OldRspSlot = 0u;
  bool IsCallRetAddr = false;
  bool ValIsRsp = false;
  uint64_t RetAddr = 0u;
  std::optional<size_t> PreStoreConstRecIdx;
  size_t StoreRecIdx = 0u;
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

static constexpr uint8_t kRI_FusableGpr  = 0x01u;
static constexpr uint8_t kRI_Faulting    = 0x02u;
static constexpr uint8_t kRI_WrGprSimple = 0x04u;
static constexpr uint8_t kRI_WrVecSimple = 0x08u;
static constexpr uint8_t kRI_FusableVec  = 0x10u;
static constexpr uint8_t kRI_NoGprRead   = 0x20u;
static constexpr uint8_t kRI_NoGprSrc2   = 0x40u;
static constexpr uint8_t kCir3RecInfo[83u] = {
  0x04u, 0x25u, 0x45u, 0x05u, 0x05u, 0x05u, 0x05u, 0x05u, 0x05u, 0x05u, 0x05u, 0x45u,
  0x47u, 0x02u, 0x05u, 0x45u, 0x45u, 0x45u, 0x05u, 0x24u, 0x40u, 0x40u, 0x05u, 0x05u,
  0x45u, 0x40u, 0x04u, 0x05u, 0x05u, 0x04u, 0x05u, 0x45u, 0x25u, 0x06u, 0x20u, 0x04u,
  0x04u, 0x20u, 0x40u, 0x05u, 0x45u, 0x04u, 0x04u, 0x1au, 0x02u, 0x38u, 0x38u, 0x38u,
  0x38u, 0x18u, 0x25u, 0x38u, 0x38u, 0x25u, 0x18u, 0x38u, 0x25u, 0x38u, 0x38u, 0x07u,
  0x02u, 0x07u, 0x24u, 0x24u, 0x04u, 0x00u, 0x00u, 0x00u, 0x06u, 0x06u, 0x18u, 0x38u,
  0x38u, 0x38u, 0x38u, 0x05u, 0x02u, 0x02u, 0x20u, 0x38u, 0x20u, 0x00u, 0x28u,
};
// Fast-path validation class for Emit():
//   low nibble: 0=slow/special, 1=GPR w{1,2,4,8}, 2=GPR w{4,8},
//               3=GPR w4 (NZCV/CarryInvert), 4=GPR w1 (StorePf/StoreAf),
//               5=Vec w16 (VecMov/VecXor/VecAnd/VecOr/VecCmpEqB),
//               6=GPR w{1,4,8} (LoadPf/LoadAf), 7=VecLoad, 8=VecStore.
//   high bits:  0x20=AnyStorePfOrAf, 0x40=AnyCarryInvert, 0x80=Copy/VecMov side-flags.
static constexpr uint8_t kCir3EmitFast[83u] = {
  /* 0..11  */ 0x00u, 0x02u, 0x82u, 0x01u, 0x01u, 0x01u, 0x01u, 0x01u, 0x02u, 0x02u, 0x02u, 0x02u,
  /* 12..23 */ 0x01u, 0x01u, 0x02u, 0x01u, 0x01u, 0x01u, 0x01u, 0x03u, 0x24u, 0x03u, 0x02u, 0x02u,
  /* 24..35 */ 0x00u, 0x24u, 0x02u, 0x01u, 0x01u, 0x02u, 0x02u, 0x00u, 0x02u, 0x00u, 0x00u, 0x02u,
  /* 36..47 */ 0x00u, 0x43u, 0x02u, 0x02u, 0x02u, 0x00u, 0x00u, 0x07u, 0x08u, 0x85u, 0x05u, 0x05u,
  /* 48..59 */ 0x05u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0x00u, 0x00u, 0x00u, 0x01u,
  /* 60..71 */ 0x01u, 0x01u, 0x06u, 0x06u, 0x01u, 0x01u, 0x01u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u,
  /* 72..82 */ 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
};
static_assert(kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Const)] == 0x02u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Copy)] == 0x82u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Add)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Load)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Store)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::Select)] == 0x02u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::AdcSbb)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::LoadScaled)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::StoreScaled)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::LoadTls)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::RotateFlags)] == 0x01u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::CheckAlign)] == 0x02u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::LoadNzcv)] == 0x03u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::StoreNzcv)] == 0x03u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::CarryInvert)] == 0x43u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::StorePf)] == 0x24u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::StoreAf)] == 0x24u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::LoadPf)] == 0x06u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::LoadAf)] == 0x06u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecLoad)] == 0x07u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecStore)] == 0x08u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecMov)] == 0x85u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecXor)] == 0x05u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecAnd)] == 0x05u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecOr)] == 0x05u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::VecCmpEqB)] == 0x05u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::DivRem)] == 0x00u &&
              kCir3EmitFast[static_cast<uint8_t>(Cir3Op::PackedFAluCmp)] == 0x00u,
              "kCir3EmitFast mapping mismatch");
static_assert([]() constexpr noexcept -> bool {
  for (size_t i = 0u; i < 83u; ++i) {
    const uint8_t v = kCir3RecInfo[i];
    if ((v & kRI_WrGprSimple) != 0u && (v & kRI_WrVecSimple) != 0u) return false;
    if ((v & kRI_FusableGpr) != 0u && (v & kRI_WrGprSimple) == 0u) return false;
    if ((v & kRI_FusableVec) != 0u && (v & kRI_WrVecSimple) == 0u) return false;
  }
  const uint8_t scmp = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::ScalarFCmp)];
  const uint8_t salu = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::ScalarFAluInsert)];
  const uint8_t scvt = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::ScalarFConvertCmp)];
  const uint8_t palu = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::PackedFAluCmp)];
  const uint8_t vld  = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::VecLoad)];
  const uint8_t vst  = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::VecStore)];
  const uint8_t vext = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::VecAluExt)];
  const uint8_t vbsl = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::VecBsl)];
  const uint8_t cp   = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::CasPair)];
  const uint8_t chk  = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::CheckAlign)];
  const uint8_t axf  = kCir3RecInfo[static_cast<uint8_t>(Cir3Op::AxFlag)];
  return scmp == kRI_NoGprRead &&
         salu == (kRI_WrVecSimple | kRI_FusableVec | kRI_NoGprRead) &&
         scvt == 0u &&
         palu == (kRI_WrVecSimple | kRI_NoGprRead) &&
         vld  == (kRI_Faulting | kRI_WrVecSimple | kRI_FusableVec) &&
         vst  == kRI_Faulting &&
         vext == (kRI_WrVecSimple | kRI_FusableVec) &&
         vbsl == (kRI_WrVecSimple | kRI_FusableVec | kRI_NoGprRead) &&
         cp   == kRI_Faulting &&
         chk  == kRI_Faulting &&
         axf  == kRI_NoGprRead;
}(), "kCir3RecInfo[0..82] invariant violation");

static inline bool IsFusableGprProducerCir3(Cir3Op Op) noexcept {
  const uint8_t O = static_cast<uint8_t>(Op);
  return O < 83u && (kCir3RecInfo[O] & kRI_FusableGpr) != 0u;
}

static inline bool IsFusableVecProducerCir3(const Cir3Record& R) noexcept {
  const uint8_t O = R.Op;
  if (O == static_cast<uint8_t>(Cir3Op::VecAluExt) && (R.FlagsMode == 90u || R.FlagsMode == 91u)) return false;
  return O < 83u && (kCir3RecInfo[O] & kRI_FusableVec) != 0u;
}

static inline bool IsFaultingOrSideEffectOpCir3(Cir3Op Op) noexcept {
  const uint8_t O = static_cast<uint8_t>(Op);
  return O < 83u && (kCir3RecInfo[O] & kRI_Faulting) != 0u;
}

static inline bool RecWritesGprSlotCir3(const Cir3Record& R, uint8_t Slot) noexcept {
  const uint8_t O = R.Op;
  if (O < 83u && (kCir3RecInfo[O] & kRI_WrGprSimple) != 0u) return R.Dst == Slot;
  if (O == static_cast<uint8_t>(Cir3Op::ScalarFConvertCmp)) return R.FlagsMode == 0u && R.Dst == Slot;
  if (O == static_cast<uint8_t>(Cir3Op::CasPair)) return R.FlagsMode == 1u && (R.Dst == Slot || R.Src2 == Slot);
  return false;
}

static inline bool RecReadsGprSlotCir3(const Cir3Record& R, uint8_t Slot) noexcept {
  const uint8_t O = R.Op;
  if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
    if (O == 1u) return false;
    if (R.Src == Slot) return true;
    if (O == 13u) return R.Src2 == Slot;
    if ((kCir3RecInfo[O] & kRI_NoGprSrc2) != 0u) return false;
    return (R.FlagsMode & kCir3FlagImmMode) == 0u && R.Src2 == Slot;
  }
  if (O < 83u && (kCir3RecInfo[O] & kRI_NoGprRead) != 0u) return false;
  const Cir3Op Op = static_cast<Cir3Op>(O);
  if (Op == Cir3Op::ScalarFConvertCmp) return R.FlagsMode == 2u && R.Src2 == Slot;
  if (Op == Cir3Op::CasPair) {
    if (R.FlagsMode == 0u) return R.Src == Slot || R.Src2 == Slot;
    return R.Src == Slot || ((R.Reserved >> 8) & 0x3fu) == Slot || (R.Reserved & 0x3fu) == Slot;
  }
  if (Op == Cir3Op::VecAluExt) {
    if (R.FlagsMode == 6u) return R.Src == Slot;
    if (R.FlagsMode == 69u) return R.Src == Slot || R.Src2 == Slot;
    return false;
  }
  if (Op == Cir3Op::VecInsertElem) return R.Src2 == Slot;
  if (Op == Cir3Op::VecFromGpr) return R.Src == Slot;
  if (Op == Cir3Op::LoadTls) return false;
  if (R.Src == Slot) return true;
  const bool ImmMode = (R.FlagsMode & kCir3FlagImmMode) != 0u;
  if (!ImmMode && (O >= 83u || (kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u) &&
      !(Op == Cir3Op::AtomicRmw && (R.FlagsMode >> 4) == 7u) && R.Src2 == Slot) {
    return true;
  }
  if (Op == Cir3Op::LoadScaled && R.Src2 == Slot) return true;
  if (Op == Cir3Op::StoreScaled && (R.Src2 == Slot || R.Dst == Slot)) return true;
  if (Op == Cir3Op::Cas && R.Reserved == Slot) return true;
  if (Op == Cir3Op::ShiftFlags &&
      ((R.Reserved & 0x3fu) == Slot || ((R.Reserved >> 8) & 0x3fu) == Slot)) return true;
  if (Op == Cir3Op::DivRem && (R.FlagsMode & 0x80u) != 0u && R.Reserved == Slot) return true;
  return false;
}

static inline bool RecWritesVecSlotCir3(const Cir3Record& R, uint8_t Slot) noexcept {
  const uint8_t O = R.Op;
  if (O < 83u && (kCir3RecInfo[O] & kRI_WrVecSimple) != 0u) return R.Dst == Slot;
  if (O == static_cast<uint8_t>(Cir3Op::ScalarFConvertCmp)) return R.FlagsMode != 0u && R.Dst == Slot;
  return false;
}

static inline bool RecReadsVecSlotCir3(const Cir3Record& R, uint8_t Slot) noexcept {
  const Cir3Op Op = static_cast<Cir3Op>(R.Op);
  if (Op == Cir3Op::ScalarFConvertCmp) {
    return (R.FlagsMode == 0u || R.FlagsMode == 2u) ? (R.Src == Slot) : (R.Src == Slot || R.Src2 == Slot);
  }
  if (Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) {
    return R.Src == Slot || R.Src2 == Slot;
  }
  if (Op == Cir3Op::VecStore) return R.Src2 == Slot;
  if (Op == Cir3Op::VecMov || Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem ||
      Op == Cir3Op::VecPmovmskb || Op == Cir3Op::VecInsertElem) {
    return R.Src == Slot;
  }
  if (Op == Cir3Op::VecXor && R.Dst == R.Src && R.Src == R.Src2) return false;
  if (Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd || Op == Cir3Op::VecOr ||
      Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi ||
      Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI || Op == Cir3Op::VecShiftI ||
      Op == Cir3Op::VecExtr || Op == Cir3Op::VecElem) {
    if (R.Src == Slot) return true;
    if (Op != Cir3Op::VecElem && R.Src2 == Slot) return true;
    if (Op == Cir3Op::VecElem && R.FlagsMode != 0u && R.Src2 == Slot) return true;
    return false;
  }
  if (Op == Cir3Op::VecBsl) return R.Src == Slot || R.Src2 == Slot || R.Reserved == Slot;
  if (Op == Cir3Op::VecAluExt) {
    if (R.FlagsMode == 91u) return R.Dst == Slot;
    if (R.FlagsMode == 6u || R.FlagsMode == 69u || R.FlagsMode == 90u) return false;
    if (R.Src == Slot) return true;
    if (R.FlagsMode != 5u && R.FlagsMode != 9u && R.FlagsMode != 10u &&
        !(R.FlagsMode >= 12u && R.FlagsMode <= 14u) &&
        !(R.FlagsMode >= 38u && R.FlagsMode <= 43u) &&
        R.FlagsMode != 50u && !(R.FlagsMode >= 54u && R.FlagsMode <= 57u) &&
        R.FlagsMode != 59u && R.FlagsMode != 64u && R.FlagsMode != 86u) {
      return R.Src2 == Slot;
    }
    return false;
  }
  return false;
}

static inline bool IsZeroExt32ProducerCir3(const Cir3Record& R) noexcept {
  const Cir3Op Op = static_cast<Cir3Op>(R.Op);
  if (Op == Cir3Op::Crc32 && R.FlagsMode == 0u) return true;
  if ((R.FlagsMode & kCir3FlagSignExtend) != 0u) return false;
  if (Op == Cir3Op::VecExtractElem && (R.Width == 1u || R.Width == 2u || R.Width == 4u)) return true;
  if (R.Width != 4u) return false;
  switch (Op) {
  case Cir3Op::Const: case Cir3Op::Copy: case Cir3Op::Add: case Cir3Op::Sub:
  case Cir3Op::And: case Cir3Op::Or: case Cir3Op::Xor: case Cir3Op::Shl:
  case Cir3Op::Shr: case Cir3Op::Sar: case Cir3Op::Not: case Cir3Op::Mul:
  case Cir3Op::Ror: case Cir3Op::Ctz: case Cir3Op::Clz: case Cir3Op::BitCount:
  case Cir3Op::Bswap: case Cir3Op::Rev: case Cir3Op::Extr: case Cir3Op::Mulh:
  case Cir3Op::Select: case Cir3Op::AdcSbb: case Cir3Op::Load:
  case Cir3Op::LoadScaled: case Cir3Op::LoadTls: case Cir3Op::Bfe:
  case Cir3Op::VecToGpr: case Cir3Op::VecPmovmskb: case Cir3Op::Crc32:
    return true;
  default:
    return false;
  }
}

} // namespace

template<bool AllowMultiBlock>
[[gnu::noinline]] static ColdIR2BExportResult LowerPreRAToCIR3Impl(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount,
    size_t BlockIdx = 0u,
    Cir4SharedState* Shared = nullptr,
    Cir4BlockOut* OutBlk = nullptr,
    uint32_t MaxScanSsaId = kMaxFastSSA - 1u,
    SingleBlockPreScan* PreLive = nullptr,
    Cir4RegionPreScan* Cir4Pre = nullptr,
    PreRAExportSplitNs* Prof = nullptr);

[[gnu::noinline]] static ColdIR2BExportResult LowerPreRAToCIR4Impl(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount,
    Cir4RegionPreScan* FusedPre = nullptr,
    PreRAExportSplitNs* Prof = nullptr);

[[gnu::noinline]] static bool PreScanCheckAcyclicMultiStore(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount) noexcept {
  struct PreStKey { uint64_t Disp; uint16_t BaseKey; uint8_t IsVec; uint8_t W; uint8_t Parts; };
  auto LoadBaseKey = [&](FEXCore::IR::OrderedNodeWrapper AddrW) noexcept -> uint16_t {
    if (AddrW.IsInvalid() || AddrW.IsImmediate()) return 0xffffu;
    const auto* OpH = IR.GetOp<FEXCore::IR::IROp_Header>(AddrW);
    if (!OpH || OpH->Op != FEXCore::IR::IROps::OP_LOADREGISTER) return 0xffffu;
    const auto* Ld = IR.GetOp<FEXCore::IR::IROp_LoadRegister>(AddrW);
    if (Ld && Ld->Class == FEXCore::IR::RegClass::GPR && Ld->Reg < kGuestGPRCount) {
      return static_cast<uint16_t>(Ld->Reg);
    }
    return 0xffffu;
  };
  auto BaseMayMatch = [](uint16_t A, uint16_t B) noexcept -> bool {
    return A == B || A == 0xffffu || B == 0xffffu;
  };
  uint32_t BlkMinStores[kCir4MaxBlocks];
  uint8_t PreSuccCnt[kCir4MaxBlocks];
  uint8_t PreSuccTbl[kCir4MaxBlocks][2];
  auto FindPreBlkIdx = [&](uint32_t TargetId) noexcept -> int32_t {
    for (size_t k = 0u; k < BlockCount; ++k) {
      if (Blocks[k].ID == TargetId) return static_cast<int32_t>(k);
    }
    return -1;
  };
  for (size_t b = 0u; b < BlockCount; ++b) {
    uint32_t MinSt = 0u;
    PreStKey SeenSt[32u];
    uint32_t SeenStCnt = 0u;
    PreSuccCnt[b] = 0u;
    auto FlushSeenSt = [&]() noexcept {
      for (uint32_t sk = 0u; sk < SeenStCnt; ++sk) MinSt += SeenSt[sk].Parts;
      SeenStCnt = 0u;
    };
    for (auto [CN, IROp] : IR.GetCode(Blocks[b].Node)) {
      if (!IROp) break;
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_STOREMEM:
      case FEXCore::IR::IROps::OP_STOREMEMTSO: {
        const bool IsTso = (IROp->Op == FEXCore::IR::IROps::OP_STOREMEMTSO);
        FEXCore::IR::RegClass SClass = FEXCore::IR::RegClass::Invalid;
        FEXCore::IR::OrderedNodeWrapper SAddr{};
        FEXCore::IR::OrderedNodeWrapper SOffset{};
        FEXCore::IR::MemOffsetType SOffsetType = FEXCore::IR::MemOffsetType::SXTX;
        uint8_t SOffsetScale = 0u;
        if (IsTso) {
          const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreMemTSO>(CN);
          SClass = St->Class; SAddr = St->Addr; SOffset = St->Offset;
          SOffsetType = St->OffsetType; SOffsetScale = St->OffsetScale;
        } else {
          const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreMem>(CN);
          SClass = St->Class; SAddr = St->Addr; SOffset = St->Offset;
          SOffsetType = St->OffsetType; SOffsetScale = St->OffsetScale;
        }
        const bool IsVec = (SClass == FEXCore::IR::RegClass::FPR);
        const auto OptW = IsVec ? VecMemSizeToWidth(IROp->Size) : MemSizeToWidth(IROp->Size);
        if (OptW && (IsVec || SClass == FEXCore::IR::RegClass::GPR)) {
          const uint8_t W = *OptW;
          const uint8_t Parts = (IsVec && W == 16u) ? uint8_t{2u} : uint8_t{1u};
          bool ValidMode = true;
          uint16_t ScaleLog2 = 0u;
          if (!SOffset.IsInvalid()) {
            if (SOffsetType != FEXCore::IR::MemOffsetType::SXTX) ValidMode = false;
            else if (SOffsetScale == 1u) ScaleLog2 = 0u;
            else if (SOffsetScale == 2u) ScaleLog2 = 1u;
            else if (SOffsetScale == 4u) ScaleLog2 = 2u;
            else if (SOffsetScale == 8u) ScaleLog2 = 3u;
            else ValidMode = false;
          }
          if (ValidMode) {
            uint64_t Disp = 0u;
            bool HasConstDisp = true;
            if (!SOffset.IsInvalid()) {
              if (const auto OffC = TryResolveConst(IR, SOffset, Input.EntryRIP)) {
                Disp = OffC->Value << ScaleLog2;
              } else {
                HasConstDisp = false;
              }
            }
            if (!HasConstDisp) {
              FlushSeenSt();
              MinSt += Parts;
            } else {
              const int64_t SDisp = static_cast<int64_t>(Disp);
              if (SDisp < -1048576 || SDisp > 1048576) {
                MinSt += Parts;
              } else {
                const uint16_t BaseKey = LoadBaseKey(SAddr);
                bool Dup = false;
                for (uint32_t sk = 0u; sk < SeenStCnt; ++sk) {
                  if (SeenSt[sk].IsVec == (IsVec ? 1u : 0u) &&
                      SeenSt[sk].W == W && SeenSt[sk].Disp == Disp &&
                      BaseMayMatch(SeenSt[sk].BaseKey, BaseKey)) {
                    Dup = true; break;
                  }
                }
                if (!Dup && SeenStCnt < 32u) {
                  SeenSt[SeenStCnt++] = PreStKey{Disp, BaseKey, static_cast<uint8_t>(IsVec ? 1u : 0u), W, Parts};
                }
              }
            }
          }
        }
        break;
      }
      case FEXCore::IR::IROps::OP_ATOMICSWAP:
      case FEXCore::IR::IROps::OP_ATOMICFETCHADD:
      case FEXCore::IR::IROps::OP_ATOMICFETCHSUB:
      case FEXCore::IR::IROps::OP_ATOMICFETCHAND:
      case FEXCore::IR::IROps::OP_ATOMICFETCHOR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHXOR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHCLR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHNEG:
      case FEXCore::IR::IROps::OP_CAS:
      case FEXCore::IR::IROps::OP_PUSH:
      case FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT:
        FlushSeenSt();
        MinSt += 1u;
        break;
      case FEXCore::IR::IROps::OP_CASPAIR:
      case FEXCore::IR::IROps::OP_PUSHTWO:
        FlushSeenSt();
        MinSt += 2u;
        break;
      case FEXCore::IR::IROps::OP_STOREMEMPAIR: {
        const auto* Pm = IR.GetOp<FEXCore::IR::IROp_StoreMemPair>(CN);
        const bool IsVec = (Pm->Class == FEXCore::IR::RegClass::FPR);
        const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i128Bit && IsVec) ? uint8_t{16u}
                        : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u}
                        : (IROp->Size == FEXCore::IR::OpSize::i32Bit && !IsVec) ? uint8_t{4u} : uint8_t{0u};
        if (W != 0u && (IsVec || Pm->Class == FEXCore::IR::RegClass::GPR)) {
          const uint8_t Parts = (IsVec && W == 16u) ? uint8_t{2u} : uint8_t{1u};
          const uint16_t BaseKey = LoadBaseKey(Pm->Addr);
          const int64_t Off0 = static_cast<int64_t>(static_cast<int32_t>(Pm->Offset));
          const int64_t Off1 = Off0 + static_cast<int64_t>(W);
          auto AddPairSlot = [&](int64_t SDisp) noexcept {
            if (SDisp < -1048576 || SDisp > 1048576) { MinSt += Parts; return; }
            const uint64_t Disp = static_cast<uint64_t>(SDisp);
            for (uint32_t sk = 0u; sk < SeenStCnt; ++sk) {
              if (SeenSt[sk].IsVec == (IsVec ? 1u : 0u) && SeenSt[sk].W == W &&
                  SeenSt[sk].Disp == Disp && BaseMayMatch(SeenSt[sk].BaseKey, BaseKey)) return;
            }
            if (SeenStCnt < 32u) SeenSt[SeenStCnt++] = PreStKey{Disp, BaseKey, static_cast<uint8_t>(IsVec ? 1u : 0u), W, Parts};
          };
          AddPairSlot(Off0);
          AddPairSlot(Off1);
        }
        break;
      }
      case FEXCore::IR::IROps::OP_VSTORENONTEMPORAL: {
        if (IROp->Size == FEXCore::IR::OpSize::i128Bit) {
          const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporal>(CN);
          const int64_t SDisp = static_cast<int64_t>(V->Offset);
          if (SDisp < -1048576 || SDisp > 1048576) { MinSt += 2u; }
          else {
            const uint16_t BaseKey = LoadBaseKey(V->Addr);
            const uint64_t Disp = static_cast<uint64_t>(SDisp);
            bool Dup = false;
            for (uint32_t sk = 0u; sk < SeenStCnt; ++sk) {
              if (SeenSt[sk].IsVec == 1u && SeenSt[sk].W == 16u && SeenSt[sk].Disp == Disp &&
                  BaseMayMatch(SeenSt[sk].BaseKey, BaseKey)) { Dup = true; break; }
            }
            if (!Dup && SeenStCnt < 32u) SeenSt[SeenStCnt++] = PreStKey{Disp, BaseKey, 1u, 16u, 2u};
          }
        }
        break;
      }
      case FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR: {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporalPair>(CN);
        const uint16_t BaseKey = LoadBaseKey(V->Addr);
        const int64_t Off0 = static_cast<int64_t>(V->Offset);
        const int64_t Off1 = Off0 + 16;
        auto AddNtSlot = [&](int64_t SDisp) noexcept {
          if (SDisp < -1048576 || SDisp > 1048576) { MinSt += 2u; return; }
          const uint64_t Disp = static_cast<uint64_t>(SDisp);
          for (uint32_t sk = 0u; sk < SeenStCnt; ++sk) {
            if (SeenSt[sk].IsVec == 1u && SeenSt[sk].W == 16u && SeenSt[sk].Disp == Disp &&
                BaseMayMatch(SeenSt[sk].BaseKey, BaseKey)) return;
          }
          if (SeenStCnt < 32u) SeenSt[SeenStCnt++] = PreStKey{Disp, BaseKey, 1u, 16u, 2u};
        };
        AddNtSlot(Off0);
        AddNtSlot(Off1);
        break;
      }
      case FEXCore::IR::IROps::OP_LOADMEM:
      case FEXCore::IR::IROps::OP_LOADMEMTSO:
      case FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT:
        FlushSeenSt();
        break;
      case FEXCore::IR::IROps::OP_JUMP: {
        const auto* J = IR.GetOp<FEXCore::IR::IROp_Jump>(CN);
        if (!J->TargetBlock.IsInvalid()) {
          const int32_t Ti = FindPreBlkIdx(J->TargetBlock.ID().Value);
          if (Ti >= 0) {
            PreSuccTbl[b][0] = static_cast<uint8_t>(Ti);
            PreSuccCnt[b] = 1u;
          }
        }
        break;
      }
      case FEXCore::IR::IROps::OP_CONDJUMP: {
        const auto* CJ = IR.GetOp<FEXCore::IR::IROp_CondJump>(CN);
        if (!CJ->TrueBlock.IsInvalid()) {
          const int32_t Ti = FindPreBlkIdx(CJ->TrueBlock.ID().Value);
          if (Ti >= 0 && PreSuccCnt[b] < 2u) {
            PreSuccTbl[b][PreSuccCnt[b]++] = static_cast<uint8_t>(Ti);
          }
        }
        if (!CJ->FromNZCV && CJ->Cond == FEXCore::IR::CondClass::AL) break;
        if (!CJ->FalseBlock.IsInvalid()) {
          const int32_t Fi = FindPreBlkIdx(CJ->FalseBlock.ID().Value);
          if (Fi >= 0 && PreSuccCnt[b] < 2u) {
            PreSuccTbl[b][PreSuccCnt[b]++] = static_cast<uint8_t>(Fi);
          }
        }
        break;
      }
      default:
        break;
      }
    }
    FlushSeenSt();
    BlkMinStores[b] = MinSt;
  }
  uint8_t PColor[kCir4MaxBlocks];
  std::memset(PColor, 0, BlockCount);
  bool PHasCycle = false;
  auto PDfs = [&](auto& Self, size_t u) noexcept -> void {
    PColor[u] = 1u;
    const uint8_t NS = PreSuccCnt[u];
    for (uint8_t si = 0u; si < NS; ++si) {
      const size_t v = PreSuccTbl[u][si];
      if (PColor[v] == 1u) { PHasCycle = true; return; }
      if (PColor[v] == 0u) Self(Self, v);
      if (PHasCycle) return;
    }
    PColor[u] = 2u;
  };
  PDfs(PDfs, 0u);
  if (PHasCycle) return false;
  int32_t PMaxSt[kCir4MaxBlocks];
  for (size_t k = 0u; k < BlockCount; ++k) PMaxSt[k] = -1;
  auto PCheckSt = [&](auto& Self, size_t u, uint32_t Cur) noexcept -> bool {
    const uint32_t Next = Cur + BlkMinStores[u];
    if (Next > kCir3MaxStores) return false;
    if (static_cast<int32_t>(Next) <= PMaxSt[u]) return true;
    PMaxSt[u] = static_cast<int32_t>(Next);
    const uint8_t NS = PreSuccCnt[u];
    for (uint8_t si = 0u; si < NS; ++si) {
      if (!Self(Self, PreSuccTbl[u][si], Next)) return false;
    }
    return true;
  };
  return !PCheckSt(PCheckSt, 0u, 0u);
}

ColdIR2BExportResult ExportPreRAToCIR3(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input) {
  return ExportPreRAToCIR3Profiled(IR, Input, nullptr);
}

ColdIR2BExportResult ExportPreRAToCIR3Profiled(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    PreRAExportSplitNs* Prof) {
  const uint64_t TSetup0 = ProfNowNs(Prof);
  if (__builtin_expect(Prof != nullptr, 0)) {
    Prof->LastDeclSite = 0u;
    Prof->LastDeclRawStores = 0u;
    Prof->LastDeclBlks = 0u;
  }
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

  BlockEntry Blocks[kCir4MaxBlocks];
  size_t BlockCount = 0u;
  for (auto [BN, BH] : IR.GetBlocks()) {
    if (BlockCount >= kCir4MaxBlocks) {
      return Reject(Input.EntryRIP, "unsupported_block_count");
    }
    const auto* CB = BH ? BH->C<FEXCore::IR::IROp_CodeBlock>() : nullptr;
    Blocks[BlockCount++] = {BN, IR.GetID(BN).Value,
                            CB ? CB->GuestEntryOffset : 0u,
                            CB ? CB->GuestBlockBoundary : false};
  }
  if (BlockCount == 0u) {
    return Reject(Input.EntryRIP, "unsupported_block_count");
  }

  // Fast pre-scan: fuses CrossBlkUseBits, LastUseOpIdx (bitmask-cleared), and per-block FirstWrite
  // in ONE IR walk for CIR4 (eliminating LowerPreRAToCIR4Impl's duplicate pre-pass walk).
  uint32_t MaxScanSsaId = 0u;
  union PreScanStorage {
    SingleBlockPreScan Single;
    Cir4RegionPreScan Cir4;
    PreScanStorage() noexcept {}
  } PreBuf;
  SingleBlockPreScan& PreLive = PreBuf.Single;
  Cir4RegionPreScan& Cir4Pre = PreBuf.Cir4;
  const bool RecordSingleLive = (BlockCount == 1u);
  bool PreLiveInited = false;
  bool Cir4PreInited = false;
  auto EnsurePreLiveInit = [&]() noexcept {
    if (!PreLiveInited) {
      PreLiveInited = true;
      std::memset(PreLive.LastUseValid, 0, sizeof(PreLive.LastUseValid));
      std::memset(PreLive.FirstGprWriteOpIdx, 0xff, sizeof(PreLive.FirstGprWriteOpIdx));
      std::memset(PreLive.FirstVecWriteOpIdx, 0xff, sizeof(PreLive.FirstVecWriteOpIdx));
    }
  };
  uint64_t DefSeen[kMaxFastSSA / 64u];
  auto EnsureCir4PreInit = [&]() noexcept {
    if (!Cir4PreInited) {
      Cir4PreInited = true;
      Cir4Pre.Ready = false;
      std::memset(Cir4Pre.LastUseValid, 0, sizeof(Cir4Pre.LastUseValid));
      std::memset(Cir4Pre.CrossBlkUseBits, 0, sizeof(Cir4Pre.CrossBlkUseBits));
      std::memset(DefSeen, 0, sizeof(DefSeen));
      std::memset(Cir4Pre.FirstGprWriteOpIdx, 0xff, BlockCount * kGuestGPRCount * sizeof(uint16_t));
      std::memset(Cir4Pre.FirstVecWriteOpIdx, 0xff, BlockCount * kGuestXmmCount * sizeof(uint16_t));
    }
  };
  {
    uint8_t DefBlk[kMaxFastSSA];
    uint32_t TotalScanOps = 0u;
    uint32_t RawStoreOps = 0u;
    const uint32_t MaxTotalScanOps = RecordSingleLive ? kMaxPreScanOps : (kMaxPreScanOps * 4u);
    if (RecordSingleLive) {
      EnsurePreLiveInit();
    } else {
      EnsureCir4PreInit();
    }
    for (size_t b = 0u; b < BlockCount; ++b) {
      uint32_t ScanInsns = 0u;
      uint16_t ScanIdx = 0u;
      bool ScanSawTerm = false;
      uint16_t* const FG = RecordSingleLive ? PreLive.FirstGprWriteOpIdx : Cir4Pre.FirstGprWriteOpIdx[b];
      uint16_t* const FV = RecordSingleLive ? PreLive.FirstVecWriteOpIdx : Cir4Pre.FirstVecWriteOpIdx[b];
      uint64_t* const LUV = RecordSingleLive ? PreLive.LastUseValid : Cir4Pre.LastUseValid;
      uint16_t* const LUO = RecordSingleLive ? PreLive.LastUseOpIdx : Cir4Pre.LastUseOpIdx;
      for (auto [CN, IROp] : IR.GetCode(Blocks[b].Node)) {
        if (!IROp) return Reject(Input.EntryRIP, "null_ir_op");
        ++ScanIdx;
        if (++TotalScanOps > MaxTotalScanOps) {
          return Reject(Input.EntryRIP, "ir_op_count_overflow");
        }
        const auto Op = IROp->Op;
        const uint32_t OpU = static_cast<uint32_t>(Op);
        const uint8_t OF = (OpU < (kPreRAOpBitWords * 64u)) ? kPreRAOpFlags[OpU] : uint8_t{0u};
        if (__builtin_expect(ScanSawTerm && Op != FEXCore::IR::IROps::OP_ENDBLOCK && Op != FEXCore::IR::IROps::OP_DUMMY, 0)) {
          return Reject(Input.EntryRIP, "op_after_terminator", FEXCore::IR::GetName(Op));
        }
        if (__builtin_expect((OF & kPreRAOF_Supported) == 0u, 0)) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", FEXCore::IR::GetName(Op));
        }
        if (__builtin_expect(Op == FEXCore::IR::IROps::OP_JUMP && BlockCount == 1u, 0)) {
          return Reject(Input.EntryRIP, "unsupported_ir_op", "Jump");
        }
        const uint8_t P1C = kPreRAP1Class[OpU];
        const uint32_t StW = static_cast<uint32_t>(OF >> kPreRAOF_StoreShift);
        RawStoreOps += StW;
        if ((OF & kPreRAOF_GuestOpcode) != 0u) {
          if (__builtin_expect(++ScanInsns > kCir3MaxGuestInsns, 0)) {
            return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
          }
          continue;
        }
        if (__builtin_expect(Input.ReadOnlyMemory && StW != 0u, 0)) {
          return Reject(Input.EntryRIP, "memory_write_unavailable", FEXCore::IR::GetName(Op));
        }
        if (P1C != 1u && P1C != 5u) {
          const uint32_t Id = IR.GetID(CN).Value;
          if (__builtin_expect(Id >= kMaxFastSSA, 0)) {
            return Reject(Input.EntryRIP, "ssa_id_overflow");
          }
          if (Id > MaxScanSsaId) MaxScanSsaId = Id;
          if (!RecordSingleLive) {
            DefBlk[Id] = static_cast<uint8_t>(b);
            DefSeen[Id >> 6] |= (1ULL << (Id & 63u));
          }
        }
        if ((OF & kPreRAOF_SkipScan) != 0u) continue;
        if (P1C == 5u) {
          const FEXCore::IR::PhysicalRegister DPR(CN);
          if (DPR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed && DPR.Reg < kGuestXmmCount) {
            if (FV[DPR.Reg] == 0xffffu) FV[DPR.Reg] = ScanIdx;
          } else if (DPR.AsRegClass() == FEXCore::IR::RegClass::GPRFixed && DPR.Reg < kGuestGPRCount) {
            if (FG[DPR.Reg] == 0xffffu) FG[DPR.Reg] = ScanIdx;
          }
          const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreRegister>(CN);
          const auto& Arg = St->Value;
          if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
            const uint32_t ArgId = Arg.ID().Value;
            if (ArgId < kMaxFastSSA) {
              if (ArgId > MaxScanSsaId) MaxScanSsaId = ArgId;
              const uint32_t ArgWord = ArgId >> 6;
              const uint64_t Bit = 1ULL << (ArgId & 63u);
              if (RecordSingleLive) {
                LUO[ArgId] = ScanIdx;
                LUV[ArgWord] |= Bit;
              } else {
                uint64_t& LvWord = LUV[ArgWord];
                if ((LvWord & Bit) == 0ULL) {
                  LvWord |= Bit;
                  LUO[ArgId] = ScanIdx;
                } else if (LUO[ArgId] < ScanIdx) {
                  LUO[ArgId] = ScanIdx;
                }
                if ((DefSeen[ArgWord] & Bit) == 0ULL || DefBlk[ArgId] != static_cast<uint8_t>(b)) {
                  Cir4Pre.CrossBlkUseBits[ArgWord] |= Bit;
                }
              }
            }
          }
          continue;
        }
        const bool IsWrite = (OF & kPreRAOF_Write) != 0u;
        const uint8_t NumArgs = FEXCore::IR::GetArgs(Op);
        if (IsWrite || NumArgs > 0u) {
          if (IsWrite) {
            if (Op == FEXCore::IR::IROps::OP_STORECONTEXT) {
              const auto* Sc = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
              if (Sc->Class == FEXCore::IR::RegClass::FPR) {
                if (const auto Xi = GuestXmmFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
                  if (FV[*Xi] == 0xffffu) FV[*Xi] = ScanIdx;
                }
              } else if (Sc->Class == FEXCore::IR::RegClass::GPR) {
                if (const auto Gi = GuestGprFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
                  if (FG[*Gi] == 0xffffu) FG[*Gi] = ScanIdx;
                }
              }
            } else {
              if (FG[kGuestRspSlot] == 0xffffu) FG[kGuestRspSlot] = ScanIdx;
            }
          }
          if (RecordSingleLive) {
            for (uint8_t A = 0u; A < NumArgs; ++A) {
              const auto& Arg = IROp->Args[A];
              if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
                const uint32_t ArgId = Arg.ID().Value;
                if (ArgId < kMaxFastSSA) {
                  if (ArgId > MaxScanSsaId) MaxScanSsaId = ArgId;
                  LUO[ArgId] = ScanIdx;
                  LUV[ArgId >> 6] |= (1ULL << (ArgId & 63u));
                }
              }
            }
          } else {
            for (uint8_t A = 0u; A < NumArgs; ++A) {
              const auto& Arg = IROp->Args[A];
              if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
                const uint32_t ArgId = Arg.ID().Value;
                if (ArgId < kMaxFastSSA) {
                  if (ArgId > MaxScanSsaId) MaxScanSsaId = ArgId;
                  const uint32_t ArgWord = ArgId >> 6;
                  const uint64_t Bit = 1ULL << (ArgId & 63u);
                  uint64_t& LvWord = LUV[ArgWord];
                  if ((LvWord & Bit) == 0ULL) {
                    LvWord |= Bit;
                    LUO[ArgId] = ScanIdx;
                  } else if (LUO[ArgId] < ScanIdx) {
                    LUO[ArgId] = ScanIdx;
                  }
                  if ((DefSeen[ArgWord] & Bit) == 0ULL || DefBlk[ArgId] != static_cast<uint8_t>(b)) {
                    Cir4Pre.CrossBlkUseBits[ArgWord] |= Bit;
                  }
                }
              }
            }
          }
        }
        if ((OF & kPreRAOF_Term) != 0u) ScanSawTerm = true;
      }
      if (!ScanSawTerm) {
        return Reject(Input.EntryRIP, "missing_terminator");
      }
      if (RecordSingleLive) break;
    }
    if (__builtin_expect(Prof != nullptr, 0)) {
      Prof->LastDeclRawStores = RawStoreOps;
      Prof->LastDeclBlks = static_cast<uint32_t>(BlockCount);
    }
    if (__builtin_expect(!RecordSingleLive && RawStoreOps > kCir3MaxStores, 0)) {
      if (__builtin_expect(Prof != nullptr, 0)) ++Prof->P1PreScanMsChecks;
      if (PreScanCheckAcyclicMultiStore(IR, Input, Blocks, BlockCount)) {
        if (__builtin_expect(Prof != nullptr, 0)) {
          Prof->LastDeclSite = 1u;
          Prof->LastDeclRawStores = RawStoreOps;
          Prof->LastDeclBlks = static_cast<uint32_t>(BlockCount);
        }
        return Reject(Input.EntryRIP, "multiple_stores_unsupported");
      }
    }
    if (!RecordSingleLive && Cir4PreInited) {
      Cir4Pre.MaxScanId = MaxScanSsaId;
      Cir4Pre.Ready = true;
    }
  }

  if (RecordSingleLive) {
    EnsurePreLiveInit();
    if (Prof) { Prof->SetupResetNs += ProfNowNs(Prof) - TSetup0; ++Prof->SingleCalls; }
    return LowerPreRAToCIR3Impl<false>(IR, Input, Blocks, BlockCount, 0u, nullptr, nullptr, MaxScanSsaId, &PreLive, nullptr, Prof);
  }
  if (BlockCount == 3u) {
    if (Prof) Prof->SetupResetNs += ProfNowNs(Prof) - TSetup0;
    ColdIR2BExportResult Res = LowerPreRAToCIR3Impl<false>(IR, Input, Blocks, BlockCount, 0u, nullptr, nullptr, MaxScanSsaId, nullptr, nullptr, Prof);
    if (Res.Success) { if (Prof) ++Prof->SingleCalls; return Res; }
    if (Res.RejectReason == "condjump_non_nzcv" ||
        Res.RejectReason == "condjump_non_stub_target" ||
        Res.RejectReason == "condjump_bad_target" ||
        Res.RejectReason == "condjump_bad_cond" ||
        Res.RejectReason == "exit_in_multiblock" ||
        Res.RejectReason == "unsupported_ir_op") {
      if (Prof) ++Prof->Cir4Calls;
      return LowerPreRAToCIR4Impl(IR, Input, Blocks, BlockCount, Cir4Pre.Ready ? &Cir4Pre : nullptr, Prof);
    }
    return Res;
  }
  if (Prof) { Prof->SetupResetNs += ProfNowNs(Prof) - TSetup0; ++Prof->Cir4Calls; }
  return LowerPreRAToCIR4Impl(IR, Input, Blocks, BlockCount, Cir4Pre.Ready ? &Cir4Pre : nullptr, Prof);
}

template<bool AllowMultiBlock>
[[gnu::noinline]] static ColdIR2BExportResult LowerPreRAToCIR3Impl(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount,
    size_t BlockIdx,
    Cir4SharedState* Shared,
    Cir4BlockOut* OutBlk,
    uint32_t MaxScanSsaId,
    SingleBlockPreScan* PreLive,
    Cir4RegionPreScan* Cir4Pre,
    PreRAExportSplitNs* Prof) {
  const uint64_t TBlkSetup0 = ProfNowNs(Prof);
  auto FindBlock = [&](uint32_t ID) -> std::optional<FEXCore::IR::Ref> {
    for (size_t i = 0u; i < BlockCount; ++i) if (Blocks[i].ID == ID) return Blocks[i].Node;
    return std::nullopt;
  };
  auto FindBlockIdx = [&](uint32_t ID) -> std::optional<uint64_t> {
    for (size_t i = 0u; i < BlockCount; ++i) if (Blocks[i].ID == ID) return static_cast<uint64_t>(i);
    return std::nullopt;
  };

  // Dedicated dynamic SSA temp-slot allocator strictly disjoint from guest GPRs 0..15.
  // All tracking structures live on the stack (zero heap allocations on decline).
  struct EmptyShared {};
  [[maybe_unused]] std::conditional_t<AllowMultiBlock, EmptyShared, Cir4SharedState> LocalShared;
  Cir4SharedState& St = [&]() noexcept -> Cir4SharedState& {
    if constexpr (AllowMultiBlock) {
      return *Shared;
    } else {
      LocalShared.InitFor(MaxScanSsaId);
      return LocalShared;
    }
  }();
  using TlsBaseInfo = Cir4SharedState::TlsBaseInfo;
  using SignExtInfo = Cir4SharedState::SignExtInfo;
  auto& NodeTlsInfo = St.NodeTlsInfo;
  auto& SsaEpOffset = St.SsaEpOffset;
  SmallNodeMap<RspDeltaInfo, kFastMapCap> RspSub8Map;
  SmallNodeMap<RspDeltaInfo, kFastMapCap> RspAdd8Map;
  auto& NodeSignExt = St.NodeSignExt;
  auto& NodeBaseGpr = St.NodeBaseGpr;
  SignExtInfo GprSignExt[kGuestGPRCount];
  uint16_t GprSignExtMask = 0u;
  auto InvalGprSignExt = [&](uint8_t Reg) noexcept {
    if (__builtin_expect(GprSignExtMask == 0u, 1) || Reg >= kGuestGPRCount) return;
    GprSignExtMask &= static_cast<uint16_t>(~(1u << Reg));
    for (uint8_t r = 0u; r < kGuestGPRCount; ++r) {
      if ((GprSignExtMask & (1u << r)) != 0u && GprSignExt[r].SrcSlot == Reg) {
        GprSignExtMask &= static_cast<uint16_t>(~(1u << r));
      }
    }
  };

  auto& SsaSlotValid = St.SsaSlotValid;
  auto& SsaToSlot = St.SsaToSlot;
  auto& VecSlotValid = St.VecSlotValid;
  auto& VecToSlot = St.VecToSlot;
  auto& RspDerivedNodeBits = St.RspDerivedNodeBits;
  auto& RspDerivedSlotMask = St.RspDerivedSlotMask;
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

  // Stack-only liveness for dead GPR/Vec temp recycling inside LowerPreRAToCIR3Impl.
  // Single-block CIR3 hits reuse PreLive; CIR4 hits reuse fused Cir4Pre to skip per-block IR re-walks.
  uint16_t LocalLastUse[AllowMultiBlock ? 1u : kMaxFastSSA];
  uint16_t LocalFirstGpr[kGuestGPRCount];
  uint16_t LocalFirstVec[kGuestXmmCount];
  uint16_t* const LastUseArr = (AllowMultiBlock && Cir4Pre) ? Cir4Pre->LastUseOpIdx : LocalLastUse;
  if ((AllowMultiBlock && !Cir4Pre) || (!AllowMultiBlock && !PreLive)) {
    const uint32_t ClearSsaCount = (MaxScanSsaId < kMaxFastSSA) ? (MaxScanSsaId + 1u) : kMaxFastSSA;
    if constexpr (!AllowMultiBlock) {
      std::fill_n(LocalLastUse, ClearSsaCount, uint16_t{0u});
    } else {
      (void)ClearSsaCount;
    }
    for (uint32_t r = 0u; r < kGuestGPRCount; ++r) LocalFirstGpr[r] = 0xffffu;
    for (uint32_t v = 0u; v < kGuestXmmCount; ++v) LocalFirstVec[v] = 0xffffu;
    uint16_t ScanIdx = 0u;
    for (auto [CN, IROp] : IR.GetCode(Blocks[BlockIdx].Node)) {
      ++ScanIdx;
      if (!IROp) break;
      if (IROp->Op == FEXCore::IR::IROps::OP_STOREREGISTER) {
        const FEXCore::IR::PhysicalRegister DPR(CN);
        if (DPR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed && DPR.Reg < kGuestXmmCount) {
          if (LocalFirstVec[DPR.Reg] == 0xffffu) LocalFirstVec[DPR.Reg] = ScanIdx;
        } else if (DPR.AsRegClass() == FEXCore::IR::RegClass::GPRFixed && DPR.Reg < kGuestGPRCount) {
          if (LocalFirstGpr[DPR.Reg] == 0xffffu) LocalFirstGpr[DPR.Reg] = ScanIdx;
        }
      } else if (IROp->Op == FEXCore::IR::IROps::OP_STORECONTEXT) {
        const auto* Sc = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
        if (Sc->Class == FEXCore::IR::RegClass::FPR) {
          if (const auto Xi = GuestXmmFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
            if (LocalFirstVec[*Xi] == 0xffffu) LocalFirstVec[*Xi] = ScanIdx;
          }
        } else if (Sc->Class == FEXCore::IR::RegClass::GPR) {
          if (const auto Gi = GuestGprFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
            if (LocalFirstGpr[*Gi] == 0xffffu) LocalFirstGpr[*Gi] = ScanIdx;
          }
        }
      } else if (IROp->Op == FEXCore::IR::IROps::OP_PUSH || IROp->Op == FEXCore::IR::IROps::OP_POP ||
                 IROp->Op == FEXCore::IR::IROps::OP_PUSHTWO || IROp->Op == FEXCore::IR::IROps::OP_POPTWO ||
                 IROp->Op == FEXCore::IR::IROps::OP_RMWHANDLE) {
        if (LocalFirstGpr[kGuestRspSlot] == 0xffffu) LocalFirstGpr[kGuestRspSlot] = ScanIdx;
      }
      const uint8_t NumArgs = FEXCore::IR::GetArgs(IROp->Op);
      for (uint8_t A = 0u; A < NumArgs; ++A) {
        const auto& Arg = IROp->Args[A];
        if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
          const uint32_t ArgId = Arg.ID().Value;
          if constexpr (!AllowMultiBlock) {
            if (ArgId < kMaxFastSSA && LastUseArr[ArgId] < ScanIdx) LastUseArr[ArgId] = ScanIdx;
          } else {
            (void)ArgId;
          }
        }
      }
    }
    if (BlockCount > 1u && !(AllowMultiBlock && Shared && Shared->HasCrossBlkUseBits)) {
      for (size_t B = 0u; B < BlockCount; ++B) {
        if (B == BlockIdx) continue;
        for (auto [CN, IROp] : IR.GetCode(Blocks[B].Node)) {
          (void)CN;
          if (!IROp) break;
          const uint8_t NumArgs = FEXCore::IR::GetArgs(IROp->Op);
          for (uint8_t A = 0u; A < NumArgs; ++A) {
            const auto& Arg = IROp->Args[A];
            if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
              const uint32_t ArgId = Arg.ID().Value;
              if constexpr (!AllowMultiBlock) {
                if (ArgId < kMaxFastSSA) LastUseArr[ArgId] = 0xffffu;
              } else {
                (void)ArgId;
              }
            }
          }
        }
      }
    }
  }
  const uint16_t* EffFirstGprWrite = (AllowMultiBlock && Cir4Pre) ? Cir4Pre->FirstGprWriteOpIdx[BlockIdx]
                                   : (!AllowMultiBlock && PreLive) ? PreLive->FirstGprWriteOpIdx
                                   : LocalFirstGpr;
  const uint16_t* EffFirstVecWrite = (AllowMultiBlock && Cir4Pre) ? Cir4Pre->FirstVecWriteOpIdx[BlockIdx]
                                   : (!AllowMultiBlock && PreLive) ? PreLive->FirstVecWriteOpIdx
                                   : LocalFirstVec;
  auto GetLastUse = [&](uint32_t Id) noexcept -> uint16_t {
    if constexpr (!AllowMultiBlock) {
      if (PreLive) {
        return ((PreLive->LastUseValid[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL)
                   ? PreLive->LastUseOpIdx[Id]
                   : uint16_t{0u};
      }
      return LastUseArr[Id];
    } else {
      if (Shared && Shared->HasCrossBlkUseBits && Shared->CrossBlkUseBitsPtr && Id < kMaxFastSSA &&
          (Shared->CrossBlkUseBitsPtr[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL) {
        return 0xffffu;
      }
      return (Cir4Pre && Id < kMaxFastSSA &&
              (Cir4Pre->LastUseValid[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL)
                 ? Cir4Pre->LastUseOpIdx[Id]
                 : uint16_t{0u};
    }
  };
  auto ClearLastUse = [&](uint32_t Id) noexcept {
    if constexpr (!AllowMultiBlock) {
      if (PreLive) {
        PreLive->LastUseValid[Id >> 6] &= ~(1ULL << (Id & 63u));
        return;
      }
      LastUseArr[Id] = 0u;
    } else {
      if (Cir4Pre && Id < kMaxFastSSA) {
        Cir4Pre->LastUseValid[Id >> 6] &= ~(1ULL << (Id & 63u));
      }
    }
  };
  const uint64_t TPass10 = ProfNowNs(Prof);
  if (Prof) Prof->SetupResetNs += TPass10 - TBlkSetup0;

  auto& FreeGprTempMask = St.FreeGprTempMask;
  auto& GprSlotRefCount = St.GprSlotRefCount;
  auto& GprSlotPinned = St.GprSlotPinned;
  uint64_t CurOpScratchMask = 0ULL;
  uint32_t SweepCurOpIdx = 0u;
  FEXCore::IR::Ref SweepCurNode{};
  const FEXCore::IR::IROp_Header* SweepCurIROp = nullptr;
  const std::optional<uint8_t>* SweepLastFlagDstSlot = nullptr;
  const std::optional<PendingPushInfo>* SweepLastPush = nullptr;
  const std::optional<PendingPreSubPush>* SweepPendingPush = nullptr;
  const std::optional<PendingPopInfo>* SweepLastPop = nullptr;
  const std::optional<PendingPreAddPop>* SweepPendingPop = nullptr;
  const uint8_t* SweepTermKind = nullptr;
  const uint8_t* SweepCondKind = nullptr;
  auto SweepDeadTempSlots = [&]() noexcept -> bool {
    if (__builtin_expect(Prof != nullptr, 0)) ++Prof->P1SweepCalls;
    if (SweepCurOpIdx == 0u) return false;
    uint64_t LiveTempMask = CurOpScratchMask;
    if (SweepLastFlagDstSlot && *SweepLastFlagDstSlot) {
      LiveTempMask |= (1ULL << **SweepLastFlagDstSlot);
    }
    if (SweepLastPush && *SweepLastPush) {
      LiveTempMask |= (1ULL << (*SweepLastPush)->PushDstSlot);
      LiveTempMask |= (1ULL << (*SweepLastPush)->AddrSlot);
    }
    if (SweepPendingPush && *SweepPendingPush) {
      LiveTempMask |= (1ULL << (*SweepPendingPush)->OldRspSlot);
    }
    if (SweepLastPop && *SweepLastPop) {
      LiveTempMask |= (1ULL << (*SweepLastPop)->OutSlot);
      LiveTempMask |= (1ULL << (*SweepLastPop)->NewRspSlot);
    }
    if (SweepPendingPop && *SweepPendingPop) {
      LiveTempMask |= (1ULL << (*SweepPendingPop)->OldRspSlot);
      LiveTempMask |= (1ULL << (*SweepPendingPop)->OutSlot);
    }
    if (SweepTermKind && SweepCondKind &&
        *SweepTermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) &&
        IsTempSlot(*SweepCondKind)) {
      LiveTempMask |= (1ULL << *SweepCondKind);
    }
    if (SweepCurIROp) {
      const uint32_t DefId = IR.GetID(SweepCurNode).Value;
      if (DefId < kMaxFastSSA && HasSlot(DefId)) {
        LiveTempMask |= (1ULL << SsaToSlot[DefId]);
      }
      const uint8_t NArg = FEXCore::IR::GetArgs(SweepCurIROp->Op);
      for (uint8_t a = 0u; a < NArg && a < 8u; ++a) {
        const auto& Arg = SweepCurIROp->Args[a];
        if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
          const uint32_t AId = Arg.ID().Value;
          if (AId < kMaxFastSSA && HasSlot(AId)) {
            LiveTempMask |= (1ULL << SsaToSlot[AId]);
          }
        }
      }
    }
    const uint32_t MaxId = (MaxScanSsaId < kMaxFastSSA) ? (MaxScanSsaId + 1u) : kMaxFastSSA;
    const size_t NumWords = (static_cast<size_t>(MaxId) + 63u) >> 6;
    for (size_t w = 0u; w < NumWords; ++w) {
      uint64_t Bits = SsaSlotValid[w];
      while (Bits != 0ULL) {
        const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(Bits));
        Bits &= (Bits - 1ULL);
        const uint32_t Id = static_cast<uint32_t>((w << 6) + Bit);
        if (Id >= MaxId) break;
        const uint8_t Slot = SsaToSlot[Id];
        if (!IsTempSlot(Slot)) continue;
        const uint16_t LU = GetLastUse(Id);
        if (LU == 0xffffu || LU >= SweepCurOpIdx) {
          LiveTempMask |= (1ULL << Slot);
        }
      }
    }
    const uint64_t Reclaim = (~0x0000'0000'0000'ffffULL) & ~FreeGprTempMask & ~LiveTempMask;
    if (Reclaim == 0ULL) return false;
    for (size_t w = 0u; w < NumWords; ++w) {
      uint64_t Bits = SsaSlotValid[w];
      while (Bits != 0ULL) {
        const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(Bits));
        Bits &= (Bits - 1ULL);
        const uint32_t Id = static_cast<uint32_t>((w << 6) + Bit);
        if (Id >= MaxId) break;
        const uint8_t Slot = SsaToSlot[Id];
        if ((Reclaim & (1ULL << Slot)) != 0ULL) {
          SsaSlotValid[w] &= ~(1ULL << Bit);
        }
      }
    }
    uint64_t R = Reclaim;
    while (R != 0ULL) {
      const uint32_t Slot = static_cast<uint32_t>(std::countr_zero(R));
      R &= (R - 1ULL);
      GprSlotRefCount[Slot] = 0u;
      GprSlotPinned[Slot] = 0u;
    }
    RspDerivedSlotMask &= ~Reclaim;
    RspCopySlotMask &= ~Reclaim;
    FreeGprTempMask |= Reclaim;
    return true;
  };
  auto AllocRawTemp = [&]() noexcept -> std::optional<uint8_t> {
    if (FreeGprTempMask == 0ULL && !SweepDeadTempSlots()) return std::nullopt;
    const uint8_t Slot = static_cast<uint8_t>(std::countr_zero(FreeGprTempMask));
    if (Slot > kCir3MaxTempSlot) return std::nullopt;
    FreeGprTempMask &= ~(1ULL << Slot);
    GprSlotRefCount[Slot] = 0u;
    GprSlotPinned[Slot] = 0u;
    CurOpScratchMask |= (1ULL << Slot);
    return Slot;
  };
  auto AllocSsaTempId = [&](uint32_t Id) noexcept -> std::optional<uint8_t> {
    if (Id >= kMaxFastSSA) return std::nullopt;
    if (HasSlot(Id)) return SsaToSlot[Id];
    const auto Slot = AllocRawTemp();
    if (!Slot) return std::nullopt;
    CurOpScratchMask &= ~(1ULL << *Slot);
    SetSlot(Id, *Slot);
    GprSlotRefCount[*Slot] = 1u;
    GprSlotPinned[*Slot] = 0u;
    return Slot;
  };
  auto AllocSsaTemp = [&](FEXCore::IR::Ref Node) noexcept -> std::optional<uint8_t> {
    return AllocSsaTempId(IR.GetID(Node).Value);
  };
  auto NodeIdOf = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint32_t> {
    if (Value.IsInvalid() || Value.IsImmediate()) return std::nullopt;
    return IR.GetID(IR.GetNode(Value)).Value;
  };
  auto ResolveSsaSlot = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint8_t> {
    const auto Id = NodeIdOf(Value);
    if (!Id || !HasSlot(*Id)) return std::nullopt;
    const uint8_t Slot = SsaToSlot[*Id];
    return (Slot <= kCir3MaxTempSlot) ? std::optional<uint8_t>{Slot} : std::nullopt;
  };
  auto& FreeVecTempMask = St.FreeVecTempMask; // slots 16..23
  auto HasVecSlot = [&](uint32_t Id) noexcept -> bool {
    return Id < kMaxFastSSA && ((VecSlotValid[Id >> 6] & (1ULL << (Id & 63u))) != 0ULL);
  };
  auto AllocVecTemp = [&](FEXCore::IR::Ref Node) noexcept -> std::optional<uint8_t> {
    const uint32_t Id = IR.GetID(Node).Value;
    if (Id >= kMaxFastSSA) return std::nullopt;
    if (HasVecSlot(Id)) return VecToSlot[Id];
    if (FreeVecTempMask == 0u) return std::nullopt;
    const uint8_t Bit = static_cast<uint8_t>(std::countr_zero(static_cast<unsigned>(FreeVecTempMask)));
    if (Bit >= (kCir3VecSlots - kCir3VecTempBase)) return std::nullopt;
    FreeVecTempMask &= static_cast<uint8_t>(~(1u << Bit));
    const uint8_t Slot = static_cast<uint8_t>(kCir3VecTempBase + Bit);
    VecSlotValid[Id >> 6] |= (1ULL << (Id & 63u));
    VecToSlot[Id] = Slot;
    return Slot;
  };
  auto ResolveVecSlot = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint8_t> {
    const auto Id = NodeIdOf(Value);
    if (!Id || !HasVecSlot(*Id)) return std::nullopt;
    const uint8_t Slot = VecToSlot[*Id];
    return (Slot < kCir3VecSlots) ? std::optional<uint8_t>{Slot} : std::nullopt;
  };
  auto LookupEpOffset = [&](FEXCore::IR::OrderedNodeWrapper Value) noexcept -> std::optional<uint64_t> {
    if (const auto C = TryResolveConst(IR, Value, Input.EntryRIP)) {
      return C->IsEntrypointOffset ? std::optional<uint64_t>{C->Value} : std::nullopt;
    }
    const auto Id = NodeIdOf(Value);
    if (!Id) return std::nullopt;
    if (const uint64_t* V = SsaEpOffset.Find(*Id)) return *V;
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

  bool AnyStorePfOrAf = false;
  bool AnyCarryInvert = false;
  bool AnyCopyOrVecMov = false;
  bool AnyTempSrcCopyOrVecMov = false;
  bool AnyTempDst = false;
  RecordVec Records;
  auto Emit = [&](Cir3Op Op, uint8_t Width, uint8_t Dst, uint8_t Src, uint8_t Src2,
                  uint8_t FlagsMode, uint64_t Imm, uint16_t Reserved = 0u) noexcept -> const char* {
    const uint8_t OpIdx = static_cast<uint8_t>(Op);
    const uint8_t EF = (OpIdx < 83u) ? kCir3EmitFast[OpIdx] : uint8_t{0u};
    if (__builtin_expect(EF != 0u, 1)) {
      const uint8_t Cls = EF & 0x0fu;
      if (__builtin_expect(Cls <= 2u, 1)) {
        const bool WOk = (Cls == 1u)
                             ? (Width <= 8u && ((0x116u >> Width) & 1u) != 0u)
                             : (Width == 4u || Width == 8u);
        if (__builtin_expect(!WOk, 0)) return "invalid_width";
        if (__builtin_expect(((Dst | Src | Src2) & ~kCir3MaxTempSlot) != 0u, 0)) return "slot_oob";
      } else if (Cls == 3u) {
        if (__builtin_expect(Width != 4u, 0)) return "invalid_nzcv_width";
        if (__builtin_expect(((Dst | Src | Src2) & ~kCir3MaxTempSlot) != 0u, 0)) return "slot_oob";
      } else if (Cls == 4u) {
        if (__builtin_expect(Width != 1u, 0)) return "invalid_flag_byte_width";
        if (__builtin_expect(((Dst | Src | Src2) & ~kCir3MaxTempSlot) != 0u, 0)) return "slot_oob";
      } else if (Cls == 5u) {
        if (__builtin_expect(Width != 16u, 0)) return "invalid_vec_width";
        if (__builtin_expect(Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots, 0)) return "slot_oob";
      } else if (Cls == 6u) {
        if (__builtin_expect(Width != 1u && Width != 4u && Width != 8u, 0)) return "invalid_flag_byte_width";
        if (__builtin_expect(((Dst | Src | Src2) & ~kCir3MaxTempSlot) != 0u, 0)) return "slot_oob";
      } else if (Cls == 7u) {
        if (__builtin_expect(Width > 16u || ((0x10116u >> Width) & 1u) == 0u, 0)) return "invalid_vec_width";
        if (__builtin_expect(Dst >= kCir3VecSlots || Src > kCir3MaxTempSlot || Src2 != 0u, 0)) return "slot_oob";
      } else {
        if (__builtin_expect(Width > 16u || ((0x10116u >> Width) & 1u) == 0u, 0)) return "invalid_vec_width";
        if (__builtin_expect(Dst != 0u || Src > kCir3MaxTempSlot || Src2 >= kCir3VecSlots, 0)) return "slot_oob";
      }
      if (__builtin_expect(Records.size() >= kCir3PreCompactCap, 0)) return "record_count_overflow";
      if ((EF & 0xe0u) != 0u) {
        if ((EF & 0x80u) != 0u) {
          AnyCopyOrVecMov = true;
          if (Src >= kCir3TempSlotBase) AnyTempSrcCopyOrVecMov = true;
        }
        if ((EF & 0x40u) != 0u) AnyCarryInvert = true;
        if ((EF & 0x20u) != 0u) AnyStorePfOrAf = true;
      }
      if (Dst >= kCir3TempSlotBase) AnyTempDst = true;
      Records.push_back(Cir3Record{OpIdx, Width, Dst, Src, Src2, FlagsMode, Reserved, Imm});
      return nullptr;
    }
    if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
        Op == Cir3Op::Or || Op == Cir3Op::Xor ||
        Op == Cir3Op::Load || Op == Cir3Op::Store || Op == Cir3Op::LoadScaled ||
        Op == Cir3Op::StoreScaled || Op == Cir3Op::LoadTls || Op == Cir3Op::Bfe ||
        Op == Cir3Op::Bfi || Op == Cir3Op::SelectCc || Op == Cir3Op::Ctz ||
        Op == Cir3Op::Clz || Op == Cir3Op::RotateFlags || Op == Cir3Op::ShiftFlags ||
        Op == Cir3Op::CondSubNZCV || Op == Cir3Op::CondAddNZCV || Op == Cir3Op::AdcSbb) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_width";
    } else if (Op == Cir3Op::BitCount || Op == Cir3Op::Rev) {
      if (Width != 2u && Width != 4u && Width != 8u) return "invalid_width";
    } else if (Op == Cir3Op::LoadNzcv || Op == Cir3Op::StoreNzcv || Op == Cir3Op::CarryInvert || Op == Cir3Op::AxFlag) {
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
    } else if (Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
               Op == Cir3Op::VecBsl || Op == Cir3Op::VecElem) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u && Width != 16u) return "invalid_vec_width";
    } else if (Op == Cir3Op::Crc32) {
      if (FlagsMode == 0u) {
        if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_crc32_width";
      } else if (FlagsMode == 1u) {
        if (Width != 4u && Width != 8u) return "invalid_rbit_width";
      } else {
        return "invalid_crc32_mode";
      }
    } else if (Op == Cir3Op::AtomicRmw) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_atomic_width";
    } else if (Op == Cir3Op::Cas) {
      if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_cas_width";
      if (Reserved > kCir3MaxTempSlot) return "slot_oob";
    } else if (Op == Cir3Op::CasPair) {
      if (Width != 4u && Width != 8u) return "invalid_caspair_width";
      if (FlagsMode == 0u) {
        if (Dst != 0u || Reserved != 0u) return "slot_oob";
      } else if (FlagsMode == 1u) {
        if ((Reserved & 0xc0c0u) != 0u) return "slot_oob";
      } else {
        return "invalid_caspair_mode";
      }
    } else if (Op == Cir3Op::DivRem) {
      if ((FlagsMode & 0x80u) != 0u) {
        if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return "invalid_div_width";
        if (Reserved > kCir3MaxTempSlot) return "slot_oob";
      } else {
        if (Width != 4u && Width != 8u) return "invalid_div_width";
        if (Reserved != 0u) return "invalid_div_reserved";
      }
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
    } else if (Op == Cir3Op::VecAluExt && FlagsMode == 6u) {
      if (Dst >= kCir3VecSlots || Src > kCir3MaxTempSlot || Src2 != 0u) return "slot_oob";
    } else if (Op == Cir3Op::VecAluExt && FlagsMode == 69u) {
      if (Dst >= kCir3VecSlots || Src > kCir3MaxTempSlot || Src2 > kCir3MaxTempSlot) return "slot_oob";
    } else if (Op == Cir3Op::VecBsl) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots || Reserved >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI || Op == Cir3Op::VecAluExt ||
               Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr || Op == Cir3Op::VecElem ||
               Op == Cir3Op::VecZipLo || Op == Cir3Op::VecZipHi) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::ScalarFCmp) {
      if (Dst != 0u || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::ScalarFAluInsert) {
      if (FlagsMode > 5u) return "invalid_scalar_fp_mode";
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::ScalarFConvertCmp) {
      if (FlagsMode > 4u) return "invalid_scalar_fp_mode";
      if (FlagsMode == 0u) {
        if ((Reserved != 4u && Reserved != 8u) || Dst > kCir3MaxTempSlot || Src >= kCir3VecSlots || Src2 != 0u) return "slot_oob";
      } else if (FlagsMode == 1u) {
        if ((Reserved != 4u && Reserved != 8u) || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
      } else if (FlagsMode == 2u) {
        if ((Reserved != 4u && Reserved != 8u) || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 > kCir3MaxTempSlot) return "slot_oob";
      } else if (FlagsMode == 3u) {
        if (Reserved > 7u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
      } else {
        if (Reserved != 0u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
      }
    } else if (Op == Cir3Op::PackedFAluCmp) {
      if (FlagsMode > 13u) return "invalid_scalar_fp_mode";
      if (Reserved > 1u || Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 >= kCir3VecSlots) return "slot_oob";
    } else if (Op == Cir3Op::VecInsertElem) {
      if (Dst >= kCir3VecSlots || Src >= kCir3VecSlots || Src2 > kCir3MaxTempSlot) return "slot_oob";
    } else if (Dst > kCir3MaxTempSlot || Src > kCir3MaxTempSlot || Src2 > kCir3MaxTempSlot) {
      return "slot_oob";
    }
    if (Records.size() >= kCir3PreCompactCap) return "record_count_overflow";
    if (Op == Cir3Op::StorePf || Op == Cir3Op::StoreAf) AnyStorePfOrAf = true;
    else if (Op == Cir3Op::CarryInvert) AnyCarryInvert = true;
    else if (Op == Cir3Op::Copy || Op == Cir3Op::VecMov) {
      AnyCopyOrVecMov = true;
      if ((Op == Cir3Op::Copy && IsTempSlot(Src)) || (Op == Cir3Op::VecMov && Src >= kCir3VecTempBase)) {
        AnyTempSrcCopyOrVecMov = true;
      }
    }
    if (Dst >= kCir3TempSlotBase) AnyTempDst = true;
    Records.push_back(Cir3Record{static_cast<uint8_t>(Op), Width, Dst, Src, Src2, FlagsMode, Reserved, Imm});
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

  // H3 W512: Sound same-block dead-store coalescing strictly preserving fault,
  // rollback, load-after-store forwarding, and base-register invariance.
  auto TryCoalesceDeadStore = [&](Cir3Op Op, uint8_t W, uint8_t Base, uint64_t RawOff) noexcept -> bool {
    if (Op != Cir3Op::Store && Op != Cir3Op::VecStore) return false;
    const int64_t CurOff = static_cast<int64_t>(RawOff);
    if (CurOff < -1048576 || CurOff > 1048576) return false;
    const int64_t CurEnd = CurOff + static_cast<int64_t>(W);
    for (size_t j = Records.Count; j > 0u; --j) {
      const size_t Idx = j - 1u;
      Cir3Record& Prev = Records.Data[Idx];
      const Cir3Op POp = static_cast<Cir3Op>(Prev.Op);
      if (POp == Cir3Op::Copy && Prev.Width == 8u && Prev.Dst == 0u &&
          Prev.Src == 0u && Prev.FlagsMode == 0u && Prev.Imm == 0u) {
        continue;
      }
      if (POp == Cir3Op::StoreNzcv || POp == Cir3Op::StorePf ||
          POp == Cir3Op::StoreAf || POp == Cir3Op::StoreDf) {
        continue;
      }
      if (POp == Cir3Op::Store || POp == Cir3Op::VecStore) {
        if (Prev.Src != Base || (Prev.FlagsMode & ~kCir3FlagImmMode) != 0u) return false;
        const int64_t POff = (Prev.FlagsMode & kCir3FlagImmMode) ? static_cast<int64_t>(Prev.Imm) : 0;
        if (POff < -1048576 || POff > 1048576) return false;
        const int64_t PEnd = POff + static_cast<int64_t>(Prev.Width);
        if (POp == Op && POff == CurOff && Prev.Width == W) {
          if ((LastPush && Idx == LastPush->StoreRecIdx) ||
              (PendingPush && Idx == PendingPush->StoreRecIdx)) {
            return false;
          }
          const uint32_t DropParts = (W == 16u) ? 2u : 1u;
          if (TotalStores >= DropParts) {
            Prev = Cir3Record{static_cast<uint8_t>(Cir3Op::Copy), 8u, 0u, 0u, 0u, 0u, 0u, 0u};
            TotalStores -= DropParts;
            return true;
          }
          return false;
        }
        if (POff < CurEnd && CurOff < PEnd) return false;
        continue;
      }
      if (POp == Cir3Op::Load || POp == Cir3Op::LoadScaled || POp == Cir3Op::VecLoad ||
          POp == Cir3Op::StoreScaled || POp == Cir3Op::AtomicRmw || POp == Cir3Op::Cas ||
          POp == Cir3Op::CasPair || Prev.Op == 36u || POp == Cir3Op::CheckAlign) {
        return false;
      }
      const bool PureVecDst =
          (POp == Cir3Op::VecMov || POp == Cir3Op::VecXor || POp == Cir3Op::VecAnd ||
           POp == Cir3Op::VecOr || POp == Cir3Op::VecCmpEqB || POp == Cir3Op::VecAluExt ||
           POp == Cir3Op::VecBsl || POp == Cir3Op::VecFromGpr ||
           POp == Cir3Op::ScalarFAluInsert || POp == Cir3Op::PackedFAluCmp);
      if (!PureVecDst && Prev.Dst == Base) return false;
    }
    return false;
  };

  auto EmitBinaryAlu = [&](FEXCore::IR::Ref CN, const FEXCore::IR::IROp_Header* IROp, Cir3Op Op,
                           FEXCore::IR::OrderedNodeWrapper S1,
                           FEXCore::IR::OrderedNodeWrapper S2,
                           bool SetsFlag = false,
                           uint8_t ExtraFlags = 0u) noexcept -> const char* {
    const auto W = (Op == Cir3Op::Add || Op == Cir3Op::Sub ||
                    Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor)
                       ? MemSizeToWidth(IROp->Size)
                       : AluSizeToWidth(IROp->Size);
    if (!W) return "unsupported_alu_width";
    const uint32_t DefId = IR.GetID(CN).Value;
    const auto Dst = AllocSsaTempId(DefId);
    if (!Dst) return "temp_slot_overflow";
    const uint8_t BaseFlags = static_cast<uint8_t>((SetsFlag ? kCir3FlagWriteNZCV : uint8_t{0u}) | ExtraFlags);
    const bool Commutative = (Op == Cir3Op::Add || Op == Cir3Op::And || Op == Cir3Op::Or || Op == Cir3Op::Xor);
    const auto S1Id = NodeIdOf(S1);
    const auto S2Id = NodeIdOf(S2);
    const std::optional<uint8_t> Src1Opt = (S1Id && HasSlot(*S1Id) && SsaToSlot[*S1Id] <= kCir3MaxTempSlot)
                                               ? std::optional<uint8_t>{SsaToSlot[*S1Id]} : std::nullopt;
    const std::optional<uint8_t> Src2Opt = (S2Id && HasSlot(*S2Id) && SsaToSlot[*S2Id] <= kCir3MaxTempSlot)
                                               ? std::optional<uint8_t>{SsaToSlot[*S2Id]} : std::nullopt;
    std::optional<ResolvedConst> C1, C2;
    if (!Src1Opt) C1 = TryResolveConst(IR, S1, Input.EntryRIP);
    if (!Src2Opt) C2 = TryResolveConst(IR, S2, Input.EntryRIP);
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
      return Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, Folded & WidthMask(*W));
    }
    if (C2) {
      if (C1) {
        const auto Scratch = AllocRawTemp();
        if (!Scratch) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, *W, *Scratch, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) return E;
        Err = Emit(Op, *W, *Dst, *Scratch, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C2->Value & WidthMask(*W));
      } else {
        if (!Src1Opt) return "undef_ssa_operand";
        Err = Emit(Op, *W, *Dst, *Src1Opt, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C2->Value & WidthMask(*W));
      }
    } else if (C1) {
      if (!Src2Opt) return "undef_ssa_operand";
      if (Commutative) {
        Err = Emit(Op, *W, *Dst, *Src2Opt, 0u, static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), C1->Value & WidthMask(*W));
      } else {
        const auto Scratch = AllocRawTemp();
        if (!Scratch) return "temp_slot_overflow";
        if (const char* E = Emit(Cir3Op::Const, *W, *Scratch, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) return E;
        Err = Emit(Op, *W, *Dst, *Scratch, *Src2Opt, BaseFlags, 0u);
      }
    } else {
      if (!Src1Opt || !Src2Opt) return "undef_ssa_operand";
      Err = Emit(Op, *W, *Dst, *Src1Opt, *Src2Opt, BaseFlags, 0u);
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
    if (NodeTlsInfo.Count != 0u && *W == 8u && !SetsFlag && Op == Cir3Op::Add) {
      if (C2 && !C2->IsEntrypointOffset && S1Id) {
        if (const TlsBaseInfo* It = NodeTlsInfo.Find(*S1Id)) {
          (void)NodeTlsInfo.Set(DefId, TlsBaseInfo{It->SegSel, It->Disp + C2->Value});
        }
      } else if (C1 && !C1->IsEntrypointOffset && S2Id) {
        if (const TlsBaseInfo* It = NodeTlsInfo.Find(*S2Id)) {
          (void)NodeTlsInfo.Set(DefId, TlsBaseInfo{It->SegSel, It->Disp + C1->Value});
        }
      }
    }
    // Track RSP - 8 / RSP + 8 patterns for Pre-RA CallRel / Ret lowering.
    if (*W == 8u && !SetsFlag && C2 && !C2->IsEntrypointOffset && C2->Value == 8ULL && S1Id && IsRspNodeId(*S1Id)) {
      const auto Src1 = ResolveSsaSlot(S1);
      if (Src1) {
        if (Op == Cir3Op::Sub) {
          MarkRspDerived(CN, *Dst);
          (void)RspSub8Map.Set(IR.GetID(CN).Value, RspDeltaInfo{*Src1, *Dst, OpRecIdx});
          if (PendingPush && NodeIdOf(S1) == PendingPush->OldRspNodeId) {
            LastPush = PendingPushInfo{
                *Dst, *Src1, PendingPush->IsCallRetAddr, PendingPush->ValIsRsp,
                PendingPush->RetAddr, PendingPush->PreStoreConstRecIdx, std::nullopt,
                PendingPush->StoreRecIdx, OpRecIdx};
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
  uint8_t EdgeFlags = 0u;
  uint64_t FallthroughRIP = 0u;
  uint64_t TakenRIP = 0u;
  std::optional<uint64_t> PendingStoreRip;

  uint16_t GprWrittenBeforeMask = 0u;
  uint16_t VecWrittenBeforeMask = 0u;
  auto CanAliasGprRead = [&](uint32_t Id, uint8_t Reg, uint8_t W) noexcept -> bool {
    if (W != 8u || Reg >= kGuestGPRCount || (GprWrittenBeforeMask & (1u << Reg)) != 0u || Id >= kMaxFastSSA) {
      return false;
    }
    const uint16_t LU = GetLastUse(Id);
    return LU > 0u && LU < EffFirstGprWrite[Reg];
  };
  auto CanAliasVecRead = [&](uint32_t Id, uint8_t Xmm) noexcept -> bool {
    if (Xmm >= kGuestXmmCount || (VecWrittenBeforeMask & (1u << Xmm)) != 0u || Id >= kMaxFastSSA) {
      return false;
    }
    const uint16_t LU = GetLastUse(Id);
    return LU > 0u && LU < EffFirstVecWrite[Xmm];
  };
  auto IsFusableGprProducer = [](Cir3Op Op) noexcept -> bool {
    return IsFusableGprProducerCir3(Op);
  };
  auto IsFusableVecProducer = [](const Cir3Record& R) noexcept -> bool {
    return IsFusableVecProducerCir3(R);
  };
  uint16_t CurOpIdx = 0u;
  auto IsFaultingOrSideEffectOp = [](Cir3Op Op) noexcept -> bool {
    return IsFaultingOrSideEffectOpCir3(Op);
  };
  auto RecWritesGprSlot = [](const Cir3Record& R, uint8_t Slot) noexcept -> bool {
    return RecWritesGprSlotCir3(R, Slot);
  };
  auto RecReadsGprSlot = [](const Cir3Record& R, uint8_t Slot) noexcept -> bool {
    return RecReadsGprSlotCir3(R, Slot);
  };
  auto RecWritesVecSlot = [](const Cir3Record& R, uint8_t Slot) noexcept -> bool {
    return RecWritesVecSlotCir3(R, Slot);
  };
  auto RecReadsVecSlot = [](const Cir3Record& R, uint8_t Slot) noexcept -> bool {
    return RecReadsVecSlotCir3(R, Slot);
  };
  auto TryFuseVecStoreSlot = [&](uint8_t ArchDst, uint32_t SrcId, uint8_t SrcSlot) noexcept -> bool {
    if (SrcSlot == ArchDst) return true;
    if (SrcId >= kMaxFastSSA || SrcSlot < kCir3VecTempBase ||
        Records.Count == 0u || GetLastUse(SrcId) != CurOpIdx) {
      return false;
    }
    for (size_t Idx = Records.Count; Idx > 0u; --Idx) {
      Cir3Record& R = Records.Data[Idx - 1u];
      if (RecWritesVecSlot(R, SrcSlot)) {
        if (!IsFusableVecProducer(R)) return false;
        if (static_cast<Cir3Op>(R.Op) == Cir3Op::VecMov && R.Src == ArchDst) {
          if (Idx == Records.Count) { --Records.Count; } else { R.Dst = ArchDst; }
        } else if (static_cast<Cir3Op>(R.Op) == Cir3Op::VecXor && R.Src == SrcSlot && R.Src2 == SrcSlot) {
          R.Dst = ArchDst;
          R.Src = ArchDst;
          R.Src2 = ArchDst;
        } else {
          R.Dst = ArchDst;
        }
        return true;
      }
      if (IsFaultingOrSideEffectOp(static_cast<Cir3Op>(R.Op))) return false;
      if (RecReadsVecSlot(R, SrcSlot) || RecWritesVecSlot(R, ArchDst) || RecReadsVecSlot(R, ArchDst)) {
        return false;
      }
    }
    return false;
  };
  auto IsZeroExt32Producer = [](const Cir3Record& R) noexcept -> bool {
    return IsZeroExt32ProducerCir3(R);
  };
  auto TryFuseGprStoreSlot = [&](uint8_t ArchDst, uint8_t W, uint32_t SrcId, uint8_t SrcSlot) noexcept -> bool {
    if (SrcSlot == ArchDst && W == 8u) {
      if (ArchDst == kGuestRspSlot) InvalidateStackTracking();
      return true;
    }
    if (ArchDst == kGuestRspSlot || SrcId >= kMaxFastSSA || !IsTempSlot(SrcSlot) ||
        GprSlotRefCount[SrcSlot] != 1u || GprSlotPinned[SrcSlot] != 0u ||
        ((RspDerivedSlotMask & (1ULL << SrcSlot)) != 0ULL) ||
        ((RspCopySlotMask & (1ULL << SrcSlot)) != 0ULL) ||
        Records.Count == 0u || GetLastUse(SrcId) != CurOpIdx) {
      return false;
    }
    for (size_t Idx = Records.Count; Idx > 0u; --Idx) {
      Cir3Record& R = Records.Data[Idx - 1u];
      const Cir3Op ROp = static_cast<Cir3Op>(R.Op);
      if (RecWritesGprSlot(R, SrcSlot)) {
        const bool WidthOk = (R.Width == W) || (W == 8u && IsZeroExt32Producer(R));
        if (!WidthOk || !IsFusableGprProducer(ROp)) return false;
        if (ROp == Cir3Op::Copy && R.Src == ArchDst && W == 8u && R.Width == 8u) {
          if (Idx == Records.Count) { --Records.Count; } else { R.Dst = ArchDst; }
        } else {
          R.Dst = ArchDst;
          if (LastFlagDstSlot && *LastFlagDstSlot == SrcSlot) {
            LastFlagDstSlot = ArchDst;
          }
        }
        return true;
      }
      if (IsFaultingOrSideEffectOp(ROp)) return false;
      if (RecReadsGprSlot(R, SrcSlot) || RecWritesGprSlot(R, ArchDst) || RecReadsGprSlot(R, ArchDst)) {
        return false;
      }
    }
    return false;
  };
  auto ReclaimCurOpScratch = [&]() noexcept {
    uint64_t M = CurOpScratchMask;
    CurOpScratchMask = 0ULL;
    while (M != 0ULL) {
      const uint32_t Slot = static_cast<uint32_t>(std::countr_zero(M));
      M &= (M - 1ULL);
      const uint64_t Bit = 1ULL << Slot;
      if (!IsTempSlot(static_cast<uint8_t>(Slot)) ||
          GprSlotRefCount[Slot] != 0u || GprSlotPinned[Slot] != 0u ||
          ((RspDerivedSlotMask | RspCopySlotMask) & Bit) != 0ULL ||
          (LastFlagDstSlot && *LastFlagDstSlot == Slot) ||
          (LastPush && (LastPush->PushDstSlot == Slot || LastPush->AddrSlot == Slot)) ||
          (PendingPush && PendingPush->OldRspSlot == Slot) ||
          (LastPop && (LastPop->OutSlot == Slot || LastPop->NewRspSlot == Slot)) ||
          (PendingPop && (PendingPop->OldRspSlot == Slot || PendingPop->OutSlot == Slot)) ||
          (TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) && CondKind == Slot)) {
        continue;
      }
      FreeGprTempMask |= Bit;
    }
  };
  SweepLastFlagDstSlot = &LastFlagDstSlot;
  SweepLastPush = &LastPush;
  SweepPendingPush = &PendingPush;
  SweepLastPop = &LastPop;
  SweepPendingPop = &PendingPop;
  SweepTermKind = &TermKind;
  SweepCondKind = &CondKind;
  // Recycle dead SSA-owned GPR/Vec temp slots whose last use was CurOpIdx (or unused defs).
  auto TryRecycleId = [&](uint32_t Id) noexcept {
    if (Id >= kMaxFastSSA) return;
    if (HasVecSlot(Id)) {
      const uint8_t Slot = VecToSlot[Id];
      if (Slot >= kCir3VecTempBase && Slot < kCir3VecSlots) {
        VecSlotValid[Id >> 6] &= ~(1ULL << (Id & 63u));
        FreeVecTempMask |= static_cast<uint8_t>(1u << (Slot - kCir3VecTempBase));
      }
      ClearLastUse(Id);
      return;
    }
    if (HasSlot(Id)) {
      const uint8_t Slot = SsaToSlot[Id];
      const bool IsPinned = !IsTempSlot(Slot) || GprSlotPinned[Slot] != 0u ||
          GprSlotRefCount[Slot] != 1u ||
          ((RspDerivedSlotMask & (1ULL << Slot)) != 0ULL) ||
          ((RspCopySlotMask & (1ULL << Slot)) != 0ULL) ||
          (LastFlagDstSlot && *LastFlagDstSlot == Slot) ||
          (LastPush && (LastPush->PushDstSlot == Slot || LastPush->AddrSlot == Slot)) ||
          (PendingPush && PendingPush->OldRspSlot == Slot) ||
          (LastPop && (LastPop->OutSlot == Slot || LastPop->NewRspSlot == Slot)) ||
          (PendingPop && (PendingPop->OldRspSlot == Slot || PendingPop->OutSlot == Slot));
      if (!IsPinned) {
        SsaSlotValid[Id >> 6] &= ~(1ULL << (Id & 63u));
        GprSlotRefCount[Slot] = 0u;
        FreeGprTempMask |= (1ULL << Slot);
      }
      ClearLastUse(Id);
    }
  };
  const bool CanRecycle = (!AllowMultiBlock || (Shared && Shared->HasCrossBlkUseBits));
  for (auto [CN, IROp] : IR.GetCode(Blocks[BlockIdx].Node)) {
    if (__builtin_expect(CurOpScratchMask != 0ULL, 0)) ReclaimCurOpScratch();
    ++CurOpIdx;
    if (__builtin_expect(!IROp, 0)) return Reject(Input.EntryRIP, "null_ir_op");
    const auto Op = IROp->Op;
    const uint32_t OpU = static_cast<uint32_t>(Op);
    const uint8_t P1C = (OpU < (kPreRAOpBitWords * 64u)) ? kPreRAP1Class[OpU] : uint8_t{0u};
    if (__builtin_expect(P1C != 0u, 1)) {
      if (P1C == 1u) continue; // OP_DUMMY / OP_ENDBLOCK
      if (__builtin_expect(SawTerm, 0)) {
        return Reject(Input.EntryRIP, "op_after_terminator", FEXCore::IR::GetName(Op));
      }
      if (P1C == 2u) continue; // pure no-op / const / marker
      if (P1C == 3u) {         // OP_GUESTOPCODE
        if (__builtin_expect(++GuestInsns > kCir3MaxGuestInsns, 0)) {
          return Reject(Input.EntryRIP, "guest_insn_count_overflow", "GuestOpcode");
        }
        continue;
      }
      if (P1C == 4u) {         // OP_LOADREGISTER (16.9% of all Pass 1 ops)
        const auto* Load = IR.GetOp<FEXCore::IR::IROp_LoadRegister>(CN);
        const uint32_t Id = IR.GetID(CN).Value;
        if (__builtin_expect(Load->Class == FEXCore::IR::RegClass::GPR, 1)) {
          const auto W = AluSizeToWidth(IROp->Size);
          if (__builtin_expect(!W || Load->Reg >= kGuestGPRCount, 0)) {
            return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
          }
          const uint8_t Reg = static_cast<uint8_t>(Load->Reg);
          if (__builtin_expect((GprSignExtMask & (1u << Reg)) != 0u, 0)) {
            (void)NodeSignExt.Set(Id, GprSignExt[Reg]);
          }
          if (CanAliasGprRead(Id, Reg, *W)) {
            SetSlot(Id, Reg);
            if (Reg == kGuestRspSlot && *W == 8u) MarkRspDerived(CN, Reg);
            continue;
          }
          SweepCurOpIdx = CurOpIdx;
          SweepCurNode = CN;
          SweepCurIROp = IROp;
          const auto Dst = AllocSsaTempId(Id);
          if (__builtin_expect(!Dst, 0)) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadRegister");
          if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, Reg, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "LoadRegister");
          }
          (void)NodeBaseGpr.Set(Id, Reg);
          if (Reg == kGuestRspSlot && *W == 8u) MarkRspDerived(CN, *Dst);
          if (CanRecycle && Id < kMaxFastSSA && GetLastUse(Id) == 0u) TryRecycleId(Id);
          continue;
        }
        if (__builtin_expect(Load->Class != FEXCore::IR::RegClass::FPR ||
                             IROp->Size != FEXCore::IR::OpSize::i128Bit ||
                             Load->Reg >= kGuestXmmCount, 0)) {
          return Reject(Input.EntryRIP, "unsupported_loadreg", "LoadRegister");
        }
        const uint8_t Xmm = static_cast<uint8_t>(Load->Reg);
        if (CanAliasVecRead(Id, Xmm)) {
          VecSlotValid[Id >> 6] |= (1ULL << (Id & 63u));
          VecToSlot[Id] = Xmm;
          continue;
        }
        SweepCurOpIdx = CurOpIdx;
        SweepCurNode = CN;
        SweepCurIROp = IROp;
        const auto Dst = AllocVecTemp(CN);
        if (__builtin_expect(!Dst, 0)) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadRegister");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, Xmm, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadRegister");
        }
        if (CanRecycle && Id < kMaxFastSSA && GetLastUse(Id) == 0u) TryRecycleId(Id);
        continue;
      }
      // P1C == 5u: OP_STOREREGISTER (14.0% of all Pass 1 ops; never allocates/sweeps)
      const FEXCore::IR::PhysicalRegister DPR(CN);
      const auto* St = IR.GetOp<FEXCore::IR::IROp_StoreRegister>(CN);
      if (__builtin_expect(DPR.AsRegClass() == FEXCore::IR::RegClass::GPRFixed, 1)) {
        const auto W = AluSizeToWidth(IROp->Size);
        if (__builtin_expect(!W || DPR.Reg >= kGuestGPRCount, 0)) {
          return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
        }
        const uint8_t ArchDst = static_cast<uint8_t>(DPR.Reg);
        GprWrittenBeforeMask |= static_cast<uint16_t>(1u << ArchDst);
        if (__builtin_expect(GprSignExtMask != 0u, 0)) InvalGprSignExt(ArchDst);
        const auto StValId = NodeIdOf(St->Value);
        if (StValId && __builtin_expect(NodeSignExt.Count != 0u, 0)) {
          if (const SignExtInfo* Se = NodeSignExt.Find(*StValId); Se && Se->Width <= *W) {
            GprSignExt[ArchDst] = *Se;
            GprSignExtMask |= static_cast<uint16_t>(1u << ArchDst);
          }
        }
        const std::optional<uint8_t> Src = (StValId && HasSlot(*StValId) && SsaToSlot[*StValId] <= kCir3MaxTempSlot)
                                               ? std::optional<uint8_t>{SsaToSlot[*StValId]} : std::nullopt;
        if (__builtin_expect(!Src, 0)) {
          const auto C = TryResolveConst(IR, St->Value, Input.EntryRIP);
          if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreRegister");
          if (const char* E = Emit(Cir3Op::Const, *W, ArchDst, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
            return Reject(Input.EntryRIP, E, "StoreRegister");
          }
          if (ArchDst == kGuestRspSlot) InvalidateStackTracking();
          continue;
        }
        const bool FusedG = TryFuseGprStoreSlot(ArchDst, *W, *StValId, *Src);
        if (!FusedG) {
          if (const char* E = Emit(Cir3Op::Copy, *W, ArchDst, *Src, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "StoreRegister");
          }
        }
        if (FusedG || ArchDst != kGuestRspSlot) {
          if (CanRecycle && *StValId < kMaxFastSSA && GetLastUse(*StValId) == CurOpIdx) TryRecycleId(*StValId);
          continue;
        }
        if (__builtin_expect(ArchDst == kGuestRspSlot, 0)) {
          const bool MatchesPush = LastPush && *W == 8u && *Src == LastPush->PushDstSlot;
          const bool MatchesPop = LastPop && *W == 8u && *Src == LastPop->NewRspSlot;
          RspCopySlotMask = 0ULL;
          if (MatchesPush && LastPush->SubRecIdx + 1u == Records.size() - 1u) {
            Cir3Record& SubR = Records.Data[LastPush->SubRecIdx];
            if (static_cast<Cir3Op>(SubR.Op) == Cir3Op::Sub && SubR.Width == 8u &&
                SubR.Dst == *Src && (SubR.FlagsMode & kCir3FlagImmMode) != 0u && SubR.Imm == 8ULL) {
              SubR.Dst = kGuestRspSlot;
              --Records.Count;
              LastPush->PushDstSlot = kGuestRspSlot;
              LastPush->RspCopyRecIdx = std::nullopt;
              LastPop.reset();
              PendingPop.reset();
              if (CanRecycle && *StValId < kMaxFastSSA && GetLastUse(*StValId) == CurOpIdx) TryRecycleId(*StValId);
              continue;
            }
          }
          if (MatchesPop && LastPop->AddRecIdx + 1u == Records.size() - 1u) {
            Cir3Record& AddR = Records.Data[LastPop->AddRecIdx];
            if (static_cast<Cir3Op>(AddR.Op) == Cir3Op::Add && AddR.Width == 8u &&
                AddR.Dst == *Src && (AddR.FlagsMode & kCir3FlagImmMode) != 0u && AddR.Imm == 8ULL) {
              AddR.Dst = kGuestRspSlot;
              --Records.Count;
              LastPop->NewRspSlot = kGuestRspSlot;
              LastPush.reset();
              PendingPush.reset();
              if (CanRecycle && *StValId < kMaxFastSSA && GetLastUse(*StValId) == CurOpIdx) TryRecycleId(*StValId);
              continue;
            }
          }
          if (*W == 8u && *Src < 64u && (RspDerivedSlotMask & (1ULL << *Src)) != 0ULL) {
            RspCopySlotMask |= (1ULL << *Src);
            RspCopyBySlot[*Src] = static_cast<uint16_t>(Records.size() - 1u);
            if (MatchesPush) LastPush->RspCopyRecIdx = Records.size() - 1u;
          }
          if (!MatchesPush) { LastPush.reset(); PendingPush.reset(); }
          if (!MatchesPop) { LastPop.reset(); PendingPop.reset(); }
        }
        if (CanRecycle && *StValId < kMaxFastSSA && GetLastUse(*StValId) == CurOpIdx) TryRecycleId(*StValId);
        continue;
      }
      if (__builtin_expect(DPR.AsRegClass() != FEXCore::IR::RegClass::FPRFixed ||
                           IROp->Size != FEXCore::IR::OpSize::i128Bit ||
                           DPR.Reg >= kGuestXmmCount, 0)) {
        return Reject(Input.EntryRIP, "unsupported_storereg", "StoreRegister");
      }
      const uint8_t ArchDst = static_cast<uint8_t>(DPR.Reg);
      VecWrittenBeforeMask |= static_cast<uint16_t>(1u << ArchDst);
      const auto SrcId = NodeIdOf(St->Value);
      if (!SrcId || !HasVecSlot(*SrcId)) return Reject(Input.EntryRIP, "undef_vec_operand", "StoreRegister");
      const uint8_t Src = VecToSlot[*SrcId];
      if (!TryFuseVecStoreSlot(ArchDst, *SrcId, Src)) {
        if (const char* E = Emit(Cir3Op::VecMov, 16u, ArchDst, Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreRegister");
        }
      }
      if (CanRecycle && *SrcId < kMaxFastSSA && GetLastUse(*SrcId) == CurOpIdx) TryRecycleId(*SrcId);
      continue;
    }
    if (__builtin_expect(SawTerm, 0)) {
      return Reject(Input.EntryRIP, "op_after_terminator", FEXCore::IR::GetName(Op));
    }
    SweepCurOpIdx = CurOpIdx;
    SweepCurNode = CN;
    SweepCurIROp = IROp;

    switch (Op) {

    case FEXCore::IR::IROps::OP_LOADCONTEXT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadContext>(CN);
      auto ClassifyLoadCtxReject = [&]() -> const char* {
        const uint64_t Off = static_cast<uint64_t>(P->Offset);
        if (P->Class == FEXCore::IR::RegClass::FPR) return "fpr_non128_or_oob";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]))) return "df_raw";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_PF_RAW_LOC]))) return "pf_raw";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_AF_RAW_LOC]))) return "af_raw";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]))) return "nzcv";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr))) return "mxcsr_bad_w";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW))) return "fcw_bad_w";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW))) return "ftw_bad_w";
        if (Off == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.rip))) return "rip";
        if (GuestGprFromCtxOffset(Off)) return "gpr_bad_w";
        if (GuestXmmFromCtxOffset(Off)) return "xmm_bad_cls_w";
        if (P->Class != FEXCore::IR::RegClass::GPR) return "non_gpr_non_fpr";
        return "other_ctx_field";
      };
      if (P->Class == FEXCore::IR::RegClass::FPR && IROp->Size == FEXCore::IR::OpSize::i128Bit) {
        const auto XmmIdx = GuestXmmFromCtxOffset(static_cast<uint64_t>(P->Offset));
        if (!XmmIdx) return Reject(Input.EntryRIP, "unsupported_loadctx", ClassifyLoadCtxReject());
        const uint32_t Id = IR.GetID(CN).Value;
        if (CanAliasVecRead(Id, *XmmIdx)) {
          VecSlotValid[Id >> 6] |= (1ULL << (Id & 63u));
          VecToSlot[Id] = *XmmIdx;
          break;
        }
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadContext");
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, *XmmIdx, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadContext");
        }
        break;
      }
      const auto W = MemSizeToWidth(IROp->Size);
      const uint64_t Off = static_cast<uint64_t>(P->Offset);
      const auto GprIdx = (P->Class == FEXCore::IR::RegClass::GPR)
                              ? GuestGprFromCtxOffset(Off)
                              : std::optional<uint8_t>{};
      if (__builtin_expect(!W || !GprIdx, 0)) {
        if (P->Class == FEXCore::IR::RegClass::GPR && W) {
          constexpr uint64_t kFsOff = static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached));
          constexpr uint64_t kGsOff = static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.gs_cached));
          constexpr uint64_t kMxcsrOff = static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr));
          constexpr uint64_t kFcwOff = static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW));
          constexpr uint64_t kFtwOff = static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW));
          uint8_t Fm = 0xffu;
          bool NeedTls = false;
          uint16_t TlsIsGs = 0u;
          if (*W == 8u && (Off == kFsOff || Off == kGsOff)) {
            Fm = (Off == kGsOff) ? 2u : 1u;
            NeedTls = true;
            TlsIsGs = (Off == kGsOff) ? 1u : 0u;
          } else if ((*W == 4u || *W == 8u) && Off == kMxcsrOff) {
            Fm = 3u;
          } else if ((*W == 2u || *W == 4u || *W == 8u) && Off == kFcwOff) {
            Fm = 4u;
          } else if (Off == kFtwOff) {
            Fm = 5u;
          }
          if (Fm != 0xffu) {
            const uint32_t FldId = IR.GetID(CN).Value;
            const auto Dst = AllocSsaTempId(FldId);
            if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadContext");
            if (const char* E = Emit(Cir3Op::LoadCtxField, *W, *Dst, 0u, 0u, Fm, 0u); E) {
              return Reject(Input.EntryRIP, E, "LoadContext");
            }
            if (NeedTls) {
              (void)NodeTlsInfo.Set(FldId, TlsBaseInfo{TlsIsGs, 0u});
            }
            break;
          }
        }
        return Reject(Input.EntryRIP, "unsupported_loadctx", ClassifyLoadCtxReject());
      }
      const uint32_t Id = IR.GetID(CN).Value;
      if ((GprSignExtMask & (1u << *GprIdx)) != 0u) {
        (void)NodeSignExt.Set(Id, GprSignExt[*GprIdx]);
      }
      if ((*W == 4u || *W == 8u) && CanAliasGprRead(Id, *GprIdx, *W)) {
        SetSlot(Id, *GprIdx);
        if (*GprIdx == kGuestRspSlot && *W == 8u) MarkRspDerived(CN, *GprIdx);
        break;
      }
      const auto Dst = AllocSsaTempId(Id);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadContext");
      if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, *GprIdx, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "LoadContext");
      }
      (void)NodeBaseGpr.Set(Id, *GprIdx);
      if (*GprIdx == kGuestRspSlot && *W == 8u) {
        MarkRspDerived(CN, *Dst);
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
        VecWrittenBeforeMask |= static_cast<uint16_t>(1u << *XmmIdx);
        const auto SrcId = NodeIdOf(P->Value);
        if (!SrcId || !HasVecSlot(*SrcId)) return Reject(Input.EntryRIP, "undef_vec_operand", "StoreContext");
        const uint8_t Src = VecToSlot[*SrcId];
        if (!TryFuseVecStoreSlot(*XmmIdx, *SrcId, Src)) {
          if (const char* E = Emit(Cir3Op::VecMov, 16u, *XmmIdx, Src, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "StoreContext");
          }
        }
        break;
      }
      constexpr uint64_t kRipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      if (IROp->Size == FEXCore::IR::OpSize::i64Bit &&
          P->Class == FEXCore::IR::RegClass::GPR &&
          static_cast<uint64_t>(P->Offset) == kRipOffset) {
        const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (!C || !IsCanonicalRIP(C->Value)) {
          return Reject(Input.EntryRIP, "unsupported_store_rip", "StoreContext");
        }
        PendingStoreRip = C->Value;
        break;
      }
      const auto W = AluSizeToWidth(IROp->Size);
      const auto GprIdx = GuestGprFromCtxOffset(static_cast<uint64_t>(P->Offset));
      if (!W || P->Class != FEXCore::IR::RegClass::GPR || !GprIdx) {
        return Reject(Input.EntryRIP, "unsupported_ir_op", "StoreContext");
      }
      GprWrittenBeforeMask |= static_cast<uint16_t>(1u << *GprIdx);
      InvalGprSignExt(*GprIdx);
      const auto StValId = NodeIdOf(P->Value);
      if (StValId) {
        if (const SignExtInfo* Se = NodeSignExt.Find(*StValId); Se && Se->Width <= *W) {
          GprSignExt[*GprIdx] = *Se;
          GprSignExtMask |= static_cast<uint16_t>(1u << *GprIdx);
        }
      }
      const std::optional<uint8_t> Src = (StValId && HasSlot(*StValId) && SsaToSlot[*StValId] <= kCir3MaxTempSlot)
                                             ? std::optional<uint8_t>{SsaToSlot[*StValId]} : std::nullopt;
      if (!Src) {
        const auto C = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "undef_ssa_operand", "StoreContext");
        if (const char* E = Emit(Cir3Op::Const, *W, *GprIdx, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "StoreContext");
        }
        if (*GprIdx == kGuestRspSlot) InvalidateStackTracking();
      } else {
        if (TryFuseGprStoreSlot(*GprIdx, *W, *StValId, *Src)) {
          break;
        }
        if (const char* E = Emit(Cir3Op::Copy, *W, *GprIdx, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "StoreContext");
        }
        if (*GprIdx == kGuestRspSlot) {
          const bool MatchesPush = LastPush && *W == 8u && *Src == LastPush->PushDstSlot;
          const bool MatchesPop = LastPop && *W == 8u && *Src == LastPop->NewRspSlot;
          RspCopySlotMask = 0ULL;
          if (MatchesPush && LastPush->SubRecIdx + 1u == Records.size() - 1u) {
            Cir3Record& SubR = Records.Data[LastPush->SubRecIdx];
            if (static_cast<Cir3Op>(SubR.Op) == Cir3Op::Sub && SubR.Width == 8u &&
                SubR.Dst == *Src && (SubR.FlagsMode & kCir3FlagImmMode) != 0u && SubR.Imm == 8ULL) {
              SubR.Dst = kGuestRspSlot;
              --Records.Count;
              LastPush->PushDstSlot = kGuestRspSlot;
              LastPush->RspCopyRecIdx = std::nullopt;
              LastPop.reset();
              PendingPop.reset();
              break;
            }
          }
          if (MatchesPop && LastPop->AddRecIdx + 1u == Records.size() - 1u) {
            Cir3Record& AddR = Records.Data[LastPop->AddRecIdx];
            if (static_cast<Cir3Op>(AddR.Op) == Cir3Op::Add && AddR.Width == 8u &&
                AddR.Dst == *Src && (AddR.FlagsMode & kCir3FlagImmMode) != 0u && AddR.Imm == 8ULL) {
              AddR.Dst = kGuestRspSlot;
              --Records.Count;
              LastPop->NewRspSlot = kGuestRspSlot;
              LastPush.reset();
              PendingPush.reset();
              break;
            }
          }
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
      if (const auto C = TryResolveConst(IR, Cp->Source, Input.EntryRIP)) {
        if (const char* E = Emit(Cir3Op::Const, *W, *Dst, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Copy");
        }
        if (C->IsEntrypointOffset) (void)SsaEpOffset.Set(IR.GetID(CN).Value, C->Value);
      } else {
        const auto Src = ResolveSsaSlot(Cp->Source);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "Copy");
        if (const char* E = Emit(Cir3Op::Copy, *W, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "Copy");
        }
        if (const auto SrcId = NodeIdOf(Cp->Source)) {
          if (const uint64_t* It = SsaEpOffset.Find(*SrcId)) {
            (void)SsaEpOffset.Set(IR.GetID(CN).Value, *It);
          }
          if (const SignExtInfo* Se = NodeSignExt.Find(*SrcId); Se && *W == Se->Width) {
            (void)NodeSignExt.Set(IR.GetID(CN).Value, *Se);
          }
          if (const uint8_t* Bg = NodeBaseGpr.Find(*SrcId)) {
            (void)NodeBaseGpr.Set(IR.GetID(CN).Value, *Bg);
          } else if (*Src < kGuestGPRCount) {
            (void)NodeBaseGpr.Set(IR.GetID(CN).Value, *Src);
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
      if (((Sb->Width == 1u && Sb->lsb == static_cast<uint32_t>(*W) * 8u - 1u) ||
           (Sb->lsb == 0u && Sb->Width == *W * 8u)) &&
          (*W == 4u || *W == 8u)) {
        uint8_t OrigSrc = *Src;
        if (const auto SrcId = NodeIdOf(Sb->Src)) {
          if (const uint8_t* Bg = NodeBaseGpr.Find(*SrcId)) OrigSrc = *Bg;
        }
        (void)NodeSignExt.Set(IR.GetID(CN).Value, SignExtInfo{OrigSrc, *W});
      } else if (Sb->Width == 1u && Sb->lsb == 31u && *W == 8u) {
        uint8_t OrigSrc = *Src;
        if (const auto SrcId = NodeIdOf(Sb->Src)) {
          if (const uint8_t* Bg = NodeBaseGpr.Find(*SrcId)) OrigSrc = *Bg;
        }
        (void)NodeSignExt.Set(IR.GetID(CN).Value, SignExtInfo{OrigSrc, 4u});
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
        if (const auto SrcId = NodeIdOf(Bfe->Src)) {
          if (const SignExtInfo* Se = NodeSignExt.Find(*SrcId); Se && Se->Width == 4u) {
            (void)NodeSignExt.Set(IR.GetID(CN).Value, *Se);
          }
          if (const uint8_t* Bg = NodeBaseGpr.Find(*SrcId)) {
            (void)NodeBaseGpr.Set(IR.GetID(CN).Value, *Bg);
          } else if (*Src < kGuestGPRCount) {
            (void)NodeBaseGpr.Set(IR.GetID(CN).Value, *Src);
          }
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
        if (ShOp == Cir3Op::Sar && (C2->Value & ShiftMask) == ShiftMask) {
          uint8_t OrigSrc = *Src1;
          if (const auto S1Id = NodeIdOf(S1)) {
            if (const uint8_t* Bg = NodeBaseGpr.Find(*S1Id)) OrigSrc = *Bg;
          }
          (void)NodeSignExt.Set(IR.GetID(CN).Value, SignExtInfo{OrigSrc, *W});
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
          const auto AddrC = TryResolveConst(IR, LoadAddr, Input.EntryRIP);
          if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
          Base = AllocRawTemp();
          if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
          if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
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
      const auto LoadAddrId = NodeIdOf(LoadAddr);
      std::optional<uint8_t> Base = (LoadAddrId && HasSlot(*LoadAddrId) && SsaToSlot[*LoadAddrId] <= kCir3MaxTempSlot)
                                        ? std::optional<uint8_t>{SsaToSlot[*LoadAddrId]}
                                        : std::nullopt;
      if (!Base) {
        const auto AddrC = TryResolveConst(IR, LoadAddr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      const size_t LoadRecIdx = Records.size();
      std::optional<ResolvedConst> OffC;
      bool IsScaledDynamic = false;
      if (!LoadOffset.IsInvalid()) {
        OffC = TryResolveConst(IR, LoadOffset, Input.EntryRIP);
        if (OffC) {
          const uint64_t Disp = OffC->Value << ScaleLog2;
          bool EmittedTls = false;
          if (NodeTlsInfo.Count != 0u && LoadAddrId) {
            if (const TlsBaseInfo* It = NodeTlsInfo.Find(*LoadAddrId)) {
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
        if (NodeTlsInfo.Count != 0u && LoadAddrId) {
          if (const TlsBaseInfo* It = NodeTlsInfo.Find(*LoadAddrId)) {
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
      const bool ValIsRsp = IsRspDerivedNode(P->Value);
      if (!Val) {
        const auto CVal = TryResolveConst(IR, P->Value, Input.EntryRIP);
        if (!CVal) return Reject(Input.EntryRIP, "undef_ssa_operand", "Push");
        Val = AllocRawTemp();
        if (!Val) return Reject(Input.EntryRIP, "temp_slot_overflow", "Push");
        PreStoreConstIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Const, 8u, *Val, 0u, 0u, kCir3FlagImmMode, CVal->Value); E) {
          return Reject(Input.EntryRIP, E, "Push");
        }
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
          LastPush = PendingPushInfo{*Dst, *Addr, true, false, *ValEp, PreStoreConstIdx, std::nullopt, StoreIdx, SubIdx};
        } else {
          LastPush.reset();
        }
      } else {
        LastPush.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ALLOCATEGPR:
    case FEXCore::IR::IROps::OP_ALLOCATEGPRAFTER: {
      if (!AllocSsaTemp(CN)) return Reject(Input.EntryRIP, "temp_slot_overflow", "AllocateGPR");
      break;
    }

    case FEXCore::IR::IROps::OP_RMWHANDLE: {
      const auto* H = IR.GetOp<FEXCore::IR::IROp_RMWHandle>(CN);
      if (H->Value.IsInvalid()) {
        if (!AllocSsaTemp(CN)) return Reject(Input.EntryRIP, "temp_slot_overflow", "RMWHandle");
        break;
      }
      if (const auto C = TryResolveConst(IR, H->Value, Input.EntryRIP)) {
        const auto Dst = AllocSsaTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "RMWHandle");
        if (const char* E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, C->Value); E) {
          return Reject(Input.EntryRIP, E, "RMWHandle");
        }
        if (C->IsEntrypointOffset) (void)SsaEpOffset.Set(IR.GetID(CN).Value, C->Value);
      } else {
        const auto Src = ResolveSsaSlot(H->Value);
        if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "RMWHandle");
        const auto SrcId = NodeIdOf(H->Value);
        if (IsTempSlot(*Src) && SrcId && *SrcId < kMaxFastSSA &&
            GetLastUse(*SrcId) == CurOpIdx && GprSlotRefCount[*Src] == 1u &&
            GprSlotPinned[*Src] == 0u) {
          SetSlot(IR.GetID(CN).Value, *Src);
          GprSlotPinned[*Src] = 1u;
          if (const uint64_t* It = SsaEpOffset.Find(*SrcId)) {
            (void)SsaEpOffset.Set(IR.GetID(CN).Value, *It);
          }
          if (IsRspNodeId(*SrcId)) MarkRspDerived(CN, *Src);
          break;
        }
        const auto Dst = AllocSsaTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "RMWHandle");
        if (const char* E = Emit(Cir3Op::Copy, 8u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "RMWHandle");
        }
        if (SrcId) {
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
      const uint32_t PopNodeId = IR.GetID(CN).Value;
      const bool PopValIsShared = (*ValDst == *Addr) ||
          (PopNodeId < kMaxFastSSA && GetLastUse(PopNodeId) != 0u);
      if (PopValIsShared) GprSlotPinned[*ValDst] = 1u;
      GprSlotPinned[*Addr] = 1u;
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

    case FEXCore::IR::IROps::OP_ADD:
      if (const char* E = EmitBinaryAlu(CN, IROp, Cir3Op::Add,
                                 IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src1,
                                 IR.GetOp<FEXCore::IR::IROp_Add>(CN)->Src2); E) {
        return Reject(Input.EntryRIP, E, "Add");
      }
      break;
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

    case FEXCore::IR::IROps::OP_WASMEXTENDALU: {
      // Exact mirror of Source/Interface/Core/JIT/ALUOps.cpp:694-744.
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmExtendALU>(CN);
      if (P->ExtKind > 5u || P->AluOp > 4u || P->ShiftAmt > 63u) {
        return Reject(Input.EntryRIP, "unsupported_wasm_extend_alu", "WasmExtendALU");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmExtendALU");
      std::optional<uint8_t> S1 = ResolveSsaSlot(P->Src1);
      if (!S1) {
        const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "undef_ssa_operand", "WasmExtendALU");
        S1 = AllocRawTemp();
        if (!S1) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmExtendALU");
        if (const char* E = Emit(Cir3Op::Const, 8u, *S1, 0u, 0u, kCir3FlagImmMode, C1->Value); E) {
          return Reject(Input.EntryRIP, E, "WasmExtendALU");
        }
      }
      std::optional<uint8_t> S2 = ResolveSsaSlot(P->Src2);
      if (!S2) {
        const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "undef_ssa_operand", "WasmExtendALU");
        S2 = AllocRawTemp();
        if (!S2) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmExtendALU");
        if (const char* E = Emit(Cir3Op::Const, 8u, *S2, 0u, 0u, kCir3FlagImmMode, C2->Value); E) {
          return Reject(Input.EntryRIP, E, "WasmExtendALU");
        }
      }
      const auto ExtT = AllocRawTemp();
      if (!ExtT) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmExtendALU");
      const char* ExtErr = nullptr;
      switch (P->ExtKind) {
      case 0u: ExtErr = Emit(Cir3Op::And, 8u, *ExtT, *S2, 0u, kCir3FlagImmMode, 0xffULL); break;
      case 1u: ExtErr = Emit(Cir3Op::And, 8u, *ExtT, *S2, 0u, kCir3FlagImmMode, 0xffffULL); break;
      case 2u: ExtErr = Emit(Cir3Op::And, 8u, *ExtT, *S2, 0u, kCir3FlagImmMode, 0xffffffffULL); break;
      case 3u: ExtErr = Emit(Cir3Op::Bfe, 8u, *ExtT, *S2, 0u, static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), 8ULL); break;
      case 4u: ExtErr = Emit(Cir3Op::Bfe, 8u, *ExtT, *S2, 0u, static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), 16ULL); break;
      case 5u: ExtErr = Emit(Cir3Op::Bfe, 8u, *ExtT, *S2, 0u, static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend), 32ULL); break;
      default: ExtErr = "unsupported_wasm_extend_alu"; break;
      }
      if (ExtErr) return Reject(Input.EntryRIP, ExtErr, "WasmExtendALU");
      if (P->ShiftAmt != 0u) {
        if (const char* E = Emit(Cir3Op::Shl, 8u, *ExtT, *ExtT, 0u, kCir3FlagImmMode, static_cast<uint64_t>(P->ShiftAmt)); E) {
          return Reject(Input.EntryRIP, E, "WasmExtendALU");
        }
      }
      Cir3Op AOp = Cir3Op::Add;
      switch (P->AluOp) {
      case 0u: AOp = Cir3Op::Add; break;
      case 1u: AOp = Cir3Op::Sub; break;
      case 2u: AOp = Cir3Op::And; break;
      case 3u: AOp = Cir3Op::Or;  break;
      case 4u: AOp = Cir3Op::Xor; break;
      default: return Reject(Input.EntryRIP, "unsupported_wasm_extend_alu", "WasmExtendALU");
      }
      if (const char* E = Emit(AOp, 8u, *Dst, *S1, *ExtT, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "WasmExtendALU");
      }
      break;
    }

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
          const auto AddrC = TryResolveConst(IR, SAddr, Input.EntryRIP);
          if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
          Base = AllocRawTemp();
          if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
          if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        if (!SOffset.IsInvalid()) {
          if (const auto OffC = TryResolveConst(IR, SOffset, Input.EntryRIP)) {
            const uint64_t Disp = OffC->Value << ScaleLog2;
            (void)TryCoalesceDeadStore(Cir3Op::VecStore, *VW, *Base, Disp);
            if (TotalStores + NParts > kCir3MaxStores) {
              { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 2u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName); }
            }
            if (const char* E = Emit(Cir3Op::VecStore, *VW, 0u, *Base, *XmmSrc, kCir3FlagImmMode, Disp); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          } else {
            if (TotalStores + NParts > kCir3MaxStores) {
              { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 2u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName); }
            }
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
          (void)TryCoalesceDeadStore(Cir3Op::VecStore, *VW, *Base, 0u);
          if (TotalStores + NParts > kCir3MaxStores) {
            { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 2u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName); }
          }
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
        const auto AddrC = TryResolveConst(IR, SAddr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      std::optional<size_t> PreStoreConstIdx;
      std::optional<uint8_t> Val = ResolveSsaSlot(SValue);
      std::optional<uint64_t> ValEp = LookupEpOffset(SValue);
      const bool ValIsRsp = IsRspDerivedNode(SValue);
      if (!Val) {
        const auto CVal = TryResolveConst(IR, SValue, Input.EntryRIP);
        if (!CVal) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        Val = AllocRawTemp();
        if (!Val) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        PreStoreConstIdx = Records.size();
        if (const char* E = Emit(Cir3Op::Const, CW, *Val, 0u, 0u, kCir3FlagImmMode, CVal->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        if (CVal->IsEntrypointOffset) ValEp = CVal->Value;
      }
      std::optional<ResolvedConst> OffC;
      bool IsScaledDynamic = false;
      const size_t StoreIdx = Records.size();
      if (!SOffset.IsInvalid()) {
        OffC = TryResolveConst(IR, SOffset, Input.EntryRIP);
        if (OffC) {
          const uint64_t Disp = OffC->Value << ScaleLog2;
          (void)TryCoalesceDeadStore(Cir3Op::Store, *W, *Base, Disp);
          if (TotalStores >= kCir3MaxStores) {
            return Reject(Input.EntryRIP, "store_count_overflow", OpName);
          }
          if (const char* E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val, kCir3FlagImmMode, Disp); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        } else {
          if (TotalStores >= kCir3MaxStores) {
            return Reject(Input.EntryRIP, "store_count_overflow", OpName);
          }
          const auto Idx = ResolveSsaSlot(SOffset);
          if (!Idx) return Reject(Input.EntryRIP, "dynamic_mem_offset_unsupported", OpName);
          if (const char* E = Emit(Cir3Op::StoreScaled, *W, *Val, *Base, *Idx, 0u, 0u, ScaleLog2); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          IsScaledDynamic = true;
        }
      } else {
        (void)TryCoalesceDeadStore(Cir3Op::Store, *W, *Base, 0u);
        if (TotalStores >= kCir3MaxStores) {
          return Reject(Input.EntryRIP, "store_count_overflow", OpName);
        }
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
              *ValEp, PreStoreConstIdx, PriorRspCopy, StoreIdx, It->RecIdx};
          PendingPush.reset();
        } else {
          LastPush.reset();
          PendingPush.reset();
        }
      } else if (*W == 8u && ValEp.has_value() && !ValIsRsp && AddrId && Neg8Off && IsRspDerivedNode(SAddr)) {
        PendingPush = PendingPreSubPush{*AddrId, *Base, true, false, *ValEp, PreStoreConstIdx, StoreIdx};
        LastPush.reset();
      } else {
        LastPush.reset();
        PendingPush.reset();
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ADDWITHFLAGS:
    case FEXCore::IR::IROps::OP_SUBWITHFLAGS: {
      const bool IsSub = (IROp->Op == FEXCore::IR::IROps::OP_SUBWITHFLAGS);
      const char* OpName = IsSub ? "SubWithFlags" : "AddWithFlags";
      const auto S1 = IsSub ? IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src1
                            : IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src1;
      const auto S2 = IsSub ? IR.GetOp<FEXCore::IR::IROp_SubWithFlags>(CN)->Src2
                            : IR.GetOp<FEXCore::IR::IROp_AddWithFlags>(CN)->Src2;
      const auto NW = MemSizeToWidth(IROp->Size);
      if (NW && *NW < 4u) {
        const uint8_t Shift = static_cast<uint8_t>(32u - (*NW) * 8u);
        const uint64_t NMask = WidthMask(*NW);
        const auto Dst = AllocSsaTemp(CN);
        const auto ShA = AllocRawTemp();
        const auto ShB = AllocRawTemp();
        if (!Dst || !ShA || !ShB) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        std::optional<uint8_t> Src1 = ResolveSsaSlot(S1);
        const auto C1 = Src1 ? std::nullopt : TryResolveConst(IR, S1, Input.EntryRIP);
        if (!Src1 && !C1) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        if (!Src1) {
          Src1 = AllocRawTemp();
          if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
          if (const char* E = Emit(Cir3Op::Const, 4u, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & NMask); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        const auto C2 = TryResolveConst(IR, S2, Input.EntryRIP);
        const auto Src2 = C2 ? std::optional<uint8_t>{} : ResolveSsaSlot(S2);
        if (!C2 && !Src2) return Reject(Input.EntryRIP, "undef_ssa_operand", OpName);
        const Cir3Op AluOp = IsSub ? Cir3Op::Sub : Cir3Op::Add;
        if (C2) {
          if (const char* E = Emit(AluOp, 4u, *Dst, *Src1, 0u, kCir3FlagImmMode, C2->Value & NMask); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        } else {
          if (const char* E = Emit(AluOp, 4u, *Dst, *Src1, *Src2, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        if (const char* E = Emit(Cir3Op::And, 4u, *Dst, *Dst, 0u, kCir3FlagImmMode, NMask); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        if (const char* E = Emit(Cir3Op::Shl, 4u, *ShA, *Src1, 0u, kCir3FlagImmMode, Shift); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        if (C2) {
          if (const char* E = Emit(AluOp, 4u, 0u, *ShA, 0u,
                                   static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode),
                                   (C2->Value & NMask) << Shift); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        } else {
          if (const char* E = Emit(Cir3Op::Shl, 4u, *ShB, *Src2, 0u, kCir3FlagImmMode, Shift); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
          if (const char* E = Emit(AluOp, 4u, 0u, *ShA, *ShB, BaseFlags, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        if (!IsSub) {
          if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, OpName);
          }
        }
        // Leave LastFlagRecIdx/LastFlagDstSlot cleared so OP_STOREPF stores unshifted Dst & 0xff.
        LastFlagRecIdx.reset();
        LastFlagDstSlot.reset();
        break;
      }
      if (const char* E = EmitBinaryAlu(CN, IROp, IsSub ? Cir3Op::Sub : Cir3Op::Add, S1, S2, true); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }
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
        const uint8_t Shift = static_cast<uint8_t>(32u - (*W) * 8u);
        const uint64_t NMask = WidthMask(*W);
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        std::optional<uint8_t> S1Slot = ResolveSsaSlot(S1);
        const auto C1 = S1Slot ? std::nullopt : TryResolveConst(IR, S1, Input.EntryRIP);
        if (!S1Slot && !C1) return Reject(Input.EntryRIP, "unsupported_flag_cmp_src1", OpName);
        const auto TmpA = AllocRawTemp();
        if (!TmpA) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (IsAdd || IsSub) {
          const Cir3Op AluOp = IsSub ? Cir3Op::Sub : Cir3Op::Add;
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
            if (const char* E = Emit(AluOp, 4u, 0u, *TmpA, 0u,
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
            if (const char* E = Emit(AluOp, 4u, 0u, *TmpA, *TmpB, BaseFlags, 0u); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
          }
          if (IsAdd) {
            if (const char* E = Emit(Cir3Op::CarryInvert, 4u, 0u, 0u, 0u, 0u, 0u); E) {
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

    case FEXCore::IR::IROps::OP_LOADNAMEDVECTORCONSTANT: {
      const auto* L = IR.GetOp<FEXCore::IR::IROp_LoadNamedVectorConstant>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit &&
          IROp->Size != FEXCore::IR::OpSize::i64Bit &&
          IROp->Size != FEXCore::IR::OpSize::i32Bit) {
        return Reject(Input.EntryRIP, "unsupported_named_vec_const", "LoadNamedVectorConstant");
      }
      if (L->Constant == FEXCore::IR::NamedVectorConstant::NAMED_VECTOR_ZERO) {
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadNamedVectorConstant");
        if (const char* E = Emit(Cir3Op::VecXor, 16u, *Dst, *Dst, *Dst, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadNamedVectorConstant");
        }
        break;
      }
      const uint32_t Idx = static_cast<uint32_t>(L->Constant);
      if (Input.NamedVectorConstants == nullptr ||
          Idx >= static_cast<uint32_t>(FEXCore::IR::NamedVectorConstant::NAMED_VECTOR_CONST_POOL_MAX)) {
        return Reject(Input.EntryRIP, "unsupported_named_vec_const", "LoadNamedVectorConstant");
      }
      const auto* Table = static_cast<const uint8_t*>(Input.NamedVectorConstants);
      uint64_t Lo = 0u, Hi = 0u;
      std::memcpy(&Lo, Table + static_cast<size_t>(Idx) * 16u, 8u);
      std::memcpy(&Hi, Table + static_cast<size_t>(Idx) * 16u + 8u, 8u);
      if (IROp->Size == FEXCore::IR::OpSize::i32Bit) { Lo &= 0xffff'ffffULL; Hi = 0ULL; }
      else if (IROp->Size == FEXCore::IR::OpSize::i64Bit) { Hi = 0ULL; }
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadNamedVectorConstant");
      if (const char* E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 90u, Lo); E) {
        return Reject(Input.EntryRIP, E, "LoadNamedVectorConstant");
      }
      if (Hi != 0ULL) {
        if (const char* E = Emit(Cir3Op::VecAluExt, 8u, *Dst, 0u, 0u, 91u, Hi); E) {
          return Reject(Input.EntryRIP, E, "LoadNamedVectorConstant");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VMOV: {
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VMov>(CN);
      const auto Src = ResolveVecSlot(V->Source);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VMov");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VMov");
      if (IROp->Size == FEXCore::IR::OpSize::i128Bit) {
        if (const char* E = Emit(Cir3Op::VecMov, 16u, *Dst, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VMov");
        }
      } else if (IROp->Size == FEXCore::IR::OpSize::i64Bit || IROp->Size == FEXCore::IR::OpSize::i32Bit) {
        const uint8_t EW = (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? 8u : 4u;
        const auto Tmp = AllocRawTemp();
        if (!Tmp) return Reject(Input.EntryRIP, "temp_slot_overflow", "VMov");
        if (const char* E = Emit(Cir3Op::VecToGpr, EW, *Tmp, *Src, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VMov");
        }
        if (const char* E = Emit(Cir3Op::VecFromGpr, EW, *Dst, *Tmp, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VMov");
        }
      } else {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VMov");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_FCMP: {
      const auto* F = IR.GetOp<FEXCore::IR::IROp_FCmp>(CN);
      const uint8_t EW = (F->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                       : (F->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (EW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "FCmp");
      const auto S1 = ResolveVecSlot(F->Scalar1);
      const auto S2 = ResolveVecSlot(F->Scalar2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", "FCmp");
      if (const char* E = Emit(Cir3Op::ScalarFCmp, EW, 0u, *S1, *S2, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "FCmp");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_AXFLAG: {
      if (const char* E = Emit(Cir3Op::AxFlag, 4u, 0u, 0u, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "AXFlag");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_FLOAT_TOGPR_ZS: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_Float_ToGPR_ZS>(CN);
      if (!P->SSEInstruction) return Reject(Input.EntryRIP, "non_sse_float_togpr", "Float_ToGPR_ZS");
      const uint8_t DstW = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      const uint8_t SrcW = (P->SrcElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (P->SrcElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (DstW == 0u || SrcW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "Float_ToGPR_ZS");
      const auto S = ResolveVecSlot(P->Scalar);
      if (!S) return Reject(Input.EntryRIP, "undef_vec_operand", "Float_ToGPR_ZS");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Float_ToGPR_ZS");
      if (const char* E = Emit(Cir3Op::ScalarFConvertCmp, DstW, *Dst, *S, 0u, 0u, 0u, SrcW); E) {
        return Reject(Input.EntryRIP, E, "Float_ToGPR_ZS");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VFTOFSCALARINSERT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_VFToFScalarInsert>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VFToFScalarInsert");
      }
      const uint8_t DstW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      const uint8_t SrcW = (P->SrcElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (P->SrcElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (DstW == 0u || SrcW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "VFToFScalarInsert");
      const auto S1 = ResolveVecSlot(P->Vector1);
      const auto S2 = ResolveVecSlot(P->Vector2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", "VFToFScalarInsert");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VFToFScalarInsert");
      if (const char* E = Emit(Cir3Op::ScalarFConvertCmp, DstW, *Dst, *S1, *S2, 1u, 0u, SrcW); E) {
        return Reject(Input.EntryRIP, E, "VFToFScalarInsert");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSTOFGPRINSERT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_VSToFGPRInsert>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VSToFGPRInsert");
      }
      const uint8_t DstW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      const uint8_t SrcW = (P->SrcElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                         : (P->SrcElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (DstW == 0u || SrcW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "VSToFGPRInsert");
      const auto V1 = ResolveVecSlot(P->Vector);
      const auto G2 = ResolveSsaSlot(P->Src);
      if (!V1) return Reject(Input.EntryRIP, "undef_vec_operand", "VSToFGPRInsert");
      if (!G2) return Reject(Input.EntryRIP, "undef_ssa_operand", "VSToFGPRInsert");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VSToFGPRInsert");
      if (const char* E = Emit(Cir3Op::ScalarFConvertCmp, DstW, *Dst, *V1, *G2, 2u, 0u, SrcW); E) {
        return Reject(Input.EntryRIP, E, "VSToFGPRInsert");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VFCMPSCALARINSERT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPScalarInsert>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VFCMPScalarInsert");
      }
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (EW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "VFCMPScalarInsert");
      uint16_t Pred = 0xffffu;
      switch (P->Op) {
      case FEXCore::IR::FloatCompareOp::EQ:  Pred = 0u; break;
      case FEXCore::IR::FloatCompareOp::LT:  Pred = 1u; break;
      case FEXCore::IR::FloatCompareOp::LE:  Pred = 2u; break;
      case FEXCore::IR::FloatCompareOp::UNO: Pred = 3u; break;
      case FEXCore::IR::FloatCompareOp::NEQ: Pred = 4u; break;
      case FEXCore::IR::FloatCompareOp::ORD: Pred = 5u; break;
      default: return Reject(Input.EntryRIP, "unsupported_fp_cmp_pred", "VFCMPScalarInsert");
      }
      const auto S1 = ResolveVecSlot(P->Vector1);
      const auto S2 = ResolveVecSlot(P->Vector2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", "VFCMPScalarInsert");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VFCMPScalarInsert");
      if (const char* E = Emit(Cir3Op::ScalarFConvertCmp, EW, *Dst, *S1, *S2, 3u, 0u, Pred); E) {
        return Reject(Input.EntryRIP, E, "VFCMPScalarInsert");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VFADDSCALARINSERT:
    case FEXCore::IR::IROps::OP_VFSUBSCALARINSERT:
    case FEXCore::IR::IROps::OP_VFMULSCALARINSERT:
    case FEXCore::IR::IROps::OP_VFDIVSCALARINSERT:
    case FEXCore::IR::IROps::OP_VFMINSCALARINSERT:
    case FEXCore::IR::IROps::OP_VFMAXSCALARINSERT: {
      const char* OpName = (IROp->Op == FEXCore::IR::IROps::OP_VFADDSCALARINSERT) ? "VFAddScalarInsert"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VFSUBSCALARINSERT) ? "VFSubScalarInsert"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VFMULSCALARINSERT) ? "VFMulScalarInsert"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VFDIVSCALARINSERT) ? "VFDivScalarInsert"
                         : (IROp->Op == FEXCore::IR::IROps::OP_VFMINSCALARINSERT) ? "VFMinScalarInsert"
                         : "VFMaxScalarInsert";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", OpName);
      }
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (EW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", OpName);
      uint8_t Fm = 0u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      if (IROp->Op == FEXCore::IR::IROps::OP_VFADDSCALARINSERT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFAddScalarInsert>(CN);
        Fm = 0u; V1 = P->Vector1; V2 = P->Vector2;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VFSUBSCALARINSERT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFSubScalarInsert>(CN);
        Fm = 1u; V1 = P->Vector1; V2 = P->Vector2;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VFMULSCALARINSERT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMulScalarInsert>(CN);
        Fm = 2u; V1 = P->Vector1; V2 = P->Vector2;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VFDIVSCALARINSERT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFDivScalarInsert>(CN);
        Fm = 3u; V1 = P->Vector1; V2 = P->Vector2;
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VFMINSCALARINSERT) {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMinScalarInsert>(CN);
        Fm = 4u; V1 = P->Vector1; V2 = P->Vector2;
      } else {
        const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMaxScalarInsert>(CN);
        Fm = 5u; V1 = P->Vector1; V2 = P->Vector2;
      }
      const auto S1 = ResolveVecSlot(V1);
      const auto S2 = ResolveVecSlot(V2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::ScalarFAluInsert, EW, *Dst, *S1, *S2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VFSQRTSCALARINSERT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_VFSqrtScalarInsert>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VFSqrtScalarInsert");
      }
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (EW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", "VFSqrtScalarInsert");
      const auto S1 = ResolveVecSlot(P->Vector1);
      const auto S2 = ResolveVecSlot(P->Vector2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", "VFSqrtScalarInsert");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VFSqrtScalarInsert");
      if (const char* E = Emit(Cir3Op::ScalarFConvertCmp, EW, *Dst, *S1, *S2, 4u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VFSqrtScalarInsert");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VFADD:
    case FEXCore::IR::IROps::OP_VFSUB:
    case FEXCore::IR::IROps::OP_VFMUL:
    case FEXCore::IR::IROps::OP_VFDIV:
    case FEXCore::IR::IROps::OP_VFMIN:
    case FEXCore::IR::IROps::OP_VFMAX:
    case FEXCore::IR::IROps::OP_VFCMPEQ:
    case FEXCore::IR::IROps::OP_VFCMPNEQ:
    case FEXCore::IR::IROps::OP_VFCMPLT:
    case FEXCore::IR::IROps::OP_VFCMPLE:
    case FEXCore::IR::IROps::OP_VFCMPGT:
    case FEXCore::IR::IROps::OP_VFCMPORD:
    case FEXCore::IR::IROps::OP_VFCMPUNO: {
      const char* OpName = "PackedFp";
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit && IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", OpName);
      }
      const uint16_t Rsv = (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? 1u : 0u;
      const uint8_t EW = (IROp->ElementSize == FEXCore::IR::OpSize::i32Bit) ? 4u
                       : (IROp->ElementSize == FEXCore::IR::OpSize::i64Bit) ? 8u : 0u;
      if (EW == 0u) return Reject(Input.EntryRIP, "unsupported_fp_width", OpName);
      uint8_t Fm = 0u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VFADD:    { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFAdd>(CN);    Fm = 0u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFAdd"; break; }
      case FEXCore::IR::IROps::OP_VFSUB:    { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFSub>(CN);    Fm = 1u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFSub"; break; }
      case FEXCore::IR::IROps::OP_VFMUL:    { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMul>(CN);    Fm = 2u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFMul"; break; }
      case FEXCore::IR::IROps::OP_VFDIV:    { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFDiv>(CN);    Fm = 3u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFDiv"; break; }
      case FEXCore::IR::IROps::OP_VFCMPEQ:  { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPEQ>(CN);  Fm = 4u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPEQ"; break; }
      case FEXCore::IR::IROps::OP_VFCMPNEQ: { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPNEQ>(CN); Fm = 5u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPNEQ"; break; }
      case FEXCore::IR::IROps::OP_VFCMPLT:  { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPLT>(CN);  Fm = 6u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPLT"; break; }
      case FEXCore::IR::IROps::OP_VFCMPLE:  { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPLE>(CN);  Fm = 7u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPLE"; break; }
      case FEXCore::IR::IROps::OP_VFCMPGT:  { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPGT>(CN);  Fm = 8u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPGT"; break; }
      case FEXCore::IR::IROps::OP_VFCMPORD: { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPORD>(CN); Fm = 9u;  V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPORD"; break; }
      case FEXCore::IR::IROps::OP_VFCMPUNO: { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFCMPUNO>(CN); Fm = 10u; V1 = P->Vector1; V2 = P->Vector2; OpName = "VFCMPUNO"; break; }
      case FEXCore::IR::IROps::OP_VFMIN:    { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMin>(CN);    Fm = 12u; V1 = P->Vector1; V2 = P->Vector2; OpName = "VFMin"; break; }
      default:                               { const auto* P = IR.GetOp<FEXCore::IR::IROp_VFMax>(CN);    Fm = 13u; V1 = P->Vector1; V2 = P->Vector2; OpName = "VFMax"; break; }
      }
      const auto S1 = ResolveVecSlot(V1);
      const auto S2 = ResolveVecSlot(V2);
      if (!S1 || !S2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::PackedFAluCmp, EW, *Dst, *S1, *S2, Fm, 0u, Rsv); E) {
        return Reject(Input.EntryRIP, E, OpName);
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

    case FEXCore::IR::IROps::OP_VNOT: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VNot");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VNot>(CN);
      const auto Src = ResolveVecSlot(V->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VNot");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VNot");
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src, 0u, 12u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VNot");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VNEG:
    case FEXCore::IR::IROps::OP_VABS: {
      const bool IsNeg = (IROp->Op == FEXCore::IR::IROps::OP_VNEG);
      const char* OpName = IsNeg ? "VNeg" : "VAbs";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_unary", OpName);
      }
      const auto Vec = IsNeg ? IR.GetOp<FEXCore::IR::IROp_VNeg>(CN)->Vector
                             : IR.GetOp<FEXCore::IR::IROp_VAbs>(CN)->Vector;
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, IsNeg ? 13u : 14u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VBSL: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_width", "VBSL");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VBSL>(CN);
      const auto MaskS = ResolveVecSlot(V->VectorMask);
      const auto TrueS = ResolveVecSlot(V->VectorTrue);
      const auto FalseS = ResolveVecSlot(V->VectorFalse);
      if (!MaskS || !TrueS || !FalseS) return Reject(Input.EntryRIP, "undef_vec_operand", "VBSL");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VBSL");
      if (const char* E = Emit(Cir3Op::VecBsl, 16u, *Dst, *TrueS, *FalseS, 0u, 0u, static_cast<uint16_t>(*MaskS)); E) {
        return Reject(Input.EntryRIP, E, "VBSL");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VUMIN:
    case FEXCore::IR::IROps::OP_VUMAX:
    case FEXCore::IR::IROps::OP_VSMIN:
    case FEXCore::IR::IROps::OP_VSMAX: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_minmax", "VMinMax");
      }
      uint8_t Fm = 1u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VUMin";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUMIN: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMin>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 1u; OpName = "VUMin"; break; }
      case FEXCore::IR::IROps::OP_VUMAX: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMax>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 2u; OpName = "VUMax"; break; }
      case FEXCore::IR::IROps::OP_VSMIN: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMin>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 3u; OpName = "VSMin"; break; }
      default:                           { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMax>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 4u; OpName = "VSMax"; break; }
      }
      const auto Src1 = ResolveVecSlot(V1);
      const auto Src2 = ResolveVecSlot(V2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VCMPEQZ: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_cmpeqz", "VCmpEqZ");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VCMPEQZ>(CN);
      const auto Src = ResolveVecSlot(V->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VCmpEqZ");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VCmpEqZ");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, 5u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VCmpEqZ");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VDUPFROMGPR: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_dup", "VDupFromGPR");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VDupFromGPR>(CN);
      const auto Src = ResolveSsaSlot(V->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_ssa_operand", "VDupFromGPR");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VDupFromGPR");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, 6u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VDupFromGPR");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSHLI:
    case FEXCore::IR::IROps::OP_VUSHRI:
    case FEXCore::IR::IROps::OP_VSSHRI: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_shift_i", "VShiftI");
      }
      uint8_t Kind = 0u;
      uint32_t BitShift = 0u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VShlI";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSHLI) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VShlI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 0u; OpName = "VShlI";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRI) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShrI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 1u; OpName = "VUShrI";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShrI>(CN); Vec = V->Vector; BitShift = V->BitShift; Kind = 2u; OpName = "VSShrI";
      }
      const auto Src = ResolveVecSlot(Vec);
      if (!Src || BitShift > 255u) return Reject(Input.EntryRIP, "unsupported_vec_shift_i", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecShiftI, *EW, *Dst, *Src, 0u, Kind, BitShift); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VEXTR: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VExtr>(CN);
      const uint32_t MaxIdx = (EW && *EW == 1u) ? 32u : (EW ? (16u / *EW) : 0u);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u || V->Index >= MaxIdx) {
        return Reject(Input.EntryRIP, "unsupported_vec_extr", "VExtr");
      }
      const auto SrcUpper = ResolveVecSlot(V->VectorUpper);
      const auto SrcLower = ResolveVecSlot(V->VectorLower);
      if (!SrcUpper || !SrcLower) return Reject(Input.EntryRIP, "undef_vec_operand", "VExtr");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VExtr");
      if (const char* E = Emit(Cir3Op::VecExtr, *EW, *Dst, *SrcUpper, *SrcLower, 0u, V->Index); E) {
        return Reject(Input.EntryRIP, E, "VExtr");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_RBIT: {
      const auto* R = IR.GetOp<FEXCore::IR::IROp_Rbit>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_rbit", "Rbit");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Rbit");
      std::optional<uint8_t> Src = ResolveSsaSlot(R->Src);
      if (!Src) {
        const auto C = TryResolveConst(IR, R->Src, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_rbit_src", "Rbit");
        Src = AllocRawTemp();
        if (!Src) return Reject(Input.EntryRIP, "temp_slot_overflow", "Rbit");
        if (const char* E = Emit(Cir3Op::Const, *W, *Src, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Rbit");
        }
      }
      if (const char* E = Emit(Cir3Op::Crc32, *W, *Dst, *Src, 0u, 1u, 0u); E) {
        return Reject(Input.EntryRIP, E, "Rbit");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_BFXIL: {
      const auto* Bfxil = IR.GetOp<FEXCore::IR::IROp_Bfxil>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_bfxil_operand", "Bfxil");
      const uint32_t MaxBits = static_cast<uint32_t>(*W) * 8u;
      if (static_cast<uint32_t>(Bfxil->Width) + static_cast<uint32_t>(Bfxil->lsb) > MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_bfxil_range", "Bfxil");
      }
      const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfxil");
      std::optional<uint8_t> DestSlot = ResolveSsaSlot(Bfxil->Dest);
      if (!DestSlot) {
        const auto CD = TryResolveConst(IR, Bfxil->Dest, Input.EntryRIP);
        if (!CD) return Reject(Input.EntryRIP, "unsupported_bfxil_dest", "Bfxil");
        DestSlot = AllocRawTemp();
        if (!DestSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfxil");
        if (const char* E = Emit(Cir3Op::Const, CW, *DestSlot, 0u, 0u, kCir3FlagImmMode, CD->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Bfxil");
        }
      }
      if (Bfxil->Width == 0u) {
        if (const char* E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, *DestSlot, kCir3FlagImmMode, 0u); E) {
          return Reject(Input.EntryRIP, E, "Bfxil");
        }
        break;
      }
      std::optional<uint8_t> SrcSlot = ResolveSsaSlot(Bfxil->Src);
      if (!SrcSlot) {
        const auto CS = TryResolveConst(IR, Bfxil->Src, Input.EntryRIP);
        if (!CS) return Reject(Input.EntryRIP, "unsupported_bfxil_src", "Bfxil");
        SrcSlot = AllocRawTemp();
        if (!SrcSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfxil");
        if (const char* E = Emit(Cir3Op::Const, CW, *SrcSlot, 0u, 0u, kCir3FlagImmMode, CS->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "Bfxil");
        }
      }
      if (Bfxil->Width == MaxBits && Bfxil->lsb == 0u) {
        if (const char* E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, *SrcSlot, kCir3FlagImmMode, Bfxil->Width); E) {
          return Reject(Input.EntryRIP, E, "Bfxil");
        }
        break;
      }
      const auto ExtT = AllocRawTemp();
      if (!ExtT) return Reject(Input.EntryRIP, "temp_slot_overflow", "Bfxil");
      const uint64_t ExtImm = static_cast<uint64_t>(Bfxil->Width) | (static_cast<uint64_t>(Bfxil->lsb) << 8);
      if (const char* E = Emit(Cir3Op::Bfe, *W, *ExtT, *SrcSlot, 0u, kCir3FlagImmMode, ExtImm); E) {
        return Reject(Input.EntryRIP, E, "Bfxil");
      }
      if (const char* E = Emit(Cir3Op::Bfi, *W, *Dst, *DestSlot, *ExtT, kCir3FlagImmMode, Bfxil->Width); E) {
        return Reject(Input.EntryRIP, E, "Bfxil");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NZCVSELECTINCREMENT: {
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelectIncrement>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      if (!W || !Jcc) return Reject(Input.EntryRIP, "unsupported_nzcvselectinc", "NZCVSelectIncrement");
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "NZCVSelectIncrement");
      std::optional<uint8_t> TrueSlot = ResolveSsaSlot(Sel->TrueVal);
      if (!TrueSlot) {
        const auto C = TryResolveConst(IR, Sel->TrueVal, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_nzcvselectinc_operand", "NZCVSelectIncrement");
        TrueSlot = AllocRawTemp();
        if (!TrueSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "NZCVSelectIncrement");
        if (const char* E = Emit(Cir3Op::Const, *W, *TrueSlot, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "NZCVSelectIncrement");
        }
      }
      if (const auto FalseImm = TryResolveConst(IR, Sel->FalseVal, Input.EntryRIP)) {
        const uint8_t Fm = static_cast<uint8_t>(((*Jcc) << 1) | kCir3FlagImmMode);
        if (const char* E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, 0u, Fm, (FalseImm->Value + 1ULL) & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "NZCVSelectIncrement");
        }
      } else {
        const auto FalseSlot = ResolveSsaSlot(Sel->FalseVal);
        const auto IncT = AllocRawTemp();
        if (!FalseSlot || !IncT) return Reject(Input.EntryRIP, "unsupported_nzcvselectinc_operand", "NZCVSelectIncrement");
        if (const char* E = Emit(Cir3Op::Add, *W, *IncT, *FalseSlot, 0u, kCir3FlagImmMode, 1ULL); E) {
          return Reject(Input.EntryRIP, E, "NZCVSelectIncrement");
        }
        const uint8_t Fm = static_cast<uint8_t>((*Jcc) << 1);
        if (const char* E = Emit(Cir3Op::Select, *W, *Dst, *TrueSlot, *IncT, Fm, 0u); E) {
          return Reject(Input.EntryRIP, E, "NZCVSelectIncrement");
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_VUNZIP:
    case FEXCore::IR::IROps::OP_VUNZIP2:
    case FEXCore::IR::IROps::OP_VTRN:
    case FEXCore::IR::IROps::OP_VTRN2: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_unzip_trn", "VUnzipTrn");
      }
      uint8_t Fm = 15u;
      FEXCore::IR::OrderedNodeWrapper Lo {}, Hi {};
      const char* OpName = "VUnZip";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUNZIP:  { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUnZip>(CN);  Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 15u; OpName = "VUnZip"; break; }
      case FEXCore::IR::IROps::OP_VUNZIP2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUnZip2>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 16u; OpName = "VUnZip2"; break; }
      case FEXCore::IR::IROps::OP_VTRN:    { const auto* V = IR.GetOp<FEXCore::IR::IROp_VTrn>(CN);    Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 17u; OpName = "VTrn"; break; }
      default:                              { const auto* V = IR.GetOp<FEXCore::IR::IROp_VTrn2>(CN);   Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 18u; OpName = "VTrn2"; break; }
      }
      const auto Src1 = ResolveVecSlot(Lo);
      const auto Src2 = ResolveVecSlot(Hi);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VMUL: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_mul", "VMul");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VMul>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VMul");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VMul");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 19u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VMul");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VUQADD:
    case FEXCore::IR::IROps::OP_VUQSUB:
    case FEXCore::IR::IROps::OP_VSQADD:
    case FEXCore::IR::IROps::OP_VSQSUB: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_sat", "VSat");
      }
      uint8_t Fm = 20u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VUQAdd";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VUQADD: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQAdd>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 20u; OpName = "VUQAdd"; break; }
      case FEXCore::IR::IROps::OP_VUQSUB: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQSub>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 21u; OpName = "VUQSub"; break; }
      case FEXCore::IR::IROps::OP_VSQADD: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQAdd>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 22u; OpName = "VSQAdd"; break; }
      default:                             { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQSub>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 23u; OpName = "VSQSub"; break; }
      }
      const auto Src1 = ResolveVecSlot(V1);
      const auto Src2 = ResolveVecSlot(V2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VUSHL:
    case FEXCore::IR::IROps::OP_VUSHR:
    case FEXCore::IR::IROps::OP_VSSHR: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_var_shift", "VVarShift");
      }
      uint8_t Fm = 24u;
      bool RangeCheck = false;
      FEXCore::IR::OrderedNodeWrapper Vec {}, ShVec {};
      const char* OpName = "VUShl";
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHL) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShl>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 24u; OpName = "VUShl";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShr>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 25u; OpName = "VUShr";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShr>(CN); Vec = V->Vector; ShVec = V->ShiftVector; RangeCheck = V->RangeCheck; Fm = 26u; OpName = "VSShr";
      }
      if (!RangeCheck) return Reject(Input.EntryRIP, "unchecked_vec_var_shift", OpName);
      const auto Src1 = ResolveVecSlot(Vec);
      const auto Src2 = ResolveVecSlot(ShVec);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VUSHLSWIDE:
    case FEXCore::IR::IROps::OP_VUSHRSWIDE:
    case FEXCore::IR::IROps::OP_VSSHRSWIDE: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_scalar_shift", "VScalarShift");
      }
      uint8_t Fm = 29u;
      FEXCore::IR::OrderedNodeWrapper Vec {}, ShSc {};
      const char* OpName = "VUShlSWide";
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHLSWIDE) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShlSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 29u; OpName = "VUShlSWide";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRSWIDE) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUShrSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 30u; OpName = "VUShrSWide";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSShrSWide>(CN); Vec = V->Vector; ShSc = V->ShiftScalar; Fm = 31u; OpName = "VSShrSWide";
      }
      const auto Src1 = ResolveVecSlot(Vec);
      const auto Src2 = ResolveVecSlot(ShSc);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VDUPELEMENT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VDupElement>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u || V->Index >= (16u / *EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_dup_elem", "VDupElement");
      }
      const auto Src = ResolveVecSlot(V->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VDupElement");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VDupElement");
      if (const char* E = Emit(Cir3Op::VecElem, *EW, *Dst, *Src, 0u, 0u, V->Index, 0u); E) {
        return Reject(Input.EntryRIP, E, "VDupElement");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VINSELEMENT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VInsElement>(CN);
      const uint32_t NLanes = (EW && *EW < 16u) ? (16u / *EW) : 0u;
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || NLanes == 0u || V->DestIdx >= NLanes || V->SrcIdx >= NLanes) {
        return Reject(Input.EntryRIP, "unsupported_vec_ins_elem", "VInsElement");
      }
      const auto DstVec = ResolveVecSlot(V->DestVector);
      const auto SrcVec = ResolveVecSlot(V->SrcVector);
      if (!DstVec || !SrcVec) return Reject(Input.EntryRIP, "undef_vec_operand", "VInsElement");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VInsElement");
      if (const char* E = Emit(Cir3Op::VecElem, *EW, *Dst, *DstVec, *SrcVec, 1u, V->DestIdx, static_cast<uint16_t>(V->SrcIdx)); E) {
        return Reject(Input.EntryRIP, E, "VInsElement");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_MASKGENERATEFROMBITWIDTH: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_MaskGenerateFromBitWidth>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_maskgen_operand", "MaskGenerateFromBitWidth");
      }
      const auto BW = TryResolveConst(IR, P->BitWidth, Input.EntryRIP);
      if (!BW) {
        return Reject(Input.EntryRIP, "dynamic_maskgen_unsupported", "MaskGenerateFromBitWidth");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "MaskGenerateFromBitWidth");
      const uint64_t Mask = (BW->Value == 0u) ? ~0ULL : ((~0ULL << (BW->Value & 63u)) ^ ~0ULL);
      if (const char* E = Emit(Cir3Op::Const, 8u, *Dst, 0u, 0u, kCir3FlagImmMode, Mask); E) {
        return Reject(Input.EntryRIP, E, "MaskGenerateFromBitWidth");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_CRC32: {
      const auto* Crc = IR.GetOp<FEXCore::IR::IROp_CRC32>(CN);
      const auto SW = MemSizeToWidth(Crc->SrcSize);
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit || !SW) {
        return Reject(Input.EntryRIP, "unsupported_crc32", "CRC32");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "CRC32");
      std::optional<uint8_t> Src1 = ResolveSsaSlot(Crc->Src1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, Crc->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_crc32_src1", "CRC32");
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "CRC32");
        if (const char* E = Emit(Cir3Op::Const, 4u, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & 0xffff'ffffULL); E) {
          return Reject(Input.EntryRIP, E, "CRC32");
        }
      }
      std::optional<uint8_t> Src2 = ResolveSsaSlot(Crc->Src2);
      if (!Src2) {
        const auto C2 = TryResolveConst(IR, Crc->Src2, Input.EntryRIP);
        if (!C2) return Reject(Input.EntryRIP, "unsupported_crc32_src2", "CRC32");
        const uint8_t CW = (*SW < 4u) ? uint8_t{4u} : *SW;
        Src2 = AllocRawTemp();
        if (!Src2) return Reject(Input.EntryRIP, "temp_slot_overflow", "CRC32");
        if (const char* E = Emit(Cir3Op::Const, CW, *Src2, 0u, 0u, kCir3FlagImmMode, C2->Value & WidthMask(*SW)); E) {
          return Reject(Input.EntryRIP, E, "CRC32");
        }
      }
      if (const char* E = Emit(Cir3Op::Crc32, *SW, *Dst, *Src1, *Src2, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "CRC32");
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

    case FEXCore::IR::IROps::OP_VSQXTNPAIR:
    case FEXCore::IR::IROps::OP_VSQXTUNPAIR:
    case FEXCore::IR::IROps::OP_VUQXTNPAIR: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > 4u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow", "VNarrowPair");
      }
      uint8_t Fm = 32u;
      FEXCore::IR::OrderedNodeWrapper Lo {}, Hi {};
      const char* OpName = "VSQXTNPair";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSQXTNPAIR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 32u; OpName = "VSQXTNPair";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VSQXTUNPAIR) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTUNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 33u; OpName = "VSQXTUNPair";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VUQXTNPair>(CN); Lo = V->VectorLower; Hi = V->VectorUpper; Fm = 34u; OpName = "VUQXTNPair";
      }
      const auto Src1 = ResolveVecSlot(Lo);
      const auto Src2 = ResolveVecSlot(Hi);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSMULH:
    case FEXCore::IR::IROps::OP_VUMULH: {
      const bool Signed = (IROp->Op == FEXCore::IR::IROps::OP_VSMULH);
      const char* OpName = Signed ? "VSMulH" : "VUMulH";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > 4u) {
        return Reject(Input.EntryRIP, "unsupported_vec_mulh", OpName);
      }
      const auto V1 = Signed ? IR.GetOp<FEXCore::IR::IROp_VSMulH>(CN)->Vector1
                             : IR.GetOp<FEXCore::IR::IROp_VUMulH>(CN)->Vector1;
      const auto V2 = Signed ? IR.GetOp<FEXCore::IR::IROp_VSMulH>(CN)->Vector2
                             : IR.GetOp<FEXCore::IR::IROp_VUMulH>(CN)->Vector2;
      const auto Src1 = ResolveVecSlot(V1);
      const auto Src2 = ResolveVecSlot(V2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Signed ? 35u : 36u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VURAVG: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > 2u) {
        return Reject(Input.EntryRIP, "unsupported_vec_avg", "VURAvg");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VURAvg>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VURAvg");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VURAvg");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 37u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VURAvg");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VREV32:
    case FEXCore::IR::IROps::OP_VREV64: {
      const bool Is64 = (IROp->Op == FEXCore::IR::IROps::OP_VREV64);
      const char* OpName = Is64 ? "VRev64" : "VRev32";
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > (Is64 ? 4u : 2u)) {
        return Reject(Input.EntryRIP, "unsupported_vec_rev", OpName);
      }
      const auto Vec = Is64 ? IR.GetOp<FEXCore::IR::IROp_VRev64>(CN)->Vector
                            : IR.GetOp<FEXCore::IR::IROp_VRev32>(CN)->Vector;
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, Is64 ? 39u : 38u, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSXTL:
    case FEXCore::IR::IROps::OP_VSXTL2:
    case FEXCore::IR::IROps::OP_VUXTL:
    case FEXCore::IR::IROps::OP_VUXTL2: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW < 2u || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen", "VXTL");
      }
      uint8_t Fm = 40u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VSXTL";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSXTL) { Vec = IR.GetOp<FEXCore::IR::IROp_VSXTL>(CN)->Vector; Fm = 40u; OpName = "VSXTL"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VSXTL2) { Vec = IR.GetOp<FEXCore::IR::IROp_VSXTL2>(CN)->Vector; Fm = 41u; OpName = "VSXTL2"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUXTL) { Vec = IR.GetOp<FEXCore::IR::IROp_VUXTL>(CN)->Vector; Fm = 42u; OpName = "VUXTL"; }
      else { Vec = IR.GetOp<FEXCore::IR::IROp_VUXTL2>(CN)->Vector; Fm = 43u; OpName = "VUXTL2"; }
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSMULL:
    case FEXCore::IR::IROps::OP_VSMULL2:
    case FEXCore::IR::IROps::OP_VUMULL:
    case FEXCore::IR::IROps::OP_VUMULL2:
    case FEXCore::IR::IROps::OP_VUABDL:
    case FEXCore::IR::IROps::OP_VUABDL2: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW < 2u || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen_bin", "VWidenBin");
      }
      uint8_t Fm = 44u;
      FEXCore::IR::OrderedNodeWrapper V1 {}, V2 {};
      const char* OpName = "VSMull";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VSMULL:  { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMull>(CN);  V1 = V->Vector1; V2 = V->Vector2; Fm = 44u; OpName = "VSMull"; break; }
      case FEXCore::IR::IROps::OP_VSMULL2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSMull2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 45u; OpName = "VSMull2"; break; }
      case FEXCore::IR::IROps::OP_VUMULL:  { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMull>(CN);  V1 = V->Vector1; V2 = V->Vector2; Fm = 46u; OpName = "VUMull"; break; }
      case FEXCore::IR::IROps::OP_VUMULL2: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUMull2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 47u; OpName = "VUMull2"; break; }
      case FEXCore::IR::IROps::OP_VUABDL:  { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUABDL>(CN);  V1 = V->Vector1; V2 = V->Vector2; Fm = 48u; OpName = "VUABDL"; break; }
      default:                              { const auto* V = IR.GetOp<FEXCore::IR::IROp_VUABDL2>(CN); V1 = V->Vector1; V2 = V->Vector2; Fm = 49u; OpName = "VUABDL2"; break; }
      }
      const auto Src1 = ResolveVecSlot(V1);
      const auto Src2 = ResolveVecSlot(V2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VUCMPGT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_ucmpgt", "VUCMPGT");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VUCMPGT>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VUCMPGT");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VUCMPGT");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 53u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VUCMPGT");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VADDV:
    case FEXCore::IR::IROps::OP_VUMINV:
    case FEXCore::IR::IROps::OP_VUMAXV:
    case FEXCore::IR::IROps::OP_VPOPCOUNT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u ||
          (IROp->Op == FEXCore::IR::IROps::OP_VPOPCOUNT && *EW != 1u)) {
        return Reject(Input.EntryRIP, "unsupported_vec_reduction", "VReduction");
      }
      uint8_t Fm = 54u;
      FEXCore::IR::OrderedNodeWrapper Vec {};
      const char* OpName = "VAddV";
      if (IROp->Op == FEXCore::IR::IROps::OP_VADDV) { Vec = IR.GetOp<FEXCore::IR::IROp_VAddV>(CN)->Vector; Fm = 54u; OpName = "VAddV"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUMINV) { Vec = IR.GetOp<FEXCore::IR::IROp_VUMinV>(CN)->Vector; Fm = 55u; OpName = "VUMinV"; }
      else if (IROp->Op == FEXCore::IR::IROps::OP_VUMAXV) { Vec = IR.GetOp<FEXCore::IR::IROp_VUMaxV>(CN)->Vector; Fm = 56u; OpName = "VUMaxV"; }
      else { Vec = IR.GetOp<FEXCore::IR::IROp_VPopcount>(CN)->Vector; Fm = 57u; OpName = "VPopcount"; }
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VADDP: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_pairwise", "VAddP");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAddP>(CN);
      const auto Src1 = ResolveVecSlot(V->VectorLower);
      const auto Src2 = ResolveVecSlot(V->VectorUpper);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "VAddP");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VAddP");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, 58u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VAddP");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_PCLMUL: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_pclmul", "PCLMUL");
      }
      const auto* Pm = IR.GetOp<FEXCore::IR::IROp_PCLMUL>(CN);
      const uint8_t Fm = static_cast<uint8_t>(60u | (Pm->Selector & 1u) | (((Pm->Selector >> 4) & 1u) << 1));
      const auto Src1 = ResolveVecSlot(Pm->Src1);
      const auto Src2 = ResolveVecSlot(Pm->Src2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "PCLMUL");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "PCLMUL");
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, "PCLMUL");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_NZCVSELECTV: {
      const uint8_t W = static_cast<uint8_t>(IROp->Size);
      const auto* Sel = IR.GetOp<FEXCore::IR::IROp_NZCVSelectV>(CN);
      const auto Jcc = MapCondClassToX86Jcc(Sel->Cond);
      if ((W != 4u && W != 8u && W != 16u) || !Jcc) {
        return Reject(Input.EntryRIP, "unsupported_nzcvselectv", "NZCVSelectV");
      }
      const auto SrcT = ResolveVecSlot(Sel->TrueVal);
      const auto SrcF = ResolveVecSlot(Sel->FalseVal);
      if (!SrcT || !SrcF) return Reject(Input.EntryRIP, "undef_vec_operand", "NZCVSelectV");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "NZCVSelectV");
      if (const char* E = Emit(Cir3Op::VecAluExt, W, *Dst, *SrcT, *SrcF, static_cast<uint8_t>(70u + *Jcc), 0u); E) {
        return Reject(Input.EntryRIP, E, "NZCVSelectV");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VECTORIMM: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VectorImm>(CN);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u ||
          V->ShiftAmount >= static_cast<uint32_t>(*EW) * 8u) {
        return Reject(Input.EntryRIP, "unsupported_vector_imm", "VectorImm");
      }
      const uint32_t EBits = static_cast<uint32_t>(*EW) * 8u;
      uint64_t Elem = 0u;
      if (V->Do64BitExpansion) {
        if (*EW != 8u) return Reject(Input.EntryRIP, "unsupported_vector_imm", "VectorImm");
        for (uint32_t Bit = 0u; Bit < 8u; ++Bit) {
          if ((V->Immediate >> Bit) & 1u) Elem |= (uint64_t{0xffu} << (Bit * 8u));
        }
        Elem <<= V->ShiftAmount;
      } else {
        Elem = static_cast<uint64_t>(V->Immediate) << V->ShiftAmount;
        if (EBits < 64u) Elem &= (uint64_t{1u} << EBits) - 1u;
      }
      uint64_t Pattern64 = 0u;
      for (uint32_t i = 0u; i < (8u / *EW); ++i) Pattern64 |= (Elem << (i * EBits));
      const auto PatT = AllocRawTemp();
      const auto Dst = AllocVecTemp(CN);
      if (!PatT || !Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VectorImm");
      if (const char* E = Emit(Cir3Op::Const, 8u, *PatT, 0u, 0u, kCir3FlagImmMode, Pattern64); E) {
        return Reject(Input.EntryRIP, E, "VectorImm");
      }
      if (const char* E = Emit(Cir3Op::VecAluExt, 8u, *Dst, *PatT, 0u, 6u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VectorImm");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMVPMULHRSW: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_pmulhrsw", "WasmVPMulHRSW");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmVPMulHRSW>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "WasmVPMulHRSW");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "WasmVPMulHRSW");
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, 92u, 0u); E) {
        return Reject(Input.EntryRIP, E, "WasmVPMulHRSW");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMVHORIZONTALSATWORD: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_hsatword", "WasmVHorizontalSatWord");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmVHorizontalSatWord>(CN);
      const auto Src1 = ResolveVecSlot(V->Vector1);
      const auto Src2 = ResolveVecSlot(V->Vector2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", "WasmVHorizontalSatWord");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "WasmVHorizontalSatWord");
      const uint8_t Fm = V->Subtract ? uint8_t{94u} : uint8_t{93u};
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, "WasmVHorizontalSatWord");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VLOADTWOGPRS: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || IROp->ElementSize != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_vloadtwogprs", "VLoadTwoGPRs");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VLoadTwoGPRs>(CN);
      std::optional<uint8_t> TmpLo;
      auto Lo = ResolveSsaSlot(V->Lower);
      if (!Lo) {
        const auto C = TryResolveConst(IR, V->Lower, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_vloadtwogprs_lo", "VLoadTwoGPRs");
        TmpLo = AllocRawTemp();
        if (!TmpLo) return Reject(Input.EntryRIP, "temp_slot_overflow", "VLoadTwoGPRs");
        if (const char* E = Emit(Cir3Op::Const, 8u, *TmpLo, 0u, 0u, kCir3FlagImmMode, C->Value); E) {
          return Reject(Input.EntryRIP, E, "VLoadTwoGPRs");
        }
        Lo = TmpLo;
      }
      std::optional<uint8_t> TmpHi;
      auto Hi = ResolveSsaSlot(V->Upper);
      if (!Hi) {
        const auto C = TryResolveConst(IR, V->Upper, Input.EntryRIP);
        if (!C) return Reject(Input.EntryRIP, "unsupported_vloadtwogprs_hi", "VLoadTwoGPRs");
        TmpHi = AllocRawTemp();
        if (!TmpHi) return Reject(Input.EntryRIP, "temp_slot_overflow", "VLoadTwoGPRs");
        if (const char* E = Emit(Cir3Op::Const, 8u, *TmpHi, 0u, 0u, kCir3FlagImmMode, C->Value); E) {
          return Reject(Input.EntryRIP, E, "VLoadTwoGPRs");
        }
        Hi = TmpHi;
      }
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VLoadTwoGPRs");
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Lo, *Hi, 69u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VLoadTwoGPRs");
      }
      if (TmpLo) FreeGprTempMask |= (1ULL << *TmpLo);
      if (TmpHi) FreeGprTempMask |= (1ULL << *TmpHi);
      break;
    }

    case FEXCore::IR::IROps::OP_VUSHRNI:
    case FEXCore::IR::IROps::OP_VRSHRN:
    case FEXCore::IR::IROps::OP_VUSHRNI2:
    case FEXCore::IR::IROps::OP_VRSHRNPAIR: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > 4u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow_shift", "VNarrowShift");
      }
      if (IROp->Op == FEXCore::IR::IROps::OP_VUSHRNI || IROp->Op == FEXCore::IR::IROps::OP_VRSHRN) {
        const bool IsRound = (IROp->Op == FEXCore::IR::IROps::OP_VRSHRN);
        const auto Vec = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRN>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VUShrNI>(CN)->Vector;
        const uint8_t Sh = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRN>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VUShrNI>(CN)->BitShift;
        const auto Src = ResolveVecSlot(Vec);
        if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", IsRound ? "VRSHRN" : "VUShrNI");
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsRound ? "VRSHRN" : "VUShrNI");
        if (const char* E = Emit(Cir3Op::VecShiftI, *EW, *Dst, *Src, 0u, IsRound ? 5u : 3u, Sh); E) {
          return Reject(Input.EntryRIP, E, IsRound ? "VRSHRN" : "VUShrNI");
        }
      } else {
        const bool IsRound = (IROp->Op == FEXCore::IR::IROps::OP_VRSHRNPAIR);
        const auto VL = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->VectorLower : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->VectorLower;
        const auto VU = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->VectorUpper : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->VectorUpper;
        const uint8_t Sh = IsRound ? IR.GetOp<FEXCore::IR::IROp_VRSHRNPair>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VUShrNI2>(CN)->BitShift;
        const auto Src1 = ResolveVecSlot(VL);
        const auto Src2 = ResolveVecSlot(VU);
        if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", IsRound ? "VRSHRNPair" : "VUShrNI2");
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsRound ? "VRSHRNPair" : "VUShrNI2");
        if (const char* E = Emit(Cir3Op::VecShiftI, *EW, *Dst, *Src1, *Src2, IsRound ? 6u : 4u, Sh); E) {
          return Reject(Input.EntryRIP, E, IsRound ? "VRSHRNPair" : "VUShrNI2");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSRSHR:
    case FEXCore::IR::IROps::OP_VSQSHL: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_sat_shift", "VSatShift");
      }
      const bool IsSqshl = (IROp->Op == FEXCore::IR::IROps::OP_VSQSHL);
      const auto Vec = IsSqshl ? IR.GetOp<FEXCore::IR::IROp_VSQSHL>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSRSHR>(CN)->Vector;
      const uint8_t Sh = IsSqshl ? IR.GetOp<FEXCore::IR::IROp_VSQSHL>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VSRSHR>(CN)->BitShift;
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", IsSqshl ? "VSQSHL" : "VSRSHR");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsSqshl ? "VSQSHL" : "VSRSHR");
      if (const char* E = Emit(Cir3Op::VecShiftI, *EW, *Dst, *Src, 0u, IsSqshl ? 8u : 7u, Sh); E) {
        return Reject(Input.EntryRIP, E, IsSqshl ? "VSQSHL" : "VSRSHR");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSSHLL:
    case FEXCore::IR::IROps::OP_VSSHLL2: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW < 2u || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_widen_shift", "VSSHLL");
      }
      const bool IsHigh = (IROp->Op == FEXCore::IR::IROps::OP_VSSHLL2);
      const auto Vec = IsHigh ? IR.GetOp<FEXCore::IR::IROp_VSSHLL2>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSSHLL>(CN)->Vector;
      const uint8_t Sh = IsHigh ? IR.GetOp<FEXCore::IR::IROp_VSSHLL2>(CN)->BitShift : IR.GetOp<FEXCore::IR::IROp_VSSHLL>(CN)->BitShift;
      const auto Src = ResolveVecSlot(Vec);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", IsHigh ? "VSSHLL2" : "VSSHLL");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsHigh ? "VSSHLL2" : "VSSHLL");
      if (const char* E = Emit(Cir3Op::VecShiftI, *EW, *Dst, *Src, 0u, IsHigh ? 10u : 9u, Sh); E) {
        return Reject(Input.EntryRIP, E, IsHigh ? "VSSHLL2" : "VSSHLL");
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

    case FEXCore::IR::IROps::OP_VSQXTN: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW > 2u) {
        return Reject(Input.EntryRIP, "unsupported_vec_narrow", "VSQXTN");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VSQXTN>(CN);
      const auto Src = ResolveVecSlot(V->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VSQXTN");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VSQXTN");
      if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, 59u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VSQXTN");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VBROADCASTFROMMEM:
    case FEXCore::IR::IROps::OP_WASMVBROADCASTFROMMEM: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW) {
        return Reject(Input.EntryRIP, "unsupported_vec_broadcast", "VBroadcastFromMem");
      }
      const auto Addr = (IROp->Op == FEXCore::IR::IROps::OP_VBROADCASTFROMMEM)
                      ? IR.GetOp<FEXCore::IR::IROp_VBroadcastFromMem>(CN)->Address
                      : IR.GetOp<FEXCore::IR::IROp_WasmVBroadcastFromMem>(CN)->Address;
      const auto Base = ResolveSsaSlot(Addr);
      if (!Base) return Reject(Input.EntryRIP, "unsupported_vec_broadcast", "VBroadcastFromMem");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VBroadcastFromMem");
      if (const char* E = Emit(Cir3Op::VecLoad, *EW, *Dst, *Base, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VBroadcastFromMem");
      }
      if (*EW < 16u) {
        if (const char* E = Emit(Cir3Op::VecElem, *EW, *Dst, *Dst, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VBroadcastFromMem");
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSADDLP:
    case FEXCore::IR::IROps::OP_VSADALP:
    case FEXCore::IR::IROps::OP_VUADALP: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW < 2u || *EW == 16u ||
          (IROp->Op == FEXCore::IR::IROps::OP_VUADALP && *EW != 8u)) {
        return Reject(Input.EntryRIP, "unsupported_vec_pairwise_long", "VPairwiseLong");
      }
      if (IROp->Op == FEXCore::IR::IROps::OP_VSADDLP) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSAddLP>(CN);
        const auto Src = ResolveVecSlot(V->Vector);
        if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VSAddLP");
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VSAddLP");
        if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src, 0u, 50u, 0u); E) {
          return Reject(Input.EntryRIP, E, "VSAddLP");
        }
      } else {
        const bool IsU = (IROp->Op == FEXCore::IR::IROps::OP_VUADALP);
        const auto Vec = IsU ? IR.GetOp<FEXCore::IR::IROp_VUAdALP>(CN)->Vector : IR.GetOp<FEXCore::IR::IROp_VSAdALP>(CN)->Vector;
        const auto Acc = IsU ? IR.GetOp<FEXCore::IR::IROp_VUAdALP>(CN)->Acc : IR.GetOp<FEXCore::IR::IROp_VSAdALP>(CN)->Acc;
        const auto Src1 = ResolveVecSlot(Vec);
        const auto Src2 = ResolveVecSlot(Acc);
        const char* OpName = IsU ? "VUAdALP" : "VSAdALP";
        if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
        const auto Dst = AllocVecTemp(CN);
        if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
        if (const char* E = Emit(Cir3Op::VecAluExt, *EW, *Dst, *Src1, *Src2, IsU ? 52u : 51u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      break;
    }

    case FEXCore::IR::IROps::OP_CMPPAIRZ: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_CmpPairZ>(CN);
      const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                      : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (W == 0u) return Reject(Input.EntryRIP, "unsupported_cmppairz_width", "CmpPairZ");
      const uint64_t WMask = WidthMask(W);
      auto EmitPairDiff = [&](FEXCore::IR::OrderedNodeWrapper S1,
                              FEXCore::IR::OrderedNodeWrapper S2,
                              std::optional<uint8_t>& OutSlot,
                              std::optional<uint64_t>& OutConst) noexcept -> const char* {
        const auto R1 = ResolveSsaSlot(S1);
        const auto R2 = ResolveSsaSlot(S2);
        const auto C1 = R1 ? std::nullopt : TryResolveConst(IR, S1, Input.EntryRIP);
        const auto C2 = R2 ? std::nullopt : TryResolveConst(IR, S2, Input.EntryRIP);
        if ((!R1 && !C1) || (!R2 && !C2)) return "unsupported_cmppairz_operand";
        if (C1 && C2) {
          OutConst = (C1->Value ^ C2->Value) & WMask;
          return nullptr;
        }
        OutConst.reset();
        OutSlot = AllocRawTemp();
        if (!OutSlot) return "temp_slot_overflow";
        if (R1 && R2) return Emit(Cir3Op::Xor, W, *OutSlot, *R1, *R2, 0u, 0u);
        const uint8_t Reg = R1 ? *R1 : *R2;
        const uint64_t Imm = (C1 ? C1->Value : C2->Value) & WMask;
        if (Imm == 0u) return Emit(Cir3Op::Copy, W, *OutSlot, Reg, 0u, 0u, 0u);
        return Emit(Cir3Op::Xor, W, *OutSlot, Reg, 0u, kCir3FlagImmMode, Imm);
      };
      std::optional<uint8_t> LoSlot, HiSlot;
      std::optional<uint64_t> LoConst, HiConst;
      if (const char* E = EmitPairDiff(P->Src1Lo, P->Src2Lo, LoSlot, LoConst); E) {
        return Reject(Input.EntryRIP, E, "CmpPairZ");
      }
      if (const char* E = EmitPairDiff(P->Src1Hi, P->Src2Hi, HiSlot, HiConst); E) {
        return Reject(Input.EntryRIP, E, "CmpPairZ");
      }
      if (LoConst && HiConst) {
        const uint64_t ZfImm = ((*LoConst | *HiConst) == 0u) ? 4ULL : 0ULL;
        if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, 0u, 0u, 0x41u, ZfImm); E) {
          return Reject(Input.EntryRIP, E, "CmpPairZ");
        }
      } else {
        uint8_t DiffSlot = 0u;
        if (LoConst) {
          DiffSlot = *HiSlot;
          if (*LoConst != 0u) {
            if (const char* E = Emit(Cir3Op::Or, W, DiffSlot, DiffSlot, 0u, kCir3FlagImmMode, *LoConst); E) {
              return Reject(Input.EntryRIP, E, "CmpPairZ");
            }
          }
        } else if (HiConst) {
          DiffSlot = *LoSlot;
          if (*HiConst != 0u) {
            if (const char* E = Emit(Cir3Op::Or, W, DiffSlot, DiffSlot, 0u, kCir3FlagImmMode, *HiConst); E) {
              return Reject(Input.EntryRIP, E, "CmpPairZ");
            }
          }
        } else {
          DiffSlot = *LoSlot;
          if (const char* E = Emit(Cir3Op::Or, W, DiffSlot, *LoSlot, *HiSlot, 0u, 0u); E) {
            return Reject(Input.EntryRIP, E, "CmpPairZ");
          }
        }
        if (const char* E = Emit(Cir3Op::Clz, W, DiffSlot, DiffSlot, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "CmpPairZ");
        }
        const uint8_t Rot = (W == 4u) ? 3u : 4u;
        if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, DiffSlot, Rot, 0x40u, 0u); E) {
          return Reject(Input.EntryRIP, E, "CmpPairZ");
        }
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_SETSMALLNZV: {
      if (IROp->Size != FEXCore::IR::OpSize::i8Bit && IROp->Size != FEXCore::IR::OpSize::i16Bit) {
        return Reject(Input.EntryRIP, "unsupported_setsmallnzv_width", "SetSmallNZV");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_SetSmallNZV>(CN);
      const uint32_t W = (IROp->Size == FEXCore::IR::OpSize::i8Bit) ? 8u : 16u;
      const uint64_t LowMask = (1ULL << W) - 1ULL;
      const auto Src = ResolveSsaSlot(P->Src);
      const auto TA = AllocRawTemp();
      const auto TB = AllocRawTemp();
      if (!Src || !TA || !TB) return Reject(Input.EntryRIP, "unsupported_setsmallnzv_operand", "SetSmallNZV");
      if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *Src, static_cast<uint8_t>(W - 4u), 0x80u, 0u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::And, 4u, *TA, *Src, 0u, kCir3FlagImmMode, LowMask); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::Clz, 4u, *TA, *TA, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *TA, 3u, 0x40u, 0u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::Shr, 4u, *TA, *Src, 0u, kCir3FlagImmMode, W); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::Shr, 4u, *TB, *Src, 0u, kCir3FlagImmMode, W - 1u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::Xor, 4u, *TA, *TA, *TB, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      if (const char* E = Emit(Cir3Op::RmifNzcv, 8u, 0u, *TA, 0u, 0x10u, 0u); E) {
        return Reject(Input.EntryRIP, E, "SetSmallNZV");
      }
      LastFlagRecIdx.reset();
      LastFlagDstSlot.reset();
      break;
    }

    case FEXCore::IR::IROps::OP_WASMCHECKALIGNMENT: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmCheckAlignment>(CN);
      if (P->Addr.IsInvalid()) return Reject(Input.EntryRIP, "invalid_align_addr", "WasmCheckAlignment");
      if (P->Alignment == 0u || (P->Alignment & (P->Alignment - 1u)) != 0u) {
        return Reject(Input.EntryRIP, "invalid_align_check", "WasmCheckAlignment");
      }
      if (P->Alignment == 1u) break;
      const uint64_t Mask = static_cast<uint64_t>(P->Alignment) - 1ULL;
      if (const auto C = TryResolveConst(IR, P->Addr, Input.EntryRIP)) {
        if ((C->Value & Mask) == 0ULL) break;
        return Reject(Input.EntryRIP, "misaligned_const_addr", "WasmCheckAlignment");
      }
      const auto AddrSlot = ResolveSsaSlot(P->Addr);
      if (!AddrSlot) return Reject(Input.EntryRIP, "unsupported_align_addr", "WasmCheckAlignment");
      const uint8_t W = (!P->Addr.IsImmediate() &&
                         IR.GetOp<FEXCore::IR::IROp_Header>(P->Addr)->Size == FEXCore::IR::OpSize::i32Bit)
                        ? uint8_t{4u} : uint8_t{8u};
      if (const char* E = Emit(Cir3Op::CheckAlign, W, 0u, *AddrSlot, 0u, 0u, static_cast<uint64_t>(P->Alignment)); E) {
        return Reject(Input.EntryRIP, E, "WasmCheckAlignment");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_FENCE: {
      const auto* F = IR.GetOp<FEXCore::IR::IROp_Fence>(CN);
      switch (F->Fence) {
      case FEXCore::IR::FenceType::Load:
      case FEXCore::IR::FenceType::Store:
      case FEXCore::IR::FenceType::LoadStore:
      case FEXCore::IR::FenceType::Inst:
        break;
      default:
        return Reject(Input.EntryRIP, "unsupported_fence_type", "Fence");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMSHIFTALU: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmShiftALU>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmShiftALU");
      }
      const uint8_t MaxBits = static_cast<uint8_t>((*W) * 8u);
      if (P->ShiftAmt >= MaxBits) {
        return Reject(Input.EntryRIP, "unsupported_shift_amount", "WasmShiftALU");
      }
      Cir3Op ShOp = Cir3Op::Shl;
      switch (P->ShiftKind) {
      case 0: ShOp = Cir3Op::Shl; break;
      case 1: ShOp = Cir3Op::Shr; break;
      case 2: ShOp = Cir3Op::Sar; break;
      default: return Reject(Input.EntryRIP, "unsupported_shift_type", "WasmShiftALU");
      }
      Cir3Op AluOp = Cir3Op::Add;
      switch (P->AluOp) {
      case 0: AluOp = Cir3Op::Add; break;
      case 1: AluOp = Cir3Op::Sub; break;
      case 2: AluOp = Cir3Op::And; break;
      case 3: AluOp = Cir3Op::Or; break;
      case 4: AluOp = Cir3Op::Xor; break;
      default: return Reject(Input.EntryRIP, "unsupported_alu_op", "WasmShiftALU");
      }
      std::optional<uint8_t> Src1 = ResolveSsaSlot(P->Src1);
      if (!Src1) {
        const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP);
        if (!C1) return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmShiftALU");
        Src1 = AllocRawTemp();
        if (!Src1) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmShiftALU");
        if (const char* E = Emit(Cir3Op::Const, *W, *Src1, 0u, 0u, kCir3FlagImmMode, C1->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "WasmShiftALU");
        }
      }
      uint8_t Rhs = 0u;
      uint8_t AluFm = 0u;
      uint64_t AluImm = 0u;
      if (const auto Src2 = ResolveSsaSlot(P->Src2)) {
        Rhs = *Src2;
        if (P->ShiftAmt != 0u) {
          const auto ShTmp = AllocRawTemp();
          if (!ShTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmShiftALU");
          if (const char* E = Emit(ShOp, *W, *ShTmp, *Src2, 0u, kCir3FlagImmMode, P->ShiftAmt); E) {
            return Reject(Input.EntryRIP, E, "WasmShiftALU");
          }
          Rhs = *ShTmp;
        }
      } else if (const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
        const uint64_t Mask = WidthMask(*W);
        uint64_t V = C2->Value & Mask;
        if (P->ShiftAmt != 0u) {
          if (P->ShiftKind == 0) {
            V = (V << P->ShiftAmt) & Mask;
          } else if (P->ShiftKind == 1) {
            V = V >> P->ShiftAmt;
          } else {
            const uint64_t Sign = (V >> (MaxBits - 1u)) & 1u;
            V = (V >> P->ShiftAmt) | (Sign ? ((Mask << (MaxBits - P->ShiftAmt)) & Mask) : 0ULL);
          }
        }
        AluFm = kCir3FlagImmMode;
        AluImm = V;
      } else {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmShiftALU");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmShiftALU");
      if (const char* E = Emit(AluOp, *W, *Dst, *Src1, Rhs, AluFm, AluImm); E) {
        return Reject(Input.EntryRIP, E, "WasmShiftALU");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_WASMMASKALU: {
      // Exact mirror of Source/Interface/Core/JIT/ALUOps.cpp:593-622.
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmMaskALU>(CN);
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmMaskALU");
      }
      Cir3Op AluOp = Cir3Op::Add;
      switch (P->ALUOp) {
      case 0u: AluOp = Cir3Op::Add; break;
      case 1u: AluOp = Cir3Op::Sub; break;
      case 2u: AluOp = Cir3Op::Xor; break;
      case 3u: AluOp = Cir3Op::Or;  break;
      default: return Reject(Input.EntryRIP, "unsupported_alu_op", "WasmMaskALU");
      }
      const uint64_t WMask = WidthMask(*W);
      const uint64_t Mask = P->Mask & WMask;
      uint8_t MaskedS1 = 0u;
      if (const auto Src1 = ResolveSsaSlot(P->Src1)) {
        if (Mask == WMask) {
          MaskedS1 = *Src1;
        } else {
          const auto MT = AllocRawTemp();
          if (!MT) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmMaskALU");
          if (Mask == 0u) {
            if (const char* E = Emit(Cir3Op::Const, *W, *MT, 0u, 0u, kCir3FlagImmMode, 0u); E) {
              return Reject(Input.EntryRIP, E, "WasmMaskALU");
            }
          } else {
            if (const char* E = Emit(Cir3Op::And, *W, *MT, *Src1, 0u, kCir3FlagImmMode, Mask); E) {
              return Reject(Input.EntryRIP, E, "WasmMaskALU");
            }
          }
          MaskedS1 = *MT;
        }
      } else if (const auto C1 = TryResolveConst(IR, P->Src1, Input.EntryRIP)) {
        const auto MT = AllocRawTemp();
        if (!MT) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmMaskALU");
        if (const char* E = Emit(Cir3Op::Const, *W, *MT, 0u, 0u, kCir3FlagImmMode, C1->Value & Mask); E) {
          return Reject(Input.EntryRIP, E, "WasmMaskALU");
        }
        MaskedS1 = *MT;
      } else {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmMaskALU");
      }
      uint8_t Rhs = 0u;
      uint8_t AluFm = 0u;
      uint64_t AluImm = 0u;
      if (const auto Src2 = ResolveSsaSlot(P->Src2)) {
        Rhs = *Src2;
      } else if (const auto C2 = TryResolveConst(IR, P->Src2, Input.EntryRIP)) {
        AluFm = kCir3FlagImmMode;
        AluImm = C2->Value & WMask;
      } else {
        return Reject(Input.EntryRIP, "unsupported_alu_operand", "WasmMaskALU");
      }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmMaskALU");
      if (const char* E = Emit(AluOp, *W, *Dst, MaskedS1, Rhs, AluFm, AluImm); E) {
        return Reject(Input.EntryRIP, E, "WasmMaskALU");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_ATOMICSWAP:
    case FEXCore::IR::IROps::OP_ATOMICFETCHADD:
    case FEXCore::IR::IROps::OP_ATOMICFETCHSUB:
    case FEXCore::IR::IROps::OP_ATOMICFETCHAND:
    case FEXCore::IR::IROps::OP_ATOMICFETCHOR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHXOR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHCLR:
    case FEXCore::IR::IROps::OP_ATOMICFETCHNEG: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", FEXCore::IR::GetName(IROp->Op));
      }
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_atomic_operand", "AtomicRmw");
      uint8_t Kind = 0u;
      FEXCore::IR::OrderedNodeWrapper Addr {}, Val {};
      bool HasVal = true;
      const char* OpName = "AtomicRmw";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_ATOMICSWAP: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicSwap>(CN);
        Kind = 0u; Addr = A->Addr; Val = A->Value; OpName = "AtomicSwap"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHADD: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchAdd>(CN);
        Kind = 1u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchAdd"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHSUB: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchSub>(CN);
        Kind = 2u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchSub"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHAND: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchAnd>(CN);
        Kind = 3u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchAnd"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHOR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchOr>(CN);
        Kind = 4u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchOr"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHXOR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchXor>(CN);
        Kind = 5u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchXor"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHCLR: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchCLR>(CN);
        Kind = 6u; Addr = A->Addr; Val = A->Value; OpName = "AtomicFetchCLR"; break;
      }
      case FEXCore::IR::IROps::OP_ATOMICFETCHNEG: {
        const auto* A = IR.GetOp<FEXCore::IR::IROp_AtomicFetchNeg>(CN);
        Kind = 7u; Addr = A->Addr; HasVal = false; OpName = "AtomicFetchNeg"; break;
      }
      default:
        return Reject(Input.EntryRIP, "unsupported_atomic_op", OpName);
      }
      std::optional<uint8_t> Base = ResolveSsaSlot(Addr);
      if (!Base) {
        const auto AddrC = TryResolveConst(IR, Addr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "unsupported_atomic_addr", OpName);
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      uint8_t Fm = static_cast<uint8_t>(Kind << 4);
      uint8_t Src2Slot = 0u;
      uint64_t ImmVal = 0u;
      if (HasVal) {
        if (const auto ValSlot = ResolveSsaSlot(Val)) {
          Src2Slot = *ValSlot;
        } else if (const auto ValC = TryResolveConst(IR, Val, Input.EntryRIP)) {
          Fm |= kCir3FlagImmMode;
          ImmVal = ValC->Value & WidthMask(*W);
        } else {
          return Reject(Input.EntryRIP, "unsupported_atomic_value", OpName);
        }
      }
      if (TotalStores >= kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 3u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", OpName); }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
      if (const char* E = Emit(Cir3Op::AtomicRmw, *W, *Dst, *Base, Src2Slot, Fm, ImmVal); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      ++TotalStores;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_CAS: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "CAS");
      }
      const auto* C = IR.GetOp<FEXCore::IR::IROp_CAS>(CN);
      const auto W = MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_cas_operand", "CAS");
      std::optional<uint8_t> Base = ResolveSsaSlot(C->Addr);
      if (!Base) {
        const auto AddrC = TryResolveConst(IR, C->Addr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "unsupported_cas_operand", "CAS");
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", "CAS");
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, "CAS");
        }
      }
      std::optional<uint8_t> ExpSlot = ResolveSsaSlot(C->Expected);
      if (!ExpSlot) {
        const auto ExpC = TryResolveConst(IR, C->Expected, Input.EntryRIP);
        if (!ExpC) return Reject(Input.EntryRIP, "unsupported_cas_expected", "CAS");
        ExpSlot = AllocRawTemp();
        if (!ExpSlot) return Reject(Input.EntryRIP, "temp_slot_overflow", "CAS");
        const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
        if (const char* E = Emit(Cir3Op::Const, CW, *ExpSlot, 0u, 0u, kCir3FlagImmMode, ExpC->Value & WidthMask(*W)); E) {
          return Reject(Input.EntryRIP, E, "CAS");
        }
      }
      uint8_t Fm = 0u;
      uint8_t DesSlot = 0u;
      uint64_t ImmVal = 0u;
      if (const auto DS = ResolveSsaSlot(C->Desired)) {
        DesSlot = *DS;
      } else if (const auto DC = TryResolveConst(IR, C->Desired, Input.EntryRIP)) {
        Fm = kCir3FlagImmMode;
        ImmVal = DC->Value & WidthMask(*W);
      } else {
        return Reject(Input.EntryRIP, "unsupported_cas_desired", "CAS");
      }
      if (TotalStores >= kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 3u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "CAS"); }
      const auto Dst = AllocSsaTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "CAS");
      if (const char* E = Emit(Cir3Op::Cas, *W, *Dst, *Base, DesSlot, Fm, ImmVal, static_cast<uint16_t>(*ExpSlot)); E) {
        return Reject(Input.EntryRIP, E, "CAS");
      }
      ++TotalStores;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_DIV:
    case FEXCore::IR::IROps::OP_UDIV: {
      const bool IsSigned = (IROp->Op == FEXCore::IR::IROps::OP_DIV);
      const char* OpName = IsSigned ? "Div" : "UDiv";
      const auto W = IsSigned ? AluSizeToWidth(IROp->Size) : MemSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_div_width", OpName);
      const auto LowerW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Lower : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Lower;
      const auto UpperW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Upper : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Upper;
      const auto DivW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->Divisor : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->Divisor;
      const auto OutQW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->OutQuotient : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->OutQuotient;
      const auto OutRW = IsSigned ? IR.GetOp<FEXCore::IR::IROp_Div>(CN)->OutRemainder : IR.GetOp<FEXCore::IR::IROp_UDiv>(CN)->OutRemainder;
      const auto LowerSlot = ResolveSsaSlot(LowerW);
      if (!LowerSlot) return Reject(Input.EntryRIP, "unsupported_div_lower", OpName);
      bool HasUpper = false;
      uint16_t UpRsv = 0u;
      if (!UpperW.IsInvalid()) {
        const auto UpC = TryResolveConst(IR, UpperW, Input.EntryRIP);
        const auto UpS = ResolveSsaSlot(UpperW);
        bool UpperOk = false;
        if (!IsSigned) {
          if (UpC && (UpC->Value & WidthMask(*W)) == 0u) {
            UpperOk = true;
          } else if (UpS) {
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(*UpS);
            UpperOk = true;
          } else if (UpC) {
            const auto UpTmp = AllocRawTemp();
            if (!UpTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
            const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
            if (const char* E = Emit(Cir3Op::Const, CW, *UpTmp, 0u, 0u, kCir3FlagImmMode, UpC->Value & WidthMask(*W)); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(*UpTmp);
            UpperOk = true;
          }
        } else {
          uint8_t LoOrig = *LowerSlot;
          if (const auto LoId = NodeIdOf(LowerW)) {
            if (const uint8_t* Bg = NodeBaseGpr.Find(*LoId)) LoOrig = *Bg;
          }
          if (const auto UpId = NodeIdOf(UpperW)) {
            if (const SignExtInfo* Se = NodeSignExt.Find(*UpId);
                Se && Se->Width == *W && (Se->SrcSlot == *LowerSlot || Se->SrcSlot == LoOrig)) {
              UpperOk = true;
            }
          }
          if (!UpperOk && UpS) {
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(*UpS);
            UpperOk = true;
          } else if (!UpperOk && UpC) {
            const auto UpTmp = AllocRawTemp();
            if (!UpTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
            const uint8_t CW = (*W < 4u) ? uint8_t{4u} : *W;
            if (const char* E = Emit(Cir3Op::Const, CW, *UpTmp, 0u, 0u, kCir3FlagImmMode, UpC->Value & WidthMask(*W)); E) {
              return Reject(Input.EntryRIP, E, OpName);
            }
            HasUpper = true;
            UpRsv = static_cast<uint16_t>(*UpTmp);
            UpperOk = true;
          }
        }
        if (!UpperOk) return Reject(Input.EntryRIP, "unsupported_div_upper", OpName);
      }
      if (!IsSigned && *W < 4u && !HasUpper) {
        const auto UpTmp = AllocRawTemp();
        if (!UpTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::Const, 4u, *UpTmp, 0u, 0u, kCir3FlagImmMode, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        HasUpper = true;
        UpRsv = static_cast<uint16_t>(*UpTmp);
      }
      const auto QSlot = OutQW.IsInvalid() ? std::optional<uint8_t>{}
                       : (OutQW.IsImmediate() ? std::optional<uint8_t>{} : AllocSsaTemp(IR.GetNode(OutQW)));
      const auto RSlot = OutRW.IsInvalid() ? std::optional<uint8_t>{}
                       : (OutRW.IsImmediate() ? std::optional<uint8_t>{} : AllocSsaTemp(IR.GetNode(OutRW)));
      if (!QSlot && !RSlot) return Reject(Input.EntryRIP, "unsupported_div_dst", OpName);
      if (QSlot && RSlot && *QSlot == *RSlot) return Reject(Input.EntryRIP, "unsupported_div_alias", OpName);
      const uint8_t BaseFm = static_cast<uint8_t>((IsSigned ? 0x20u : 0x00u) | (HasUpper ? 0x80u : 0x00u));
      const auto DivC = TryResolveConst(IR, DivW, Input.EntryRIP);
      const auto DivSlot = DivC ? std::optional<uint8_t>{} : ResolveSsaSlot(DivW);
      if (!DivC && !DivSlot) return Reject(Input.EntryRIP, "unsupported_div_divisor", OpName);
      const uint8_t FmQ = static_cast<uint8_t>(BaseFm | (DivC ? kCir3FlagImmMode : 0u));
      const uint8_t FmR = static_cast<uint8_t>(BaseFm | 0x40u | (DivC ? kCir3FlagImmMode : 0u));
      const uint8_t S2 = DivC ? 0u : *DivSlot;
      const uint64_t Imm = DivC ? (DivC->Value & WidthMask(*W)) : 0u;
      if (QSlot && RSlot) {
        const auto ScratchQ = AllocRawTemp();
        if (!ScratchQ) return Reject(Input.EntryRIP, "temp_slot_overflow", OpName);
        if (const char* E = Emit(Cir3Op::DivRem, *W, *ScratchQ, *LowerSlot, S2, FmQ, Imm, UpRsv); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        if (const char* E = Emit(Cir3Op::DivRem, *W, *RSlot, *LowerSlot, S2, FmR, Imm, UpRsv); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
        const uint8_t CopyW = (*W < 4u) ? uint8_t{4u} : *W;
        if (const char* E = Emit(Cir3Op::Copy, CopyW, *QSlot, *ScratchQ, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else if (QSlot) {
        if (const char* E = Emit(Cir3Op::DivRem, *W, *QSlot, *LowerSlot, S2, FmQ, Imm, UpRsv); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      } else {
        if (const char* E = Emit(Cir3Op::DivRem, *W, *RSlot, *LowerSlot, S2, FmR, Imm, UpRsv); E) {
          return Reject(Input.EntryRIP, E, OpName);
        }
      }
      if (QSlot) GprSlotPinned[*QSlot] = 1u;
      if (RSlot) GprSlotPinned[*RSlot] = 1u;
      break;
    }

    case FEXCore::IR::IROps::OP_CASPAIR: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "CASPair");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_CASPair>(CN);
      const uint8_t W = (IROp->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u}
                      : (IROp->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u} : uint8_t{0u};
      if (W == 0u || IROp->Size != IROp->ElementSize) {
        return Reject(Input.EntryRIP, "unsupported_caspair_width", "CASPair");
      }
      const auto Base = ResolveSsaSlot(P->Addr);
      if (!Base) return Reject(Input.EntryRIP, "unsupported_caspair_operand", "CASPair");
      auto ResolveOrConst = [&](FEXCore::IR::OrderedNodeWrapper Node) noexcept -> std::optional<uint8_t> {
        if (const auto S = ResolveSsaSlot(Node)) return S;
        const auto C = TryResolveConst(IR, Node, Input.EntryRIP);
        if (!C) return std::nullopt;
        const auto T = AllocRawTemp();
        if (!T) return std::nullopt;
        if (Emit(Cir3Op::Const, W, *T, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(W))) return std::nullopt;
        return T;
      };
      const auto DesLo = ResolveOrConst(P->DesiredLo);
      const auto DesHi = ResolveOrConst(P->DesiredHi);
      const auto ExpLo = ResolveOrConst(P->ExpectedLo);
      const auto ExpHi = ResolveOrConst(P->ExpectedHi);
      if (!DesLo || !DesHi || !ExpLo || !ExpHi) {
        return Reject(Input.EntryRIP, "unsupported_caspair_operand", "CASPair");
      }
      if (TotalStores + 2u > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 3u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "CASPair"); }
      if (P->OutLo.IsInvalid() || P->OutLo.IsImmediate() || P->OutHi.IsInvalid() || P->OutHi.IsImmediate()) {
        return Reject(Input.EntryRIP, "unsupported_caspair_operand", "CASPair");
      }
      const auto OutLo = AllocSsaTemp(IR.GetNode(P->OutLo));
      const auto OutHi = AllocSsaTemp(IR.GetNode(P->OutHi));
      if (!OutLo || !OutHi || *OutLo == *OutHi) {
        return Reject(Input.EntryRIP, "unsupported_caspair_operand", "CASPair");
      }
      if (const char* E = Emit(Cir3Op::CasPair, W, 0u, *DesLo, *DesHi, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "CASPair");
      }
      const uint16_t Rsv = static_cast<uint16_t>((static_cast<uint16_t>(*ExpLo) << 8) | static_cast<uint16_t>(*ExpHi));
      if (const char* E = Emit(Cir3Op::CasPair, W, *OutLo, *Base, *OutHi, 1u, 0u, Rsv); E) {
        return Reject(Input.EntryRIP, E, "CASPair");
      }
      GprSlotPinned[*OutLo] = 1u;
      GprSlotPinned[*OutHi] = 1u;
      TotalStores += 2u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_LOADMEMPAIR: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_LoadMemPair>(CN);
      const auto Base = ResolveSsaSlot(P->Addr);
      if (!Base) return Reject(Input.EntryRIP, "unsupported_load_operand", "LoadMemPair");
      if (P->Class == FEXCore::IR::RegClass::FPR) {
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u} : uint8_t{0u};
        if (VW == 0u || P->OutValue1.IsInvalid() || P->OutValue1.IsImmediate() ||
            P->OutValue2.IsInvalid() || P->OutValue2.IsImmediate()) {
          return Reject(Input.EntryRIP, "non_gpr_mem_load", "LoadMemPair");
        }
        const auto Xmm1 = AllocVecTemp(IR.GetNode(P->OutValue1));
        const auto Xmm2 = AllocVecTemp(IR.GetNode(P->OutValue2));
        if (!Xmm1 || !Xmm2) return Reject(Input.EntryRIP, "vec_temp_overflow", "LoadMemPair");
        const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
        if (const char* E = Emit(Cir3Op::VecLoad, VW, *Xmm1, *Base, 0u, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff)); E) {
          return Reject(Input.EntryRIP, E, "LoadMemPair");
        }
        if (const char* E = Emit(Cir3Op::VecLoad, VW, *Xmm2, *Base, 0u, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff + static_cast<int64_t>(VW))); E) {
          return Reject(Input.EntryRIP, E, "LoadMemPair");
        }
        break;
      }
      if (P->Class != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_load", "LoadMemPair");
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W || P->OutValue1.IsInvalid() || P->OutValue1.IsImmediate() ||
          P->OutValue2.IsInvalid() || P->OutValue2.IsImmediate()) {
        return Reject(Input.EntryRIP, "unsupported_load_operand", "LoadMemPair");
      }
      const auto Dst1 = AllocSsaTemp(IR.GetNode(P->OutValue1));
      const auto Dst2 = AllocSsaTemp(IR.GetNode(P->OutValue2));
      if (!Dst1 || !Dst2) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadMemPair");
      uint8_t BaseReg = *Base;
      if (*Dst1 == BaseReg) {
        const auto Snap = AllocRawTemp();
        if (!Snap) return Reject(Input.EntryRIP, "temp_slot_overflow", "LoadMemPair");
        if (const char* E = Emit(Cir3Op::Copy, 8u, *Snap, BaseReg, 0u, 0u, 0u); E) {
          return Reject(Input.EntryRIP, E, "LoadMemPair");
        }
        BaseReg = *Snap;
      }
      const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
      if (const char* E = Emit(Cir3Op::Load, *W, *Dst1, BaseReg, 0u, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff)); E) {
        return Reject(Input.EntryRIP, E, "LoadMemPair");
      }
      if (const char* E = Emit(Cir3Op::Load, *W, *Dst2, BaseReg, 0u, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff + static_cast<int64_t>(*W))); E) {
        return Reject(Input.EntryRIP, E, "LoadMemPair");
      }
      GprSlotPinned[*Dst1] = 1u;
      GprSlotPinned[*Dst2] = 1u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_STOREMEMPAIR: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "StoreMemPair");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_StoreMemPair>(CN);
      const auto Base = ResolveSsaSlot(P->Addr);
      if (!Base) return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
      if (P->Class == FEXCore::IR::RegClass::FPR) {
        const uint8_t VW = (IROp->Size == FEXCore::IR::OpSize::i128Bit) ? uint8_t{16u}
                         : (IROp->Size == FEXCore::IR::OpSize::i64Bit)  ? uint8_t{8u} : uint8_t{0u};
        const auto Xmm1 = ResolveVecSlot(P->Value1);
        const auto Xmm2 = ResolveVecSlot(P->Value2);
        if (VW == 0u || !Xmm1 || !Xmm2) return Reject(Input.EntryRIP, "non_gpr_mem_store", "StoreMemPair");
        const uint32_t NParts = (VW == 16u) ? 4u : 2u;
        if (TotalStores + NParts > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 4u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "StoreMemPair"); }
        const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
        if (const char* E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *Xmm1, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff)); E) {
          return Reject(Input.EntryRIP, E, "StoreMemPair");
        }
        if (const char* E = Emit(Cir3Op::VecStore, VW, 0u, *Base, *Xmm2, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff + static_cast<int64_t>(VW))); E) {
          return Reject(Input.EntryRIP, E, "StoreMemPair");
        }
        TotalStores += NParts;
        InvalidateStackTracking();
        break;
      }
      if (P->Class != FEXCore::IR::RegClass::GPR) {
        return Reject(Input.EntryRIP, "non_gpr_mem_store", "StoreMemPair");
      }
      const auto W = AluSizeToWidth(IROp->Size);
      if (!W) return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
      if (TotalStores + 2u > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 4u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "StoreMemPair"); }
      const uint8_t CW = (*W == 8u) ? uint8_t{8u} : uint8_t{4u};
      auto ResolveVal = [&](FEXCore::IR::OrderedNodeWrapper Node) noexcept -> std::optional<uint8_t> {
        if (const auto S = ResolveSsaSlot(Node)) return S;
        const auto C = TryResolveConst(IR, Node, Input.EntryRIP);
        if (!C) return std::nullopt;
        const auto T = AllocRawTemp();
        if (!T) return std::nullopt;
        if (Emit(Cir3Op::Const, CW, *T, 0u, 0u, kCir3FlagImmMode, C->Value & WidthMask(*W))) return std::nullopt;
        return T;
      };
      const auto Val1 = ResolveVal(P->Value1);
      const auto Val2 = ResolveVal(P->Value2);
      if (!Val1 || !Val2) return Reject(Input.EntryRIP, "unsupported_store_operand", "StoreMemPair");
      const int64_t SignedOff = static_cast<int64_t>(static_cast<int32_t>(P->Offset));
      if (const char* E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val1, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff)); E) {
        return Reject(Input.EntryRIP, E, "StoreMemPair");
      }
      if (const char* E = Emit(Cir3Op::Store, *W, 0u, *Base, *Val2, kCir3FlagImmMode, static_cast<uint64_t>(SignedOff + static_cast<int64_t>(*W))); E) {
        return Reject(Input.EntryRIP, E, "StoreMemPair");
      }
      TotalStores += 2u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_PUSHTWO: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "PushTwo");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_PushTwo>(CN);
      if (P->ValueSize != FEXCore::IR::OpSize::i64Bit) {
        return Reject(Input.EntryRIP, "unsupported_pushtwo_width", "PushTwo");
      }
      const auto Addr = ResolveSsaSlot(P->Addr);
      const auto V1 = ResolveSsaSlot(P->Value1);
      const auto V2 = ResolveSsaSlot(P->Value2);
      if (!Addr || !V1 || !V2) return Reject(Input.EntryRIP, "unsupported_pushtwo_shape", "PushTwo");
      if (TotalStores + 2u > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 4u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "PushTwo"); }
      if (const char* E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *V2, kCir3FlagImmMode, static_cast<uint64_t>(-8LL)); E) {
        return Reject(Input.EntryRIP, E, "PushTwo");
      }
      if (const char* E = Emit(Cir3Op::Store, 8u, 0u, *Addr, *V1, kCir3FlagImmMode, static_cast<uint64_t>(-16LL)); E) {
        return Reject(Input.EntryRIP, E, "PushTwo");
      }
      if (const char* E = Emit(Cir3Op::Sub, 8u, *Addr, *Addr, 0u, kCir3FlagImmMode, 16ULL); E) {
        return Reject(Input.EntryRIP, E, "PushTwo");
      }
      GprSlotPinned[*Addr] = 1u;
      TotalStores += 2u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_POPTWO: {
      const auto* P = IR.GetOp<FEXCore::IR::IROp_PopTwo>(CN);
      const uint8_t PW = (P->Size == FEXCore::IR::OpSize::i64Bit) ? uint8_t{8u}
                       : (P->Size == FEXCore::IR::OpSize::i32Bit) ? uint8_t{4u} : uint8_t{0u};
      if (PW == 0u || P->OutValue1.IsInvalid() || P->OutValue1.IsImmediate() ||
          P->OutValue2.IsInvalid() || P->OutValue2.IsImmediate()) {
        return Reject(Input.EntryRIP, "unsupported_poptwo_width", "PopTwo");
      }
      const auto Addr = ResolveSsaSlot(P->InoutAddr);
      const auto Out1 = AllocSsaTemp(IR.GetNode(P->OutValue1));
      const auto Out2 = AllocSsaTemp(IR.GetNode(P->OutValue2));
      if (!Addr || !Out1 || !Out2 || *Out1 == *Addr || *Out2 == *Addr) {
        return Reject(Input.EntryRIP, "unsupported_poptwo_shape", "PopTwo");
      }
      if (const char* E = Emit(Cir3Op::Load, PW, *Out1, *Addr, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "PopTwo");
      }
      if (const char* E = Emit(Cir3Op::Load, PW, *Out2, *Addr, 0u, kCir3FlagImmMode, static_cast<uint64_t>(PW)); E) {
        return Reject(Input.EntryRIP, E, "PopTwo");
      }
      if (const char* E = Emit(Cir3Op::Add, 8u, *Addr, *Addr, 0u, kCir3FlagImmMode, static_cast<uint64_t>(PW) * 2u); E) {
        return Reject(Input.EntryRIP, E, "PopTwo");
      }
      GprSlotPinned[*Out1] = 1u;
      GprSlotPinned[*Out2] = 1u;
      GprSlotPinned[*Addr] = 1u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_VSDOT4:
    case FEXCore::IR::IROps::OP_VUSDOT4: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || IROp->ElementSize != FEXCore::IR::OpSize::i32Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_dot", "VDot4");
      }
      const bool IsU = (IROp->Op == FEXCore::IR::IROps::OP_VUSDOT4);
      const auto V1 = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Vector1 : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Vector1;
      const auto V2 = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Vector2 : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Vector2;
      const auto Acc = IsU ? IR.GetOp<FEXCore::IR::IROp_VUSDot4>(CN)->Acc : IR.GetOp<FEXCore::IR::IROp_VSDot4>(CN)->Acc;
      const auto S1 = ResolveVecSlot(V1);
      const auto S2 = ResolveVecSlot(V2);
      const auto SAcc = ResolveVecSlot(Acc);
      if (!S1 || !S2 || !SAcc) return Reject(Input.EntryRIP, "undef_vec_operand", IsU ? "VUSDot4" : "VSDot4");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsU ? "VUSDot4" : "VSDot4");
      if (const char* E = Emit(Cir3Op::VecBsl, 16u, *Dst, *S1, *S2, IsU ? 10u : 9u, 0u, *SAcc); E) {
        return Reject(Input.EntryRIP, E, IsU ? "VUSDot4" : "VSDot4");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VLOADNONTEMPORAL:
    case FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_load", "VLoadNonTemporal");
      }
      const bool IsW = (IROp->Op == FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL);
      const auto Addr = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->Addr
                            : IR.GetOp<FEXCore::IR::IROp_VLoadNonTemporal>(CN)->Addr;
      const int64_t Off = IsW ? static_cast<int64_t>(IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->Offset)
                              : static_cast<int64_t>(IR.GetOp<FEXCore::IR::IROp_VLoadNonTemporal>(CN)->Offset);
      if (IsW) {
        const auto ReqAlign = IR.GetOp<FEXCore::IR::IROp_WasmVLoadNonTemporal>(CN)->RequiredAlignment;
        if (ReqAlign != 16u && ReqAlign != 32u) {
          return Reject(Input.EntryRIP, "unsupported_vec_nt_load_align", "WasmVLoadNonTemporal");
        }
      }
      const auto Base = ResolveSsaSlot(Addr);
      if (!Base) return Reject(Input.EntryRIP, "unsupported_vec_nt_load", "VLoadNonTemporal");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VLoadNonTemporal");
      const uint8_t Fm = (Off != 0) ? kCir3FlagImmMode : uint8_t{0u};
      if (const char* E = Emit(Cir3Op::VecLoad, 16u, *Dst, *Base, 0u, Fm, static_cast<uint64_t>(Off)); E) {
        return Reject(Input.EntryRIP, E, "VLoadNonTemporal");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSTORENONTEMPORAL: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "VStoreNonTemporal");
      }
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_store", "VStoreNonTemporal");
      }
      if (TotalStores + 2u > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 4u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "VStoreNonTemporal"); }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporal>(CN);
      const auto Base = ResolveSsaSlot(V->Addr);
      const auto Val = ResolveVecSlot(V->Value);
      if (!Base || !Val) return Reject(Input.EntryRIP, "unsupported_vec_nt_store", "VStoreNonTemporal");
      const uint8_t Fm = (V->Offset != 0) ? kCir3FlagImmMode : uint8_t{0u};
      if (const char* E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *Val, Fm, static_cast<uint64_t>(static_cast<int64_t>(V->Offset))); E) {
        return Reject(Input.EntryRIP, E, "VStoreNonTemporal");
      }
      TotalStores += 2u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "VStoreNonTemporalPair");
      }
      if (TotalStores + 4u > kCir3MaxStores) { if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 4u; return Reject(Input.EntryRIP, "multiple_stores_unsupported", "VStoreNonTemporalPair"); }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreNonTemporalPair>(CN);
      const auto Base = ResolveSsaSlot(V->Addr);
      const auto ValLo = ResolveVecSlot(V->ValueLow);
      const auto ValHi = ResolveVecSlot(V->ValueHigh);
      if (!Base || !ValLo || !ValHi) {
        return Reject(Input.EntryRIP, "unsupported_vec_nt_store_pair", "VStoreNonTemporalPair");
      }
      const int64_t OffLo = static_cast<int64_t>(V->Offset);
      const int64_t OffHi = OffLo + 16;
      if (const char* E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *ValLo, (OffLo != 0) ? kCir3FlagImmMode : uint8_t{0u}, static_cast<uint64_t>(OffLo)); E) {
        return Reject(Input.EntryRIP, E, "VStoreNonTemporalPair");
      }
      if (const char* E = Emit(Cir3Op::VecStore, 16u, 0u, *Base, *ValHi, (OffHi != 0) ? kCir3FlagImmMode : uint8_t{0u}, static_cast<uint64_t>(OffHi)); E) {
        return Reject(Input.EntryRIP, E, "VStoreNonTemporalPair");
      }
      TotalStores += 4u;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_WASMVLOADCONTEXTELEMENT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem", "WasmVLoadContextElement");
      }
      const auto* P = IR.GetOp<FEXCore::IR::IROp_WasmVLoadContextElement>(CN);
      const auto SrcV = ResolveVecSlot(P->DstSrc);
      const auto IdxC = TryResolveConst(IR, P->ContextIndex, Input.EntryRIP);
      if (!SrcV || !IdxC || P->Lane >= (16u / *EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem", "WasmVLoadContextElement");
      }
      const uint64_t CtxOff = IdxC->Value * static_cast<uint64_t>(P->Stride);
      uint8_t Fm = 0xffu;
      uint8_t FieldW = *EW;
      bool MaskByte = false;
      if (*EW == 8u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.fs_cached))) {
        Fm = 1u;
      } else if (*EW == 8u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.gs_cached))) {
        Fm = 2u;
      } else if (*EW == 4u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr))) {
        Fm = 3u;
      } else if (*EW == 2u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.FCW))) {
        Fm = 4u;
      } else if (*EW == 1u && CtxOff == static_cast<uint64_t>(offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW))) {
        Fm = 5u; FieldW = 2u; MaskByte = true;
      } else {
        return Reject(Input.EntryRIP, "unsupported_vec_load_ctx_elem_offset", "WasmVLoadContextElement");
      }
      const auto Tmp = AllocRawTemp();
      const auto Dst = AllocVecTemp(CN);
      if (!Tmp || !Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "WasmVLoadContextElement");
      if (const char* E = Emit(Cir3Op::LoadCtxField, FieldW, *Tmp, 0u, 0u, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, "WasmVLoadContextElement");
      }
      if (MaskByte) {
        if (const char* E = Emit(Cir3Op::And, 4u, *Tmp, *Tmp, 0u, kCir3FlagImmMode, 0xffu); E) {
          return Reject(Input.EntryRIP, E, "WasmVLoadContextElement");
        }
      }
      if (const char* E = Emit(Cir3Op::VecInsertElem, *EW, *Dst, *SrcV, *Tmp, 0u, P->Lane); E) {
        return Reject(Input.EntryRIP, E, "WasmVLoadContextElement");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VLOADVECTORELEMENT:
    case FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT: {
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_elem", "VLoadVectorElement");
      }
      const bool IsW = (IROp->Op == FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT);
      const auto DstSrc = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->DstSrc : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->DstSrc;
      const auto Addr   = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->Addr   : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->Addr;
      const uint8_t Idx = IsW ? IR.GetOp<FEXCore::IR::IROp_WasmVLoadVectorElement>(CN)->Index  : IR.GetOp<FEXCore::IR::IROp_VLoadVectorElement>(CN)->Index;
      const auto SrcV = ResolveVecSlot(DstSrc);
      if (!SrcV || Idx >= (16u / *EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_load_elem", "VLoadVectorElement");
      }
      std::optional<uint8_t> Base = ResolveSsaSlot(Addr);
      if (!Base) {
        const auto AddrC = TryResolveConst(IR, Addr, Input.EntryRIP);
        if (!AddrC) return Reject(Input.EntryRIP, "unsupported_vec_load_elem", "VLoadVectorElement");
        Base = AllocRawTemp();
        if (!Base) return Reject(Input.EntryRIP, "temp_slot_overflow", "VLoadVectorElement");
        if (const char* E = Emit(Cir3Op::Const, 8u, *Base, 0u, 0u, kCir3FlagImmMode, AddrC->Value); E) {
          return Reject(Input.EntryRIP, E, "VLoadVectorElement");
        }
      }
      const auto Tmp = AllocRawTemp();
      const auto Dst = AllocVecTemp(CN);
      if (!Tmp || !Dst) return Reject(Input.EntryRIP, "temp_slot_overflow", "VLoadVectorElement");
      if (const char* E = Emit(Cir3Op::Load, *EW, *Tmp, *Base, 0u, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VLoadVectorElement");
      }
      if (const char* E = Emit(Cir3Op::VecInsertElem, *EW, *Dst, *SrcV, *Tmp, 0u, Idx); E) {
        return Reject(Input.EntryRIP, E, "VLoadVectorElement");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT: {
      if (Input.ReadOnlyMemory) {
        return Reject(Input.EntryRIP, "memory_write_unavailable", "VStoreVectorElement");
      }
      const auto EW = VecMemSizeToWidth(IROp->ElementSize);
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit || !EW || *EW == 16u) {
        return Reject(Input.EntryRIP, "unsupported_vec_store_elem", "VStoreVectorElement");
      }
      if (TotalStores >= kCir3MaxStores) return Reject(Input.EntryRIP, "store_count_overflow", "VStoreVectorElement");
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VStoreVectorElement>(CN);
      const auto SrcV = ResolveVecSlot(V->Value);
      const auto Base = ResolveSsaSlot(V->Addr);
      if (!SrcV || !Base || V->Index >= (16u / *EW)) {
        return Reject(Input.EntryRIP, "unsupported_vec_store_elem", "VStoreVectorElement");
      }
      const auto Tmp = AllocRawTemp();
      if (!Tmp) return Reject(Input.EntryRIP, "temp_slot_overflow", "VStoreVectorElement");
      if (const char* E = Emit(Cir3Op::VecExtractElem, *EW, *Tmp, *SrcV, 0u, 0u, V->Index); E) {
        return Reject(Input.EntryRIP, E, "VStoreVectorElement");
      }
      if (const char* E = Emit(Cir3Op::Store, *EW, 0u, *Base, *Tmp, 0u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VStoreVectorElement");
      }
      ++TotalStores;
      InvalidateStackTracking();
      break;
    }

    case FEXCore::IR::IROps::OP_VTBL2:
    case FEXCore::IR::IROps::OP_VTBX1: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_tri", "VTri");
      }
      const bool IsTbx = (IROp->Op == FEXCore::IR::IROps::OP_VTBX1);
      const auto S1W = IsTbx ? IR.GetOp<FEXCore::IR::IROp_VTBX1>(CN)->VectorSrcDst : IR.GetOp<FEXCore::IR::IROp_VTBL2>(CN)->VectorTable1;
      const auto S2W = IsTbx ? IR.GetOp<FEXCore::IR::IROp_VTBX1>(CN)->VectorTable  : IR.GetOp<FEXCore::IR::IROp_VTBL2>(CN)->VectorTable2;
      const auto S3W = IsTbx ? IR.GetOp<FEXCore::IR::IROp_VTBX1>(CN)->VectorIndices : IR.GetOp<FEXCore::IR::IROp_VTBL2>(CN)->VectorIndices;
      const auto Src1 = ResolveVecSlot(S1W);
      const auto Src2 = ResolveVecSlot(S2W);
      const auto Src3 = ResolveVecSlot(S3W);
      if (!Src1 || !Src2 || !Src3) return Reject(Input.EntryRIP, "undef_vec_operand", IsTbx ? "VTBX1" : "VTBL2");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", IsTbx ? "VTBX1" : "VTBL2");
      if (const char* E = Emit(Cir3Op::VecBsl, 16u, *Dst, *Src1, *Src2, IsTbx ? 8u : 7u, 0u, *Src3); E) {
        return Reject(Input.EntryRIP, E, IsTbx ? "VTBX1" : "VTBL2");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSHA1H: {
      if (IROp->Size != FEXCore::IR::OpSize::i32Bit) {
        return Reject(Input.EntryRIP, "unsupported_sha", "VSha1H");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1H>(CN);
      const auto Src = ResolveVecSlot(V->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VSha1H");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VSha1H");
      if (const char* E = Emit(Cir3Op::VecAluExt, 4u, *Dst, *Src, 0u, 86u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VSha1H");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSHA1SU1:
    case FEXCore::IR::IROps::OP_VSHA256U0:
    case FEXCore::IR::IROps::OP_VSHA256U1: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_sha", "VShaBin");
      }
      uint8_t Fm = 87u;
      FEXCore::IR::OrderedNodeWrapper S1{}, S2{};
      const char* OpName = "VSha1SU1";
      if (IROp->Op == FEXCore::IR::IROps::OP_VSHA1SU1) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1SU1>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 87u; OpName = "VSha1SU1";
      } else if (IROp->Op == FEXCore::IR::IROps::OP_VSHA256U0) {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256U0>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 88u; OpName = "VSha256U0";
      } else {
        const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256U1>(CN); S1 = V->Src1; S2 = V->Src2; Fm = 89u; OpName = "VSha256U1";
      }
      const auto Src1 = ResolveVecSlot(S1);
      const auto Src2 = ResolveVecSlot(S2);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VSHA1C:
    case FEXCore::IR::IROps::OP_VSHA1P:
    case FEXCore::IR::IROps::OP_VSHA1M:
    case FEXCore::IR::IROps::OP_VSHA256H:
    case FEXCore::IR::IROps::OP_VSHA256H2:
    case FEXCore::IR::IROps::OP_WASMSHA256RNDS2: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vec_tri", "VShaTri");
      }
      uint8_t Fm = 1u;
      FEXCore::IR::OrderedNodeWrapper S1{}, S2{}, S3{};
      const char* OpName = "VSha1C";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VSHA1C:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1C>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 1u; OpName = "VSha1C"; break; }
      case FEXCore::IR::IROps::OP_VSHA1P:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1P>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 2u; OpName = "VSha1P"; break; }
      case FEXCore::IR::IROps::OP_VSHA1M:          { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha1M>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 3u; OpName = "VSha1M"; break; }
      case FEXCore::IR::IROps::OP_VSHA256H:        { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256H>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 4u; OpName = "VSha256H"; break; }
      case FEXCore::IR::IROps::OP_VSHA256H2:       { const auto* V = IR.GetOp<FEXCore::IR::IROp_VSha256H2>(CN); S1 = V->Src1; S2 = V->Src2; S3 = V->Src3; Fm = 5u; OpName = "VSha256H2"; break; }
      default:                                     { const auto* V = IR.GetOp<FEXCore::IR::IROp_WasmSHA256RNDS2>(CN); S1 = V->CDGH; S2 = V->ABEF; S3 = V->WK; Fm = 6u; OpName = "WasmSHA256RNDS2"; break; }
      }
      const auto Src1 = ResolveVecSlot(S1);
      const auto Src2 = ResolveVecSlot(S2);
      const auto Src3 = ResolveVecSlot(S3);
      if (!Src1 || !Src2 || !Src3) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecBsl, 16u, *Dst, *Src1, *Src2, Fm, 0u, *Src3); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VAESIMC: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vaes", "VAESImc");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESImc>(CN);
      const auto Src = ResolveVecSlot(V->Vector);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VAESImc");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VAESImc");
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src, 0u, 64u, 0u); E) {
        return Reject(Input.EntryRIP, E, "VAESImc");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VAESENC:
    case FEXCore::IR::IROps::OP_VAESENCLAST:
    case FEXCore::IR::IROps::OP_VAESDEC:
    case FEXCore::IR::IROps::OP_VAESDECLAST: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vaes", "VAES");
      }
      uint8_t Fm = 65u;
      FEXCore::IR::OrderedNodeWrapper State{}, Key{};
      const char* OpName = "VAESEnc";
      switch (IROp->Op) {
      case FEXCore::IR::IROps::OP_VAESENC:     { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESEnc>(CN); State = V->State; Key = V->Key; Fm = 65u; OpName = "VAESEnc"; break; }
      case FEXCore::IR::IROps::OP_VAESENCLAST: { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESEncLast>(CN); State = V->State; Key = V->Key; Fm = 66u; OpName = "VAESEncLast"; break; }
      case FEXCore::IR::IROps::OP_VAESDEC:     { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESDec>(CN); State = V->State; Key = V->Key; Fm = 67u; OpName = "VAESDec"; break; }
      default:                                 { const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESDecLast>(CN); State = V->State; Key = V->Key; Fm = 68u; OpName = "VAESDecLast"; break; }
      }
      const auto Src1 = ResolveVecSlot(State);
      const auto Src2 = ResolveVecSlot(Key);
      if (!Src1 || !Src2) return Reject(Input.EntryRIP, "undef_vec_operand", OpName);
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", OpName);
      if (const char* E = Emit(Cir3Op::VecAluExt, 16u, *Dst, *Src1, *Src2, Fm, 0u); E) {
        return Reject(Input.EntryRIP, E, OpName);
      }
      break;
    }

    case FEXCore::IR::IROps::OP_VAESKEYGENASSIST: {
      if (IROp->Size != FEXCore::IR::OpSize::i128Bit) {
        return Reject(Input.EntryRIP, "unsupported_vaes", "VAESKeyGenAssist");
      }
      const auto* V = IR.GetOp<FEXCore::IR::IROp_VAESKeyGenAssist>(CN);
      const auto Src = ResolveVecSlot(V->Src);
      if (!Src) return Reject(Input.EntryRIP, "undef_vec_operand", "VAESKeyGenAssist");
      const auto Dst = AllocVecTemp(CN);
      if (!Dst) return Reject(Input.EntryRIP, "vec_temp_overflow", "VAESKeyGenAssist");
      if (const char* E = Emit(Cir3Op::VecShiftI, 16u, *Dst, *Src, 0u, 11u, V->RCON); E) {
        return Reject(Input.EntryRIP, E, "VAESKeyGenAssist");
      }
      break;
    }

    case FEXCore::IR::IROps::OP_JUMP: {
      if (!AllowMultiBlock) return Reject(Input.EntryRIP, "unsupported_ir_op", "Jump");
      const auto* J = IR.GetOp<FEXCore::IR::IROp_Jump>(CN);
      const auto TIdx = FindBlockIdx(J->TargetBlock.ID().Value);
      if (!TIdx) return Reject(Input.EntryRIP, "jump_bad_target", "Jump");
      TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
      EdgeFlags = kCir4EdgeFtInternal;
      FallthroughRIP = *TIdx;
      TakenRIP = 0u;
      SawTerm = true;
      break;
    }

    case FEXCore::IR::IROps::OP_CONDJUMP: {
      const auto* CJ = IR.GetOp<FEXCore::IR::IROp_CondJump>(CN);
      std::optional<uint8_t> Jcc;
      bool IsTempPred = false;
      if (CJ->FromNZCV && CJ->Cmp1.IsInvalid() && CJ->Cmp2.IsInvalid()) {
        Jcc = MapCondClassToX86Jcc(CJ->Cond);
      } else if (AllowMultiBlock && !CJ->FromNZCV && CJ->Cond == FEXCore::IR::CondClass::AL) {
        Jcc = std::nullopt;
      } else if (AllowMultiBlock && !CJ->FromNZCV && !CJ->Cmp1.IsInvalid() && !CJ->Cmp2.IsInvalid()) {
        std::optional<uint8_t> CmpReg = ResolveSsaSlot(CJ->Cmp1);
        const auto CmpConst = TryResolveConst(IR, CJ->Cmp2, Input.EntryRIP);
        const auto CmpReg2 = CmpConst ? std::optional<uint8_t>{} : ResolveSsaSlot(CJ->Cmp2);
        const bool IsTst = (CJ->Cond == FEXCore::IR::CondClass::TSTZ || CJ->Cond == FEXCore::IR::CondClass::TSTNZ);
        const auto CW = (IsTst && CJ->CompareSize == FEXCore::IR::OpSize::iInvalid)
                            ? std::optional<uint8_t>{8u}
                            : MemSizeToWidth(CJ->CompareSize);
        if (!CW || (!CmpConst && !CmpReg2)) {
          return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
        }
        const uint64_t WMask = WidthMask(*CW);
        if (!CmpReg) {
          const auto C1C = TryResolveConst(IR, CJ->Cmp1, Input.EntryRIP);
          if (!C1C) return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
          CmpReg = AllocRawTemp();
          if (!CmpReg) return Reject(Input.EntryRIP, "temp_slot_overflow", "CondJump");
          const uint8_t CwEmit = (*CW < 4u) ? uint8_t{4u} : *CW;
          if (const char* E = Emit(Cir3Op::Const, CwEmit, *CmpReg, 0u, 0u, kCir3FlagImmMode,
                                   C1C->Value & WMask); E) {
            return Reject(Input.EntryRIP, E, "CondJump");
          }
        }
        const uint8_t BaseFlags = static_cast<uint8_t>(kCir3FlagWriteNZCV | kCir3FlagDiscardDst);
        if (CmpConst && (CJ->Cond == FEXCore::IR::CondClass::EQ || CJ->Cond == FEXCore::IR::CondClass::NEQ) &&
            (CmpConst->Value & WMask) == 0u && (*CW == 1u || *CW == 2u || *CW == 4u || *CW == 8u)) {
          uint8_t UseReg = *CmpReg;
          const uint8_t EmitW = (*CW < 4u) ? uint8_t{4u} : *CW;
          if (*CW < 4u) {
            const auto MT = AllocRawTemp();
            if (!MT) return Reject(Input.EntryRIP, "temp_slot_overflow", "CondJump");
            if (const char* E = Emit(Cir3Op::And, 4u, *MT, *CmpReg, 0u, kCir3FlagImmMode, WMask); E) {
              return Reject(Input.EntryRIP, E, "CondJump");
            }
            UseReg = *MT;
          }
          if (const char* E = Emit(Cir3Op::And, EmitW, 0u, UseReg, UseReg, BaseFlags, 0u); E) {
            return Reject(Input.EntryRIP, E, "CondJump");
          }
          Jcc = (CJ->Cond == FEXCore::IR::CondClass::EQ) ? uint8_t{4u} : uint8_t{5u};
          IsTempPred = true;
        } else if (CmpConst && IsTst && CmpConst->Value < static_cast<uint64_t>(*CW) * 8u) {
          if (const char* E = Emit(Cir3Op::And, 8u, 0u, *CmpReg, 0u,
                                   static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode), 1ULL << CmpConst->Value); E) {
            return Reject(Input.EntryRIP, E, "CondJump");
          }
          Jcc = (CJ->Cond == FEXCore::IR::CondClass::TSTZ) ? uint8_t{4u} : uint8_t{5u};
          IsTempPred = true;
        } else if (!CmpConst && CmpReg2 && IsTst) {
          uint8_t U1 = *CmpReg;
          uint8_t U2 = *CmpReg2;
          const uint8_t EmitW = (*CW < 4u) ? uint8_t{4u} : *CW;
          if (*CW < 4u) {
            const auto T1 = AllocRawTemp();
            const auto T2 = AllocRawTemp();
            if (!T1 || !T2) return Reject(Input.EntryRIP, "temp_slot_overflow", "CondJump");
            if (const char* E = Emit(Cir3Op::And, 4u, *T1, *CmpReg, 0u, kCir3FlagImmMode, WMask); E) {
              return Reject(Input.EntryRIP, E, "CondJump");
            }
            if (const char* E = Emit(Cir3Op::And, 4u, *T2, *CmpReg2, 0u, kCir3FlagImmMode, WMask); E) {
              return Reject(Input.EntryRIP, E, "CondJump");
            }
            U1 = *T1;
            U2 = *T2;
          }
          if (const char* E = Emit(Cir3Op::And, EmitW, 0u, U1, U2, BaseFlags, 0u); E) {
            return Reject(Input.EntryRIP, E, "CondJump");
          }
          Jcc = (CJ->Cond == FEXCore::IR::CondClass::TSTZ) ? uint8_t{4u} : uint8_t{5u};
          IsTempPred = true;
        } else if (const auto MappedJcc = static_cast<uint8_t>(CJ->Cond) < 16u
                                              ? MapCondClassToX86Jcc(CJ->Cond)
                                              : std::optional<uint8_t>{};
                   MappedJcc && *MappedJcc != 10u && *MappedJcc != 11u) {
          const uint8_t J = *MappedJcc;
          if (*CW == 4u || *CW == 8u) {
            if (CmpConst) {
              if (const char* E = Emit(Cir3Op::Sub, *CW, 0u, *CmpReg, 0u,
                                       static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode),
                                       CmpConst->Value & WMask); E) {
                return Reject(Input.EntryRIP, E, "CondJump");
              }
            } else {
              if (const char* E = Emit(Cir3Op::Sub, *CW, 0u, *CmpReg, *CmpReg2, BaseFlags, 0u); E) {
                return Reject(Input.EntryRIP, E, "CondJump");
              }
            }
          } else {
            // Exact 1B/2B comparison via 32-bit Sub temp_pred:
            //   Signed (SLT/SGE/SLE/SGT): sign-extend both to 32-bit (OF=0 guaranteed).
            //   Sign/Overflow (MI/PL/VS/VC): shift both left to top of 32-bit word.
            //   Unsigned/Eq (EQ/NEQ/ULT/UGE/ULE/UGT): zero-extend both to 32-bit.
            const bool IsSigned = (J >= 12u && J <= 15u);
            const bool IsShiftTop = (J == 0u || J == 1u || J == 8u || J == 9u);
            const uint32_t Bits = static_cast<uint32_t>(*CW) * 8u;
            const uint32_t ShiftTop = 32u - Bits;
            auto PrepReg = [&](uint8_t Src, uint8_t& Out) -> const char* {
              const auto T = AllocRawTemp();
              if (!T) return "temp_slot_overflow";
              if (IsSigned) {
                if (const char* E = Emit(Cir3Op::Bfe, 4u, *T, Src, 0u,
                                         static_cast<uint8_t>(kCir3FlagImmMode | kCir3FlagSignExtend),
                                         static_cast<uint64_t>(Bits)); E) return E;
              } else if (IsShiftTop) {
                if (const char* E = Emit(Cir3Op::Shl, 4u, *T, Src, 0u, kCir3FlagImmMode,
                                         static_cast<uint64_t>(ShiftTop)); E) return E;
              } else {
                if (const char* E = Emit(Cir3Op::And, 4u, *T, Src, 0u, kCir3FlagImmMode, WMask); E) return E;
              }
              Out = *T;
              return nullptr;
            };
            auto PrepConst = [&](uint64_t V) noexcept -> uint64_t {
              const uint64_t M = V & WMask;
              if (IsSigned) {
                return static_cast<uint64_t>(static_cast<uint32_t>(
                    static_cast<int32_t>((static_cast<int64_t>(M) << (64u - Bits)) >> (64u - Bits))));
              }
              if (IsShiftTop) {
                return (M << ShiftTop) & 0xffff'ffffULL;
              }
              return M;
            };
            uint8_t U1 = 0u;
            if (const char* E = PrepReg(*CmpReg, U1); E) return Reject(Input.EntryRIP, E, "CondJump");
            if (CmpConst) {
              if (const char* E = Emit(Cir3Op::Sub, 4u, 0u, U1, 0u,
                                       static_cast<uint8_t>(BaseFlags | kCir3FlagImmMode),
                                       PrepConst(CmpConst->Value)); E) {
                return Reject(Input.EntryRIP, E, "CondJump");
              }
            } else {
              uint8_t U2 = 0u;
              if (const char* E = PrepReg(*CmpReg2, U2); E) return Reject(Input.EntryRIP, E, "CondJump");
              if (const char* E = Emit(Cir3Op::Sub, 4u, 0u, U1, U2, BaseFlags, 0u); E) {
                return Reject(Input.EntryRIP, E, "CondJump");
              }
            }
          }
          Jcc = J;
          IsTempPred = true;
        } else {
          return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
        }
      } else {
        // CIR3 has no kCir4EdgeTempPred flag; emitting And/Sub with WriteNZCV
        // would clobber live architectural NZCV/PF/AF on jrcxz/jecxz/cbz/tbz.
        return Reject(Input.EntryRIP, "condjump_non_nzcv", "CondJump");
      }
      if (!Jcc && CJ->Cond == FEXCore::IR::CondClass::AL) {
        if (AllowMultiBlock) {
          const auto TIdx = FindBlockIdx(CJ->TrueBlock.ID().Value);
          if (!TIdx) return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
          TermKind = static_cast<uint8_t>(Cir3TermKind::StraightLine);
          EdgeFlags = kCir4EdgeFtInternal;
          FallthroughRIP = *TIdx;
          TakenRIP = 0u;
          SawTerm = true;
          break;
        }
        return Reject(Input.EntryRIP, "condjump_bad_cond", "CondJump");
      }
      if (!Jcc) return Reject(Input.EntryRIP, "condjump_bad_cond", "CondJump");
      if (CJ->TrueBlock.IsInvalid() || CJ->FalseBlock.IsInvalid()) {
        return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
      }
      if (AllowMultiBlock) {
        const auto TIdx = FindBlockIdx(CJ->TrueBlock.ID().Value);
        const auto FIdx = FindBlockIdx(CJ->FalseBlock.ID().Value);
        if (!TIdx || !FIdx) return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
        TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJcc);
        CondKind = *Jcc;
        EdgeFlags = static_cast<uint8_t>(kCir4EdgeFtInternal | kCir4EdgeTkInternal |
                                         (IsTempPred ? kCir4EdgeTempPred : 0u));
        FallthroughRIP = *FIdx;
        TakenRIP = *TIdx;
        SawTerm = true;
        break;
      }
      if (BlockCount != 3u) return Reject(Input.EntryRIP, "condjump_bad_block_count", "CondJump");
      const auto TN = FindBlock(CJ->TrueBlock.ID().Value);
      const auto FN = FindBlock(CJ->FalseBlock.ID().Value);
      if (!TN || !FN || *TN == Blocks[0].Node || *FN == Blocks[0].Node) {
        return Reject(Input.EntryRIP, "condjump_bad_target", "CondJump");
      }
      const auto TR = TryParseExitStubBlock(IR, *TN, Input.EntryRIP, GuestInsns);
      const auto FR = TryParseExitStubBlock(IR, *FN, Input.EntryRIP, GuestInsns);
      if (!TR || !FR) return Reject(Input.EntryRIP, "condjump_non_stub_target", "CondJump");
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJcc);
      CondKind = *Jcc;
      TakenRIP = *TR;
      FallthroughRIP = *FR;
      SawTerm = true;
      break;
    }

    case FEXCore::IR::IROps::OP_EXITFUNCTION: {
      if (!AllowMultiBlock && BlockCount != 1u) return Reject(Input.EntryRIP, "exit_in_multiblock", "ExitFunction");
      const auto* E = IR.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
      if (E->PatchSiteAddress != 0 || E->PatchSiteSize != 0 ||
          (!E->CallReturnBlock.IsInvalid() && !(AllowMultiBlock && E->Hint == FEXCore::IR::BranchHint::Call))) {
        return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
      }
      if (E->Hint != FEXCore::IR::BranchHint::Call && !E->CallReturnAddress.IsInvalid()) {
        return Reject(Input.EntryRIP, "patchable_exit_unsupported", "ExitFunction");
      }

      if (E->Hint == FEXCore::IR::BranchHint::Call) {
        if (Input.ReadOnlyMemory) {
          return Reject(Input.EntryRIP, "memory_write_unavailable", "ExitFunction");
        }
        const auto Target = TryResolveConst(IR, E->NewRIP, Input.EntryRIP);
        if (!LastPush || !LastPush->IsCallRetAddr ||
            LastPush->ValIsRsp || !IsCanonicalRIP(LastPush->RetAddr) ||
            TotalStores == 0u || TotalStores > kCir3MaxStores ||
            LastPush->StoreRecIdx >= Records.size() || LastPush->SubRecIdx >= Records.size()) {
          return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        }
        if (!E->CallReturnAddress.IsInvalid()) {
          const auto ExplicitRet = TryResolveConst(IR, E->CallReturnAddress, Input.EntryRIP);
          if (!ExplicitRet || ExplicitRet->Value != LastPush->RetAddr) {
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
        }
        if (!Target) {
          // Proven indirect CALL (call *%rax, call *%rsp, call *(%rsp), call *8(%rdi)):
          // keep the explicit Store(RSP-8, RetAddr) + Sub(RSP, 8) in Records so
          // ColdIR2BExecute.c probes stack writability in Phase 2 and rolls back
          // RIP/RSP/GPRs/flags with zero partial writes on #PF, then exit via IndirectJmp.
          if (PendingStoreRip) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
          const bool RspUpdated = (LastPush->PushDstSlot == kGuestRspSlot) || LastPush->RspCopyRecIdx.has_value();
          if (!RspUpdated) {
            // IndirectJmp does not implicitly decrement RSP; require explicit RSP = OldRsp - 8 writeback.
            return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          }
          auto TargetSlot = ResolveSsaSlot(E->NewRIP);
          if (!TargetSlot) return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
          const size_t PushStart = std::min(LastPush->StoreRecIdx, LastPush->SubRecIdx);
          bool OverwrittenInPushTail = false;
          for (size_t k = PushStart; k < Records.Count; ++k) {
            if (RecWritesGprSlot(Records.Data[k], *TargetSlot)) {
              OverwrittenInPushTail = true;
              break;
            }
          }
          if (OverwrittenInPushTail) {
            if (*TargetSlot != kGuestRspSlot || Records.Count >= kCir3PreCompactCap) {
              return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
            }
            const auto SaveTmp = AllocRawTemp();
            if (!SaveTmp) return Reject(Input.EntryRIP, "temp_slot_overflow", "ExitFunction");
            CurOpScratchMask &= ~(1ULL << *SaveTmp);
            GprSlotPinned[*SaveTmp] = 1u;
            for (size_t k = Records.Count; k > PushStart; --k) {
              Records.Data[k] = Records.Data[k - 1u];
            }
            Cir3Record SaveRec{};
            SaveRec.Op = static_cast<uint8_t>(Cir3Op::Copy);
            SaveRec.Width = 8u;
            SaveRec.Dst = *SaveTmp;
            SaveRec.Src = kGuestRspSlot;
            Records.Data[PushStart] = SaveRec;
            ++Records.Count;
            AnyTempDst = true;
            TargetSlot = SaveTmp;
          }
          TermKind = static_cast<uint8_t>(Cir3TermKind::IndirectJmp);
          CondKind = *TargetSlot;
          FallthroughRIP = 0u;
          TakenRIP = 0u;
          EdgeFlags = 0u;
          SawTerm = true;
          break;
        }
        if (!IsCanonicalRIP(Target->Value)) {
          return Reject(Input.EntryRIP, "unsupported_call_exit", "ExitFunction");
        }
        const size_t TailStart = std::max(LastPush->StoreRecIdx, LastPush->SubRecIdx) + 1u;
        size_t DropIdxs[5]{};
        size_t DropCount = 0u;
        DropIdxs[DropCount++] = LastPush->StoreRecIdx;
        DropIdxs[DropCount++] = LastPush->SubRecIdx;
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
        DropRecordIndices(Records, DropIdxs, DropCount);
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
        size_t DropIdxs[3]{};
        size_t DropCount = 0u;
        DropIdxs[DropCount++] = LastPop->LoadRecIdx;
        DropIdxs[DropCount++] = LastPop->AddRecIdx;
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
        DropRecordIndices(Records, DropIdxs, DropCount);
        TermKind = static_cast<uint8_t>(Cir3TermKind::Ret);
        FallthroughRIP = AllowMultiBlock ? Input.EntryRIP : 0u;
        TakenRIP = 0u;
        EdgeFlags = 0u;
        SawTerm = true;
        break;
      }

      if (E->Hint != FEXCore::IR::BranchHint::None) {
        return Reject(Input.EntryRIP, "unsupported_exit_hint", "ExitFunction");
      }
      const auto Target = TryResolveConst(IR, E->NewRIP, Input.EntryRIP);
      if (!Target) {
        if (PendingStoreRip) {
          return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        }
        const auto TargetSlot = ResolveSsaSlot(E->NewRIP);
        if (!TargetSlot) {
          return Reject(Input.EntryRIP, "indirect_exit_unsupported", "ExitFunction");
        }
        TermKind = static_cast<uint8_t>(Cir3TermKind::IndirectJmp);
        CondKind = *TargetSlot;
        FallthroughRIP = 0u;
        TakenRIP = 0u;
        EdgeFlags = 0u;
        SawTerm = true;
        break;
      }
      if (!IsCanonicalRIP(Target->Value)) return Reject(Input.EntryRIP, "non_canonical_exit_rip", "ExitFunction");
      if (PendingStoreRip) {
        if (*PendingStoreRip != Target->Value) return Reject(Input.EntryRIP, "mismatched_store_rip", "ExitFunction");
        PendingStoreRip.reset();
      }
      TermKind = static_cast<uint8_t>(Cir3TermKind::DirectJmp);
      FallthroughRIP = AllowMultiBlock ? Target->Value : 0u;
      TakenRIP = Target->Value;
      EdgeFlags = 0u;
      SawTerm = true;
      break;
    }

    default:
      return Reject(Input.EntryRIP, "unsupported_ir_op", FEXCore::IR::GetName(IROp->Op));
    }

    if (CanRecycle) {
      if (FreeGprTempMask != ~0x0000'0000'0000'ffffULL || FreeVecTempMask != 0xffu) {
        const uint8_t NArg = FEXCore::IR::GetArgs(IROp->Op);
        for (uint8_t A = 0u; A < NArg; ++A) {
          const auto& Arg = IROp->Args[A];
          if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
            const uint32_t ArgId = Arg.ID().Value;
            if (ArgId < kMaxFastSSA && GetLastUse(ArgId) == CurOpIdx) {
              TryRecycleId(ArgId);
            }
          }
        }
        const uint32_t DefId = IR.GetID(CN).Value;
        if (DefId < kMaxFastSSA && GetLastUse(DefId) == 0u) {
          TryRecycleId(DefId);
        }
      }
    }
    if (CurOpScratchMask != 0ULL) ReclaimCurOpScratch();
  }
  if (CurOpScratchMask != 0ULL) ReclaimCurOpScratch();

  if (PendingStoreRip) return Reject(Input.EntryRIP, "dangling_store_rip");
  if (!SawTerm) return Reject(Input.EntryRIP, "missing_terminator");
  const uint32_t EffInsns = AllowMultiBlock ? GuestInsns
                                            : ((Input.ExpectedGuestInsns > 0u) ? Input.ExpectedGuestInsns : GuestInsns);
  if constexpr (!AllowMultiBlock) {
    if (EffInsns < kCir3MinGuestInsns || EffInsns > kCir3MaxGuestInsns) {
      return Reject(Input.EntryRIP, "guest_insn_count_invalid");
    }
  }

  const uint64_t TPass20 = ProfNowNs(Prof);
  if (Prof) Prof->Pass1LowerNs += TPass20 - TPass10;
  // Stack-only Pass 1: exact StorePF/StoreAF fusion onto Add/Sub/AdcSbb + CarryInvert pair cancel.
  // For CIR4 blocks with kCir4EdgeTempPred, strictly exclude the trailing predicate record.
  const size_t PassEndInit = (AllowMultiBlock && (EdgeFlags & kCir4EdgeTempPred) != 0u && Records.Count > 0u)
                                 ? (Records.Count - 1u)
                                 : Records.Count;
  if (PassEndInit > 1u && (AnyStorePfOrAf || AnyCarryInvert)) {
    auto RecWritesPf = [](const Cir3Record& R) noexcept -> bool {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::StorePf || Op == Cir3Op::ShiftFlags) return true;
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
          Op == Cir3Op::Or || Op == Cir3Op::Xor || Op == Cir3Op::AdcSbb ||
          Op == Cir3Op::Shl || Op == Cir3Op::Shr || Op == Cir3Op::Sar) {
        return (R.FlagsMode & kCir3FlagWritePF) != 0u;
      }
      return false;
    };
    auto RecReadsPf = [](const Cir3Record& R) noexcept -> bool {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      return Op == Cir3Op::LoadPf || Op == Cir3Op::Select ||
             Op == Cir3Op::SelectCc || Op == Cir3Op::ShiftFlags;
    };
    auto RecWritesAf = [](const Cir3Record& R) noexcept -> bool {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::StoreAf) return true;
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::AdcSbb) {
        return (R.FlagsMode & (kCir3FlagWriteAF | kCir3FlagWritePF)) != 0u;
      }
      return false;
    };
    auto RecReadsAf = [](const Cir3Record& R) noexcept -> bool {
      return static_cast<Cir3Op>(R.Op) == Cir3Op::LoadAf;
    };
    auto RecTouchesNzcv = [](const Cir3Record& R) noexcept -> bool {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::LoadNzcv || Op == Cir3Op::StoreNzcv || Op == Cir3Op::Select ||
          Op == Cir3Op::SelectCc || Op == Cir3Op::AdcSbb || Op == Cir3Op::CondSubNZCV ||
          Op == Cir3Op::CondAddNZCV || Op == Cir3Op::RmifNzcv || Op == Cir3Op::ShiftFlags ||
          Op == Cir3Op::RotateFlags || Op == Cir3Op::CarryInvert || Op == Cir3Op::ShiftNzcv ||
          Op == Cir3Op::BitTest || Op == Cir3Op::ScalarFCmp || Op == Cir3Op::AxFlag) {
        return true;
      }
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
          Op == Cir3Op::Or || Op == Cir3Op::Xor || Op == Cir3Op::Shl ||
          Op == Cir3Op::Shr || Op == Cir3Op::Sar) {
        return (R.FlagsMode & kCir3FlagWriteNZCV) != 0u;
      }
      return false;
    };
    auto RangeWritesGpr = [&](size_t Lo, size_t Hi, uint8_t Slot) noexcept -> bool {
      for (size_t k = Lo; k < Hi; ++k) {
        if (RecWritesGprSlot(Records.Data[k], Slot)) return true;
      }
      return false;
    };
    uint8_t Dropped1[kCir3PreCompactCap];
    std::memset(Dropped1, 0, Records.Count);
    // 1a) Fuse standalone StorePF(t) onto earlier DiscardDst Add/Sub with matching producer.
    if (AnyStorePfOrAf) for (size_t i = 0u; i < PassEndInit; ++i) {
      if (Dropped1[i]) continue;
      Cir3Record& R = Records.Data[i];
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if ((Op != Cir3Op::Add && Op != Cir3Op::Sub) || R.Width < 4u ||
          (R.FlagsMode & kCir3FlagWriteNZCV) == 0u ||
          (R.FlagsMode & kCir3FlagDiscardDst) == 0u ||
          (R.FlagsMode & kCir3FlagWritePF) != 0u) {
        continue;
      }
      const bool ImmMode = (R.FlagsMode & kCir3FlagImmMode) != 0u;
      for (size_t j = i + 1u; j < PassEndInit; ++j) {
        if (Dropped1[j]) continue;
        const Cir3Record& S = Records.Data[j];
        if (static_cast<Cir3Op>(S.Op) == Cir3Op::StorePf &&
            (S.FlagsMode & kCir3FlagImmMode) == 0u) {
          const uint8_t PfSlot = S.Src;
          bool Matched = false;
          for (size_t p = j; p > 0u; --p) {
            if (Dropped1[p - 1u]) continue;
            const Cir3Record& P = Records.Data[p - 1u];
            if (RecWritesGprSlot(P, PfSlot)) {
              const bool PImm = (P.FlagsMode & kCir3FlagImmMode) != 0u;
              const uint8_t PFlagMask = kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF | kCir3FlagDiscardDst;
              if (static_cast<Cir3Op>(P.Op) == Op && P.Width == R.Width &&
                  (P.FlagsMode & PFlagMask) == 0u && PImm == ImmMode &&
                  P.Src == R.Src && (ImmMode ? (P.Imm == R.Imm) : (P.Src2 == R.Src2))) {
                const size_t Lo = (p - 1u < i) ? (p - 1u) : (i + 1u);
                const size_t Hi = (p - 1u < i) ? i : (p - 1u);
                if (!RangeWritesGpr(Lo, Hi, R.Src) &&
                    (ImmMode || !RangeWritesGpr(Lo, Hi, R.Src2))) {
                  Matched = true;
                }
              }
              break;
            }
          }
          if (Matched) {
            R.FlagsMode |= kCir3FlagWritePF;
            Dropped1[j] = 1u;
          }
          break;
        }
        if (RecReadsPf(S) || RecWritesPf(S) || RecWritesAf(S)) break;
      }
    }
    // 1b) Fuse standalone StoreAF(t) onto earlier Add/Sub/AdcSbb that writes PF.
    if (AnyStorePfOrAf) for (size_t i = 0u; i < PassEndInit; ++i) {
      if (Dropped1[i]) continue;
      Cir3Record& R = Records.Data[i];
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if ((Op != Cir3Op::Add && Op != Cir3Op::Sub && Op != Cir3Op::AdcSbb) ||
          R.Width < 4u ||
          (R.FlagsMode & kCir3FlagWritePF) == 0u ||
          (R.FlagsMode & kCir3FlagWriteAF) != 0u) {
        continue;
      }
      const bool ImmMode = (R.FlagsMode & kCir3FlagImmMode) != 0u;
      const bool DiscardDst = (R.FlagsMode & kCir3FlagDiscardDst) != 0u;
      for (size_t j = i + 1u; j < PassEndInit; ++j) {
        if (Dropped1[j]) continue;
        const Cir3Record& S = Records.Data[j];
        if (static_cast<Cir3Op>(S.Op) == Cir3Op::StoreAf &&
            (S.FlagsMode & kCir3FlagImmMode) == 0u) {
          const uint8_t AfSlot = S.Src;
          bool Matched = false;
          // Case I: imm mode with (imm & 0x10)==0 and StoreAF reads unmodified R.Src.
          if (ImmMode && (R.Imm & 0x10u) == 0u && AfSlot == R.Src &&
              (DiscardDst || R.Dst != R.Src) && !RangeWritesGpr(i + 1u, j, R.Src)) {
            Matched = true;
          }
          // Case II / III: trace latest writer q of AfSlot before j.
          if (!Matched) {
            for (size_t q = j; q > 0u; --q) {
              if (Dropped1[q - 1u]) continue;
              const Cir3Record& Q = Records.Data[q - 1u];
              if (RecWritesGprSlot(Q, AfSlot)) {
                const Cir3Op QOp = static_cast<Cir3Op>(Q.Op);
                const bool QImm = (Q.FlagsMode & kCir3FlagImmMode) != 0u;
                const uint8_t QFlagMask = kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF | kCir3FlagDiscardDst;
                if ((Q.Width == 4u || Q.Width == 8u) && (Q.FlagsMode & QFlagMask) == 0u) {
                  const bool QBeforeI = (q - 1u) < i;
                  const size_t Lo = QBeforeI ? (q - 1u) : (i + 1u);
                  const size_t Hi = QBeforeI ? i : (q - 1u);
                  const bool SrcUnchanged = !RangeWritesGpr(Lo, Hi, R.Src) &&
                      (QBeforeI || DiscardDst || R.Dst != R.Src);
                  const bool Src2Unchanged = ImmMode || (!RangeWritesGpr(Lo, Hi, R.Src2) &&
                      (QBeforeI || DiscardDst || R.Dst != R.Src2));
                  if (QOp == Cir3Op::Xor && !ImmMode && !QImm && SrcUnchanged && Src2Unchanged) {
                    if ((Q.Src == R.Src && Q.Src2 == R.Src2) ||
                        (Q.Src == R.Src2 && Q.Src2 == R.Src)) {
                      Matched = true;
                    }
                  } else if (QOp == Cir3Op::Xor && ImmMode && QImm && SrcUnchanged) {
                    if (Q.Src == R.Src && ((Q.Imm ^ R.Imm) & 0x10u) == 0u) {
                      Matched = true;
                    }
                  } else if (QOp == Cir3Op::Not && ImmMode && (R.Imm & 0x10u) != 0u && SrcUnchanged) {
                    if (Q.Src == R.Src) {
                      Matched = true;
                    }
                  }
                }
                break;
              }
            }
          }
          if (Matched) {
            R.FlagsMode |= kCir3FlagWriteAF;
            Dropped1[j] = 1u;
          }
          break;
        }
        if (RecReadsAf(S) || RecWritesAf(S) || RecWritesPf(S)) break;
      }
    }
    // 1c) Cancel matching CarryInvert pairs separated only by NZCV-clean ops.
    if (AnyCarryInvert) for (size_t i = 0u; i < PassEndInit; ++i) {
      if (Dropped1[i] || static_cast<Cir3Op>(Records.Data[i].Op) != Cir3Op::CarryInvert) continue;
      for (size_t j = i + 1u; j < PassEndInit; ++j) {
        if (Dropped1[j]) continue;
        if (static_cast<Cir3Op>(Records.Data[j].Op) == Cir3Op::CarryInvert) {
          Dropped1[i] = 1u;
          Dropped1[j] = 1u;
          break;
        }
        if (RecTouchesNzcv(Records.Data[j])) break;
      }
    }
    size_t W = 0u;
    for (size_t i = 0u; i < Records.Count; ++i) {
      if (!Dropped1[i]) Records.Data[W++] = Records.Data[i];
    }
    Records.Count = W;
  }

  // Stack-only Pass 2: forward full-width Copy/VecMov + safe 32-bit Copy alias propagation
  // (also records reverse temp->arch alias on Copy(8, ArchDst, TempSrc) so dead temp coalesces).
  // For CIR4 blocks, runs strictly block-local starting empty and excluding trailing kCir4EdgeTempPred.
  const size_t PassEnd2 = (AllowMultiBlock && (EdgeFlags & kCir4EdgeTempPred) != 0u && Records.Count > 0u)
                              ? (Records.Count - 1u)
                              : Records.Count;
  if (AnyCopyOrVecMov && PassEnd2 > 1u) {
    uint64_t GprAliasValid = 0ULL;
    uint8_t GprAliasOf[64u];
    uint64_t GprAlias32Valid = 0ULL;
    uint8_t GprAlias32Of[64u];
    uint32_t VecAliasValid = 0u;
    uint8_t VecAliasOf[kCir3VecSlots];
    auto ResolveGpr = [&](uint8_t Slot) noexcept -> uint8_t {
      return (Slot < 64u && (GprAliasValid & (1ULL << Slot)) != 0ULL) ? GprAliasOf[Slot] : Slot;
    };
    auto ResolveGpr32 = [&](uint8_t Slot) noexcept -> uint8_t {
      if (Slot < 64u && (GprAliasValid & (1ULL << Slot)) != 0ULL) return GprAliasOf[Slot];
      if (Slot < 64u && (GprAlias32Valid & (1ULL << Slot)) != 0ULL) return GprAlias32Of[Slot];
      return Slot;
    };
    auto ResolveVec = [&](uint8_t Slot) noexcept -> uint8_t {
      return (Slot < kCir3VecSlots && (VecAliasValid & (1u << Slot)) != 0u) ? VecAliasOf[Slot] : Slot;
    };
    auto InvalGpr = [&](uint8_t Slot) noexcept {
      if (Slot >= 64u) return;
      GprAliasValid &= ~(1ULL << Slot);
      GprAlias32Valid &= ~(1ULL << Slot);
      uint64_t M = GprAliasValid;
      while (M != 0ULL) {
        const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(M));
        M &= (M - 1ULL);
        if (GprAliasOf[Bit] == Slot) GprAliasValid &= ~(1ULL << Bit);
      }
      uint64_t M32 = GprAlias32Valid;
      while (M32 != 0ULL) {
        const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(M32));
        M32 &= (M32 - 1ULL);
        if (GprAlias32Of[Bit] == Slot) GprAlias32Valid &= ~(1ULL << Bit);
      }
    };
    auto InvalVec = [&](uint8_t Slot) noexcept {
      if (Slot >= kCir3VecSlots) return;
      VecAliasValid &= ~(1u << Slot);
      uint32_t M = VecAliasValid;
      while (M != 0u) {
        const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(M));
        M &= (M - 1u);
        if (VecAliasOf[Bit] == Slot) VecAliasValid &= ~(1u << Bit);
      }
    };
    auto IsSafe32BitMaskingOp = [](const Cir3Record& R) noexcept -> bool {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::Crc32 && R.FlagsMode == 0u) return true;
      if (R.Width != 4u) return false;
      switch (Op) {
      case Cir3Op::Copy: case Cir3Op::Add: case Cir3Op::Sub: case Cir3Op::And:
      case Cir3Op::Or: case Cir3Op::Xor: case Cir3Op::Shl: case Cir3Op::Shr:
      case Cir3Op::Sar: case Cir3Op::Not: case Cir3Op::Mul: case Cir3Op::Mulh:
      case Cir3Op::Ror: case Cir3Op::Ctz: case Cir3Op::Clz: case Cir3Op::BitCount:
      case Cir3Op::Bswap: case Cir3Op::Rev: case Cir3Op::AdcSbb:
        return true;
      default:
        return false;
      }
    };
    for (size_t i = 0u; i < PassEnd2; ++i) {
      Cir3Record& R = Records.Data[i];
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if ((GprAliasValid | GprAlias32Valid | static_cast<uint64_t>(VecAliasValid)) == 0ULL &&
          Op != Cir3Op::Copy && Op != Cir3Op::VecMov) {
        continue;
      }
      const uint8_t OrigSrc = R.Src;
      const uint8_t O = R.Op;
      // 1) Rewrite READ operands to canonical alias.
      if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
        if (O != 1u) {
          const bool Safe32 = (R.Width == 4u && O >= 2u && O <= 11u);
          R.Src = Safe32 ? ResolveGpr32(R.Src) : ResolveGpr(R.Src);
          if (O == 13u || ((kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u && (R.FlagsMode & kCir3FlagImmMode) == 0u)) {
            R.Src2 = Safe32 ? ResolveGpr32(R.Src2) : ResolveGpr(R.Src2);
          }
        }
      } else if (Op == Cir3Op::VecAluExt && (R.FlagsMode == 90u || R.FlagsMode == 91u)) {
        // Immediate load; no source slot reads.
      } else if (Op == Cir3Op::VecAluExt && R.FlagsMode == 6u) {
        R.Src = ResolveGpr(R.Src);
      } else if (Op == Cir3Op::VecAluExt && R.FlagsMode == 69u) {
        R.Src = ResolveGpr(R.Src);
        R.Src2 = ResolveGpr(R.Src2);
      } else if (Op == Cir3Op::VecFromGpr) {
        R.Src = ResolveGpr(R.Src);
      } else if (Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) {
        R.Src = ResolveVec(R.Src);
        R.Src2 = ResolveVec(R.Src2);
      } else if (Op == Cir3Op::ScalarFConvertCmp) {
        R.Src = ResolveVec(R.Src);
        if (R.FlagsMode == 2u) R.Src2 = ResolveGpr(R.Src2);
        else if (R.FlagsMode == 1u || R.FlagsMode == 3u) R.Src2 = ResolveVec(R.Src2);
      } else if (Op == Cir3Op::VecInsertElem) {
        R.Src = ResolveVec(R.Src);
        R.Src2 = ResolveGpr(R.Src2);
      } else if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        R.Src = ResolveVec(R.Src);
      } else if (Op == Cir3Op::VecStore) {
        R.Src = ResolveGpr(R.Src);
        R.Src2 = ResolveVec(R.Src2);
      } else if (Op == Cir3Op::VecLoad) {
        R.Src = ResolveGpr(R.Src);
      } else if (Op == Cir3Op::VecBsl) {
        R.Src = ResolveVec(R.Src);
        R.Src2 = ResolveVec(R.Src2);
        R.Reserved = ResolveVec(static_cast<uint8_t>(R.Reserved));
      } else if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
                 Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
                 Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
                 Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
                 Op == Cir3Op::VecElem) {
        R.Src = ResolveVec(R.Src);
        if (Op != Cir3Op::VecMov && !(Op == Cir3Op::VecElem && R.FlagsMode == 0u)) {
          if (Op == Cir3Op::VecAluExt &&
              (R.FlagsMode == 5u || R.FlagsMode == 9u || R.FlagsMode == 10u ||
               (R.FlagsMode >= 12u && R.FlagsMode <= 14u) ||
               (R.FlagsMode >= 38u && R.FlagsMode <= 43u) ||
               R.FlagsMode == 50u || (R.FlagsMode >= 54u && R.FlagsMode <= 57u) ||
               R.FlagsMode == 59u || R.FlagsMode == 64u || R.FlagsMode == 86u)) {
            // unary VecAluExt
          } else {
            R.Src2 = ResolveVec(R.Src2);
          }
        }
      } else if (Op == Cir3Op::Const || Op == Cir3Op::LoadNzcv || Op == Cir3Op::LoadPf ||
                 Op == Cir3Op::LoadAf || Op == Cir3Op::LoadCtxField || Op == Cir3Op::CarryInvert || Op == Cir3Op::AxFlag ||
                 Op == Cir3Op::StoreDf || Op == Cir3Op::LoadTls) {
        // no slot reads
      } else {
        const bool Safe32 = IsSafe32BitMaskingOp(R);
        R.Src = Safe32 ? ResolveGpr32(R.Src) : ResolveGpr(R.Src);
        if (Op != Cir3Op::Copy && Op != Cir3Op::Not && Op != Cir3Op::Ctz &&
            Op != Cir3Op::Clz && Op != Cir3Op::Rev && Op != Cir3Op::Bswap &&
            Op != Cir3Op::BitCount && Op != Cir3Op::Bfe && Op != Cir3Op::StoreNzcv &&
            Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf && Op != Cir3Op::Load &&
            Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign &&
            !(Op == Cir3Op::AtomicRmw && (R.FlagsMode >> 4) == 7u)) {
          if ((R.FlagsMode & kCir3FlagImmMode) == 0u || Op == Cir3Op::Store ||
              Op == Cir3Op::StoreScaled || Op == Cir3Op::LoadScaled ||
              Op == Cir3Op::Bfi || Op == Cir3Op::Extr) {
            const bool Safe32S2 = Safe32 && !(Op == Cir3Op::Crc32 && R.Width > 4u);
            R.Src2 = Safe32S2 ? ResolveGpr32(R.Src2) : ResolveGpr(R.Src2);
          }
        }
        if (Op == Cir3Op::StoreScaled) R.Dst = ResolveGpr(R.Dst);
        if (Op == Cir3Op::Cas) R.Reserved = ResolveGpr(static_cast<uint8_t>(R.Reserved));
        if (Op == Cir3Op::CasPair && R.FlagsMode == 1u) {
          const uint8_t ELo = ResolveGpr(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
          const uint8_t EHi = ResolveGpr(static_cast<uint8_t>(R.Reserved & 0x3fu));
          R.Reserved = static_cast<uint16_t>((static_cast<uint16_t>(ELo) << 8) | static_cast<uint16_t>(EHi));
        }
        if (Op == Cir3Op::ShiftFlags) {
          const uint8_t PfS = ResolveGpr(static_cast<uint8_t>(R.Reserved & 0x3fu));
          const uint8_t ResS = ResolveGpr(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
          R.Reserved = static_cast<uint16_t>(static_cast<uint16_t>(PfS) | (static_cast<uint16_t>(ResS) << 8));
        }
        if (Op == Cir3Op::DivRem && (R.FlagsMode & 0x80u) != 0u) {
          R.Reserved = ResolveGpr(static_cast<uint8_t>(R.Reserved));
        }
      }
      // 2) Invalidate written Dst and record new full-width/32-bit Copy/VecMov temp aliases.
      if (Op == Cir3Op::CasPair && R.FlagsMode == 1u) {
        InvalGpr(R.Dst);
        InvalGpr(R.Src2);
      } else if (RecWritesGprSlot(R, R.Dst)) {
        InvalGpr(R.Dst);
        if (Op == Cir3Op::Copy && R.Width == 8u && R.FlagsMode == 0u && R.Imm == 0u &&
            R.Dst != R.Src) {
          if (IsTempSlot(R.Dst)) {
            GprAliasOf[R.Dst] = R.Src;
            GprAliasValid |= (1ULL << R.Dst);
          } else if (IsTempSlot(OrigSrc) && (GprAliasValid & (1ULL << OrigSrc)) == 0ULL &&
                     R.Dst != OrigSrc) {
            GprAliasOf[OrigSrc] = R.Dst;
            GprAliasValid |= (1ULL << OrigSrc);
          }
        } else if (Op == Cir3Op::Copy && R.Width == 4u && R.FlagsMode == 0u && R.Imm == 0u &&
                   R.Dst != R.Src && IsTempSlot(R.Dst)) {
          GprAlias32Of[R.Dst] = R.Src;
          GprAlias32Valid |= (1ULL << R.Dst);
        }
      } else if (RecWritesVecSlot(R, R.Dst)) {
        InvalVec(R.Dst);
        if (Op == Cir3Op::VecMov && R.Width == 16u && R.FlagsMode == 0u && R.Imm == 0u &&
            R.Dst != R.Src) {
          if (R.Dst >= kCir3VecTempBase && R.Dst < kCir3VecSlots) {
            VecAliasOf[R.Dst] = R.Src;
            VecAliasValid |= (1u << R.Dst);
          } else if (OrigSrc >= kCir3VecTempBase && OrigSrc < kCir3VecSlots &&
                     (VecAliasValid & (1u << OrigSrc)) == 0u && R.Dst != OrigSrc) {
            VecAliasOf[OrigSrc] = R.Dst;
            VecAliasValid |= (1u << OrigSrc);
          }
        }
      }
    }
  }

  // Stack-only Pass 3: dead-temp Copy/VecMov -> producer Dst coalescing (single-block & 3-block stub-exit).
  // Strictly refuses to cross faulting/side-effect ops so fault-rollback guards remain intact.
  const bool PruneDeadTemps = (!AllowMultiBlock) && AnyTempDst && (BlockCount == 1u || BlockCount == 3u);
  if constexpr (!AllowMultiBlock) if (PruneDeadTemps && AnyTempSrcCopyOrVecMov && Records.Count > 1u) {
    auto IsTempGprLiveAfter = [&](size_t AfterIdx, uint8_t Slot) noexcept -> bool {
      for (size_t k = AfterIdx; k < Records.Count; ++k) {
        const Cir3Record& R = Records.Data[k];
        if (RecReadsGprSlot(R, Slot)) return true;
        if (RecWritesGprSlot(R, Slot) && (R.FlagsMode & kCir3FlagDiscardDst) == 0u) return false;
      }
      return TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) && CondKind == Slot;
    };
    auto IsTempVecLiveAfter = [&](size_t AfterIdx, uint8_t Slot) noexcept -> bool {
      for (size_t k = AfterIdx; k < Records.Count; ++k) {
        const Cir3Record& R = Records.Data[k];
        if (RecReadsVecSlot(R, Slot)) return true;
        if (RecWritesVecSlot(R, Slot)) return false;
      }
      return false;
    };
    uint8_t Dropped3[kCir3PreCompactCap];
    std::memset(Dropped3, 0, Records.Count);
    for (size_t j = 1u; j < Records.Count; ++j) {
      if (Dropped3[j]) continue;
      const Cir3Record& C = Records.Data[j];
      const Cir3Op COp = static_cast<Cir3Op>(C.Op);
      if (COp == Cir3Op::Copy && (C.Width == 4u || C.Width == 8u) &&
          C.FlagsMode == 0u && C.Imm == 0u && IsTempSlot(C.Src) && C.Dst != C.Src) {
        const uint8_t TSrc = C.Src;
        const uint8_t Dst = C.Dst;
        if (IsTempGprLiveAfter(j + 1u, TSrc)) continue;
        for (size_t p = j; p > 0u; --p) {
          if (Dropped3[p - 1u]) continue;
          Cir3Record& P = Records.Data[p - 1u];
          const Cir3Op POp = static_cast<Cir3Op>(P.Op);
          if (RecWritesGprSlot(P, TSrc) && (P.FlagsMode & kCir3FlagDiscardDst) == 0u) {
            const bool WidthOk = (P.Width == C.Width) || (C.Width == 8u && IsZeroExt32Producer(P));
            if (WidthOk && IsFusableGprProducer(POp)) {
              P.Dst = Dst;
              Dropped3[j] = 1u;
            }
            break;
          }
          if (IsFaultingOrSideEffectOp(POp)) break;
          if (RecReadsGprSlot(P, TSrc) || RecWritesGprSlot(P, Dst) || RecReadsGprSlot(P, Dst)) break;
        }
      } else if (COp == Cir3Op::VecMov && C.Width == 16u &&
                 C.FlagsMode == 0u && C.Imm == 0u &&
                 C.Src >= kCir3VecTempBase && C.Src < kCir3VecSlots && C.Dst != C.Src) {
        const uint8_t TSrc = C.Src;
        const uint8_t Dst = C.Dst;
        if (IsTempVecLiveAfter(j + 1u, TSrc)) continue;
        for (size_t p = j; p > 0u; --p) {
          if (Dropped3[p - 1u]) continue;
          Cir3Record& P = Records.Data[p - 1u];
          const Cir3Op POp = static_cast<Cir3Op>(P.Op);
          if (RecWritesVecSlot(P, TSrc)) {
            if (IsFusableVecProducer(P)) {
              if (POp == Cir3Op::VecXor && P.Src == TSrc && P.Src2 == TSrc) {
                P.Src = Dst;
                P.Src2 = Dst;
              }
              P.Dst = Dst;
              Dropped3[j] = 1u;
            }
            break;
          }
          if (IsFaultingOrSideEffectOp(POp)) break;
          if (RecReadsVecSlot(P, TSrc) || RecWritesVecSlot(P, Dst) || RecReadsVecSlot(P, Dst)) break;
        }
      }
    }
    size_t W = 0u;
    for (size_t i = 0u; i < Records.Count; ++i) {
      if (!Dropped3[i]) Records.Data[W++] = Records.Data[i];
    }
    Records.Count = W;
  }

  // Stack-only Pass 4: intra-block dead-flag, no-op copy, and dead-temp pruning
  // matching ColdIR2BExport.cpp:6069-6165 (zero heap allocations, exact exit flags).
  // For CIR4 blocks, start strictly before any trailing kCir4EdgeTempPred record
  // and keep PruneDeadTemps=false so cross-block temps are never dropped.
  if (Records.Count > 0u) {
    const size_t LivenessStart = (AllowMultiBlock && (EdgeFlags & kCir4EdgeTempPred) != 0u)
                                     ? (Records.Count - 1u)
                                     : Records.Count;
    bool LiveNzcv = true;
    bool LivePf = true;
    bool LiveAf = true;
    uint64_t LiveGprTemp = 0ULL; // bits 0..47 -> slots 16..63
    if (TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) && IsTempSlot(CondKind)) {
      LiveGprTemp |= (1ULL << (CondKind - kCir3TempSlotBase));
    }
    uint8_t LiveVecTemp = 0u;    // bits 0..7  -> slots 16..23
    auto MarkGprRead = [&](uint8_t Slot) noexcept {
      if (IsTempSlot(Slot)) LiveGprTemp |= (1ULL << (Slot - kCir3TempSlotBase));
    };
    auto MarkVecRead = [&](uint8_t Slot) noexcept {
      if (Slot >= kCir3VecTempBase && Slot < kCir3VecSlots) {
        LiveVecTemp |= static_cast<uint8_t>(1u << (Slot - kCir3VecTempBase));
      }
    };
    auto IsPureDeadGprTempDef = [&](const Cir3Record& R) noexcept -> bool {
      if (!PruneDeadTemps || !IsTempSlot(R.Dst)) return false;
      if ((LiveGprTemp & (1ULL << (R.Dst - kCir3TempSlotBase))) != 0ULL) return false;
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
          Op == Cir3Op::Or || Op == Cir3Op::Xor) {
        return (R.FlagsMode & (kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF)) == 0u;
      }
      switch (Op) {
      case Cir3Op::Const: case Cir3Op::Copy: case Cir3Op::Shl: case Cir3Op::Shr:
      case Cir3Op::Sar: case Cir3Op::Not: case Cir3Op::Mul: case Cir3Op::Ror:
      case Cir3Op::Rev: case Cir3Op::Bfe: case Cir3Op::Bfi: case Cir3Op::Ctz:
      case Cir3Op::Clz: case Cir3Op::BitCount: case Cir3Op::Extr: case Cir3Op::Bswap:
      case Cir3Op::Mulh: case Cir3Op::Select: case Cir3Op::SelectCc:
      case Cir3Op::LoadCtxField: case Cir3Op::Crc32:
        return true;
      default:
        return false;
      }
    };
    auto IsPureDeadVecTempDef = [&](const Cir3Record& R) noexcept -> bool {
      if (!PruneDeadTemps || R.Dst < kCir3VecTempBase || R.Dst >= kCir3VecSlots) return false;
      if ((LiveVecTemp & static_cast<uint8_t>(1u << (R.Dst - kCir3VecTempBase))) != 0u) return false;
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::VecAluExt && (R.FlagsMode == 90u || R.FlagsMode == 91u)) return false;
      switch (Op) {
      case Cir3Op::VecMov: case Cir3Op::VecXor: case Cir3Op::VecAnd: case Cir3Op::VecOr:
      case Cir3Op::VecCmpEqB: case Cir3Op::VecFromGpr: case Cir3Op::VecZipLo:
      case Cir3Op::VecZipHi: case Cir3Op::VecInsertElem: case Cir3Op::VecAddI:
      case Cir3Op::VecSubI: case Cir3Op::VecAluExt: case Cir3Op::VecShiftI:
      case Cir3Op::VecExtr: case Cir3Op::VecBsl: case Cir3Op::VecElem:
      case Cir3Op::ScalarFAluInsert:
        return true;
      default:
        return false;
      }
    };
    auto UpdateLiveTempsForKept = [&](const Cir3Record& R) noexcept {
      if (!PruneDeadTemps) return;
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      // First clear Dst if this op unconditionally overwrites a temp slot (except fm=91 which merges hi64).
      if (RecWritesGprSlot(R, R.Dst) && (R.FlagsMode & kCir3FlagDiscardDst) == 0u && IsTempSlot(R.Dst)) {
        LiveGprTemp &= ~(1ULL << (R.Dst - kCir3TempSlotBase));
      } else if (RecWritesVecSlot(R, R.Dst) && R.Dst >= kCir3VecTempBase && R.Dst < kCir3VecSlots) {
        if (!(Op == Cir3Op::VecAluExt && R.FlagsMode == 91u)) {
          LiveVecTemp &= static_cast<uint8_t>(~(1u << (R.Dst - kCir3VecTempBase)));
        }
      }
      // Then mark all temp slots read by R as live (conservative over exact helpers).
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 91u) { MarkVecRead(R.Dst); return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 90u) { return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 6u)  { MarkGprRead(R.Src); return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 69u) { MarkGprRead(R.Src); MarkGprRead(R.Src2); return; }
      if (Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) { MarkVecRead(R.Src); MarkVecRead(R.Src2); return; }
      if (Op == Cir3Op::ScalarFConvertCmp) {
        MarkVecRead(R.Src);
        if (R.FlagsMode == 2u) MarkGprRead(R.Src2);
        else if (R.FlagsMode == 1u || R.FlagsMode == 3u) MarkVecRead(R.Src2);
        return;
      }
      if (Op == Cir3Op::AxFlag) { return; }
      if (Op == Cir3Op::VecFromGpr) { MarkGprRead(R.Src); return; }
      if (Op == Cir3Op::VecInsertElem) { MarkVecRead(R.Src); MarkGprRead(R.Src2); return; }
      if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        MarkVecRead(R.Src); return;
      }
      if (Op == Cir3Op::VecStore) { MarkGprRead(R.Src); MarkVecRead(R.Src2); return; }
      if (Op == Cir3Op::VecLoad)  { MarkGprRead(R.Src); return; }
      if (Op == Cir3Op::VecBsl)   { MarkVecRead(R.Src); MarkVecRead(R.Src2); MarkVecRead(static_cast<uint8_t>(R.Reserved)); return; }
      if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
          Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
          Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
          Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
          Op == Cir3Op::VecElem) {
        MarkVecRead(R.Src);
        if (Op != Cir3Op::VecMov) MarkVecRead(R.Src2);
        return;
      }
      if (Op == Cir3Op::Const || Op == Cir3Op::LoadNzcv || Op == Cir3Op::LoadPf ||
          Op == Cir3Op::LoadAf || Op == Cir3Op::LoadCtxField || Op == Cir3Op::CarryInvert ||
          Op == Cir3Op::StoreDf || Op == Cir3Op::LoadTls) {
        return;
      }
      if (Op == Cir3Op::CasPair) {
        if (R.FlagsMode == 0u) {
          MarkGprRead(R.Src);
          MarkGprRead(R.Src2);
          return;
        }
        if (IsTempSlot(R.Dst)) LiveGprTemp &= ~(1ULL << (R.Dst - kCir3TempSlotBase));
        if (IsTempSlot(R.Src2)) LiveGprTemp &= ~(1ULL << (R.Src2 - kCir3TempSlotBase));
        MarkGprRead(R.Src);
        MarkGprRead(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
        MarkGprRead(static_cast<uint8_t>(R.Reserved & 0x3fu));
        return;
      }
      MarkGprRead(R.Src);
      if (Op == Cir3Op::AtomicRmw && (R.FlagsMode >> 4) == 7u) return;
      if ((R.FlagsMode & kCir3FlagImmMode) == 0u || Op == Cir3Op::Store ||
          Op == Cir3Op::StoreScaled || Op == Cir3Op::LoadScaled ||
          Op == Cir3Op::Bfi || Op == Cir3Op::Extr) {
        MarkGprRead(R.Src2);
      }
      if (Op == Cir3Op::StoreScaled) MarkGprRead(R.Dst);
      if (Op == Cir3Op::Cas) MarkGprRead(static_cast<uint8_t>(R.Reserved));
      if (Op == Cir3Op::ShiftFlags) {
        MarkGprRead(static_cast<uint8_t>(R.Reserved & 0x3fu));
        MarkGprRead(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
      }
      if (Op == Cir3Op::DivRem && (R.FlagsMode & 0x80u) != 0u) MarkGprRead(static_cast<uint8_t>(R.Reserved));
    };
    uint8_t Drop[kCir3PreCompactCap];
    bool DroppedAny4 = false;
    size_t KeptCount = Records.Count;
    auto DropAt = [&](size_t Idx) noexcept {
      if (KeptCount > 1u || TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) {
        if (!DroppedAny4) {
          DroppedAny4 = true;
          std::memset(Drop, 0, Records.Count);
        }
        Drop[Idx] = 1u;
        --KeptCount;
      }
    };
    for (size_t i = LivenessStart; i > 0u; --i) {
      Cir3Record& R = Records.Data[i - 1u];
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (Op == Cir3Op::Copy && R.Width == 8u && R.Dst == R.Src && R.FlagsMode == 0u && R.Imm == 0u) {
        DropAt(i - 1u);
        continue;
      }
      if (Op == Cir3Op::VecMov && R.Width == 16u && R.Dst == R.Src && R.FlagsMode == 0u && R.Imm == 0u) {
        DropAt(i - 1u);
        continue;
      }
      if (Op == Cir3Op::StoreNzcv) {
        if (!LiveNzcv) DropAt(i - 1u); else { LiveNzcv = false; UpdateLiveTempsForKept(R); }
        continue;
      }
      if (Op == Cir3Op::StorePf) {
        if (!LivePf) DropAt(i - 1u); else { LivePf = false; UpdateLiveTempsForKept(R); }
        continue;
      }
      if (Op == Cir3Op::StoreAf) {
        if (!LiveAf) DropAt(i - 1u); else { LiveAf = false; UpdateLiveTempsForKept(R); }
        continue;
      }
      if (Op == Cir3Op::LoadNzcv) { LiveNzcv = true; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::LoadPf) { LivePf = true; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::LoadAf) { LiveAf = true; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::ShiftFlags) { LiveNzcv = true; LivePf = true; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::ScalarFCmp) { LiveNzcv = false; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::AxFlag) { LiveNzcv = true; UpdateLiveTempsForKept(R); continue; }
      if (Op == Cir3Op::CondSubNZCV || Op == Cir3Op::CondAddNZCV || Op == Cir3Op::RmifNzcv) {
        LiveNzcv = true; UpdateLiveTempsForKept(R); continue;
      }
      if (Op == Cir3Op::Select || Op == Cir3Op::SelectCc) { LiveNzcv = true; LivePf = true; }
      if (Op == Cir3Op::AdcSbb) { LiveNzcv = true; }
      if (Op == Cir3Op::ShiftNzcv || Op == Cir3Op::BitTest || Op == Cir3Op::RotateFlags) {
        UpdateLiveTempsForKept(R);
        continue;
      }
      if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
          Op == Cir3Op::Or || Op == Cir3Op::Xor) {
        if ((R.FlagsMode & kCir3FlagWriteNZCV) != 0u) {
          if (!LiveNzcv) R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWriteNZCV);
          else LiveNzcv = false;
        }
        if ((R.FlagsMode & kCir3FlagWritePF) != 0u) {
          if (!LivePf) R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWritePF);
          else LivePf = false;
        }
        if ((R.FlagsMode & kCir3FlagWriteAF) != 0u) {
          if (!LiveAf) R.FlagsMode &= static_cast<uint8_t>(~kCir3FlagWriteAF);
          else LiveAf = false;
        }
        if ((R.FlagsMode & kCir3FlagDiscardDst) != 0u &&
            (R.FlagsMode & (kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF)) == 0u) {
          DropAt(i - 1u);
          continue;
        }
      }
      if (IsPureDeadGprTempDef(R) || IsPureDeadVecTempDef(R)) {
        DropAt(i - 1u);
        continue;
      }
      UpdateLiveTempsForKept(R);
    }
    if (DroppedAny4) {
      size_t W = 0u;
      for (size_t i = 0u; i < Records.Count; ++i) {
        if (!Drop[i]) Records.Data[W++] = Records.Data[i];
      }
      Records.Count = W;
    }
  }

  if (Records.Count > kCir3MaxRecords) {
    if (__builtin_expect(Prof != nullptr, 0)) Prof->LastDeclSite = 8u;
    return Reject(Input.EntryRIP, "record_count_overflow", "post_compact_blk_gt128");
  }
  if constexpr (AllowMultiBlock) {
    if (Records.Count > OutBlk->Records.Cap) {
      return Reject(Input.EntryRIP, "record_count_overflow", "cir4_pool_gt512");
    }
    if (Records.Count > 0u) {
      std::memcpy(OutBlk->Records.Data, Records.Data, Records.Count * sizeof(Cir3Record));
    }
    OutBlk->Records.Count = Records.Count;
    OutBlk->TermKind = TermKind;
    OutBlk->CondKind = CondKind;
    OutBlk->EdgeFlags = EdgeFlags;
    OutBlk->GuestInsns = GuestInsns;
    OutBlk->StoreCount = TotalStores;
    OutBlk->SawStore = (TotalStores > 0u);
    OutBlk->FtTarget = FallthroughRIP;
    OutBlk->TkTarget = TakenRIP;
    uint64_t LocalDef = 0ULL;
    uint64_t UpwardUse = 0ULL;
    uint8_t VecLocalDef = 0u;
    uint8_t VecUpwardMask = 0u;
    auto UseG = [&](uint8_t S) noexcept {
      if (IsTempSlot(S)) {
        const uint64_t Bit = 1ULL << S;
        if ((LocalDef & Bit) == 0ULL) UpwardUse |= Bit;
      }
    };
    auto DefG = [&](uint8_t S) noexcept {
      if (IsTempSlot(S)) LocalDef |= (1ULL << S);
    };
    auto UseV = [&](uint8_t S) noexcept {
      if (S >= kCir3VecTempBase && S < kCir3VecSlots) {
        const uint8_t Bit = static_cast<uint8_t>(1u << (S - kCir3VecTempBase));
        if ((VecLocalDef & Bit) == 0u) VecUpwardMask |= Bit;
      }
    };
    auto DefV = [&](uint8_t S) noexcept {
      if (S >= kCir3VecTempBase && S < kCir3VecSlots) {
        VecLocalDef |= static_cast<uint8_t>(1u << (S - kCir3VecTempBase));
      }
    };
    for (size_t i = 0u; i < Records.Count; ++i) {
      const Cir3Record& R = Records.Data[i];
      const uint8_t O = R.Op;
      if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
        if (O != 1u) {
          UseG(R.Src);
          if (O == 13u || ((kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u && (R.FlagsMode & kCir3FlagImmMode) == 0u)) {
            UseG(R.Src2);
          }
        }
        if (O != 13u && (R.FlagsMode & kCir3FlagDiscardDst) == 0u) DefG(R.Dst);
        continue;
      }
      const Cir3Op Op = static_cast<Cir3Op>(O);
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 91u) { UseV(R.Dst); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 90u) { DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 6u)  { UseG(R.Src); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 69u) { UseG(R.Src); UseG(R.Src2); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecLoad) { UseG(R.Src); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecStore) { UseG(R.Src); UseV(R.Src2); continue; }
      if (Op == Cir3Op::ScalarFCmp) { UseV(R.Src); UseV(R.Src2); continue; }
      if (Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) { UseV(R.Src); UseV(R.Src2); DefV(R.Dst); continue; }
      if (Op == Cir3Op::ScalarFConvertCmp) {
        UseV(R.Src);
        if (R.FlagsMode == 0u) DefG(R.Dst);
        else if (R.FlagsMode == 2u) { UseG(R.Src2); DefV(R.Dst); }
        else { UseV(R.Src2); DefV(R.Dst); }
        continue;
      }
      if (Op == Cir3Op::VecFromGpr) { UseG(R.Src); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecInsertElem) { UseV(R.Src); UseG(R.Src2); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        UseV(R.Src); DefG(R.Dst); continue;
      }
      if (Op == Cir3Op::VecBsl) { UseV(R.Src); UseV(R.Src2); UseV(static_cast<uint8_t>(R.Reserved)); DefV(R.Dst); continue; }
      if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
          Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
          Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
          Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
          Op == Cir3Op::VecElem) {
        if (Op == Cir3Op::VecXor && R.Dst == R.Src && R.Src == R.Src2) {
          DefV(R.Dst);
          continue;
        }
        UseV(R.Src);
        const bool UnaryVecExt = (Op == Cir3Op::VecAluExt) &&
            (R.FlagsMode == 5u || R.FlagsMode == 9u || R.FlagsMode == 10u ||
             (R.FlagsMode >= 12u && R.FlagsMode <= 14u) ||
             (R.FlagsMode >= 38u && R.FlagsMode <= 43u) ||
             R.FlagsMode == 50u || (R.FlagsMode >= 54u && R.FlagsMode <= 57u) ||
             R.FlagsMode == 59u || R.FlagsMode == 64u || R.FlagsMode == 86u);
        if (Op != Cir3Op::VecMov && !(Op == Cir3Op::VecElem && R.FlagsMode == 0u) && !UnaryVecExt) {
          UseV(R.Src2);
        }
        DefV(R.Dst);
        continue;
      }
      if (Op == Cir3Op::CasPair) {
        if (R.FlagsMode == 0u) { UseG(R.Src); UseG(R.Src2); }
        else { UseG(R.Src); UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu)); UseG(static_cast<uint8_t>(R.Reserved & 0x3fu)); DefG(R.Dst); DefG(R.Src2); }
        continue;
      }
      if (Op == Cir3Op::Const || Op == Cir3Op::LoadNzcv || Op == Cir3Op::LoadPf ||
          Op == Cir3Op::LoadAf || Op == Cir3Op::LoadCtxField || Op == Cir3Op::LoadTls) {
        DefG(R.Dst); continue;
      }
      if (Op == Cir3Op::CarryInvert || Op == Cir3Op::StoreDf || Op == Cir3Op::AxFlag ||
          Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) continue;
      if (Op == Cir3Op::ScalarFConvertCmp) {
        if (R.FlagsMode == 0u) DefG(R.Dst);
        else if (R.FlagsMode == 2u) UseG(R.Src2);
        continue;
      }
      UseG(R.Src);
      if (Op == Cir3Op::Store) { UseG(R.Src2); continue; }
      if (Op == Cir3Op::StoreScaled) { UseG(R.Dst); UseG(R.Src2); continue; }
      if (Op == Cir3Op::LoadScaled) { UseG(R.Src2); DefG(R.Dst); continue; }
      if (Op == Cir3Op::Cas) { UseG(static_cast<uint8_t>(R.Reserved)); if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2); DefG(R.Dst); continue; }
      if (Op == Cir3Op::ShiftFlags) {
        UseG(static_cast<uint8_t>(R.Reserved & 0x3fu));
        UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        DefG(R.Dst);
        continue;
      }
      if (Op == Cir3Op::DivRem) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        if ((R.FlagsMode & 0x80u) != 0u) UseG(static_cast<uint8_t>(R.Reserved));
        DefG(R.Dst); continue;
      }
      if (Op == Cir3Op::AtomicRmw) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u && (R.FlagsMode >> 4) != 7u) UseG(R.Src2);
        DefG(R.Dst); continue;
      }
      if (Op == Cir3Op::Bfi || Op == Cir3Op::Extr || (R.FlagsMode & kCir3FlagImmMode) == 0u) {
        if (Op != Cir3Op::Copy && Op != Cir3Op::Not && Op != Cir3Op::Ctz &&
            Op != Cir3Op::Clz && Op != Cir3Op::Rev && Op != Cir3Op::Bswap &&
            Op != Cir3Op::BitCount && Op != Cir3Op::Bfe && Op != Cir3Op::StoreNzcv &&
            Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf && Op != Cir3Op::Load &&
            Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign) {
          UseG(R.Src2);
        }
      }
      if (Op != Cir3Op::StoreNzcv && Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf &&
          Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign &&
          Op != Cir3Op::CondSubNZCV && Op != Cir3Op::CondAddNZCV &&
          (R.FlagsMode & kCir3FlagDiscardDst) == 0u) {
        DefG(R.Dst);
      }
    }
    if (TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) && IsTempSlot(CondKind)) {
      UseG(CondKind);
    }
    OutBlk->LocalDefMask = LocalDef;
    OutBlk->UpwardUseMask = UpwardUse;
    OutBlk->HasVecUpwardUse = (VecUpwardMask != 0u);
    OutBlk->HasAnyVecRec = (VecLocalDef != 0u || VecUpwardMask != 0u);
    OutBlk->HasTempDst = AnyTempDst;
    OutBlk->HasTempSrcCopyOrVecMov = AnyTempSrcCopyOrVecMov;
    OutBlk->VecLocalDefMask = VecLocalDef;
    OutBlk->VecUpwardUseMask = VecUpwardMask;
    if (Prof) Prof->Pass2AliasDceNs += ProfNowNs(Prof) - TPass20;
    ColdIR2BExportResult Ok;
    Ok.Success = true;
    return Ok;
  }

  const uint64_t TEmit0 = ProfNowNs(Prof);
  if (Prof) Prof->Pass2AliasDceNs += TEmit0 - TPass20;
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
  W.Records(Records.Data, RecCount);

  ColdIR2BExportResult Out;
  Out.Success = true;
  Out.EntryRIP = Input.EntryRIP;
  Out.FallthroughRIP = FallthroughRIP;
  Out.TakenRIP = TakenRIP;
  Out.TermKind = TermKind;
  Out.CondKind = CondKind;
  Out.GuestInsns = static_cast<uint16_t>(EffInsns);
  Out.RecordCount = RecCount;
  Out.Cir3Bytes.assign(Cir3StackBuf, Cir3StackBuf + TotalBytes);
  if (Prof) Prof->EmitSerializeNs += ProfNowNs(Prof) - TEmit0;
  return Out;
}

[[gnu::noinline]] static ColdIR2BExportResult LowerPreRAToCIR4BuildFallback(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount,
    PreRAExportSplitNs* Prof) {
  Cir4RegionPreScan LocalPre;
  uint32_t MaxScanId = 0u;
  std::memset(LocalPre.LastUseValid, 0, sizeof(LocalPre.LastUseValid));
  std::memset(LocalPre.FirstGprWriteOpIdx, 0xff, BlockCount * kGuestGPRCount * sizeof(uint16_t));
  std::memset(LocalPre.FirstVecWriteOpIdx, 0xff, BlockCount * kGuestXmmCount * sizeof(uint16_t));
  struct EdgeUse { uint16_t Id; uint8_t Blk; };
  uint8_t DefBlk[kMaxFastSSA];
  uint64_t DefSeen[kMaxFastSSA / 64u]{};
  EdgeUse Uses[512u];
  size_t UseCount = 0u;
  bool OverflowUses = false;
  for (size_t b = 0u; b < BlockCount; ++b) {
    uint16_t ScanIdx = 0u;
    auto* FG = LocalPre.FirstGprWriteOpIdx[b];
    auto* FV = LocalPre.FirstVecWriteOpIdx[b];
    for (auto [CN, IROp] : IR.GetCode(Blocks[b].Node)) {
      ++ScanIdx;
      if (!IROp) break;
      const uint32_t Id = IR.GetID(CN).Value;
      if (Id < kMaxFastSSA) {
        if (Id > MaxScanId) MaxScanId = Id;
        DefBlk[Id] = static_cast<uint8_t>(b);
        DefSeen[Id >> 6] |= (1ULL << (Id & 63u));
      }
      const auto Op = IROp->Op;
      if (Op == FEXCore::IR::IROps::OP_STOREREGISTER) {
        const FEXCore::IR::PhysicalRegister DPR(CN);
        if (DPR.AsRegClass() == FEXCore::IR::RegClass::FPRFixed && DPR.Reg < kGuestXmmCount) {
          if (FV[DPR.Reg] == 0xffffu) FV[DPR.Reg] = ScanIdx;
        } else if (DPR.AsRegClass() == FEXCore::IR::RegClass::GPRFixed && DPR.Reg < kGuestGPRCount) {
          if (FG[DPR.Reg] == 0xffffu) FG[DPR.Reg] = ScanIdx;
        }
      } else if (Op == FEXCore::IR::IROps::OP_STORECONTEXT) {
        const auto* Sc = IR.GetOp<FEXCore::IR::IROp_StoreContext>(CN);
        if (Sc->Class == FEXCore::IR::RegClass::FPR) {
          if (const auto Xi = GuestXmmFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
            if (FV[*Xi] == 0xffffu) FV[*Xi] = ScanIdx;
          }
        } else if (Sc->Class == FEXCore::IR::RegClass::GPR) {
          if (const auto Gi = GuestGprFromCtxOffset(static_cast<uint64_t>(Sc->Offset))) {
            if (FG[*Gi] == 0xffffu) FG[*Gi] = ScanIdx;
          }
        }
      } else if (Op == FEXCore::IR::IROps::OP_PUSH || Op == FEXCore::IR::IROps::OP_POP ||
                 Op == FEXCore::IR::IROps::OP_PUSHTWO || Op == FEXCore::IR::IROps::OP_POPTWO ||
                 Op == FEXCore::IR::IROps::OP_RMWHANDLE) {
        if (FG[kGuestRspSlot] == 0xffffu) FG[kGuestRspSlot] = ScanIdx;
      }
      const uint8_t NumArgs = FEXCore::IR::GetArgs(Op);
      for (uint8_t A = 0u; A < NumArgs; ++A) {
        const auto& Arg = IROp->Args[A];
        if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
          const uint32_t ArgId = Arg.ID().Value;
          if (ArgId < kMaxFastSSA) {
            if (ArgId > MaxScanId) MaxScanId = ArgId;
            const uint64_t Bit = 1ULL << (ArgId & 63u);
            if ((LocalPre.LastUseValid[ArgId >> 6] & Bit) == 0ULL) {
              LocalPre.LastUseValid[ArgId >> 6] |= Bit;
              LocalPre.LastUseOpIdx[ArgId] = ScanIdx;
            } else if (LocalPre.LastUseOpIdx[ArgId] < ScanIdx) {
              LocalPre.LastUseOpIdx[ArgId] = ScanIdx;
            }
            if (!OverflowUses) {
              if (UseCount < 512u) {
                Uses[UseCount++] = EdgeUse{static_cast<uint16_t>(ArgId), static_cast<uint8_t>(b)};
              } else {
                OverflowUses = true;
              }
            }
          }
        }
      }
    }
  }
  const size_t CrossWords = std::min<size_t>(kMaxFastSSA / 64u, (static_cast<size_t>(MaxScanId) >> 6) + 1u);
  std::memset(LocalPre.CrossBlkUseBits, 0, CrossWords * sizeof(uint64_t));
  if (!OverflowUses) {
    for (size_t u = 0u; u < UseCount; ++u) {
      const uint32_t ArgId = Uses[u].Id;
      if ((DefSeen[ArgId >> 6] & (1ULL << (ArgId & 63u))) == 0ULL ||
          DefBlk[ArgId] != Uses[u].Blk) {
        LocalPre.CrossBlkUseBits[ArgId >> 6] |= (1ULL << (ArgId & 63u));
      }
    }
  } else {
    for (size_t b = 0u; b < BlockCount; ++b) {
      for (auto [CN, IROp] : IR.GetCode(Blocks[b].Node)) {
        (void)CN;
        if (!IROp) break;
        const uint8_t NumArgs = FEXCore::IR::GetArgs(IROp->Op);
        for (uint8_t A = 0u; A < NumArgs; ++A) {
          const auto& Arg = IROp->Args[A];
          if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
            const uint32_t ArgId = Arg.ID().Value;
            if (ArgId < kMaxFastSSA) {
              if ((DefSeen[ArgId >> 6] & (1ULL << (ArgId & 63u))) == 0ULL ||
                  DefBlk[ArgId] != static_cast<uint8_t>(b)) {
                LocalPre.CrossBlkUseBits[ArgId >> 6] |= (1ULL << (ArgId & 63u));
              }
            }
          }
        }
      }
    }
  }
  LocalPre.MaxScanId = MaxScanId;
  LocalPre.Ready = true;
  return LowerPreRAToCIR4Impl(IR, Input, Blocks, BlockCount, &LocalPre, Prof);
}

[[gnu::noinline]] static ColdIR2BExportResult LowerPreRAToCIR4Impl(
    const FEXCore::IR::IRListView& IR,
    const ColdIR2BExportInput& Input,
    const BlockEntry* Blocks,
    size_t BlockCount,
    Cir4RegionPreScan* FusedPre,
    PreRAExportSplitNs* Prof) {
  const uint64_t TC4Setup0 = ProfNowNs(Prof);
  if (BlockCount < 2u || BlockCount > kCir4MaxBlocks) {
    return Reject(Input.EntryRIP, "unsupported_block_count");
  }
  if (__builtin_expect(!(FusedPre && FusedPre->Ready), 0)) {
    return LowerPreRAToCIR4BuildFallback(IR, Input, Blocks, BlockCount, Prof);
  }
  Cir4SharedState Shared;
  Cir4RegionPreScan* EffPre = FusedPre;
  const uint32_t MaxScanId = FusedPre->MaxScanId;
  Shared.InitFor(MaxScanId);
  Shared.CrossBlkUseBitsPtr = FusedPre->CrossBlkUseBits;
  Shared.HasCrossBlkUseBits = true;
  static constexpr size_t kCir4RecPoolCap = kCir3MaxRecords * 4u;
  Cir3Record RecPool[kCir4RecPoolCap];
  size_t RecPoolUsed = 0u;
  Cir4BlockOut LB[kCir4MaxBlocks];
  uint32_t TotalRecs = 0u;
  uint32_t TotalGuestInsns = 0u;
  bool AnyVecUpwardUse = false;
  // Precompute duplicate-free GuestEntryOffset mask and fast O(B) BlockGuestInsns lookup.
  const bool HasBlkGuestInsns = !Input.BlockGuestInsns.empty();
  uint32_t UniqueOffMask = 0u;
  if (HasBlkGuestInsns) {
    bool StrictlyInc = true;
    uint32_t PrevOff = 0u;
    bool SawBnd = false;
    uint32_t BndMask = 0u;
    for (size_t a = 0u; a < BlockCount; ++a) {
      if (!Blocks[a].GuestBlockBoundary) continue;
      const uint32_t Off = Blocks[a].GuestEntryOffset;
      if (SawBnd && Off <= PrevOff) { StrictlyInc = false; break; }
      SawBnd = true;
      PrevOff = Off;
      BndMask |= (1u << a);
    }
    if (StrictlyInc) {
      UniqueOffMask = BndMask;
    } else {
      for (size_t a = 0u; a < BlockCount; ++a) {
        if (!Blocks[a].GuestBlockBoundary) continue;
        bool Unique = true;
        for (size_t b = 0u; b < BlockCount; ++b) {
          if (b != a && Blocks[b].GuestBlockBoundary &&
              Blocks[b].GuestEntryOffset == Blocks[a].GuestEntryOffset) {
            Unique = false; break;
          }
        }
        if (Unique) UniqueOffMask |= (1u << a);
      }
    }
  }
  size_t BgHint = 0u;
  const size_t BgSize = Input.BlockGuestInsns.size();
  bool BgSortedUnique = false;
  if (HasBlkGuestInsns) {
    BgSortedUnique = true;
    for (size_t k = 1u; k < BgSize; ++k) {
      if (Input.BlockGuestInsns[k].first <= Input.BlockGuestInsns[k - 1u].first) {
        BgSortedUnique = false; break;
      }
    }
  }
  auto IsPureDeadGprTempRec = [](const Cir3Record& R) noexcept -> bool {
    if (!IsTempSlot(R.Dst)) return false;
    const Cir3Op Op = static_cast<Cir3Op>(R.Op);
    if (Op == Cir3Op::Add || Op == Cir3Op::Sub || Op == Cir3Op::And ||
        Op == Cir3Op::Or || Op == Cir3Op::Xor) {
      return (R.FlagsMode & (kCir3FlagWriteNZCV | kCir3FlagWritePF | kCir3FlagWriteAF)) == 0u;
    }
    switch (Op) {
    case Cir3Op::Const: case Cir3Op::Copy: case Cir3Op::Shl: case Cir3Op::Shr:
    case Cir3Op::Sar: case Cir3Op::Not: case Cir3Op::Mul: case Cir3Op::Mulh:
    case Cir3Op::Ror: case Cir3Op::Rev: case Cir3Op::Bfe: case Cir3Op::Bfi:
    case Cir3Op::Ctz: case Cir3Op::Clz: case Cir3Op::BitCount: case Cir3Op::Extr:
    case Cir3Op::Bswap: case Cir3Op::Select: case Cir3Op::SelectCc:
    case Cir3Op::LoadCtxField: case Cir3Op::LoadTls:
    case Cir3Op::LoadNzcv: case Cir3Op::LoadPf: case Cir3Op::LoadAf:
      return true;
    default:
      return false;
    }
  };
  auto StepLivenessGpr = [](const Cir3Record& R, uint64_t& Live, bool KillDef, bool MarkUse) noexcept {
      const uint8_t O = R.Op;
      auto UseG = [&](uint8_t S) noexcept { if (MarkUse && IsTempSlot(S)) Live |= (1ULL << S); };
      auto DefG = [&](uint8_t S) noexcept { if (KillDef && IsTempSlot(S)) Live &= ~(1ULL << S); };
      if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
        if (O != 13u && (R.FlagsMode & kCir3FlagDiscardDst) == 0u) DefG(R.Dst);
        if (O != 1u) UseG(R.Src);
        if (O == 13u || ((kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u && (R.FlagsMode & kCir3FlagImmMode) == 0u && O != 1u)) {
          UseG(R.Src2);
        }
        return;
      }
      const Cir3Op Op = static_cast<Cir3Op>(O);
      if (Op == Cir3Op::VecAluExt && (R.FlagsMode == 90u || R.FlagsMode == 91u)) return;
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 6u)  { UseG(R.Src); return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 69u) { UseG(R.Src); UseG(R.Src2); return; }
      if (Op == Cir3Op::VecLoad || Op == Cir3Op::VecFromGpr) { UseG(R.Src); return; }
      if (Op == Cir3Op::VecStore) { UseG(R.Src); return; }
      if (Op == Cir3Op::VecInsertElem) { UseG(R.Src2); return; }
      if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        DefG(R.Dst); return;
      }
      if (Op == Cir3Op::VecBsl || Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
          Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
          Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
          Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
          Op == Cir3Op::VecElem) {
        return;
      }
      if (Op == Cir3Op::CasPair) {
        if (R.FlagsMode == 0u) { UseG(R.Src); UseG(R.Src2); }
        else {
          DefG(R.Dst); DefG(R.Src2);
          UseG(R.Src);
          UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
          UseG(static_cast<uint8_t>(R.Reserved & 0x3fu));
        }
        return;
      }
      if (Op == Cir3Op::Const || Op == Cir3Op::LoadNzcv || Op == Cir3Op::LoadPf ||
          Op == Cir3Op::LoadAf || Op == Cir3Op::LoadCtxField || Op == Cir3Op::LoadTls) {
        DefG(R.Dst); return;
      }
      if (Op == Cir3Op::CarryInvert || Op == Cir3Op::StoreDf || Op == Cir3Op::AxFlag ||
          Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) return;
      if (Op == Cir3Op::ScalarFConvertCmp) {
        if (R.FlagsMode == 0u) DefG(R.Dst);
        else if (R.FlagsMode == 2u) UseG(R.Src2);
        return;
      }
      if (Op != Cir3Op::StoreNzcv && Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf &&
          Op != Cir3Op::Store && Op != Cir3Op::StoreScaled &&
          Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign &&
          Op != Cir3Op::CondSubNZCV && Op != Cir3Op::CondAddNZCV &&
          (R.FlagsMode & kCir3FlagDiscardDst) == 0u) {
        DefG(R.Dst);
      }
      UseG(R.Src);
      if (Op == Cir3Op::Store) { UseG(R.Src2); return; }
      if (Op == Cir3Op::StoreScaled) { UseG(R.Dst); UseG(R.Src2); return; }
      if (Op == Cir3Op::LoadScaled) { UseG(R.Src2); return; }
      if (Op == Cir3Op::Cas) { UseG(static_cast<uint8_t>(R.Reserved)); if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2); return; }
      if (Op == Cir3Op::ShiftFlags) {
        UseG(static_cast<uint8_t>(R.Reserved & 0x3fu));
        UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        return;
      }
      if (Op == Cir3Op::DivRem) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        if ((R.FlagsMode & 0x80u) != 0u) UseG(static_cast<uint8_t>(R.Reserved));
        return;
      }
      if (Op == Cir3Op::AtomicRmw) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u && (R.FlagsMode >> 4) != 7u) UseG(R.Src2);
        return;
      }
      if (Op == Cir3Op::Bfi || Op == Cir3Op::Extr || (R.FlagsMode & kCir3FlagImmMode) == 0u) {
        if (Op != Cir3Op::Copy && Op != Cir3Op::Not && Op != Cir3Op::Ctz &&
            Op != Cir3Op::Clz && Op != Cir3Op::Rev && Op != Cir3Op::Bswap &&
            Op != Cir3Op::BitCount && Op != Cir3Op::Bfe && Op != Cir3Op::StoreNzcv &&
            Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf && Op != Cir3Op::Load &&
            Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign) {
          UseG(R.Src2);
        }
      }
    };
  uint32_t NonPureCountedBlks = 0u;
  uint32_t NonPureTotalRecs = 0u;
  if (Prof) Prof->SetupResetNs += ProfNowNs(Prof) - TC4Setup0;
  for (size_t i = 0u; i < BlockCount; ++i) {
    LB[i].Records.Data = RecPool + RecPoolUsed;
    LB[i].Records.Count = 0u;
    LB[i].Records.Cap = kCir4RecPoolCap - RecPoolUsed;
    ColdIR2BExportResult BR = LowerPreRAToCIR3Impl<true>(IR, Input, Blocks, BlockCount, i, &Shared, &LB[i], MaxScanId, nullptr, EffPre, Prof);
    if (__builtin_expect(Prof != nullptr, 0)) ++Prof->P1Cir4Blks;
    if (!BR.Success) return BR;
    RecPoolUsed += LB[i].Records.Count;
    if (LB[i].HasVecUpwardUse) AnyVecUpwardUse = true;
    if (HasBlkGuestInsns && (UniqueOffMask & (1u << i)) != 0u) {
      const uint64_t BlkPC = Input.EntryRIP + static_cast<uint64_t>(Blocks[i].GuestEntryOffset);
      uint32_t ExactInsns = 0u;
      uint32_t MatchCount = 0u;
      if (BgSortedUnique && BgHint < BgSize && Input.BlockGuestInsns[BgHint].first == BlkPC) {
        ExactInsns = Input.BlockGuestInsns[BgHint].second;
        MatchCount = 1u;
        ++BgHint;
      } else {
        for (size_t k = 0u; k < BgSize; ++k) {
          if (Input.BlockGuestInsns[k].first == BlkPC) { ++MatchCount; ExactInsns = Input.BlockGuestInsns[k].second; BgHint = k + 1u; }
        }
      }
      if (MatchCount == 1u && ExactInsns > 0u) LB[i].GuestInsns = ExactInsns;
    }
    if (LB[i].GuestInsns > kCir3MaxGuestInsns ||
        (!LB[i].Records.empty() && LB[i].GuestInsns == 0u)) {
      return Reject(Input.EntryRIP, "cir4_block_guest_insns_invalid");
    }
    TotalRecs += static_cast<uint32_t>(LB[i].Records.size());
    TotalGuestInsns += LB[i].GuestInsns;
    // Zero-overhead on <= 128-record regions; provably sound fail-fast on gt128.
    // Neither Pass 3 (Copy/VecMov only) nor dead-GPR-temp pruning (IsPureDeadGprTempRec)
    // can ever eliminate any record counted here.
    if (__builtin_expect(TotalRecs > kCir3MaxRecords, 0)) {
      while (NonPureCountedBlks <= i) {
        const auto& Blk = LB[NonPureCountedBlks];
        const auto& Recs = Blk.Records;
        uint64_t MustLive = 0ULL;
        if (Blk.TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) &&
            IsTempSlot(Blk.CondKind)) {
          MustLive |= (1ULL << Blk.CondKind);
        }
        const bool HasPred = ((Blk.EdgeFlags & kCir4EdgeTempPred) != 0u);
        size_t StartIdx = Recs.Count;
        if (HasPred && Recs.Count > 0u) {
          StartIdx = Recs.Count - 1u;
          ++NonPureTotalRecs;
          StepLivenessGpr(Recs.Data[StartIdx], MustLive, true, true);
        }
        for (size_t idx = StartIdx; idx > 0u; --idx) {
          const Cir3Record& Rec = Recs.Data[idx - 1u];
          const uint8_t RO = Rec.Op;
          const bool DropableCopy =
              (RO == static_cast<uint8_t>(Cir3Op::Copy) &&
               (Rec.Width == 4u || Rec.Width == 8u) &&
               Rec.FlagsMode == 0u && Rec.Imm == 0u &&
               IsTempSlot(Rec.Src) && Rec.Dst != Rec.Src);
          const bool DropableVecMov =
              (RO == static_cast<uint8_t>(Cir3Op::VecMov) &&
               Rec.Width == 16u && Rec.FlagsMode == 0u && Rec.Imm == 0u &&
               Rec.Src >= kCir3VecTempBase && Rec.Src < kCir3VecSlots &&
               Rec.Dst != Rec.Src);
          if (DropableCopy) {
            if (IsTempSlot(Rec.Dst) && (MustLive & (1ULL << Rec.Dst)) != 0ULL) {
              MustLive &= ~(1ULL << Rec.Dst);
              MustLive |= (1ULL << Rec.Src);
            }
          } else if (DropableVecMov) {
            // conservatively skip; Pass 3 may eliminate
          } else if (!IsPureDeadGprTempRec(Rec)) {
            ++NonPureTotalRecs;
            StepLivenessGpr(Rec, MustLive, true, true);
          } else if ((MustLive & (1ULL << Rec.Dst)) != 0ULL) {
            ++NonPureTotalRecs;
            StepLivenessGpr(Rec, MustLive, true, true);
          }
        }
        ++NonPureCountedBlks;
      }
      if (NonPureTotalRecs > kCir3MaxRecords) {
        if (__builtin_expect(Prof != nullptr, 0)) {
          Prof->LastDeclSite = 6u;
          Prof->LastDeclBlks = static_cast<uint32_t>(BlockCount);
        }
        return Reject(Input.EntryRIP, "record_count_overflow", "cir4_post_compact_gt128");
      }
    }
  }
  auto SuccsOf = [&](size_t b, size_t Out[2]) noexcept -> size_t {
    size_t N = 0u;
    const auto& B = LB[b];
    if ((B.TermKind == static_cast<uint8_t>(Cir3TermKind::StraightLine) ||
         B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJcc)) &&
        (B.EdgeFlags & kCir4EdgeFtInternal) != 0u && B.FtTarget < BlockCount) {
      Out[N++] = static_cast<size_t>(B.FtTarget);
    }
    if ((B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJmp) ||
         B.TermKind == static_cast<uint8_t>(Cir3TermKind::DirectJcc)) &&
        (B.EdgeFlags & kCir4EdgeTkInternal) != 0u && B.TkTarget < BlockCount) {
      Out[N++] = static_cast<size_t>(B.TkTarget);
    }
    return N;
  };

  const uint64_t TC4Live0 = ProfNowNs(Prof);
  uint8_t SuccCnt[kCir4MaxBlocks];
  uint8_t SuccTbl[kCir4MaxBlocks][2];
  for (size_t b = 0u; b < BlockCount; ++b) {
    size_t TmpS[2];
    const size_t N = SuccsOf(b, TmpS);
    SuccCnt[b] = static_cast<uint8_t>(N);
    if (N > 0u) SuccTbl[b][0] = static_cast<uint8_t>(TmpS[0]);
    if (N > 1u) SuccTbl[b][1] = static_cast<uint8_t>(TmpS[1]);
  }
  // Early cycle detection + sound acyclic multi_store check BEFORE backward liveness
  // (Cir4CfgLiveness never removes stores or alters CFG edges).
  uint8_t Color[kCir4MaxBlocks];
  std::memset(Color, 0, BlockCount);
  bool HasCycle = false;
  auto Dfs = [&](auto& Self, size_t u) noexcept -> void {
    Color[u] = 1u;
    const uint8_t NS = SuccCnt[u];
    for (uint8_t si = 0u; si < NS; ++si) {
      const size_t v = SuccTbl[u][si];
      if (Color[v] == 1u) { HasCycle = true; return; }
      if (Color[v] == 0u) Self(Self, v);
      if (HasCycle) return;
    }
    Color[u] = 2u;
  };
  Dfs(Dfs, 0u);
  if (!HasCycle) {
    int32_t MaxSt[kCir4MaxBlocks];
    for (size_t k = 0u; k < BlockCount; ++k) MaxSt[k] = -1;
    auto CheckSt = [&](auto& Self, size_t u, uint32_t Cur) noexcept -> bool {
      const uint32_t Next = Cur + LB[u].StoreCount;
      if (Next > kCir3MaxStores) return false;
      if (static_cast<int32_t>(Next) <= MaxSt[u]) return true;
      MaxSt[u] = static_cast<int32_t>(Next);
      const uint8_t NS = SuccCnt[u];
      for (uint8_t si = 0u; si < NS; ++si) {
        if (!Self(Self, SuccTbl[u][si], Next)) return false;
      }
      return true;
    };
    if (!CheckSt(CheckSt, 0u, 0u)) {
      if (__builtin_expect(Prof != nullptr, 0)) {
        Prof->LastDeclSite = 5u;
        Prof->LastDeclBlks = static_cast<uint32_t>(BlockCount);
      }
      return Reject(Input.EntryRIP, "multiple_stores_unsupported");
    }
  }

  // Cross-block backward liveness dead-GPR-temp pruning (stack-only, uint64_t[16]).
  // Runs BEFORE TotalRecs / TotalBytes checks so dead ret Copy(tmp, rsp) and dead
  // pure temp chains never bloat CIR4 exports or trip size/record limits.
  {
    // StepLivenessGpr hoisted above block loop for sound gt128 early-reject.noexcept { if (MarkUse && IsTempSlot(S)) Live |= (1ULL << S); };
      auto DefG = [&](uint8_t S) noexcept { if (KillDef && IsTempSlot(S)) Live &= ~(1ULL << S); };
      if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
        if (O != 13u && (R.FlagsMode & kCir3FlagDiscardDst) == 0u) DefG(R.Dst);
        if (O != 1u) UseG(R.Src);
        if (O == 13u || ((kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u && (R.FlagsMode & kCir3FlagImmMode) == 0u && O != 1u)) {
          UseG(R.Src2);
        }
        return;
      }
      const Cir3Op Op = static_cast<Cir3Op>(O);
      if (Op == Cir3Op::VecAluExt && (R.FlagsMode == 90u || R.FlagsMode == 91u)) return;
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 6u)  { UseG(R.Src); return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 69u) { UseG(R.Src); UseG(R.Src2); return; }
      if (Op == Cir3Op::VecLoad || Op == Cir3Op::VecFromGpr) { UseG(R.Src); return; }
      if (Op == Cir3Op::VecStore) { UseG(R.Src); return; }
      if (Op == Cir3Op::VecInsertElem) { UseG(R.Src2); return; }
      if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        DefG(R.Dst); return;
      }
      if (Op == Cir3Op::VecBsl || Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
          Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
          Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
          Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
          Op == Cir3Op::VecElem) {
        return;
      }
      if (Op == Cir3Op::CasPair) {
        if (R.FlagsMode == 0u) { UseG(R.Src); UseG(R.Src2); }
        else {
          DefG(R.Dst); DefG(R.Src2);
          UseG(R.Src);
          UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
          UseG(static_cast<uint8_t>(R.Reserved & 0x3fu));
        }
        return;
      }
      if (Op == Cir3Op::Const || Op == Cir3Op::LoadNzcv || Op == Cir3Op::LoadPf ||
          Op == Cir3Op::LoadAf || Op == Cir3Op::LoadCtxField || Op == Cir3Op::LoadTls) {
        DefG(R.Dst); return;
      }
      if (Op == Cir3Op::CarryInvert || Op == Cir3Op::StoreDf || Op == Cir3Op::AxFlag ||
          Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) return;
      if (Op == Cir3Op::ScalarFConvertCmp) {
        if (R.FlagsMode == 0u) DefG(R.Dst);
        else if (R.FlagsMode == 2u) UseG(R.Src2);
        return;
      }
      if (Op != Cir3Op::StoreNzcv && Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf &&
          Op != Cir3Op::Store && Op != Cir3Op::StoreScaled &&
          Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign &&
          Op != Cir3Op::CondSubNZCV && Op != Cir3Op::CondAddNZCV &&
          (R.FlagsMode & kCir3FlagDiscardDst) == 0u) {
        DefG(R.Dst);
      }
      UseG(R.Src);
      if (Op == Cir3Op::Store) { UseG(R.Src2); return; }
      if (Op == Cir3Op::StoreScaled) { UseG(R.Dst); UseG(R.Src2); return; }
      if (Op == Cir3Op::LoadScaled) { UseG(R.Src2); return; }
      if (Op == Cir3Op::Cas) { UseG(static_cast<uint8_t>(R.Reserved)); if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2); return; }
      if (Op == Cir3Op::ShiftFlags) {
        UseG(static_cast<uint8_t>(R.Reserved & 0x3fu));
        UseG(static_cast<uint8_t>((R.Reserved >> 8) & 0x3fu));
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        return;
      }
      if (Op == Cir3Op::DivRem) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u) UseG(R.Src2);
        if ((R.FlagsMode & 0x80u) != 0u) UseG(static_cast<uint8_t>(R.Reserved));
        return;
      }
      if (Op == Cir3Op::AtomicRmw) {
        if ((R.FlagsMode & kCir3FlagImmMode) == 0u && (R.FlagsMode >> 4) != 7u) UseG(R.Src2);
        return;
      }
      if (Op == Cir3Op::Bfi || Op == Cir3Op::Extr || (R.FlagsMode & kCir3FlagImmMode) == 0u) {
        if (Op != Cir3Op::Copy && Op != Cir3Op::Not && Op != Cir3Op::Ctz &&
            Op != Cir3Op::Clz && Op != Cir3Op::Rev && Op != Cir3Op::Bswap &&
            Op != Cir3Op::BitCount && Op != Cir3Op::Bfe && Op != Cir3Op::StoreNzcv &&
            Op != Cir3Op::StorePf && Op != Cir3Op::StoreAf && Op != Cir3Op::Load &&
            Op != Cir3Op::RmifNzcv && Op != Cir3Op::CheckAlign) {
          UseG(R.Src2);
        }
      }
    };

    // Compute Vec temp (slots 16..23) LocalDef/UpwardUse masks for sound CIR4 Pass 3 Vec coalescing.
    uint8_t VecLocalDef[kCir4MaxBlocks]{};
    uint8_t VecUpwardUse[kCir4MaxBlocks]{};
    bool AnyVecTempInRegion = false;
    auto StepLivenessVec = [](const Cir3Record& R, uint8_t& Live, bool KillDef, bool MarkUse) noexcept {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      auto UseV = [&](uint8_t S) noexcept {
        if (MarkUse && S >= kCir3VecTempBase && S < kCir3VecSlots) {
          Live |= static_cast<uint8_t>(1u << (S - kCir3VecTempBase));
        }
      };
      auto DefV = [&](uint8_t S) noexcept {
        if (KillDef && S >= kCir3VecTempBase && S < kCir3VecSlots) {
          Live &= static_cast<uint8_t>(~(1u << (S - kCir3VecTempBase)));
        }
      };
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 91u) { DefV(R.Dst); UseV(R.Dst); return; }
      if (Op == Cir3Op::VecAluExt && R.FlagsMode == 90u) { DefV(R.Dst); return; }
      if (Op == Cir3Op::VecAluExt && (R.FlagsMode == 6u || R.FlagsMode == 69u)) { DefV(R.Dst); return; }
      if (Op == Cir3Op::ScalarFCmp) { UseV(R.Src); UseV(R.Src2); return; }
      if (Op == Cir3Op::ScalarFAluInsert || Op == Cir3Op::PackedFAluCmp) { DefV(R.Dst); UseV(R.Src); UseV(R.Src2); return; }
      if (Op == Cir3Op::ScalarFConvertCmp) {
        if (R.FlagsMode == 0u) { UseV(R.Src); }
        else if (R.FlagsMode == 2u) { DefV(R.Dst); UseV(R.Src); }
        else { DefV(R.Dst); UseV(R.Src); UseV(R.Src2); }
        return;
      }
      if (Op == Cir3Op::VecLoad || Op == Cir3Op::VecFromGpr) { DefV(R.Dst); return; }
      if (Op == Cir3Op::VecStore) { UseV(R.Src2); return; }
      if (Op == Cir3Op::VecInsertElem) { DefV(R.Dst); UseV(R.Src); return; }
      if (Op == Cir3Op::VecToGpr || Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
        UseV(R.Src); return;
      }
      if (Op == Cir3Op::VecBsl) { DefV(R.Dst); UseV(R.Src); UseV(R.Src2); UseV(static_cast<uint8_t>(R.Reserved)); return; }
      if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
          Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
          Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
          Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
          Op == Cir3Op::VecElem) {
        if (Op == Cir3Op::VecXor && R.Dst == R.Src && R.Src == R.Src2) { DefV(R.Dst); return; }
        DefV(R.Dst);
        UseV(R.Src);
        const bool UnaryVecExt = (Op == Cir3Op::VecAluExt) &&
            (R.FlagsMode == 5u || R.FlagsMode == 9u || R.FlagsMode == 10u ||
             (R.FlagsMode >= 12u && R.FlagsMode <= 14u) ||
             (R.FlagsMode >= 38u && R.FlagsMode <= 43u) ||
             R.FlagsMode == 50u || (R.FlagsMode >= 54u && R.FlagsMode <= 57u) ||
             R.FlagsMode == 59u || R.FlagsMode == 64u || R.FlagsMode == 86u);
        if (Op != Cir3Op::VecMov && !(Op == Cir3Op::VecElem && R.FlagsMode == 0u) && !UnaryVecExt) {
          UseV(R.Src2);
        }
      }
    };
    auto RecomputeBlockMasks = [&](size_t b) noexcept {
      uint64_t NewDef = 0ULL, NewUp = 0ULL;
      uint8_t VDef = 0u, VUp = 0u;
      const bool BlkHasVec = LB[b].HasAnyVecRec;
      for (size_t r = 0u; r < LB[b].Records.Count; ++r) {
        const Cir3Record& Rec = LB[b].Records.Data[r];
        const uint8_t O = Rec.Op;
        if (__builtin_expect(O >= 1u && O <= 14u, 1)) {
          if (O != 1u) {
            if (IsTempSlot(Rec.Src)) { const uint64_t B = 1ULL << Rec.Src; if ((NewDef & B) == 0ULL) NewUp |= B; }
            if ((O == 13u || ((kCir3RecInfo[O] & kRI_NoGprSrc2) == 0u && (Rec.FlagsMode & kCir3FlagImmMode) == 0u)) &&
                IsTempSlot(Rec.Src2)) {
              const uint64_t B = 1ULL << Rec.Src2;
              if ((NewDef & B) == 0ULL) NewUp |= B;
            }
          }
          if (O != 13u && (Rec.FlagsMode & kCir3FlagDiscardDst) == 0u && IsTempSlot(Rec.Dst)) {
            NewDef |= (1ULL << Rec.Dst);
          }
          continue;
        }
        uint64_t Uses = 0ULL, All = ~0ULL;
        StepLivenessGpr(Rec, Uses, /*KillDef=*/false, /*MarkUse=*/true);
        StepLivenessGpr(Rec, All, /*KillDef=*/true, /*MarkUse=*/false);
        NewUp |= (Uses & ~NewDef);
        NewDef |= ~All;
        if (BlkHasVec) {
          uint8_t VUses = 0u, VAll = 0xffu;
          StepLivenessVec(Rec, VUses, /*KillDef=*/false, /*MarkUse=*/true);
          StepLivenessVec(Rec, VAll, /*KillDef=*/true, /*MarkUse=*/false);
          VUp |= static_cast<uint8_t>(VUses & ~VDef);
          VDef |= static_cast<uint8_t>(~VAll);
        }
      }
      if (LB[b].TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) &&
          IsTempSlot(LB[b].CondKind)) {
        const uint64_t Bit = 1ULL << LB[b].CondKind;
        if ((NewDef & Bit) == 0ULL) NewUp |= Bit;
      }
      LB[b].LocalDefMask = NewDef;
      LB[b].UpwardUseMask = NewUp;
      LB[b].HasVecUpwardUse = (VUp != 0u);
      VecLocalDef[b] = VDef;
      VecUpwardUse[b] = VUp;
      if (VDef != 0u || VUp != 0u) AnyVecTempInRegion = true;
    };
    for (size_t b = 0u; b < BlockCount; ++b) {
      VecLocalDef[b] = LB[b].VecLocalDefMask;
      VecUpwardUse[b] = LB[b].VecUpwardUseMask;
      if (VecLocalDef[b] != 0u || VecUpwardUse[b] != 0u) AnyVecTempInRegion = true;
    }

    uint64_t AllUpwardGpr = 0ULL;
    uint8_t AllUpwardVec = 0u;
    bool AnyPass3Cand = false;
    bool AnyTempDstInRegion = false;
    for (size_t b = 0u; b < BlockCount; ++b) {
      AllUpwardGpr |= LB[b].UpwardUseMask;
      AllUpwardVec |= VecUpwardUse[b];
      if (LB[b].HasTempSrcCopyOrVecMov) AnyPass3Cand = true;
      if (LB[b].HasTempDst) AnyTempDstInRegion = true;
    }

    uint64_t LiveIn[kCir4MaxBlocks];
    uint64_t LiveOut[kCir4MaxBlocks];
    uint8_t LiveInVec[kCir4MaxBlocks];
    uint8_t LiveOutVec[kCir4MaxBlocks];
    auto SolveLiveness = [&]() noexcept {
      if ((AllUpwardGpr == 0ULL) && (AllUpwardVec == 0u)) {
        std::memset(LiveIn, 0, BlockCount * sizeof(uint64_t));
        std::memset(LiveOut, 0, BlockCount * sizeof(uint64_t));
        std::memset(LiveInVec, 0, BlockCount);
        std::memset(LiveOutVec, 0, BlockCount);
        return;
      }
      std::memset(LiveOut, 0, BlockCount * sizeof(uint64_t));
      std::memset(LiveOutVec, 0, BlockCount);
      for (size_t b = 0u; b < BlockCount; ++b) {
        LiveIn[b] = LB[b].UpwardUseMask;
        LiveInVec[b] = VecUpwardUse[b];
      }
      bool LiveChanged = true;
      while (LiveChanged) {
        LiveChanged = false;
        for (size_t bi = BlockCount; bi > 0u; --bi) {
          const size_t b = bi - 1u;
          const uint8_t NS = SuccCnt[b];
          uint64_t OutB = 0ULL;
          uint8_t OutV = 0u;
          for (uint8_t si = 0u; si < NS; ++si) {
            const uint8_t S = SuccTbl[b][si];
            OutB |= LiveIn[S];
            OutV |= LiveInVec[S];
          }
          LiveOut[b] = OutB;
          LiveOutVec[b] = OutV;
          const uint64_t NextIn = LB[b].UpwardUseMask | (OutB & ~LB[b].LocalDefMask);
          const uint8_t NextInV = static_cast<uint8_t>(VecUpwardUse[b] | (OutV & ~VecLocalDef[b]));
          if (NextIn != LiveIn[b] || NextInV != LiveInVec[b]) {
            LiveIn[b] = NextIn;
            LiveInVec[b] = NextInV;
            LiveChanged = true;
          }
        }
      }
    };
    if (AnyPass3Cand || AnyTempDstInRegion) SolveLiveness();

    // LiveOut[b]-guarded Pass 3 for CIR4: coalesce dead-temp Copy/VecMov into producer Dst.
    // Strictly excludes trailing kCir4EdgeTempPred record and never crosses faulting/side-effect ops.
    bool AnyPass3Changed = false;
    if (AnyPass3Cand) for (size_t b = 0u; b < BlockCount; ++b) {
      if (!LB[b].HasTempSrcCopyOrVecMov || LB[b].Records.Count <= 1u) continue;
      const bool HasPred = ((LB[b].EdgeFlags & kCir4EdgeTempPred) != 0u);
      const size_t PassEnd = HasPred ? (LB[b].Records.Count - 1u) : LB[b].Records.Count;
      if (PassEnd <= 1u) continue;
      uint64_t OutLiveGpr = LiveOut[b];
      if (LB[b].TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) &&
          IsTempSlot(LB[b].CondKind)) {
        OutLiveGpr |= (1ULL << LB[b].CondKind);
      }
      const uint8_t OutLiveVec = LiveOutVec[b];
      const bool AllowEmpty =
          (LB[b].TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) ||
          ((LB[b].EdgeFlags & kCir4EdgeFtInternal) != 0u);
      auto IsTempGprLiveAfter = [&](size_t AfterIdx, uint8_t Slot) noexcept -> bool {
        for (size_t k = AfterIdx; k < LB[b].Records.Count; ++k) {
          const Cir3Record& R = LB[b].Records.Data[k];
          if (RecReadsGprSlotCir3(R, Slot)) return true;
          if (RecWritesGprSlotCir3(R, Slot) && (R.FlagsMode & kCir3FlagDiscardDst) == 0u) return false;
        }
        return (OutLiveGpr & (1ULL << Slot)) != 0ULL;
      };
      auto IsTempVecLiveAfter = [&](size_t AfterIdx, uint8_t Slot) noexcept -> bool {
        for (size_t k = AfterIdx; k < LB[b].Records.Count; ++k) {
          const Cir3Record& R = LB[b].Records.Data[k];
          const Cir3Op Op = static_cast<Cir3Op>(R.Op);
          if (Op == Cir3Op::VecAluExt && R.FlagsMode == 91u && R.Dst == Slot) return true;
          if (RecReadsVecSlotCir3(R, Slot)) return true;
          if (RecWritesVecSlotCir3(R, Slot)) return false;
        }
        return (OutLiveVec & static_cast<uint8_t>(1u << (Slot - kCir3VecTempBase))) != 0u;
      };
      uint8_t Dropped3[kCir3PreCompactCap];
      size_t Kept3 = LB[b].Records.Count;
      bool BlkChanged = false;
      auto MarkDrop3 = [&](size_t Idx) noexcept {
        if (!BlkChanged) {
          BlkChanged = true;
          std::memset(Dropped3, 0, LB[b].Records.Count);
        }
        Dropped3[Idx] = 1u;
        --Kept3;
      };
      for (size_t j = 1u; j < PassEnd; ++j) {
        if (BlkChanged && Dropped3[j]) continue;
        const Cir3Record& C = LB[b].Records.Data[j];
        const Cir3Op COp = static_cast<Cir3Op>(C.Op);
        if (COp == Cir3Op::Copy && (C.Width == 4u || C.Width == 8u) &&
            C.FlagsMode == 0u && C.Imm == 0u && IsTempSlot(C.Src) && C.Dst != C.Src) {
          const uint8_t TSrc = C.Src;
          const uint8_t Dst = C.Dst;
          if (IsTempGprLiveAfter(j + 1u, TSrc)) continue;
          for (size_t p = j; p > 0u; --p) {
            if (BlkChanged && Dropped3[p - 1u]) continue;
            Cir3Record& P = LB[b].Records.Data[p - 1u];
            const Cir3Op POp = static_cast<Cir3Op>(P.Op);
            if (RecWritesGprSlotCir3(P, TSrc) && (P.FlagsMode & kCir3FlagDiscardDst) == 0u) {
              const bool WidthOk = (P.Width == C.Width) || (C.Width == 8u && IsZeroExt32ProducerCir3(P));
              if (WidthOk && IsFusableGprProducerCir3(POp)) {
                P.Dst = Dst;
                MarkDrop3(j);
                if (POp == Cir3Op::Copy && P.Width == 8u && P.FlagsMode == 0u &&
                    P.Imm == 0u && P.Src == Dst && (AllowEmpty || Kept3 > 1u)) {
                  MarkDrop3(p - 1u);
                }
              }
              break;
            }
            if (IsFaultingOrSideEffectOpCir3(POp)) break;
            if (RecReadsGprSlotCir3(P, TSrc) || RecWritesGprSlotCir3(P, Dst) || RecReadsGprSlotCir3(P, Dst)) break;
          }
        } else if (COp == Cir3Op::VecMov && C.Width == 16u &&
                   C.FlagsMode == 0u && C.Imm == 0u &&
                   C.Src >= kCir3VecTempBase && C.Src < kCir3VecSlots && C.Dst != C.Src) {
          const uint8_t TSrc = C.Src;
          const uint8_t Dst = C.Dst;
          if (IsTempVecLiveAfter(j + 1u, TSrc)) continue;
          for (size_t p = j; p > 0u; --p) {
            if (BlkChanged && Dropped3[p - 1u]) continue;
            Cir3Record& P = LB[b].Records.Data[p - 1u];
            const Cir3Op POp = static_cast<Cir3Op>(P.Op);
            if (RecWritesVecSlotCir3(P, TSrc)) {
              if (IsFusableVecProducerCir3(P)) {
                if (POp == Cir3Op::VecXor && P.Src == TSrc && P.Src2 == TSrc) {
                  P.Src = Dst;
                  P.Src2 = Dst;
                }
                P.Dst = Dst;
                MarkDrop3(j);
                if (POp == Cir3Op::VecMov && P.Width == 16u && P.FlagsMode == 0u &&
                    P.Imm == 0u && P.Src == Dst && (AllowEmpty || Kept3 > 1u)) {
                  MarkDrop3(p - 1u);
                }
              }
              break;
            }
            if (IsFaultingOrSideEffectOpCir3(POp)) break;
            if (RecReadsVecSlotCir3(P, TSrc) || RecWritesVecSlotCir3(P, Dst) || RecReadsVecSlotCir3(P, Dst)) break;
          }
        }
      }
      if (BlkChanged) {
        size_t W = 0u;
        for (size_t r = 0u; r < LB[b].Records.Count; ++r) {
          if (!Dropped3[r]) LB[b].Records.Data[W++] = LB[b].Records.Data[r];
        }
        LB[b].Records.Count = W;
        RecomputeBlockMasks(b);
        AnyPass3Changed = true;
      }
    }
    if (AnyPass3Changed) {
      AnyVecUpwardUse = false;
      AllUpwardGpr = 0ULL;
      AllUpwardVec = 0u;
      for (size_t b = 0u; b < BlockCount; ++b) {
        if (LB[b].HasVecUpwardUse) AnyVecUpwardUse = true;
        AllUpwardGpr |= LB[b].UpwardUseMask;
        AllUpwardVec |= VecUpwardUse[b];
      }
      if (AnyTempDstInRegion) SolveLiveness();
    }
    (void)AnyVecTempInRegion;

    if (AnyTempDstInRegion) for (size_t b = 0u; b < BlockCount; ++b) {
      if (!LB[b].HasTempDst || LB[b].Records.Count == 0u) continue;
      uint64_t Live = LiveOut[b];
      if (LB[b].TermKind == static_cast<uint8_t>(Cir3TermKind::IndirectJmp) &&
          IsTempSlot(LB[b].CondKind)) {
        Live |= (1ULL << LB[b].CondKind);
      }
      const bool HasPred = ((LB[b].EdgeFlags & kCir4EdgeTempPred) != 0u);
      const size_t StartIdx = HasPred ? (LB[b].Records.Count - 1u) : LB[b].Records.Count;
      if (HasPred) StepLivenessGpr(LB[b].Records.Data[StartIdx], Live, /*KillDef=*/true, /*MarkUse=*/true);
      const bool AllowEmpty =
          (LB[b].TermKind != static_cast<uint8_t>(Cir3TermKind::StraightLine)) ||
          ((LB[b].EdgeFlags & kCir4EdgeFtInternal) != 0u);
      uint8_t Drop[kCir3MaxRecords];
      size_t Kept = LB[b].Records.Count;
      bool DroppedAny = false;
      for (size_t idx = StartIdx; idx > 0u; --idx) {
        const size_t r = idx - 1u;
        const Cir3Record& Rec = LB[b].Records.Data[r];
        if (IsPureDeadGprTempRec(Rec) && (Live & (1ULL << Rec.Dst)) == 0ULL &&
            (AllowEmpty || Kept > 1u)) {
          if (!DroppedAny) {
            DroppedAny = true;
            std::memset(Drop, 0, LB[b].Records.Count);
          }
          Drop[r] = 1u;
          --Kept;
          continue;
        }
        StepLivenessGpr(Rec, Live, /*KillDef=*/true, /*MarkUse=*/true);
      }
      if (DroppedAny) {
        size_t W = 0u;
        for (size_t r = 0u; r < LB[b].Records.Count; ++r) {
          if (!Drop[r]) LB[b].Records.Data[W++] = LB[b].Records.Data[r];
        }
        LB[b].Records.Count = W;
        RecomputeBlockMasks(b);
      }
    }
    TotalRecs = 0u;
    for (size_t b = 0u; b < BlockCount; ++b) {
      TotalRecs += static_cast<uint32_t>(LB[b].Records.Count);
    }
  }

  if (TotalRecs > kCir3MaxRecords) {
    if (__builtin_expect(Prof != nullptr, 0)) {
      Prof->LastDeclSite = 7u;
      Prof->LastDeclBlks = static_cast<uint32_t>(BlockCount);
    }
    return Reject(Input.EntryRIP, "record_count_overflow", "cir4_post_compact_gt128");
  }
  if (TotalGuestInsns < kCir3MinGuestInsns) return Reject(Input.EntryRIP, "guest_insn_count_invalid");
  size_t TotalBytes = kCir4HeaderBytes + BlockCount * kCir4BlockBytes + TotalRecs * kCir3RecordBytes;
  if (TotalBytes > kCir4MaxBytes) return Reject(Input.EntryRIP, "cir4_byte_size_overflow");

  uint64_t AnyGprUpwardUse = 0ULL;
  for (size_t b = 0u; b < BlockCount; ++b) AnyGprUpwardUse |= LB[b].UpwardUseMask;
  if (AnyGprUpwardUse != 0ULL) {
    uint64_t InDef[kCir4MaxBlocks];
    std::memset(InDef, 0, BlockCount * sizeof(uint64_t));
    uint32_t ReachMask = 1u;
    bool Changed = true;
    while (Changed) {
      Changed = false;
      for (size_t b = 0u; b < BlockCount; ++b) {
        if ((ReachMask & (1u << b)) == 0u) continue;
        const uint64_t OutB = InDef[b] | LB[b].LocalDefMask;
        const uint8_t NS = SuccCnt[b];
        for (uint8_t si = 0u; si < NS; ++si) {
          const size_t s = SuccTbl[b][si];
          const uint32_t SBit = 1u << s;
          if ((ReachMask & SBit) == 0u) { ReachMask |= SBit; InDef[s] = OutB; Changed = true; }
          else {
            const uint64_t Next = InDef[s] & OutB;
            if (Next != InDef[s]) { InDef[s] = Next; Changed = true; }
          }
        }
      }
    }
    for (size_t b = 0u; b < BlockCount; ++b) {
      if ((ReachMask & (1u << b)) == 0u) continue;
      const uint64_t Missing = LB[b].UpwardUseMask & ~InDef[b];
      if (Missing != 0ULL) {
        uint32_t NumPred = 0u;
        bool HasBackEdge = false;
        uint64_t UnionPredDef = 0ULL;
        for (size_t p = 0u; p < BlockCount; ++p) {
          if ((ReachMask & (1u << p)) == 0u) continue;
          const uint8_t PNS = SuccCnt[p];
          for (uint8_t si = 0u; si < PNS; ++si) {
            if (SuccTbl[p][si] == b) {
              ++NumPred;
              UnionPredDef |= (InDef[p] | LB[p].LocalDefMask);
              if (p >= b) HasBackEdge = true;
            }
          }
        }
        const char* Cause =
            (b == 0u) ? "entry_undef"
            : (NumPred == 1u) ? "single_pred_undef"
            : HasBackEdge ? ((Missing & ~UnionPredDef) == 0ULL ? "loop_partial_def" : "loop_undef")
            : ((Missing & ~UnionPredDef) == 0ULL ? "merge_partial_def" : "merge_all_undef");
        return Reject(Input.EntryRIP, "cir4_undef_cross_block_temp", Cause);
      }
    }
  }

  // Exact must-alias fixed point for cross-block upward-use Vec temps (16..23):
  // rewrite only when ALL reachable paths prove the temp holds the same unmodified
  // architectural xmm0..15 slot; strictly reject any unaliased or clobbered Vec temp.
  if (AnyVecUpwardUse) {
    constexpr uint8_t kNoVecAlias = 0xffu;
    constexpr uint8_t kNumVecTemps = kCir3VecSlots - kCir3VecTempBase;
    auto IsUnaryVecAluExt = [](uint8_t FM) noexcept -> bool {
      return FM == 5u || FM == 9u || FM == 10u || (FM >= 12u && FM <= 14u) ||
             (FM >= 38u && FM <= 43u) || FM == 50u || (FM >= 54u && FM <= 57u) ||
             FM == 59u || FM == 64u || FM == 86u;
    };
    auto WritesVecDst = [](Cir3Op O, uint8_t FM) noexcept -> bool {
      if (O == Cir3Op::VecAluExt && (FM == 90u || FM == 91u || FM == 6u || FM == 69u)) return true;
      if (O == Cir3Op::ScalarFConvertCmp && FM != 0u) return true;
      switch (O) {
      case Cir3Op::VecLoad: case Cir3Op::VecFromGpr: case Cir3Op::VecInsertElem:
      case Cir3Op::VecBsl: case Cir3Op::VecMov: case Cir3Op::VecXor: case Cir3Op::VecAnd:
      case Cir3Op::VecOr: case Cir3Op::VecCmpEqB: case Cir3Op::VecZipLo: case Cir3Op::VecZipHi:
      case Cir3Op::VecAddI: case Cir3Op::VecSubI: case Cir3Op::VecAluExt: case Cir3Op::VecShiftI:
      case Cir3Op::VecExtr: case Cir3Op::VecElem: case Cir3Op::ScalarFAluInsert:
      case Cir3Op::PackedFAluCmp:
        return true;
      default:
        return false;
      }
    };
    auto UpdateVecAliasForRec = [&](const Cir3Record& R, uint8_t Alias[kNumVecTemps]) noexcept {
      const Cir3Op Op = static_cast<Cir3Op>(R.Op);
      if (!WritesVecDst(Op, R.FlagsMode)) return;
      const bool IsFullMov = (Op == Cir3Op::VecMov && R.Width == 16u &&
                              R.FlagsMode == 0u && R.Imm == 0u && R.Dst != R.Src);
      uint8_t SrcAlias = kNoVecAlias;
      if (IsFullMov) {
        if (R.Src < kGuestXmmCount) SrcAlias = R.Src;
        else if (R.Src >= kCir3VecTempBase && R.Src < kCir3VecSlots) {
          SrcAlias = Alias[R.Src - kCir3VecTempBase];
        }
      }
      if (R.Dst < kGuestXmmCount) {
        for (uint8_t t = 0u; t < kNumVecTemps; ++t) {
          if (Alias[t] == R.Dst) Alias[t] = kNoVecAlias;
        }
      } else if (R.Dst >= kCir3VecTempBase && R.Dst < kCir3VecSlots) {
        Alias[R.Dst - kCir3VecTempBase] = kNoVecAlias;
      }
      if (IsFullMov) {
        if (R.Dst < kGuestXmmCount && R.Src >= kCir3VecTempBase && R.Src < kCir3VecSlots) {
          const uint8_t TIdx = R.Src - kCir3VecTempBase;
          if (Alias[TIdx] == kNoVecAlias) Alias[TIdx] = R.Dst;
        } else if (R.Dst >= kCir3VecTempBase && R.Dst < kCir3VecSlots) {
          Alias[R.Dst - kCir3VecTempBase] = SrcAlias;
        }
      }
    };
    uint8_t InVecAlias[kCir4MaxBlocks][kNumVecTemps];
    uint32_t VecVisitMask = 1u;
    for (size_t b = 0u; b < BlockCount; ++b) {
      std::memset(InVecAlias[b], kNoVecAlias, kNumVecTemps);
    }
    bool VecChanged = true;
    while (VecChanged) {
      VecChanged = false;
      for (size_t b = 0u; b < BlockCount; ++b) {
        if ((VecVisitMask & (1u << b)) == 0u) continue;
        uint8_t OutA[kNumVecTemps];
        std::memcpy(OutA, InVecAlias[b], kNumVecTemps);
        for (size_t i = 0u; i < LB[b].Records.Count; ++i) {
          UpdateVecAliasForRec(LB[b].Records.Data[i], OutA);
        }
        const uint8_t NS = SuccCnt[b];
        for (uint8_t si = 0u; si < NS; ++si) {
          const size_t s = SuccTbl[b][si];
          const uint32_t SBit = 1u << s;
          if ((VecVisitMask & SBit) == 0u) {
            VecVisitMask |= SBit;
            std::memcpy(InVecAlias[s], OutA, kNumVecTemps);
            VecChanged = true;
          } else {
            for (uint8_t t = 0u; t < kNumVecTemps; ++t) {
              if (InVecAlias[s][t] != kNoVecAlias && InVecAlias[s][t] != OutA[t]) {
                InVecAlias[s][t] = kNoVecAlias;
                VecChanged = true;
              }
            }
          }
        }
      }
    }
    bool DroppedAnyNoop = false;
    for (size_t b = 0u; b < BlockCount; ++b) {
      if ((VecVisitMask & (1u << b)) == 0u || !LB[b].HasVecUpwardUse) continue;
      uint8_t CurA[kNumVecTemps];
      std::memcpy(CurA, InVecAlias[b], kNumVecTemps);
      uint8_t LocalVecDef = 0u;
      auto RewriteUpward = [&](uint8_t& Slot) noexcept -> bool {
        if (Slot >= kCir3VecTempBase && Slot < kCir3VecSlots) {
          const uint8_t TIdx = Slot - kCir3VecTempBase;
          if ((LocalVecDef & static_cast<uint8_t>(1u << TIdx)) == 0u) {
            if (CurA[TIdx] >= kGuestXmmCount) return false;
            Slot = CurA[TIdx];
          }
        }
        return true;
      };
      size_t WriteIdx = 0u;
      for (size_t i = 0u; i < LB[b].Records.Count; ++i) {
        const Cir3Record OrigR = LB[b].Records.Data[i];
        Cir3Record R = OrigR;
        const Cir3Op Op = static_cast<Cir3Op>(R.Op);
        if (Op == Cir3Op::VecAluExt && R.FlagsMode == 91u) {
          if (R.Dst >= kCir3VecTempBase && R.Dst < kCir3VecSlots &&
              (LocalVecDef & static_cast<uint8_t>(1u << (R.Dst - kCir3VecTempBase))) == 0u) {
            return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          }
        } else if (Op == Cir3Op::VecStore) {
          if (!RewriteUpward(R.Src2)) return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
        } else if (Op == Cir3Op::VecInsertElem || Op == Cir3Op::VecToGpr ||
                   Op == Cir3Op::VecExtractElem || Op == Cir3Op::VecPmovmskb) {
          if (!RewriteUpward(R.Src)) return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
        } else if (Op == Cir3Op::VecBsl) {
          uint8_t ResS = static_cast<uint8_t>(R.Reserved);
          if (!RewriteUpward(R.Src) || !RewriteUpward(R.Src2) || !RewriteUpward(ResS)) {
            return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          }
          R.Reserved = ResS;
        } else if ((Op == Cir3Op::VecAluExt &&
                    (R.FlagsMode == 90u || R.FlagsMode == 6u || R.FlagsMode == 69u)) ||
                   Op == Cir3Op::VecLoad || Op == Cir3Op::VecFromGpr) {
          // no Vec source operands
        } else if (Op == Cir3Op::VecXor && R.Dst == R.Src && R.Src == R.Src2) {
          // Pure self-zeroing idiom: no upward Vec temp read.
        } else if (Op == Cir3Op::ScalarFCmp || Op == Cir3Op::ScalarFAluInsert ||
                   Op == Cir3Op::PackedFAluCmp) {
          if (!RewriteUpward(R.Src) || !RewriteUpward(R.Src2)) {
            return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          }
        } else if (Op == Cir3Op::ScalarFConvertCmp) {
          if (!RewriteUpward(R.Src)) return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          if ((R.FlagsMode == 1u || R.FlagsMode == 3u) && !RewriteUpward(R.Src2)) {
            return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          }
        } else if (Op == Cir3Op::VecMov || Op == Cir3Op::VecXor || Op == Cir3Op::VecAnd ||
                   Op == Cir3Op::VecOr || Op == Cir3Op::VecCmpEqB || Op == Cir3Op::VecZipLo ||
                   Op == Cir3Op::VecZipHi || Op == Cir3Op::VecAddI || Op == Cir3Op::VecSubI ||
                   Op == Cir3Op::VecAluExt || Op == Cir3Op::VecShiftI || Op == Cir3Op::VecExtr ||
                   Op == Cir3Op::VecElem) {
          if (!RewriteUpward(R.Src)) return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          if (Op != Cir3Op::VecMov && !(Op == Cir3Op::VecElem && R.FlagsMode == 0u) &&
              !(Op == Cir3Op::VecAluExt && IsUnaryVecAluExt(R.FlagsMode))) {
            if (!RewriteUpward(R.Src2)) return Reject(Input.EntryRIP, "cir4_undef_cross_block_vec_temp");
          }
        }
        UpdateVecAliasForRec(OrigR, CurA);
        if (WritesVecDst(Op, OrigR.FlagsMode) &&
            OrigR.Dst >= kCir3VecTempBase && OrigR.Dst < kCir3VecSlots) {
          LocalVecDef |= static_cast<uint8_t>(1u << (OrigR.Dst - kCir3VecTempBase));
        }
        if (Op == Cir3Op::VecMov && R.Width == 16u && R.FlagsMode == 0u &&
            R.Imm == 0u && R.Dst == R.Src) {
          DroppedAnyNoop = true;
          continue;
        }
        LB[b].Records.Data[WriteIdx++] = R;
      }
      LB[b].Records.Count = WriteIdx;
    }
    if (DroppedAnyNoop) {
      TotalRecs = 0u;
      for (size_t b = 0u; b < BlockCount; ++b) {
        TotalRecs += static_cast<uint32_t>(LB[b].Records.size());
      }
      TotalBytes = kCir4HeaderBytes + BlockCount * kCir4BlockBytes + TotalRecs * kCir3RecordBytes;
    }
  }

  if (HasCycle && Input.SkipCyclic) {
    ColdIR2BExportResult Out = Reject(Input.EntryRIP, "cyclic_region_skipped");
    Out.IsCyclic = true;
    return Out;
  }
  const uint8_t MaxSteps = HasCycle ? kCir4MaxSteps : static_cast<uint8_t>(BlockCount);
  const uint64_t TC4Emit0 = ProfNowNs(Prof);
  if (Prof) Prof->Cir4CfgLivenessNs += TC4Emit0 - TC4Live0;

  uint8_t Cir4StackBuf[kCir4MaxBytes];
  StackWriter W{Cir4StackBuf, 0u};
  for (uint8_t M : kCir4Magic) W.U8(M);
  W.U32LE(static_cast<uint32_t>(TotalBytes));
  W.U64LE(Input.EntryRIP);
  W.U8(static_cast<uint8_t>(BlockCount));
  W.U8(MaxSteps);
  W.U8(kCir4HdrFlagSafePred);
  W.U8(0u);
  W.U32LE(TotalRecs);
  uint16_t RecCursor = 0u;
  for (size_t b = 0u; b < BlockCount; ++b) {
    const auto& B = LB[b];
    const uint16_t RC = static_cast<uint16_t>(B.Records.size());
    W.U16LE(RecCursor);
    W.U16LE(RC);
    W.U8(B.TermKind);
    W.U8(B.CondKind);
    W.U8(B.EdgeFlags);
    W.U8(static_cast<uint8_t>(B.GuestInsns));
    W.U64LE(B.FtTarget);
    W.U64LE(B.TkTarget);
    RecCursor = static_cast<uint16_t>(RecCursor + RC);
  }
  for (size_t b = 0u; b < BlockCount; ++b) {
    W.Records(LB[b].Records.Data, LB[b].Records.Count);
  }

  ColdIR2BExportResult Out;
  Out.Success = true;
  Out.IsCyclic = HasCycle;
  Out.EntryRIP = Input.EntryRIP;
  Out.FallthroughRIP = LB[0].FtTarget;
  Out.TakenRIP = LB[0].TkTarget;
  Out.TermKind = LB[0].TermKind;
  Out.CondKind = LB[0].CondKind;
  Out.GuestInsns = static_cast<uint16_t>(TotalGuestInsns);
  Out.RecordCount = TotalRecs;
  Out.Cir3Bytes.assign(Cir4StackBuf, Cir4StackBuf + TotalBytes);
  if (Prof) Prof->EmitSerializeNs += ProfNowNs(Prof) - TC4Emit0;
  return Out;
}

} // namespace Wafex::ColdIR
