// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/VDSOParserHelpers.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::exit(1);
  }
}

template<typename Ehdr, typename Shdr, typename Sym>
std::vector<std::byte> BuildSyntheticVDSO(
    uint8_t ElfClass,
    uint16_t Machine,
    uint32_t SymShType,
    const char* SymSecName,
    uint64_t SymEntSizeOverride,
    uint32_t ShStrNdxOverride,
    uint32_t ShLinkOverride,
    uint64_t SigreturnVal,
    uint64_t RTSigreturnVal,
    uint64_t CallbackRetVal,
    uint8_t SigreturnOther,
    bool TerminateSymName,
    bool TerminateSecName,
    uint64_t EntryVal) {
  // Layout: [Ehdr][Shdr[0..3]][shstrtab][symtab][strtab]
  constexpr uint32_t NumShdrs = 4;
  std::string ShStrTab;
  ShStrTab.push_back('\0');
  const uint32_t OffShStrName = static_cast<uint32_t>(ShStrTab.size());
  ShStrTab += ".shstrtab";
  ShStrTab.push_back('\0');
  const uint32_t OffSymSecName = static_cast<uint32_t>(ShStrTab.size());
  ShStrTab += SymSecName;
  if (TerminateSecName) {
    ShStrTab.push_back('\0');
  }
  const uint32_t OffStrSecName = static_cast<uint32_t>(ShStrTab.size());
  ShStrTab += ".dynstr";
  ShStrTab.push_back('\0');

  std::string StrTab;
  StrTab.push_back('\0');
  const uint32_t OffSigret = static_cast<uint32_t>(StrTab.size());
  StrTab += "__kernel_sigreturn";
  StrTab.push_back('\0');
  const uint32_t OffRTSigret = static_cast<uint32_t>(StrTab.size());
  StrTab += "__kernel_rt_sigreturn";
  StrTab.push_back('\0');
  const uint32_t OffCbRet = static_cast<uint32_t>(StrTab.size());
  StrTab += "__fex_callback_ret";
  if (TerminateSymName) {
    StrTab.push_back('\0');
  }

  std::vector<Sym> Syms(4);
  Syms[1].st_name = OffSigret;
  Syms[1].st_value = static_cast<decltype(Syms[1].st_value)>(SigreturnVal);
  Syms[1].st_other = SigreturnOther;

  Syms[2].st_name = OffRTSigret;
  Syms[2].st_value = static_cast<decltype(Syms[2].st_value)>(RTSigreturnVal);
  Syms[2].st_other = STV_DEFAULT;

  Syms[3].st_name = OffCbRet;
  Syms[3].st_value = static_cast<decltype(Syms[3].st_value)>(CallbackRetVal);
  Syms[3].st_other = STV_DEFAULT;

  const uint64_t ShdrOff = sizeof(Ehdr);
  const uint64_t ShStrOff = ShdrOff + NumShdrs * sizeof(Shdr);
  const uint64_t SymOff = ShStrOff + ShStrTab.size();
  const uint64_t SymBytes = Syms.size() * sizeof(Sym);
  const uint64_t StrOff = SymOff + SymBytes;
  const uint64_t Total = StrOff + StrTab.size();

  std::vector<std::byte> Buf(Total, std::byte {0});

  Ehdr H {};
  H.e_ident[EI_MAG0] = ELFMAG0;
  H.e_ident[EI_MAG1] = ELFMAG1;
  H.e_ident[EI_MAG2] = ELFMAG2;
  H.e_ident[EI_MAG3] = ELFMAG3;
  H.e_ident[EI_CLASS] = ElfClass;
  H.e_ident[EI_DATA] = ELFDATA2LSB;
  H.e_ident[EI_VERSION] = EV_CURRENT;
  H.e_type = ET_DYN;
  H.e_machine = Machine;
  H.e_version = EV_CURRENT;
  H.e_entry = static_cast<decltype(H.e_entry)>(EntryVal);
  H.e_ehsize = sizeof(Ehdr);
  H.e_shoff = static_cast<decltype(H.e_shoff)>(ShdrOff);
  H.e_shentsize = sizeof(Shdr);
  H.e_shnum = NumShdrs;
  H.e_shstrndx = static_cast<uint16_t>(ShStrNdxOverride == UINT32_MAX ? 1u : ShStrNdxOverride);
  std::memcpy(Buf.data(), &H, sizeof(H));

  Shdr Sh[NumShdrs] {};
  Sh[1].sh_name = OffShStrName;
  Sh[1].sh_type = SHT_STRTAB;
  Sh[1].sh_offset = static_cast<decltype(Sh[1].sh_offset)>(ShStrOff);
  Sh[1].sh_size = static_cast<decltype(Sh[1].sh_size)>(ShStrTab.size());

  Sh[2].sh_name = OffSymSecName;
  Sh[2].sh_type = SymShType;
  Sh[2].sh_offset = static_cast<decltype(Sh[2].sh_offset)>(SymOff);
  Sh[2].sh_size = static_cast<decltype(Sh[2].sh_size)>(SymBytes);
  Sh[2].sh_link = (ShLinkOverride == UINT32_MAX) ? 3u : ShLinkOverride;
  Sh[2].sh_entsize = static_cast<decltype(Sh[2].sh_entsize)>(
      SymEntSizeOverride == UINT64_MAX ? sizeof(Sym) : SymEntSizeOverride);

  Sh[3].sh_name = OffStrSecName;
  Sh[3].sh_type = SHT_STRTAB;
  Sh[3].sh_offset = static_cast<decltype(Sh[3].sh_offset)>(StrOff);
  Sh[3].sh_size = static_cast<decltype(Sh[3].sh_size)>(StrTab.size());

  std::memcpy(Buf.data() + ShdrOff, Sh, sizeof(Sh));
  std::memcpy(Buf.data() + ShStrOff, ShStrTab.data(), ShStrTab.size());
  std::memcpy(Buf.data() + SymOff, Syms.data(), SymBytes);
  std::memcpy(Buf.data() + StrOff, StrTab.data(), StrTab.size());
  return Buf;
}

} // namespace

int main() {
  using namespace FEX::VDSO;
  int Cases = 0;

  // 1. Valid 64-bit ELF symbol parsing + hidden symbol ignored.
  {
    auto Img = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0x1'0000'0400ULL);
    GuestVDSOSymbolOffsets Out {};
    RequireTrue(ParseGuestVDSOSymbolsBounded<true>(Img, 0x1000, Out), "valid 64-bit ELF");
    RequireTrue(Out.Sigreturn == 0x100 && Out.RTSigreturn == 0x200 && Out.CallbackReturn == 0x300,
                "64-bit symbol offsets match");

    auto Hidden = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_HIDDEN, true, true, 0);
    GuestVDSOSymbolOffsets OutH {};
    RequireTrue(ParseGuestVDSOSymbolsBounded<true>(Hidden, 0x1000, OutH), "hidden sym valid");
    RequireTrue(OutH.Sigreturn == 0 && OutH.RTSigreturn == 0x200 && OutH.CallbackReturn == 0x300,
                "STV_HIDDEN ignored");
    ++Cases;
  }

  // 2. Valid 32-bit ELF symbol parsing.
  {
    auto Img = BuildSyntheticVDSO<Elf32_Ehdr, Elf32_Shdr, Elf32_Sym>(
        ELFCLASS32, EM_386, SHT_SYMTAB, ".symtab", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x40, 0x80, 0xC0, STV_DEFAULT, true, true, 0x240);
    GuestVDSOSymbolOffsets Out {};
    RequireTrue(ParseGuestVDSOSymbolsBounded<false>(Img, 0x1000, Out), "valid 32-bit ELF");
    RequireTrue(Out.Sigreturn == 0x40 && Out.RTSigreturn == 0x80 && Out.CallbackReturn == 0xC0,
                "32-bit symbol offsets match");
    ++Cases;
  }

  // 3. Reject zero and undersized sh_entsize (previously SIGFPE / OOB read).
  {
    auto ZeroEnt = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", 0, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    GuestVDSOSymbolOffsets Out {};
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(ZeroEnt, 0x1000, Out), "reject zero sh_entsize");

    auto SmallEnt = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", 4, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(SmallEnt, 0x1000, Out), "reject undersized sh_entsize");
    ++Cases;
  }

  // 4. Reject out-of-bounds e_shstrndx, SHN_XINDEX, and sh_link.
  {
    auto BadShStr = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, 99, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    GuestVDSOSymbolOffsets Out {};
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(BadShStr, 0x1000, Out), "reject OOB e_shstrndx");

    auto XIndex = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, SHN_XINDEX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(XIndex, 0x1000, Out), "reject SHN_XINDEX");

    auto BadLink = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, 42,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(BadLink, 0x1000, Out), "reject OOB sh_link");
    ++Cases;
  }

  // 5. Reject non-NUL-terminated strings, truncated images, and out-of-mapping symbol values.
  {
    auto NoSymNul = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, false, true, 0);
    GuestVDSOSymbolOffsets Out {};
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(NoSymNul, 0x1000, Out), "reject unterminated sym name");

    auto Valid = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0);
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(Valid, 0x200, Out), "reject st_value >= GuestMappingSize");
    RequireTrue(!ParseGuestVDSOSymbolsBounded<true>(std::span<const std::byte>(Valid.data(), 56), 0x1000, Out),
                "reject truncated 64-bit header");
    ++Cases;
  }

  // 6. ResolveVSyscallEntry preserves 64-bit e_entry, handles 32-bit, rejects bad magic and overflow.
  {
    RequireTrue(ResolveVSyscallEntry(nullptr) == 0, "null base returns 0");
    auto Img64 = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0x1'0000'0400ULL);
    const uint64_t Base64 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Img64.data()));
    RequireTrue(ResolveVSyscallEntry(Img64.data()) == Base64 + 0x1'0000'0400ULL,
                "64-bit e_entry not truncated");

    auto Img32 = BuildSyntheticVDSO<Elf32_Ehdr, Elf32_Shdr, Elf32_Sym>(
        ELFCLASS32, EM_386, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, 0x440u);
    const uint64_t Base32 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Img32.data()));
    RequireTrue(ResolveVSyscallEntry(Img32.data()) == Base32 + 0x440u, "32-bit e_entry resolved");

    auto Overflow64 = BuildSyntheticVDSO<Elf64_Ehdr, Elf64_Shdr, Elf64_Sym>(
        ELFCLASS64, EM_X86_64, SHT_DYNSYM, ".dynsym", UINT64_MAX, UINT32_MAX, UINT32_MAX,
        0x100, 0x200, 0x300, STV_DEFAULT, true, true, std::numeric_limits<uint64_t>::max());
    RequireTrue(ResolveVSyscallEntry(Overflow64.data()) == 0, "e_entry overflow rejected");

    Img32[0] = std::byte {0};
    RequireTrue(ResolveVSyscallEntry(Img32.data()) == 0, "bad magic rejected");
    ++Cases;
  }

  // 7. ComputeVDSOMappingSize overflow and ComputeVDSOHint underflow guards.
  {
    uint64_t Size = 0;
    uint64_t Hint = 0;
    RequireTrue(ComputeVDSOMappingSize(123, 4096, Size) && Size == 4096, "align up 123 -> 4096");
    RequireTrue(!ComputeVDSOMappingSize(std::numeric_limits<uint64_t>::max(), 4096, Size),
                "mapping size overflow rejected");
    RequireTrue(!ComputeVDSOMappingSize(0, 4096, Size), "zero size rejected");
    RequireTrue(!ComputeVDSOMappingSize(4096, 3000, Size), "non-pow2 page rejected");

    RequireTrue(ComputeVDSOHint(false, 48, 4096, Hint) && Hint == 0xFFFF'F000ULL, "32-bit hint");
    RequireTrue(!ComputeVDSOHint(false, 48, 0x1'0000'1000ULL, Hint), "32-bit hint underflow rejected");
    RequireTrue(ComputeVDSOHint(true, 48, 4096, Hint) && Hint == (1ULL << 47) - 4096, "64-bit hint clamped 47");
    RequireTrue(!ComputeVDSOHint(true, 47, (1ULL << 47) + 4096, Hint), "64-bit hint underflow rejected");
    ++Cases;
  }

  std::printf("VDSO_PARSER_HELPERS_TEST_PASS cases=%d\n", Cases);
  return 0;
}
