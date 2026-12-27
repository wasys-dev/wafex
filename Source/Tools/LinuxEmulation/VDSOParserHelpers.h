// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <elf.h>
#include <limits>
#include <span>

namespace FEX::VDSO {

struct GuestVDSOSymbolOffsets {
  uint64_t Sigreturn = 0;
  uint64_t RTSigreturn = 0;
  uint64_t CallbackReturn = 0;
};

inline bool ComputeVDSOMappingSize(uint64_t RawFileSize, uint64_t PageSize, uint64_t& OutSize) noexcept {
  if (RawFileSize == 0 || PageSize == 0 || (PageSize & (PageSize - 1)) != 0) {
    return false;
  }
  const uint64_t Mask = PageSize - 1;
  if (RawFileSize > std::numeric_limits<uint64_t>::max() - Mask) {
    return false;
  }
  OutSize = (RawFileSize + Mask) & ~Mask;
  return OutSize != 0;
}

inline bool ComputeVDSOHint(bool Is64Bit, uint32_t HostVABits, uint64_t MappingSize, uint64_t& OutHint) noexcept {
  if (MappingSize == 0) {
    return false;
  }
  uint64_t MaxAddress = 0;
  if (Is64Bit) {
    const uint32_t EffectiveBits = std::min<uint32_t>(HostVABits, 47u);
    if (EffectiveBits == 0) {
      return false;
    }
    MaxAddress = 1ULL << EffectiveBits;
  } else {
    MaxAddress = 0x1'0000'0000ULL;
  }
  if (MappingSize > MaxAddress) {
    return false;
  }
  OutHint = MaxAddress - MappingSize;
  return true;
}

inline bool VDSOImageRangeInBounds(std::span<const std::byte> Image, uint64_t Offset, uint64_t Length) noexcept {
  return Offset <= Image.size() && Length <= Image.size() - static_cast<size_t>(Offset);
}

inline bool VDSOTableEntryOffset(uint64_t Base, uint64_t Index, uint64_t EntrySize, uint64_t& OutOffset) noexcept {
  if (Index != 0 && EntrySize > (std::numeric_limits<uint64_t>::max() - Base) / Index) {
    return false;
  }
  OutOffset = Base + Index * EntrySize;
  return true;
}

template<typename T>
inline bool ReadVDSOObject(std::span<const std::byte> Image, uint64_t Offset, T& Out) noexcept {
  if (!VDSOImageRangeInBounds(Image, Offset, sizeof(T))) {
    return false;
  }
  std::memcpy(&Out, Image.data() + static_cast<size_t>(Offset), sizeof(T));
  return true;
}

inline bool VDSOStringEquals(std::span<const std::byte> Table, uint64_t Offset, const char* Expected) noexcept {
  if (Offset >= Table.size()) {
    return false;
  }
  const auto* Start = reinterpret_cast<const char*>(Table.data() + static_cast<size_t>(Offset));
  const size_t Remaining = Table.size() - static_cast<size_t>(Offset);
  const auto* End = static_cast<const char*>(std::memchr(Start, '\0', Remaining));
  if (!End) {
    return false;
  }
  const size_t Length = static_cast<size_t>(End - Start);
  const size_t ExpectedLength = std::strlen(Expected);
  return Length == ExpectedLength && std::memcmp(Start, Expected, Length) == 0;
}

template<bool Is64Bit>
inline bool ParseGuestVDSOSymbolsBounded(std::span<const std::byte> Image, uint64_t GuestMappingSize,
                                         GuestVDSOSymbolOffsets& Out) noexcept {
  using ELFHeaderType = std::conditional_t<Is64Bit, Elf64_Ehdr, Elf32_Ehdr>;
  using ELFSHeaderType = std::conditional_t<Is64Bit, Elf64_Shdr, Elf32_Shdr>;
  using ELFSymbolType = std::conditional_t<Is64Bit, Elf64_Sym, Elf32_Sym>;
  constexpr uint8_t ExpectedClass = Is64Bit ? ELFCLASS64 : ELFCLASS32;
  constexpr uint16_t ExpectedMachine = Is64Bit ? EM_X86_64 : EM_386;

  ELFHeaderType Header {};
  if (!ReadVDSOObject(Image, 0, Header)) {
    return false;
  }
  if (Header.e_ident[EI_MAG0] != ELFMAG0 || Header.e_ident[EI_MAG1] != ELFMAG1 ||
      Header.e_ident[EI_MAG2] != ELFMAG2 || Header.e_ident[EI_MAG3] != ELFMAG3) {
    return false;
  }
  if (Header.e_ident[EI_CLASS] != ExpectedClass || Header.e_ident[EI_DATA] != ELFDATA2LSB ||
      Header.e_ident[EI_VERSION] != EV_CURRENT || Header.e_machine != ExpectedMachine ||
      Header.e_version != EV_CURRENT) {
    return false;
  }
  if (Header.e_ehsize < sizeof(ELFHeaderType) || Header.e_shentsize < sizeof(ELFSHeaderType) ||
      Header.e_shnum == 0 || Header.e_shstrndx == SHN_XINDEX || Header.e_shstrndx >= Header.e_shnum) {
    return false;
  }

  const uint64_t SectionOffset = Header.e_shoff;
  const uint64_t SectionEntrySize = Header.e_shentsize;
  if (static_cast<uint64_t>(Header.e_shnum) > std::numeric_limits<uint64_t>::max() / SectionEntrySize) {
    return false;
  }
  if (!VDSOImageRangeInBounds(Image, SectionOffset, static_cast<uint64_t>(Header.e_shnum) * SectionEntrySize)) {
    return false;
  }

  auto ReadSection = [&](uint64_t Index, ELFSHeaderType& Shdr) noexcept {
    uint64_t Offset = 0;
    if (!VDSOTableEntryOffset(SectionOffset, Index, SectionEntrySize, Offset)) {
      return false;
    }
    return ReadVDSOObject(Image, Offset, Shdr);
  };

  ELFSHeaderType StrHeader {};
  if (!ReadSection(Header.e_shstrndx, StrHeader) || StrHeader.sh_type != SHT_STRTAB ||
      !VDSOImageRangeInBounds(Image, StrHeader.sh_offset, StrHeader.sh_size)) {
    return false;
  }
  const auto SHStrings = Image.subspan(static_cast<size_t>(StrHeader.sh_offset), static_cast<size_t>(StrHeader.sh_size));

  GuestVDSOSymbolOffsets Parsed = Out;
  struct SymbolTableSpec {
    const char* Name;
    uint32_t ShType;
  };
  constexpr SymbolTableSpec Specs[2] = {{".dynsym", SHT_DYNSYM}, {".symtab", SHT_SYMTAB}};

  for (const auto& Spec : Specs) {
    ELFSHeaderType SymTableHeader {};
    bool Found = false;
    for (uint64_t i = 0; i < Header.e_shnum; ++i) {
      ELFSHeaderType Candidate {};
      if (!ReadSection(i, Candidate)) {
        return false;
      }
      if (Candidate.sh_name >= SHStrings.size()) {
        return false;
      }
      const auto* SecName = reinterpret_cast<const char*>(SHStrings.data() + Candidate.sh_name);
      if (!std::memchr(SecName, '\0', SHStrings.size() - Candidate.sh_name)) {
        return false;
      }
      if (Candidate.sh_type == Spec.ShType && VDSOStringEquals(SHStrings, Candidate.sh_name, Spec.Name)) {
        SymTableHeader = Candidate;
        Found = true;
        break;
      }
    }
    if (!Found) {
      continue;
    }

    if (SymTableHeader.sh_link >= Header.e_shnum || SymTableHeader.sh_entsize == 0 ||
        SymTableHeader.sh_entsize < sizeof(ELFSymbolType) ||
        SymTableHeader.sh_size % SymTableHeader.sh_entsize != 0 ||
        !VDSOImageRangeInBounds(Image, SymTableHeader.sh_offset, SymTableHeader.sh_size)) {
      return false;
    }

    ELFSHeaderType StringTableHeader {};
    if (!ReadSection(SymTableHeader.sh_link, StringTableHeader) || StringTableHeader.sh_type != SHT_STRTAB ||
        !VDSOImageRangeInBounds(Image, StringTableHeader.sh_offset, StringTableHeader.sh_size)) {
      return false;
    }
    const auto StrTab =
      Image.subspan(static_cast<size_t>(StringTableHeader.sh_offset), static_cast<size_t>(StringTableHeader.sh_size));
    const uint64_t NumSymbols = SymTableHeader.sh_size / SymTableHeader.sh_entsize;

    for (uint64_t i = 0; i < NumSymbols; ++i) {
      uint64_t SymOffset = 0;
      if (!VDSOTableEntryOffset(SymTableHeader.sh_offset, i, SymTableHeader.sh_entsize, SymOffset)) {
        return false;
      }
      ELFSymbolType Symbol {};
      if (!ReadVDSOObject(Image, SymOffset, Symbol)) {
        return false;
      }
      if (ELF32_ST_VISIBILITY(Symbol.st_other) == STV_HIDDEN || Symbol.st_value == 0) {
        continue;
      }
      if (Symbol.st_name >= StrTab.size()) {
        return false;
      }
      const auto* NameStart = reinterpret_cast<const char*>(StrTab.data() + Symbol.st_name);
      if (!std::memchr(NameStart, '\0', StrTab.size() - Symbol.st_name)) {
        return false;
      }
      uint64_t* Dest = nullptr;
      if (VDSOStringEquals(StrTab, Symbol.st_name, "__kernel_sigreturn")) {
        Dest = &Parsed.Sigreturn;
      } else if (VDSOStringEquals(StrTab, Symbol.st_name, "__kernel_rt_sigreturn")) {
        Dest = &Parsed.RTSigreturn;
      } else if (VDSOStringEquals(StrTab, Symbol.st_name, "__fex_callback_ret")) {
        Dest = &Parsed.CallbackReturn;
      }
      if (!Dest) {
        continue;
      }
      const uint64_t Value = static_cast<uint64_t>(Symbol.st_value);
      if (Value >= GuestMappingSize) {
        return false;
      }
      *Dest = Value;
    }
  }

  Out = Parsed;
  return true;
}

inline uint64_t ResolveVSyscallEntry(const void* VDSOBase) noexcept {
  if (!VDSOBase) {
    return 0;
  }
  const auto* Bytes = static_cast<const unsigned char*>(VDSOBase);
  if (Bytes[EI_MAG0] != ELFMAG0 || Bytes[EI_MAG1] != ELFMAG1 ||
      Bytes[EI_MAG2] != ELFMAG2 || Bytes[EI_MAG3] != ELFMAG3) {
    return 0;
  }
  uint64_t Entry = 0;
  if (Bytes[EI_CLASS] == ELFCLASS64) {
    Elf64_Ehdr Header {};
    std::memcpy(&Header, VDSOBase, sizeof(Header));
    if (Header.e_ehsize < sizeof(Elf64_Ehdr)) {
      return 0;
    }
    Entry = Header.e_entry;
  } else if (Bytes[EI_CLASS] == ELFCLASS32) {
    Elf32_Ehdr Header {};
    std::memcpy(&Header, VDSOBase, sizeof(Header));
    if (Header.e_ehsize < sizeof(Elf32_Ehdr)) {
      return 0;
    }
    Entry = Header.e_entry;
  } else {
    return 0;
  }

  const uint64_t Base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(VDSOBase));
  if (Entry == 0 || Entry > std::numeric_limits<uint64_t>::max() - Base) {
    return 0;
  }
  return Base + Entry;
}

} // namespace FEX::VDSO
