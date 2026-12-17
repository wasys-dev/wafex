// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestVDSO.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <limits>

namespace FEXCore::CPU {
namespace {
  template<typename T>
  bool ReadObject(std::span<const std::byte> Image, std::uint64_t Offset, T& Out) noexcept {
    if (Offset > Image.size() || sizeof(T) > Image.size() - static_cast<std::size_t>(Offset)) {
      return false;
    }
    std::memcpy(&Out, Image.data() + static_cast<std::size_t>(Offset), sizeof(T));
    return true;
  }

  bool IsRangeInImage(std::span<const std::byte> Image, std::uint64_t Offset, std::uint64_t Length) noexcept {
    return Offset <= Image.size() && Length <= Image.size() - static_cast<std::size_t>(Offset);
  }

  bool CheckedTableEntryOffset(std::uint64_t Base, std::uint64_t Index, std::uint64_t EntrySize, std::uint64_t& Result) noexcept {
    if (Index != 0 && EntrySize > (std::numeric_limits<std::uint64_t>::max() - Base) / Index) {
      return false;
    }
    Result = Base + Index * EntrySize;
    return true;
  }

  bool StringEquals(std::span<const std::byte> Table, std::uint64_t Offset, const char* Expected) noexcept {
    if (Offset >= Table.size()) {
      return false;
    }
    const auto* Start = reinterpret_cast<const char*>(Table.data() + static_cast<std::size_t>(Offset));
    const std::size_t Remaining = Table.size() - static_cast<std::size_t>(Offset);
    const auto* End = static_cast<const char*>(std::memchr(Start, '\0', Remaining));
    if (!End) {
      return false;
    }
    const std::size_t Length = static_cast<std::size_t>(End - Start);
    const std::size_t ExpectedLength = std::strlen(Expected);
    return Length == ExpectedLength && std::memcmp(Start, Expected, Length) == 0;
  }

  template<typename HeaderType, typename SectionType, typename SymbolType>
  bool ParseGuestVDSOSymbols(std::span<const std::byte> Image, std::uint8_t ExpectedClass, std::uint16_t ExpectedMachine,
                             std::uint64_t GuestBase, std::uint64_t GuestMappingSize, WafexGuestVDSOSymbols& Symbols) noexcept {
    HeaderType Header {};
    if (!ReadObject(Image, 0, Header) || Header.e_ident[EI_MAG0] != ELFMAG0 || Header.e_ident[EI_MAG1] != ELFMAG1 ||
        Header.e_ident[EI_MAG2] != ELFMAG2 || Header.e_ident[EI_MAG3] != ELFMAG3 || Header.e_ident[EI_CLASS] != ExpectedClass ||
        Header.e_ident[EI_DATA] != ELFDATA2LSB || Header.e_ident[EI_VERSION] != EV_CURRENT || Header.e_machine != ExpectedMachine ||
        Header.e_version != EV_CURRENT || Header.e_ehsize < sizeof(HeaderType) || Header.e_shentsize < sizeof(SectionType) ||
        Header.e_shnum == 0 || Header.e_shstrndx >= Header.e_shnum || Header.e_shstrndx == SHN_XINDEX) {
      return false;
    }

    const std::uint64_t SectionOffset = Header.e_shoff;
    const std::uint64_t SectionEntrySize = Header.e_shentsize;
    if (!IsRangeInImage(Image, SectionOffset, static_cast<std::uint64_t>(Header.e_shnum) * SectionEntrySize)) {
      return false;
    }

    auto ReadSection = [&](std::uint64_t Index, SectionType& Out) noexcept {
      std::uint64_t Offset {};
      if (!CheckedTableEntryOffset(SectionOffset, Index, SectionEntrySize, Offset)) {
        return false;
      }
      return ReadObject(Image, Offset, Out);
    };

    SectionType SectionNamesHeader {};
    if (!ReadSection(Header.e_shstrndx, SectionNamesHeader) || SectionNamesHeader.sh_type != SHT_STRTAB ||
        !IsRangeInImage(Image, SectionNamesHeader.sh_offset, SectionNamesHeader.sh_size)) {
      return false;
    }
    const auto SectionNames =
      Image.subspan(static_cast<std::size_t>(SectionNamesHeader.sh_offset), static_cast<std::size_t>(SectionNamesHeader.sh_size));

    for (std::uint64_t SectionIndex = 0; SectionIndex < Header.e_shnum; ++SectionIndex) {
      SectionType SymbolsHeader {};
      if (!ReadSection(SectionIndex, SymbolsHeader)) {
        return false;
      }

      if (SymbolsHeader.sh_name >= SectionNames.size()) {
        return false;
      }
      const auto* SectionName = reinterpret_cast<const char*>(SectionNames.data() + SymbolsHeader.sh_name);
      if (!std::memchr(SectionName, '\0', SectionNames.size() - SymbolsHeader.sh_name)) {
        return false;
      }

      const bool IsDynamicSymbols = SymbolsHeader.sh_type == SHT_DYNSYM && StringEquals(SectionNames, SymbolsHeader.sh_name, ".dynsym");
      const bool IsStaticSymbols = SymbolsHeader.sh_type == SHT_SYMTAB && StringEquals(SectionNames, SymbolsHeader.sh_name, ".symtab");
      if (!IsDynamicSymbols && !IsStaticSymbols) {
        continue;
      }

      if (SymbolsHeader.sh_link >= Header.e_shnum || SymbolsHeader.sh_entsize < sizeof(SymbolType) || SymbolsHeader.sh_entsize == 0 ||
          SymbolsHeader.sh_size % SymbolsHeader.sh_entsize != 0 || !IsRangeInImage(Image, SymbolsHeader.sh_offset, SymbolsHeader.sh_size)) {
        return false;
      }

      SectionType StringHeader {};
      if (!ReadSection(SymbolsHeader.sh_link, StringHeader) || StringHeader.sh_type != SHT_STRTAB ||
          !IsRangeInImage(Image, StringHeader.sh_offset, StringHeader.sh_size)) {
        return false;
      }
      const auto StringTable = Image.subspan(static_cast<std::size_t>(StringHeader.sh_offset), static_cast<std::size_t>(StringHeader.sh_size));
      const std::uint64_t SymbolCount = SymbolsHeader.sh_size / SymbolsHeader.sh_entsize;
      for (std::uint64_t SymbolIndex = 0; SymbolIndex < SymbolCount; ++SymbolIndex) {
        std::uint64_t SymbolOffset {};
        if (!CheckedTableEntryOffset(SymbolsHeader.sh_offset, SymbolIndex, SymbolsHeader.sh_entsize, SymbolOffset)) {
          return false;
        }
        SymbolType Symbol {};
        if (!ReadObject(Image, SymbolOffset, Symbol)) {
          return false;
        }
        if (ELF32_ST_VISIBILITY(Symbol.st_other) == STV_HIDDEN || Symbol.st_value == 0) {
          continue;
        }

        if (Symbol.st_name >= StringTable.size()) {
          return false;
        }
        const auto* NameStart = reinterpret_cast<const char*>(StringTable.data() + Symbol.st_name);
        const auto NameRemaining = StringTable.size() - Symbol.st_name;
        if (!std::memchr(NameStart, '\0', NameRemaining)) {
          return false;
        }

        std::uint64_t* Destination {};
        if (StringEquals(StringTable, Symbol.st_name, "__kernel_sigreturn")) {
          Destination = &Symbols.Sigreturn;
        } else if (StringEquals(StringTable, Symbol.st_name, "__kernel_rt_sigreturn")) {
          Destination = &Symbols.RTSigreturn;
        } else if (StringEquals(StringTable, Symbol.st_name, "__fex_callback_ret")) {
          Destination = &Symbols.CallbackReturn;
        }
        if (!Destination) {
          continue;
        }

        const std::uint64_t SymbolValue = Symbol.st_value;
        if (SymbolValue >= GuestMappingSize || SymbolValue > std::numeric_limits<std::uint64_t>::max() - GuestBase) {
          return false;
        }
        *Destination = GuestBase + SymbolValue;
      }
    }
    return true;
  }

} // namespace

bool WafexParseGuestVDSOSymbols(std::span<const std::byte> Image, bool Is64Bit, std::uint64_t GuestBase, std::uint64_t GuestMappingSize,
                                  WafexGuestVDSOSymbols& Out) noexcept {
  WafexGuestVDSOSymbols Parsed {};
  const bool Valid =
    Is64Bit ? ParseGuestVDSOSymbols<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(Image, ELFCLASS64, EM_X86_64, GuestBase, GuestMappingSize, Parsed) :
              ParseGuestVDSOSymbols<Elf32_Ehdr, Elf32_Shdr, Elf32_Sym>(Image, ELFCLASS32, EM_386, GuestBase, GuestMappingSize, Parsed);
  if (!Valid) {
    return false;
  }
  Out = Parsed;
  return true;
}

bool WafexInitializeGuestBytes(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, const void* Source, std::size_t Length) noexcept {
  if (Length == 0) {
    return true;
  }
  if (Frame == nullptr || Frame->WasmAddressSpace == nullptr || Source == nullptr || GuestAddress == 0 ||
      Length > std::numeric_limits<std::uint64_t>::max() - GuestAddress) {
    return false;
  }

  auto* AddressSpace = Frame->WasmAddressSpace;
  WasmGuestMemoryGuard Guard;
  if (AddressSpace->CheckLocked(GuestAddress, Length, WasmGuestAddressSpace::Write, Guard).Kind != WasmGuestAddressSpace::CheckKind::None) {
    return false;
  }

  std::uint64_t Offset {};
  while (Offset < Length) {
    const std::uint64_t Remaining = static_cast<std::uint64_t>(Length) - Offset;
    const auto Translation = AddressSpace->TranslateLocked(GuestAddress + Offset, Remaining, WasmGuestAddressSpace::Write, Guard);
    if (Translation.Kind != WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 || Translation.Length > Remaining ||
        Translation.HostAddress == 0 || Translation.HostAddress > std::numeric_limits<std::uintptr_t>::max() ||
        Translation.Length > std::numeric_limits<std::size_t>::max() ||
        Translation.Length > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Translation.HostAddress) ||
        WafexValidateUserRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Translation.HostAddress)),
                                 static_cast<std::size_t>(Translation.Length)) != 0) {
      return false;
    }
    Offset += Translation.Length;
  }

  const auto* SourceBytes = static_cast<const std::byte*>(Source);
  Offset = 0;
  while (Offset < Length) {
    const std::uint64_t Remaining = static_cast<std::uint64_t>(Length) - Offset;
    const auto Translation = AddressSpace->TranslateLocked(GuestAddress + Offset, Remaining, WasmGuestAddressSpace::Write, Guard);
    std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Translation.HostAddress)), SourceBytes + Offset,
                static_cast<std::size_t>(Translation.Length));
    Offset += Translation.Length;
  }
  return true;
}
} // namespace FEXCore::CPU
