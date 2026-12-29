// SPDX-License-Identifier: MIT
#include "Interface/Core/GuestIRCompiler.h"
#include "Interface/Core/TailCache.h"
#include "Tools/GuestELFProbe/ELFProbeBounds.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// Z3 W497: opt-in ASLR-style PIE load bias (WAFEX_GUEST_ELF_LOAD_BIAS, page
// aligned, [64 KiB, 64 MiB)). Unset/invalid keeps the historical 0x01000000.
uint64_t PieLoadBias() {
  const char* B = std::getenv("WAFEX_GUEST_ELF_LOAD_BIAS");
  if (B && *B) {
    const uint64_t V = std::strtoull(B, nullptr, 0);
    if (V >= 0x10000ULL && V < 0x4000000ULL && (V & 0xfffULL) == 0ULL) return V;
  }
  return 0x01000000ULL;
}

struct Segment {
  uint64_t VAddr {0};
  uint64_t MemSz {0};
  uint64_t FileSz {0};
  uint64_t FileOff {0};
  uint32_t Flags {0};
};

struct Relocation {
  uint64_t Addr {0};
  uint64_t Val {0};
};

struct FuncSymbol {
  std::string Name;
  uint64_t Addr {0};
  uint64_t Size {0};
};

struct LoadedELF {
  FEXCore::GuestArch Arch {FEXCore::GuestArch::Unknown};
  bool Is64Bit {false};
  uint64_t Entry {0};
  uint64_t LoadBias {0};
  uint64_t PhdrAddr {0};
  uint16_t PhentSize {0};
  uint16_t Phnum {0};
  uint64_t MemoryPages {1024}; // 64 MiB default
  std::vector<uint8_t> FileBytes;
  std::vector<Segment> Segments;
  std::vector<Relocation> Relocations;
  std::vector<FuncSymbol> Functions;
  std::vector<std::pair<uint64_t, uint64_t>> ExecRanges;
  std::vector<uint64_t> ReturnTargets;
  std::vector<uint64_t> IndirectReturnTargets;
  std::unordered_set<uint64_t> IndirectJumpFuncs;
  std::map<uint64_t, std::vector<uint64_t>> CallGraph;
  size_t TailCallEdgeCount {0};
};

const char* ArchName(FEXCore::GuestArch Arch) {
  switch (Arch) {
  case FEXCore::GuestArch::Arm64: return "arm64";
  case FEXCore::GuestArch::Arm32: return "arm32";
  case FEXCore::GuestArch::RiscV64: return "riscv64";
  case FEXCore::GuestArch::RiscV32: return "riscv32";
  case FEXCore::GuestArch::X86_64: return "x86_64";
  default: return "unknown";
  }
}

bool LoadELFFile(const std::string& Path, LoadedELF& Out, std::string& Err) {
  std::ifstream In(Path, std::ios::binary | std::ios::ate);
  if (!In) {
    Err = "Failed to open ELF file: " + Path;
    return false;
  }
  const auto Sz = In.tellg();
  if (Sz < static_cast<std::streamoff>(sizeof(Elf32_Ehdr))) {
    Err = "File too small for ELF header";
    return false;
  }
  Out.FileBytes.resize(static_cast<size_t>(Sz));
  In.seekg(0);
  if (!In.read(reinterpret_cast<char*>(Out.FileBytes.data()), Sz)) {
    Err = "Failed to read ELF file: " + Path;
    return false;
  }

  using Wafex::GuestELFProbe::CheckedAdd;
  using Wafex::GuestELFProbe::ComputeMemoryPages;
  using Wafex::GuestELFProbe::HasByteRange;
  using Wafex::GuestELFProbe::RangeContains;
  using Wafex::GuestELFProbe::ReadBoundedCString;
  using Wafex::GuestELFProbe::TableEntryOffset;

  const auto* Ident = Out.FileBytes.data();
  if (std::memcmp(Ident, ELFMAG, SELFMAG) != 0 || Ident[EI_DATA] != ELFDATA2LSB) {
    Err = "Only little-endian ELF files are supported";
    return false;
  }

  uint64_t MaxEnd = 0;
  if (Ident[EI_CLASS] == ELFCLASS64) {
    if (Out.FileBytes.size() < sizeof(Elf64_Ehdr)) {
      Err = "Truncated ELF64 header";
      return false;
    }
    Elf64_Ehdr Ehdr {};
    std::memcpy(&Ehdr, Out.FileBytes.data(), sizeof(Ehdr));
    if (Ehdr.e_machine == EM_AARCH64) Out.Arch = FEXCore::GuestArch::Arm64;
    else if (Ehdr.e_machine == EM_RISCV) Out.Arch = FEXCore::GuestArch::RiscV64;
    else if (Ehdr.e_machine == EM_X86_64) Out.Arch = FEXCore::GuestArch::X86_64;
    else {
      Err = "Unsupported ELF64 e_machine";
      return false;
    }
    Out.Is64Bit = true;
    Out.LoadBias = (Ehdr.e_type == ET_DYN) ? PieLoadBias() : 0ULL;
    Out.Entry = Ehdr.e_entry + Out.LoadBias;
    Out.PhentSize = Ehdr.e_phentsize;
    Out.Phnum = Ehdr.e_phnum;

    for (uint16_t i = 0; i < Ehdr.e_phnum; ++i) {
      size_t Off = 0;
      if (!TableEntryOffset(Ehdr.e_phoff, Ehdr.e_phentsize, sizeof(Elf64_Phdr), i, Out.FileBytes.size(), Off)) break;
      Elf64_Phdr Ph {};
      std::memcpy(&Ph, Out.FileBytes.data() + Off, sizeof(Ph));
      if (Ph.p_type == PT_PHDR) {
        uint64_t PhdrAddr = 0;
        if (CheckedAdd(Ph.p_vaddr, Out.LoadBias, PhdrAddr)) {
          Out.PhdrAddr = PhdrAddr;
        }
      }
      if (Ph.p_type == PT_LOAD && Ph.p_memsz > 0) {
        uint64_t VAddr = 0;
        uint64_t SegEnd = 0;
        if (!CheckedAdd(Ph.p_vaddr, Out.LoadBias, VAddr) || !CheckedAdd(VAddr, Ph.p_memsz, SegEnd)) {
          Err = "PT_LOAD virtual address range overflow";
          return false;
        }
        if (Ph.p_filesz > 0 && !HasByteRange(Out.FileBytes.size(), Ph.p_offset, Ph.p_filesz)) {
          Err = "PT_LOAD file range out of bounds";
          return false;
        }
        Segment S {VAddr, Ph.p_memsz, Ph.p_filesz, Ph.p_offset, Ph.p_flags};
        Out.Segments.push_back(S);
        MaxEnd = std::max(MaxEnd, SegEnd);
        if (Out.PhdrAddr == 0 && RangeContains(Ph.p_offset, Ph.p_filesz, Ehdr.e_phoff, 1)) {
          Out.PhdrAddr = S.VAddr + (Ehdr.e_phoff - Ph.p_offset);
        }
      }
    }
    for (uint16_t i = 0; i < Ehdr.e_shnum; ++i) {
      size_t Off = 0;
      if (!TableEntryOffset(Ehdr.e_shoff, Ehdr.e_shentsize, sizeof(Elf64_Shdr), i, Out.FileBytes.size(), Off)) break;
      Elf64_Shdr Sh {};
      std::memcpy(&Sh, Out.FileBytes.data() + Off, sizeof(Sh));
      if (Sh.sh_type == SHT_PROGBITS && (Sh.sh_flags & SHF_EXECINSTR) != 0 && Sh.sh_size > 0) {
        uint64_t ExecStart = 0;
        uint64_t ExecEnd = 0;
        if (CheckedAdd(Sh.sh_addr, Out.LoadBias, ExecStart) && CheckedAdd(ExecStart, Sh.sh_size, ExecEnd)) {
          Out.ExecRanges.push_back({ExecStart, ExecEnd});
        }
      }
      if (Sh.sh_type == SHT_RELA && Sh.sh_entsize == sizeof(Elf64_Rela) &&
          HasByteRange(Out.FileBytes.size(), Sh.sh_offset, Sh.sh_size)) {
        const size_t ShEnd = static_cast<size_t>(Sh.sh_offset + Sh.sh_size);
        for (size_t ROff = static_cast<size_t>(Sh.sh_offset); ROff <= ShEnd && ShEnd - ROff >= sizeof(Elf64_Rela);
             ROff += sizeof(Elf64_Rela)) {
          Elf64_Rela R {};
          std::memcpy(&R, Out.FileBytes.data() + ROff, sizeof(R));
          const uint32_t Type = ELF64_R_TYPE(R.r_info);
          if ((Out.Arch == FEXCore::GuestArch::Arm64 && Type == 1027 /* R_AARCH64_RELATIVE */) ||
              (Out.Arch == FEXCore::GuestArch::RiscV64 && Type == 3 /* R_RISCV_RELATIVE */) ||
              (Out.Arch == FEXCore::GuestArch::X86_64 && Type == 8 /* R_X86_64_RELATIVE */)) {
            Out.Relocations.push_back({R.r_offset + Out.LoadBias, static_cast<uint64_t>(R.r_addend) + Out.LoadBias});
          }
        }
      } else if (Sh.sh_type == SHT_SYMTAB && Sh.sh_entsize == sizeof(Elf64_Sym) && Sh.sh_link < Ehdr.e_shnum &&
                 HasByteRange(Out.FileBytes.size(), Sh.sh_offset, Sh.sh_size)) {
        size_t StrOff = 0;
        if (TableEntryOffset(Ehdr.e_shoff, Ehdr.e_shentsize, sizeof(Elf64_Shdr), Sh.sh_link, Out.FileBytes.size(), StrOff)) {
          Elf64_Shdr StrSh {};
          std::memcpy(&StrSh, Out.FileBytes.data() + StrOff, sizeof(StrSh));
          if (HasByteRange(Out.FileBytes.size(), StrSh.sh_offset, StrSh.sh_size)) {
            const size_t SymEnd = static_cast<size_t>(Sh.sh_offset + Sh.sh_size);
            for (size_t SOff = static_cast<size_t>(Sh.sh_offset); SOff <= SymEnd && SymEnd - SOff >= sizeof(Elf64_Sym);
                 SOff += sizeof(Elf64_Sym)) {
              Elf64_Sym Sym {};
              std::memcpy(&Sym, Out.FileBytes.data() + SOff, sizeof(Sym));
              std::string Name;
              uint64_t SymAddr = 0;
              if (ELF64_ST_TYPE(Sym.st_info) == STT_FUNC && Sym.st_value != 0 && Sym.st_size > 0 &&
                  CheckedAdd(Sym.st_value, Out.LoadBias, SymAddr) &&
                  RangeContains(0, std::numeric_limits<uint64_t>::max(), SymAddr, Sym.st_size) &&
                  ReadBoundedCString(Out.FileBytes.data(), Out.FileBytes.size(), StrSh.sh_offset, StrSh.sh_size,
                                     Sym.st_name, Name)) {
                Out.Functions.push_back({std::move(Name), SymAddr, Sym.st_size});
              }
            }
          }
        }
      }
    }
  } else if (Ident[EI_CLASS] == ELFCLASS32) {
    Elf32_Ehdr Ehdr {};
    std::memcpy(&Ehdr, Out.FileBytes.data(), sizeof(Ehdr));
    if (Ehdr.e_machine == EM_ARM) Out.Arch = FEXCore::GuestArch::Arm32;
    else if (Ehdr.e_machine == EM_RISCV) Out.Arch = FEXCore::GuestArch::RiscV32;
    else {
      Err = "Unsupported ELF32 e_machine";
      return false;
    }
    Out.Is64Bit = false;
    Out.LoadBias = (Ehdr.e_type == ET_DYN) ? PieLoadBias() : 0ULL;
    Out.Entry = static_cast<uint64_t>(Ehdr.e_entry) + Out.LoadBias;

    for (uint16_t i = 0; i < Ehdr.e_phnum; ++i) {
      size_t Off = 0;
      if (!TableEntryOffset(Ehdr.e_phoff, Ehdr.e_phentsize, sizeof(Elf32_Phdr), i, Out.FileBytes.size(), Off)) break;
      Elf32_Phdr Ph {};
      std::memcpy(&Ph, Out.FileBytes.data() + Off, sizeof(Ph));
      if (Ph.p_type == PT_LOAD && Ph.p_memsz > 0) {
        if (Ph.p_filesz > 0 && !HasByteRange(Out.FileBytes.size(), Ph.p_offset, Ph.p_filesz)) {
          Err = "PT_LOAD file range out of bounds";
          return false;
        }
        uint64_t VAddr = static_cast<uint64_t>(Ph.p_vaddr) + Out.LoadBias;
        uint64_t SegEnd = 0;
        if (!CheckedAdd(VAddr, Ph.p_memsz, SegEnd)) {
          Err = "PT_LOAD virtual address range overflow";
          return false;
        }
        Segment S {VAddr, Ph.p_memsz, Ph.p_filesz, Ph.p_offset, Ph.p_flags};
        Out.Segments.push_back(S);
        MaxEnd = std::max(MaxEnd, SegEnd);
      }
    }
  } else {
    Err = "Unknown ELF class";
    return false;
  }

  if (Out.Segments.empty()) {
    Err = "No PT_LOAD segments found";
    return false;
  }
  // Reserve enough pages for ELF + 32 MiB brk/mmap/stack + 3 MiB TailCache headroom (capped at 4096 pages = 256 MiB).
  // When opt-in ASLR bias (WAFEX_GUEST_ELF_LOAD_BIAS) is set on a PIE, size
  // against the fixed 64 MiB bias ceiling so BudgetMemoryPages stays invariant
  // across randomized load bases while always remaining >= ComputeMemoryPages(MaxEnd).
  if (Out.LoadBias != 0ULL && std::getenv("WAFEX_GUEST_ELF_LOAD_BIAS") != nullptr &&
      Out.LoadBias < 0x04000000ULL && MaxEnd >= Out.LoadBias) {
    Out.MemoryPages = std::max(
        ComputeMemoryPages(MaxEnd),
        ComputeMemoryPages((MaxEnd - Out.LoadBias) + 0x04000000ULL));
  } else {
    Out.MemoryPages = ComputeMemoryPages(MaxEnd);
  }

  // Statically discover call-return continuation PCs in executable segments so AOT batches
  // can pack both function entries and return continuations into a single Wasm module.
  auto InExecRange = [&](uint64_t Addr) -> bool {
    if (Out.ExecRanges.empty()) return true;
    for (const auto& R : Out.ExecRanges) {
      if (Addr >= R.first && Addr < R.second) return true;
    }
    return false;
  };
  std::unordered_set<uint64_t> KnownFuncAddrs;
  KnownFuncAddrs.insert(Out.Entry);
  std::vector<std::pair<uint64_t, uint64_t>> FuncRanges;
  FuncRanges.reserve(Out.Functions.size());
  for (const auto& F : Out.Functions) {
    KnownFuncAddrs.insert(F.Addr);
    if (F.Size > 0) {
      FuncRanges.push_back({F.Addr, F.Addr + F.Size});
    }
  }
  std::sort(FuncRanges.begin(), FuncRanges.end());
  auto EnclosingFunc = [&](uint64_t PC) -> uint64_t {
    auto It = std::upper_bound(
        FuncRanges.begin(), FuncRanges.end(), PC,
        [](uint64_t Value, const std::pair<uint64_t, uint64_t>& Range) { return Value < Range.first; });
    if (It == FuncRanges.begin()) return 0;
    --It;
    return (PC >= It->first && PC < It->second) ? It->first : 0;
  };
  std::vector<std::pair<uint64_t, uint64_t>> TailCallEdges;
  for (const auto& S : Out.Segments) {
    if ((S.Flags & PF_X) == 0 || S.FileSz == 0 || !HasByteRange(Out.FileBytes.size(), S.FileOff, S.FileSz)) continue;
    const uint8_t* Code = Out.FileBytes.data() + S.FileOff;
    if (Out.Arch == FEXCore::GuestArch::Arm64) {
      for (size_t Off = 0; Off + 4 <= S.FileSz; Off += 4) {
        const uint64_t InsnPC = S.VAddr + Off;
        if (!InExecRange(InsnPC)) continue;
        uint32_t Insn = 0;
        std::memcpy(&Insn, Code + Off, 4);
        if ((Insn & 0xFC000000u) == 0x94000000u) {
          const uint64_t RetPC = InsnPC + 4;
          if (!InExecRange(RetPC)) continue;
          const int64_t Imm26 = static_cast<int64_t>(static_cast<int32_t>(Insn << 6) >> 6) * 4;
          const uint64_t Callee = static_cast<uint64_t>(static_cast<int64_t>(InsnPC) + Imm26);
          Out.ReturnTargets.push_back(RetPC);
          Out.CallGraph[Callee].push_back(RetPC);
        } else if ((Insn & 0xFC000000u) == 0x14000000u) {
          const int64_t Imm26 = static_cast<int64_t>(static_cast<int32_t>(Insn << 6) >> 6) * 4;
          const uint64_t Callee = static_cast<uint64_t>(static_cast<int64_t>(InsnPC) + Imm26);
          if (KnownFuncAddrs.count(Callee)) {
            const uint64_t Caller = EnclosingFunc(InsnPC);
            if (Caller != 0 && Caller != Callee) {
              TailCallEdges.push_back({Caller, Callee});
            }
          }
        } else if ((Insn & 0xFFFFFC1Fu) == 0xD63F0000u) {
          const uint64_t RetPC = InsnPC + 4;
          if (!InExecRange(RetPC)) continue;
          Out.ReturnTargets.push_back(RetPC);
          Out.IndirectReturnTargets.push_back(RetPC);
          if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
            Out.IndirectJumpFuncs.insert(Caller);
          }
        } else if ((Insn & 0xFFFFFC1Fu) == 0xD61F0000u) {
          if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
            Out.IndirectJumpFuncs.insert(Caller);
          }
        } else if ((Insn & 0xFFE0001Fu) == 0xD4000001u && Off + 4 < S.FileSz && InExecRange(InsnPC + 4)) {
          Out.ReturnTargets.push_back(InsnPC + 4);
        }
      }
      for (const auto& F : Out.Functions) {
        if (!RangeContains(S.VAddr, S.FileSz, F.Addr, F.Size) || F.Size < 8) continue;
        const size_t FStart = static_cast<size_t>(F.Addr - S.VAddr);
        const size_t FEnd = FStart + static_cast<size_t>(F.Size);
        for (size_t Off = FStart; Off + 4 <= FEnd; Off += 4) {
          uint32_t Insn = 0;
          std::memcpy(&Insn, Code + Off, 4);
          const uint64_t InsnPC = S.VAddr + Off;
          int64_t Rel = 0;
          bool IsBranch = false;
          if ((Insn & 0xFC000000u) == 0x14000000u) {
            Rel = static_cast<int64_t>(static_cast<int32_t>(Insn << 6) >> 6) * 4;
            IsBranch = true;
          } else if ((Insn & 0xFF000010u) == 0x54000000u || (Insn & 0x7E000000u) == 0x34000000u) {
            Rel = static_cast<int64_t>(static_cast<int32_t>((Insn >> 5) << 13) >> 13) * 4;
            IsBranch = true;
          } else if ((Insn & 0x7E000000u) == 0x36000000u) {
            Rel = static_cast<int64_t>(static_cast<int32_t>((Insn >> 5) << 18) >> 18) * 4;
            IsBranch = true;
          }
          if (!IsBranch) continue;
          const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(InsnPC) + Rel);
          if (TargetPC >= F.Addr && TargetPC < InsnPC && !KnownFuncAddrs.count(TargetPC)) {
            const size_t TStart = static_cast<size_t>(TargetPC - S.VAddr);
            for (size_t K = TStart; K + 4 <= Off; K += 4) {
              uint32_t W = 0;
              std::memcpy(&W, Code + K, 4);
              if ((W & 0xFC000000u) == 0x94000000u || (W & 0xFFFFFC1Fu) == 0xD63F0000u ||
                  (W & 0xFFE0001Fu) == 0xD4000001u) {
                Out.ReturnTargets.push_back(TargetPC);
                break;
              }
            }
          }
        }
      }
    } else if (Out.Arch == FEXCore::GuestArch::RiscV64 || Out.Arch == FEXCore::GuestArch::RiscV32) {
      size_t Off = 0;
      while (Off + 2 <= S.FileSz) {
        const uint64_t InsnPC = S.VAddr + Off;
        uint16_t Hw = 0;
        std::memcpy(&Hw, Code + Off, 2);
        if ((Hw & 3u) != 3u) {
          if (InExecRange(InsnPC) && InExecRange(InsnPC + 2)) {
            if (((Hw & 0xF07Fu) == 0x9002u && ((Hw >> 7) & 0x1Fu) != 0u) ||
                (!Out.Is64Bit && (Hw & 0xE003u) == 0x2001u)) {
              const uint64_t RetPC = InsnPC + 2;
              Out.ReturnTargets.push_back(RetPC);
              Out.IndirectReturnTargets.push_back(RetPC);
              if ((Hw & 0xF07Fu) == 0x9002u) {
                if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
                  Out.IndirectJumpFuncs.insert(Caller);
                }
              }
            } else if ((Hw & 0xF07Fu) == 0x8002u && ((Hw >> 7) & 0x1Fu) > 1u) {
              if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
                Out.IndirectJumpFuncs.insert(Caller);
              }
            } else if ((Hw & 0xE003u) == 0xA001u) {
              // C.J imm[11|4|9:8|10|6|7|3:1|5] (sign-extended from bit 11).
              uint32_t CJ = (((Hw >> 12) & 1u) << 11) |
                            (((Hw >> 11) & 1u) << 4) |
                            (((Hw >> 9) & 3u) << 8) |
                            (((Hw >> 8) & 1u) << 10) |
                            (((Hw >> 7) & 1u) << 6) |
                            (((Hw >> 6) & 1u) << 7) |
                            (((Hw >> 3) & 7u) << 1) |
                            (((Hw >> 2) & 1u) << 5);
              if (CJ & 0x800u) CJ |= 0xFFFFF000u;
              const uint64_t Callee = static_cast<uint64_t>(
                  static_cast<int64_t>(InsnPC) + static_cast<int64_t>(static_cast<int32_t>(CJ)));
              if (KnownFuncAddrs.count(Callee)) {
                const uint64_t Caller = EnclosingFunc(InsnPC);
                if (Caller != 0 && Caller != Callee) {
                  TailCallEdges.push_back({Caller, Callee});
                }
              }
            }
          }
          Off += 2;
        } else {
          if (Off + 4 > S.FileSz) break;
          if (!InExecRange(InsnPC) || !InExecRange(InsnPC + 4)) {
            Off += 4;
            continue;
          }
          uint32_t Insn = 0;
          std::memcpy(&Insn, Code + Off, 4);
          if ((Insn & 0xFFFu) == 0x0EFu || (Insn & 0xFFFu) == 0x06Fu) {
            const uint64_t RetPC = InsnPC + 4;
            const uint32_t JImm = ((Insn >> 31) ? 0xFFF00000u : 0u) | (Insn & 0xFF000u) |
                                  ((Insn >> 9) & 0x800u) | ((Insn >> 20) & 0x7FEu);
            const uint64_t Callee = static_cast<uint64_t>(
                static_cast<int64_t>(InsnPC) + static_cast<int64_t>(static_cast<int32_t>(JImm)));
            if ((Insn & 0xFFFu) == 0x0EFu) {
              Out.ReturnTargets.push_back(RetPC);
              Out.CallGraph[Callee].push_back(RetPC);
            } else if (KnownFuncAddrs.count(Callee)) {
              const uint64_t Caller = EnclosingFunc(InsnPC);
              if (Caller != 0 && Caller != Callee) {
                TailCallEdges.push_back({Caller, Callee});
              }
            }
          } else if ((Insn & 0x70FFu) == 0x00E7u) {
            const uint64_t RetPC = InsnPC + 4;
            Out.ReturnTargets.push_back(RetPC);
            Out.IndirectReturnTargets.push_back(RetPC);
            if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
              Out.IndirectJumpFuncs.insert(Caller);
            }
          } else if ((Insn & 0x70FFu) == 0x0067u && ((Insn >> 15) & 0x1Fu) != 1u) {
            if (const uint64_t Caller = EnclosingFunc(InsnPC)) {
              Out.IndirectJumpFuncs.insert(Caller);
            }
          } else if (Insn == 0x00000073u && Off + 4 < S.FileSz) {
            Out.ReturnTargets.push_back(InsnPC + 4);
          }
          Off += 4;
        }
      }
      for (const auto& F : Out.Functions) {
        if (!RangeContains(S.VAddr, S.FileSz, F.Addr, F.Size) || F.Size < 4) continue;
        const size_t FStart = static_cast<size_t>(F.Addr - S.VAddr);
        const size_t FEnd = FStart + static_cast<size_t>(F.Size);
        auto HasRiscVCallInSpan = [&](size_t StartOff, size_t EndOff) -> bool {
          size_t K = StartOff;
          while (K + 2 <= EndOff) {
            uint16_t H = 0;
            std::memcpy(&H, Code + K, 2);
            if ((H & 3u) != 3u) {
              if (((H & 0xF07Fu) == 0x9002u && ((H >> 7) & 0x1Fu) != 0u) ||
                  (!Out.Is64Bit && (H & 0xE003u) == 0x2001u)) {
                return true;
              }
              K += 2;
            } else {
              if (K + 4 > EndOff) break;
              uint32_t W = 0;
              std::memcpy(&W, Code + K, 4);
              if ((W & 0xFFFu) == 0x0EFu || (W & 0x70FFu) == 0x00E7u || W == 0x00000073u) {
                return true;
              }
              K += 4;
            }
          }
          return false;
        };
        size_t Off = FStart;
        while (Off + 2 <= FEnd) {
          const uint64_t InsnPC = S.VAddr + Off;
          uint16_t Hw = 0;
          std::memcpy(&Hw, Code + Off, 2);
          int64_t Rel = 0;
          bool IsBranch = false;
          size_t Step = 2;
          if ((Hw & 3u) != 3u) {
            if ((Hw & 0xE003u) == 0xA001u) {
              uint32_t CJ = (((Hw >> 12) & 1u) << 11) | (((Hw >> 11) & 1u) << 4) |
                            (((Hw >> 9) & 3u) << 8) | (((Hw >> 8) & 1u) << 10) |
                            (((Hw >> 7) & 1u) << 6) | (((Hw >> 6) & 1u) << 7) |
                            (((Hw >> 3) & 7u) << 1) | (((Hw >> 2) & 1u) << 5);
              if (CJ & 0x800u) CJ |= 0xFFFFF000u;
              Rel = static_cast<int32_t>(CJ);
              IsBranch = true;
            } else if ((Hw & 0xC003u) == 0xC001u) {
              uint32_t CB = (((Hw >> 12) & 1u) << 8) | (((Hw >> 5) & 3u) << 6) |
                            (((Hw >> 2) & 1u) << 5) | (((Hw >> 10) & 3u) << 3) |
                            (((Hw >> 3) & 3u) << 1);
              if (CB & 0x100u) CB |= 0xFFFFFE00u;
              Rel = static_cast<int32_t>(CB);
              IsBranch = true;
            }
          } else {
            if (Off + 4 > FEnd) break;
            Step = 4;
            uint32_t Insn = 0;
            std::memcpy(&Insn, Code + Off, 4);
            if ((Insn & 0x7Fu) == 0x63u) {
              uint32_t BImm = ((Insn >> 31) ? 0xFFFFF000u : 0u) |
                              (((Insn >> 7) & 1u) << 11) |
                              (((Insn >> 25) & 0x3Fu) << 5) |
                              (((Insn >> 8) & 0xFu) << 1);
              Rel = static_cast<int32_t>(BImm);
              IsBranch = true;
            } else if ((Insn & 0xFFFu) == 0x06Fu) {
              uint32_t JImm = ((Insn >> 31) ? 0xFFF00000u : 0u) | (Insn & 0xFF000u) |
                              ((Insn >> 9) & 0x800u) | ((Insn >> 20) & 0x7FEu);
              Rel = static_cast<int32_t>(JImm);
              IsBranch = true;
            }
          }
          if (IsBranch) {
            const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(InsnPC) + Rel);
            if (TargetPC >= F.Addr && TargetPC < InsnPC && !KnownFuncAddrs.count(TargetPC)) {
              const size_t TStart = static_cast<size_t>(TargetPC - S.VAddr);
              if (HasRiscVCallInSpan(TStart, Off)) {
                Out.ReturnTargets.push_back(TargetPC);
              }
            }
          }
          Off += Step;
        }
      }
    } else if (Out.Arch == FEXCore::GuestArch::X86_64 && !Out.Functions.empty()) {
      auto TryDecodeX64IndirectLen = [](const uint8_t* Buf, size_t Pos, size_t End, uint8_t& OutRegOp, size_t& OutLen) -> bool {
        size_t P = Pos;
        if (P < End && Buf[P] >= 0x40u && Buf[P] <= 0x4Fu) {
          ++P;
        }
        if (P + 2 > End || Buf[P] != 0xFFu) {
          return false;
        }
        const uint8_t ModRM = Buf[P + 1];
        const uint8_t RegOp = (ModRM >> 3) & 7u;
        if (RegOp != 2u && RegOp != 4u) {
          return false;
        }
        const uint8_t Mod = (ModRM >> 6) & 3u;
        const uint8_t RM = ModRM & 7u;
        size_t Len = (P - Pos) + 2;
        if (Mod != 3u && RM == 4u) {
          if (Pos + Len >= End) return false;
          const uint8_t SIB = Buf[Pos + Len];
          ++Len;
          if (Mod == 0u && (SIB & 7u) == 5u) Len += 4;
        } else if (Mod == 0u && RM == 5u) {
          Len += 4;
        }
        if (Mod == 1u) Len += 1;
        else if (Mod == 2u) Len += 4;
        if (Pos + Len > End) return false;
        OutRegOp = RegOp;
        OutLen = Len;
        return true;
      };
      auto TryDecodeX64IndirectCallLen = [&](const uint8_t* Buf, size_t Pos, size_t End, size_t& OutLen) -> bool {
        uint8_t RegOp = 0;
        return TryDecodeX64IndirectLen(Buf, Pos, End, RegOp, OutLen) && RegOp == 2u;
      };
      for (const auto& F : Out.Functions) {
        if (!RangeContains(S.VAddr, S.FileSz, F.Addr, F.Size) || F.Size < 2) continue;
        const size_t FStart = static_cast<size_t>(F.Addr - S.VAddr);
        const size_t FEnd = FStart + static_cast<size_t>(F.Size);
        for (size_t Off = FStart; Off < FEnd; ++Off) {
          if (Off + 2 < FEnd && Code[Off] == 0x0Fu && Code[Off + 1] == 0x05u) {
            Out.ReturnTargets.push_back(S.VAddr + Off + 2);
          }
          // Backward branch loop-head wrapping an internal call (e.g. jcc/jmp rel8/rel32):
          // when the call's return block branches back to the loop head, it must be an AOT entry.
          const uint64_t InsnPC = S.VAddr + Off;
          auto RecordBackwardLoopHead = [&](uint64_t TargetPC) {
            if (TargetPC >= F.Addr && TargetPC < InsnPC && !KnownFuncAddrs.count(TargetPC)) {
              const size_t TStart = static_cast<size_t>(TargetPC - S.VAddr);
              for (size_t K = TStart; K + 2 <= Off; ++K) {
                size_t IndLen = 0;
                if ((K + 5 <= Off && Code[K] == 0xE8u) || TryDecodeX64IndirectCallLen(Code, K, Off, IndLen)) {
                  Out.ReturnTargets.push_back(TargetPC);
                  break;
                }
              }
            }
          };
          if (Off + 2 <= FEnd && ((Code[Off] >= 0x70u && Code[Off] <= 0x7Fu) || Code[Off] == 0xEBu)) {
            const int8_t Rel8 = static_cast<int8_t>(Code[Off + 1]);
            RecordBackwardLoopHead(static_cast<uint64_t>(static_cast<int64_t>(InsnPC + 2) + Rel8));
          } else if (Off + 6 <= FEnd && Code[Off] == 0x0Fu && Code[Off + 1] >= 0x80u && Code[Off + 1] <= 0x8Fu) {
            int32_t Rel32 = 0;
            std::memcpy(&Rel32, Code + Off + 2, 4);
            RecordBackwardLoopHead(static_cast<uint64_t>(static_cast<int64_t>(InsnPC + 6) + Rel32));
          }
          size_t IndLen = 0;
          uint8_t IndRegOp = 0;
          if (TryDecodeX64IndirectLen(Code, Off, FEnd, IndRegOp, IndLen)) {
            if (IndRegOp == 2u) {
              const uint64_t RetPC = S.VAddr + Off + IndLen;
              Out.ReturnTargets.push_back(RetPC);
              Out.IndirectReturnTargets.push_back(RetPC);
            }
            Out.IndirectJumpFuncs.insert(F.Addr);
          }
          if (Off + 5 > FEnd || (Code[Off] != 0xE8u && Code[Off] != 0xE9u)) continue;
          int32_t Rel32 = 0;
          std::memcpy(&Rel32, Code + Off + 1, 4);
          const uint64_t RetPC = S.VAddr + Off + 5;
          const uint64_t Callee = static_cast<uint64_t>(static_cast<int64_t>(RetPC) + Rel32);
          if (KnownFuncAddrs.count(Callee)) {
            if (Code[Off] == 0xE8u) {
              Out.ReturnTargets.push_back(RetPC);
              Out.CallGraph[Callee].push_back(RetPC);
            } else if (F.Addr != Callee) {
              TailCallEdges.push_back({F.Addr, Callee});
            }
          }
        }
      }
    }
  }
  Out.TailCallEdgeCount = TailCallEdges.size();
  for (int Pass = 0; Pass < 16 && !TailCallEdges.empty(); ++Pass) {
    bool Changed = false;
    for (const auto& [Caller, Callee] : TailCallEdges) {
      auto CallerIt = Out.CallGraph.find(Caller);
      if (CallerIt == Out.CallGraph.end() || CallerIt->second.empty()) continue;
      auto& Dst = Out.CallGraph[Callee];
      const size_t PrevSize = Dst.size();
      Dst.insert(Dst.end(), CallerIt->second.begin(), CallerIt->second.end());
      std::sort(Dst.begin(), Dst.end());
      Dst.erase(std::unique(Dst.begin(), Dst.end()), Dst.end());
      if (Dst.size() != PrevSize) {
        Changed = true;
      }
    }
    if (!Changed) break;
  }
  auto DedupeAndFilter = [&](std::vector<uint64_t>& Vec) {
    std::sort(Vec.begin(), Vec.end());
    Vec.erase(std::unique(Vec.begin(), Vec.end()), Vec.end());
    Vec.erase(
        std::remove_if(Vec.begin(), Vec.end(), [&](uint64_t PC) {
          for (const auto& F : Out.Functions) {
            if (F.Addr == PC) return true;
          }
          return PC == Out.Entry;
        }),
        Vec.end());
  };
  DedupeAndFilter(Out.ReturnTargets);
  DedupeAndFilter(Out.IndirectReturnTargets);
  for (auto& [Callee, Rets] : Out.CallGraph) {
    DedupeAndFilter(Rets);
  }
  return true;
}

void PrintManifestFields(FILE* Out, const LoadedELF& Elf) {
  using FEXCore::Core::CpuStateFrame;
  const uint64_t ExtOffset = offsetof(CpuStateFrame, State.GuestExt.ExtGPR[0]);
  const uint64_t GregsOffset = offsetof(CpuStateFrame, State.gregs[0]);
  const uint64_t RipOffset = offsetof(CpuStateFrame, State.rip);
  const uint64_t XmmOffset = offsetof(CpuStateFrame, State.xmm.avx.data[0][0]);
  const uint64_t BudgetOffset = offsetof(CpuStateFrame, CooperativeDispatchBudget);
  const uint64_t TpidrOffset = offsetof(CpuStateFrame, State.GuestExt.TPIDR);
  const uint64_t SyscallNrOffset = offsetof(CpuStateFrame, State.GuestExt.SyscallNr);
  const uint64_t SyscallArgsOffset = offsetof(CpuStateFrame, State.GuestExt.SyscallArgs[0]);

  std::fprintf(Out, "{\"arch\":\"%s\",\"is64\":%s,\"entry\":\"0x%llx\",\"phdr\":\"0x%llx\",\"phent\":%u,\"phnum\":%u,\"memory_pages\":%llu,\"stack_top\":\"0x%llx\",",
              ArchName(Elf.Arch), Elf.Is64Bit ? "true" : "false",
              static_cast<unsigned long long>(Elf.Entry),
              static_cast<unsigned long long>(Elf.PhdrAddr),
              static_cast<unsigned>(Elf.PhentSize),
              static_cast<unsigned>(Elf.Phnum),
              static_cast<unsigned long long>(Elf.MemoryPages),
              static_cast<unsigned long long>(Elf.MemoryPages * 65536ULL));
  std::fprintf(Out, "\"frame\":{\"size\":%zu,\"rip\":%llu,\"gregs\":%llu,\"extgpr\":%llu,\"xmm\":%llu,\"budget\":%llu,"
              "\"tpidr\":%llu,\"syscall_nr\":%llu,\"syscall_args\":%llu,"
              "\"tail_cache_ptr\":%llu,\"global_epoch_ptr\":%llu,\"fast_pid_off\":%llu},"
              "\"tail_cache\":{\"size\":%zu,\"entries_off\":%zu,\"bytes\":%zu},",
              sizeof(CpuStateFrame),
              static_cast<unsigned long long>(RipOffset),
              static_cast<unsigned long long>(GregsOffset),
              static_cast<unsigned long long>(ExtOffset),
              static_cast<unsigned long long>(XmmOffset),
              static_cast<unsigned long long>(BudgetOffset),
              static_cast<unsigned long long>(TpidrOffset),
              static_cast<unsigned long long>(SyscallNrOffset),
              static_cast<unsigned long long>(SyscallArgsOffset),
              static_cast<unsigned long long>(offsetof(CpuStateFrame, Pointers.L2Pointer)),
              static_cast<unsigned long long>(offsetof(CpuStateFrame, Pointers.MonoBackpatcherWrite)),
              static_cast<unsigned long long>(offsetof(CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry)),
              FEXCore::CPU::WasmTailCacheSize,
              offsetof(FEXCore::CPU::WasmTailCache, Entries),
              sizeof(FEXCore::CPU::WasmTailCache));
  std::fprintf(Out, "\"segments\":[");
  for (size_t i = 0; i < Elf.Segments.size(); ++i) {
    const auto& S = Elf.Segments[i];
    if (i) std::fprintf(Out, ",");
    std::fprintf(Out, "{\"vaddr\":\"0x%llx\",\"memsz\":%llu,\"filesz\":%llu,\"offset\":%llu,\"flags\":%u}",
                static_cast<unsigned long long>(S.VAddr),
                static_cast<unsigned long long>(S.MemSz),
                static_cast<unsigned long long>(S.FileSz),
                static_cast<unsigned long long>(S.FileOff),
                S.Flags);
  }
  std::fprintf(Out, "],\"relocations\":[");
  for (size_t i = 0; i < Elf.Relocations.size(); ++i) {
    const auto& R = Elf.Relocations[i];
    if (i) std::fprintf(Out, ",");
    std::fprintf(Out, "{\"addr\":\"0x%llx\",\"val\":\"0x%llx\"}",
                static_cast<unsigned long long>(R.Addr),
                static_cast<unsigned long long>(R.Val));
  }
  std::fprintf(Out, "],\"functions\":[");
  for (size_t i = 0; i < Elf.Functions.size(); ++i) {
    const auto& F = Elf.Functions[i];
    if (i) std::fprintf(Out, ",");
    std::fprintf(Out, "{\"name\":\"%s\",\"addr\":\"0x%llx\",\"size\":%llu}",
                F.Name.c_str(),
                static_cast<unsigned long long>(F.Addr),
                static_cast<unsigned long long>(F.Size));
  }
  std::fprintf(Out, "],\"return_targets\":[");
  for (size_t i = 0; i < Elf.ReturnTargets.size(); ++i) {
    if (i) std::fprintf(Out, ",");
    std::fprintf(Out, "\"0x%llx\"", static_cast<unsigned long long>(Elf.ReturnTargets[i]));
  }
  std::fprintf(Out, "],\"indirect_return_targets\":[");
  for (size_t i = 0; i < Elf.IndirectReturnTargets.size(); ++i) {
    if (i) std::fprintf(Out, ",");
    std::fprintf(Out, "\"0x%llx\"", static_cast<unsigned long long>(Elf.IndirectReturnTargets[i]));
  }
  std::fprintf(Out, "],\"call_graph\":{");
  bool FirstCg = true;
  for (const auto& [Callee, Rets] : Elf.CallGraph) {
    if (Rets.empty()) continue;
    if (!FirstCg) std::fprintf(Out, ",");
    FirstCg = false;
    std::fprintf(Out, "\"0x%llx\":[", static_cast<unsigned long long>(Callee));
    for (size_t i = 0; i < Rets.size(); ++i) {
      if (i) std::fprintf(Out, ",");
      std::fprintf(Out, "\"0x%llx\"", static_cast<unsigned long long>(Rets[i]));
    }
    std::fprintf(Out, "]");
  }
  std::fprintf(Out, "}");
}

void PrintManifest(const LoadedELF& Elf) {
  PrintManifestFields(stdout, Elf);
  std::printf("}\n");
}

int ServeELF(const LoadedELF& Elf) {
  Wafex::GuestIR::GuestIRCompiler Compiler;
  std::string Line;
  while (std::getline(std::cin, Line)) {
    if (Line.empty()) continue;
    if (Line[0] == 'Q') break;
    if (Line[0] == 'B') {
      std::istringstream Iss(Line.substr(1));
      int Direct = 0;
      uint32_t MaxInsns = 768;
      Iss >> Direct >> MaxInsns;
      std::vector<Wafex::GuestIR::GuestRegionSpec> Regions;
      std::string Tok;
      while (Iss >> Tok) {
        const size_t At = Tok.find('@');
        const std::string Head = (At == std::string::npos) ? Tok : Tok.substr(0, At);
        const std::string RetCsv = (At == std::string::npos) ? std::string{} : Tok.substr(At + 1);
        const size_t Colon = Head.find(':');
        const bool IsRet = (Colon != std::string::npos && Head.substr(Colon + 1) == "ret");
        const uint64_t RawPC = std::strtoull(Head.substr(0, Colon).c_str(), nullptr, 16);
        const bool IsThumb = (Elf.Arch == FEXCore::GuestArch::Arm32) && ((RawPC & 1ULL) != 0);
        const uint64_t PC = (Elf.Arch == FEXCore::GuestArch::Arm32) ? (RawPC & ~1ULL) : RawPC;
        std::vector<uint64_t> AllowedRets;
        if (!RetCsv.empty()) {
          std::istringstream Rss(RetCsv);
          std::string RTok;
          while (std::getline(Rss, RTok, ',')) {
            if (!RTok.empty()) {
              AllowedRets.push_back(std::strtoull(RTok.c_str(), nullptr, 16));
            }
          }
        }
        for (const auto& S : Elf.Segments) {
          if (Wafex::GuestELFProbe::RangeContains(S.VAddr, S.FileSz, PC, 1) &&
              Wafex::GuestELFProbe::HasByteRange(Elf.FileBytes.size(), S.FileOff, S.FileSz)) {
            Wafex::GuestIR::GuestRegionSpec Spec;
            Spec.Code = Elf.FileBytes.data() + S.FileOff;
            Spec.CodeSize = static_cast<size_t>(S.FileSz);
            Spec.BasePC = S.VAddr;
            Spec.EntryPC = PC;
            Spec.MaxInstructions = MaxInsns;
            Spec.IsThumb = IsThumb;
            Spec.IsReturnTarget = IsRet;
            Spec.AllowedReturnTargets = std::move(AllowedRets);
            Regions.push_back(std::move(Spec));
            break;
          }
        }
      }
      uint32_t Header[4] {1, 0, 0, 0};
      const auto T0 = std::chrono::steady_clock::now();
      const auto Res = Compiler.CompileBatchRegions(
          Elf.Arch, Regions, Elf.MemoryPages, /*EnableTailChaining=*/true,
          /*EnableDirectModuleCalls=*/Direct >= 1, /*StaticAOT=*/Direct >= 2);
      const auto T1 = std::chrono::steady_clock::now();
      const uint32_t CompileUs = static_cast<uint32_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(T1 - T0).count());
      if (!Res.Success) {
        Header[0] = 1;
        Header[1] = static_cast<uint32_t>(Res.Error.size());
        Header[3] = CompileUs;
        std::fwrite(Header, sizeof(Header), 1, stdout);
        std::fwrite(Res.Error.data(), 1, Res.Error.size(), stdout);
      } else {
        Header[0] = 0;
        Header[1] = static_cast<uint32_t>(Res.WasmModuleBytes.size());
        Header[2] = Res.RegionCount;
        Header[3] = CompileUs;
        std::fwrite(Header, sizeof(Header), 1, stdout);
        std::fwrite(Res.WasmModuleBytes.data(), 1, Res.WasmModuleBytes.size(), stdout);
      }
      std::fflush(stdout);
      continue;
    }
    if (Line[0] != 'C') continue;

    std::istringstream Iss(Line.substr(1));
    std::string PcHex;
    uint32_t MaxInsns = 512;
    Iss >> PcHex >> MaxInsns;
    std::vector<std::pair<uint32_t, uint64_t>> LiveSpecGPRs;
    std::string RegTok;
    while (Iss >> RegTok) {
      const size_t Colon = RegTok.find(':');
      if (Colon != std::string::npos && Colon > 0 && Colon + 1 < RegTok.size()) {
        const uint32_t RegIdx = static_cast<uint32_t>(std::strtoul(RegTok.substr(0, Colon).c_str(), nullptr, 10));
        const uint64_t RegVal = std::strtoull(RegTok.substr(Colon + 1).c_str(), nullptr, 16);
        if (RegIdx < 30 && RegVal != 0) {
          LiveSpecGPRs.push_back({RegIdx, RegVal});
        }
      }
    }
    const uint64_t RawPC = std::strtoull(PcHex.c_str(), nullptr, 16);
    const bool IsThumb = (Elf.Arch == FEXCore::GuestArch::Arm32) && ((RawPC & 1ULL) != 0);
    const uint64_t PC = (Elf.Arch == FEXCore::GuestArch::Arm32) ? (RawPC & ~1ULL) : RawPC;

    const Segment* Found = nullptr;
    for (const auto& S : Elf.Segments) {
      if (Wafex::GuestELFProbe::RangeContains(S.VAddr, S.FileSz, PC, 1)) {
        Found = &S;
        break;
      }
    }

    uint32_t Header[4] {1, 0, 0, 0};
    if (!Found || !Wafex::GuestELFProbe::HasByteRange(Elf.FileBytes.size(), Found->FileOff, Found->FileSz)) {
      char Buf[128];
      std::snprintf(Buf, sizeof(Buf), "PC 0x%llx outside executable file-backed PT_LOAD",
                    static_cast<unsigned long long>(RawPC));
      std::string Err(Buf);
      Header[1] = static_cast<uint32_t>(Err.size());
      std::fwrite(Header, sizeof(Header), 1, stdout);
      std::fwrite(Err.data(), 1, Err.size(), stdout);
      std::fflush(stdout);
      continue;
    }

    static const bool OptInMultiblock = []() {
      const char* MB = std::getenv("WAFEX_GUEST_ELF_MULTIBLOCK");
      return MB && MB[0] == '1';
    }();
    const auto T0 = std::chrono::steady_clock::now();
    const auto Res = Compiler.CompileRegion(
        Elf.Arch,
        Elf.FileBytes.data() + Found->FileOff,
        static_cast<size_t>(Found->FileSz),
        Found->VAddr,
        PC,
        MaxInsns,
        IsThumb,
        Elf.MemoryPages,
        true,
        LiveSpecGPRs,
        Wafex::GuestIR::WasmAddressMode::Mem64Table64,
        false,
        false,
        OptInMultiblock);
    const auto T1 = std::chrono::steady_clock::now();
    const uint32_t CompileUs = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(T1 - T0).count());

    if (!Res.Success) {
      Header[0] = 1;
      Header[1] = static_cast<uint32_t>(Res.Error.size());
      Header[3] = CompileUs;
      std::fwrite(Header, sizeof(Header), 1, stdout);
      std::fwrite(Res.Error.data(), 1, Res.Error.size(), stdout);
    } else {
      Header[0] = 0;
      Header[1] = static_cast<uint32_t>(Res.WasmModuleBytes.size());
      Header[2] = Res.DecodedInstructions;
      Header[3] = CompileUs;
      std::fwrite(Header, sizeof(Header), 1, stdout);
      std::fwrite(Res.WasmModuleBytes.data(), 1, Res.WasmModuleBytes.size(), stdout);
    }
    std::fflush(stdout);
  }
  return 0;
}

struct PgoProfileData {
  std::vector<uint64_t> Addrs;
  std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>> Edges;
  std::unordered_map<uint64_t, uint64_t> ResolvedTargets;
};

int EmitOfflineAot(const LoadedELF& Elf, const char* OutWasmPath, const char* OutJsonPath,
                   int Direct, uint32_t MaxInsns, bool AllowSkipFailed = false,
                   const PgoProfileData* Pgo = nullptr) {
  struct OrderedEntry {
    uint64_t Addr;
    bool IsRet;
  };
  std::vector<OrderedEntry> Ordered;
  std::unordered_map<uint64_t, bool> Seen;
  Ordered.push_back({Elf.Entry, false});
  Seen[Elf.Entry] = true;
  if (Pgo != nullptr) {
    std::unordered_set<uint64_t> ReturnTargetSet(Elf.ReturnTargets.begin(), Elf.ReturnTargets.end());
    std::unordered_set<uint64_t> KnownFuncSet;
    KnownFuncSet.insert(Elf.Entry);
    for (const auto& F : Elf.Functions) {
      KnownFuncSet.insert(F.Addr);
    }
    for (uint64_t Addr : Pgo->Addrs) {
      if (Seen.emplace(Addr, true).second) {
        const bool IsRet = (Direct >= 1) && (ReturnTargetSet.count(Addr) > 0 || KnownFuncSet.count(Addr) == 0);
        Ordered.push_back({Addr, IsRet});
      }
    }
  } else {
    for (const auto& F : Elf.Functions) {
      if (F.Name == "_start") continue;
      if (Seen.emplace(F.Addr, true).second) {
        Ordered.push_back({F.Addr, Direct >= 1});
      }
    }
    for (uint64_t RAddr : Elf.ReturnTargets) {
      if (Seen.emplace(RAddr, true).second) {
        Ordered.push_back({RAddr, true});
      }
    }
  }

  std::unordered_set<uint64_t> ReturnTargetSet(Elf.ReturnTargets.begin(), Elf.ReturnTargets.end());
  ReturnTargetSet.insert(Elf.IndirectReturnTargets.begin(), Elf.IndirectReturnTargets.end());
  std::unordered_set<uint64_t> KnownFuncSet;
  for (const auto& F : Elf.Functions) {
    if (F.Name != "_start") {
      KnownFuncSet.insert(F.Addr);
    }
  }
  std::vector<uint64_t> GlobalIndirectCandidates;
  std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>> FuncEdges;
  auto EnclosingFuncAddr = [&](uint64_t Addr) -> uint64_t {
    for (const auto& F : Elf.Functions) {
      if (F.Size > 0 && Wafex::GuestELFProbe::RangeContains(F.Addr, F.Size, Addr, 1)) {
        return F.Addr;
      }
    }
    return Addr;
  };
  if (Direct >= 1 && Pgo != nullptr) {
    // Tier 1: address-taken functions executed in PGO without static direct callers.
    for (uint64_t Addr : Pgo->Addrs) {
      if (Addr == Elf.Entry || ReturnTargetSet.count(Addr) > 0) continue;
      if (KnownFuncSet.count(Addr) > 0 && Elf.CallGraph.count(Addr) == 0) {
        GlobalIndirectCandidates.push_back(Addr);
        if (GlobalIndirectCandidates.size() >= 4) break;
      }
    }
    // Tier 2: fallback for stripped ELFs where KnownFuncSet is empty.
    if (KnownFuncSet.empty() && GlobalIndirectCandidates.size() < 4) {
      for (uint64_t Addr : Pgo->Addrs) {
        if (Addr == Elf.Entry || ReturnTargetSet.count(Addr) > 0) continue;
        if (Elf.CallGraph.count(Addr) == 0 && Pgo->ResolvedTargets.count(Addr) > 0 &&
            std::find(GlobalIndirectCandidates.begin(), GlobalIndirectCandidates.end(), Addr) ==
                GlobalIndirectCandidates.end()) {
          GlobalIndirectCandidates.push_back(Addr);
          if (GlobalIndirectCandidates.size() >= 4) break;
        }
      }
    }
    for (const auto& [Src, DstMap] : Pgo->Edges) {
      const uint64_t EncSrc = EnclosingFuncAddr(Src);
      auto& Agg = FuncEdges[EncSrc];
      for (const auto& [Dst, Cnt] : DstMap) {
        Agg[Dst] += Cnt;
      }
    }
  } else if (Direct >= 1 && !Elf.IndirectJumpFuncs.empty()) {
    for (const auto& F : Elf.Functions) {
      if (F.Name == "_start" || F.Addr == Elf.Entry || ReturnTargetSet.count(F.Addr) > 0) continue;
      if (Elf.CallGraph.count(F.Addr) == 0) {
        GlobalIndirectCandidates.push_back(F.Addr);
        if (GlobalIndirectCandidates.size() >= 4) break;
      }
    }
  }

  std::vector<Wafex::GuestIR::GuestRegionSpec> Regions;
  std::vector<uint64_t> RegionAddrs;
  Regions.reserve(Ordered.size());
  RegionAddrs.reserve(Ordered.size());
  for (const auto& E : Ordered) {
    const bool IsThumb = (Elf.Arch == FEXCore::GuestArch::Arm32) && ((E.Addr & 1ULL) != 0);
    const uint64_t PC = (Elf.Arch == FEXCore::GuestArch::Arm32) ? (E.Addr & ~1ULL) : E.Addr;
    std::vector<uint64_t> AllowedRets;
    std::vector<uint64_t> AllowedIndirects;
    if (Direct >= 1) {
      auto CgIt = Elf.CallGraph.find(E.Addr);
      if (CgIt != Elf.CallGraph.end()) {
        AllowedRets.insert(AllowedRets.end(), CgIt->second.begin(), CgIt->second.end());
      }
      AllowedRets.insert(AllowedRets.end(), Elf.IndirectReturnTargets.begin(), Elf.IndirectReturnTargets.end());
      if (Pgo != nullptr) {
        auto EdgeIt = FuncEdges.find(EnclosingFuncAddr(E.Addr));
        if (EdgeIt != FuncEdges.end()) {
          std::vector<std::pair<uint64_t, uint64_t>> DstCounts;
          for (const auto& [Dst, Cnt] : EdgeIt->second) {
            if (ReturnTargetSet.count(Dst) == 0 && Elf.CallGraph.count(Dst) == 0 &&
                Seen.count(Dst) > 0 && (KnownFuncSet.empty() || KnownFuncSet.count(Dst) > 0)) {
              DstCounts.push_back({Cnt, Dst});
            }
          }
          std::sort(DstCounts.begin(), DstCounts.end(),
                    [](const auto& A, const auto& B) { return A.first > B.first; });
          for (const auto& [Cnt, Dst] : DstCounts) {
            (void)Cnt;
            AllowedIndirects.push_back(Dst);
            if (AllowedIndirects.size() >= 4) break;
          }
        }
        for (uint64_t Cand : GlobalIndirectCandidates) {
          if (AllowedIndirects.size() >= 4) break;
          if (Cand != E.Addr &&
              std::find(AllowedIndirects.begin(), AllowedIndirects.end(), Cand) == AllowedIndirects.end()) {
            AllowedIndirects.push_back(Cand);
          }
        }
      } else if (Elf.IndirectJumpFuncs.count(EnclosingFuncAddr(E.Addr)) > 0) {
        for (uint64_t Cand : GlobalIndirectCandidates) {
          if (AllowedIndirects.size() >= 4) break;
          if (Cand != E.Addr &&
              std::find(AllowedIndirects.begin(), AllowedIndirects.end(), Cand) == AllowedIndirects.end()) {
            AllowedIndirects.push_back(Cand);
          }
        }
      }
    }
    for (const auto& S : Elf.Segments) {
      if (Wafex::GuestELFProbe::RangeContains(S.VAddr, S.FileSz, PC, 1) &&
          Wafex::GuestELFProbe::HasByteRange(Elf.FileBytes.size(), S.FileOff, S.FileSz)) {
        Wafex::GuestIR::GuestRegionSpec Spec;
        Spec.Code = Elf.FileBytes.data() + S.FileOff;
        Spec.CodeSize = static_cast<size_t>(S.FileSz);
        Spec.BasePC = S.VAddr;
        Spec.EntryPC = PC;
        Spec.MaxInstructions = MaxInsns;
        Spec.IsThumb = IsThumb;
        Spec.IsReturnTarget = E.IsRet;
        Spec.AllowedReturnTargets = std::move(AllowedRets);
        Spec.AllowedIndirectTargets = std::move(AllowedIndirects);
        Regions.push_back(std::move(Spec));
        RegionAddrs.push_back(E.Addr);
        break;
      }
    }
  }

  Wafex::GuestIR::GuestIRCompiler Compiler;
  const auto T0 = std::chrono::steady_clock::now();
  const auto Res = Compiler.CompileBatchRegions(
      Elf.Arch, Regions, Elf.MemoryPages, /*EnableTailChaining=*/true,
      /*EnableDirectModuleCalls=*/Direct >= 1, /*StaticAOT=*/Direct >= 2,
      AllowSkipFailed);
  const auto T1 = std::chrono::steady_clock::now();
  const uint32_t CompileUs = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(T1 - T0).count());
  if (!Res.Success) {
    std::fprintf(stderr, "EmitOfflineAot error: %s\n", Res.Error.c_str());
    return 1;
  }

  FILE* WasmOut = std::fopen(OutWasmPath, "wb");
  if (!WasmOut) {
    std::fprintf(stderr, "Failed to open %s for writing\n", OutWasmPath);
    return 1;
  }
  const size_t Written = std::fwrite(Res.WasmModuleBytes.data(), 1, Res.WasmModuleBytes.size(), WasmOut);
  std::fclose(WasmOut);
  if (Written != Res.WasmModuleBytes.size()) {
    std::fprintf(stderr, "Short write to %s\n", OutWasmPath);
    return 1;
  }

  FILE* JsonOut = std::fopen(OutJsonPath, "wb");
  if (!JsonOut) {
    std::fprintf(stderr, "Failed to open %s for writing\n", OutJsonPath);
    return 1;
  }
  size_t DirectRetCount = 0;
  size_t DirectIndirectCount = 0;
  for (uint32_t RegIdx : Res.CompiledRegionIndices) {
    if (RegIdx >= Regions.size()) continue;
    if (Regions[RegIdx].IsReturnTarget) ++DirectRetCount;
    if (!Regions[RegIdx].AllowedIndirectTargets.empty()) ++DirectIndirectCount;
  }
  PrintManifestFields(JsonOut, Elf);
  std::fprintf(JsonOut,
               ",\"aot_mode\":%d,\"aot_pgo\":%s,\"fex_compile_us\":%u,\"aot_skipped_regions\":%u,"
               "\"aot_tail_call_edges\":%zu,\"aot_direct_return_targets\":%zu,"
               "\"aot_direct_indirect_targets\":%zu,\"aot_regions\":[",
               Direct, Pgo ? "true" : "false", CompileUs, Res.SkippedRegions,
               Elf.TailCallEdgeCount, DirectRetCount, DirectIndirectCount);
  for (size_t i = 0; i < Res.CompiledRegionIndices.size(); ++i) {
    const uint32_t RegIdx = Res.CompiledRegionIndices[i];
    if (i) std::fprintf(JsonOut, ",");
    std::fprintf(JsonOut, "{\"addr\":\"0x%llx\",\"export\":\"b%zu\"}",
                 static_cast<unsigned long long>(RegionAddrs[RegIdx]), i);
  }
  std::fprintf(JsonOut, "]}\n");
  std::fclose(JsonOut);
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  LogMan::Throw::InstallHandler([](const char* Msg) {
    std::fprintf(stderr, "FEXCore THROW: %s\n", Msg ? Msg : "(null)");
    std::fflush(stderr);
    std::abort();
  });
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char* Msg) {
    std::fprintf(stderr, "FEXCore MSG: %s\n", Msg ? Msg : "(null)");
  });
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <--load|--serve|--emit-aot> <guest-elf> [out.wasm out.json [mode [maxInsns]]]\n", argv[0]);
    return 2;
  }
  const std::string Mode = argv[1];
  LoadedELF Elf;
  std::string Err;
  if (!LoadELFFile(argv[2], Elf, Err)) {
    std::fprintf(stderr, "LoadELFFile error: %s\n", Err.c_str());
    return 1;
  }
  if (Mode == "--load") {
    PrintManifest(Elf);
    return 0;
  }
  if (Mode == "--serve") {
    return ServeELF(Elf);
  }
  if (Mode == "--emit-aot" || Mode == "--emit-hybrid-aot") {
    if (argc < 5 || argc > 7) {
      std::fprintf(stderr, "Usage: %s %s <guest-elf> <out.wasm> <out.json> [mode [maxInsns]]\n", argv[0], Mode.c_str());
      return 2;
    }
    const int Direct = (argc >= 6) ? std::atoi(argv[5]) : 2;
    const uint32_t MaxInsns = (argc >= 7) ? static_cast<uint32_t>(std::strtoul(argv[6], nullptr, 10)) : 768u;
    return EmitOfflineAot(Elf, argv[3], argv[4], Direct, MaxInsns, Mode == "--emit-hybrid-aot");
  }
  if (Mode == "--emit-pgo-aot") {
    if (argc < 6 || argc > 8) {
      std::fprintf(stderr, "Usage: %s --emit-pgo-aot <guest-elf> <profile.txt> <out.wasm> <out.json> [mode [maxInsns]]\n", argv[0]);
      return 2;
    }
    std::ifstream ProfIn(argv[3]);
    if (!ProfIn) {
      std::fprintf(stderr, "Failed to open profile file %s\n", argv[3]);
      return 1;
    }
    PgoProfileData Pgo;
    std::string Line;
    while (std::getline(ProfIn, Line)) {
      if (Line.empty() || Line[0] == '#') continue;
      if (Line[0] == 'E' && (Line.size() > 1 && Line[1] == ' ')) {
        unsigned long long Src = 0, Dst = 0, Cnt = 1;
        if (std::sscanf(Line.c_str() + 2, "%llx %llx %llu", &Src, &Dst, &Cnt) >= 2 && Src && Dst) {
          Pgo.Edges[Src][Dst] += Cnt;
        }
        continue;
      }
      if (Line[0] == 'R' && (Line.size() > 1 && Line[1] == ' ')) {
        unsigned long long Dst = 0, Cnt = 1;
        if (std::sscanf(Line.c_str() + 2, "%llx %llu", &Dst, &Cnt) >= 1 && Dst) {
          Pgo.ResolvedTargets[Dst] += Cnt;
        }
        continue;
      }
      char* EndPtr = nullptr;
      const uint64_t Addr = std::strtoull(Line.c_str(), &EndPtr, 16);
      if (EndPtr != Line.c_str() && Addr != 0) {
        Pgo.Addrs.push_back(Addr);
      }
    }
    const int Direct = (argc >= 7) ? std::atoi(argv[6]) : 2;
    const uint32_t MaxInsns = (argc >= 8) ? static_cast<uint32_t>(std::strtoul(argv[7], nullptr, 10)) : 768u;
    return EmitOfflineAot(Elf, argv[4], argv[5], Direct, MaxInsns, /*AllowSkipFailed=*/true, &Pgo);
  }
  std::fprintf(stderr, "Unknown mode: %s\n", Mode.c_str());
  return 2;
}
