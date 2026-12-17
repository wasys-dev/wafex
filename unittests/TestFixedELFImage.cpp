// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/FixedELFImage.h"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include <elf.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept = default;
WasmGuestMemoryGuard::~WasmGuestMemoryGuard() = default;
} // namespace FEXCore::CPU

namespace {
Elf64_Phdr MakeLoadHeader(uint64_t Vaddr, uint64_t Offset, uint64_t Filesz, uint64_t Memsz, Elf64_Word Flags, uint64_t Align = 0x1000) {
  Elf64_Phdr Header {};
  Header.p_type = PT_LOAD;
  Header.p_flags = Flags;
  Header.p_offset = Offset;
  Header.p_vaddr = Vaddr;
  Header.p_paddr = Vaddr;
  Header.p_filesz = Filesz;
  Header.p_memsz = Memsz;
  Header.p_align = Align;
  return Header;
}
} // namespace

int main() {
  using FEX::HLE::PrepareWasmFixedELFImage;

  // Invalid FD, empty headers, and unaligned LoadBias.
  {
    const Elf64_Phdr Valid = MakeLoadHeader(0x400000, 0, 0, 0x1000, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(-1, std::span<const Elf64_Phdr> {&Valid, 1}, 0));
    assert(errno == EINVAL);

    errno = 0;
    assert(!PrepareWasmFixedELFImage(0, std::span<const Elf64_Phdr> {}, 0));
    assert(errno == EINVAL);

    errno = 0;
    assert(!PrepareWasmFixedELFImage(0, std::span<const Elf64_Phdr> {&Valid, 1}, 0, 0x123));
    assert(errno == EINVAL);
  }

  // Create a backing temporary file with known bytes for validation & load tests.
  std::FILE* File = std::tmpfile();
  assert(File != nullptr);
  std::vector<uint8_t> FileData(0x2000, 0);
  for (size_t i = 0; i < 16; ++i) {
    FileData[i] = static_cast<uint8_t>(0xA0 + i);
  }
  for (size_t i = 0; i < 8; ++i) {
    FileData[0x1100 + i] = static_cast<uint8_t>(0xB0 + i);
  }
  assert(std::fwrite(FileData.data(), 1, FileData.size(), File) == FileData.size());
  assert(std::fflush(File) == 0);
  const int FD = fileno(File);
  assert(FD >= 0);

  // No PT_LOAD segments -> ENOEXEC.
  {
    Elf64_Phdr Note {};
    Note.p_type = PT_NOTE;
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&Note, 1}, 0));
    assert(errno == ENOEXEC);
  }

  // p_filesz > p_memsz -> ENOEXEC.
  {
    const Elf64_Phdr Bad = MakeLoadHeader(0x400000, 0, 0x200, 0x100, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&Bad, 1}, 0));
    assert(errno == ENOEXEC);
  }

  // Virtual address + memsz overflow and LoadBias overflow -> EOVERFLOW.
  {
    const Elf64_Phdr OverflowVaddr = MakeLoadHeader(std::numeric_limits<uint64_t>::max() - 0x10, 0, 0, 0x100, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&OverflowVaddr, 1}, 0));
    assert(errno == EOVERFLOW);

    const Elf64_Phdr OverflowBias = MakeLoadHeader(0x400000, 0, 0, 0x1000, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&OverflowBias, 1}, 0, std::numeric_limits<uint64_t>::max() & ~uint64_t {0xFFF}));
    assert(errno == EOVERFLOW);
  }

  // Page offset / vaddr congruence mismatch and p_align mismatch -> ENOEXEC.
  {
    const Elf64_Phdr MisalignedOffset = MakeLoadHeader(0x400100, 0x200, 0x10, 0x10, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&MisalignedOffset, 1}, 0));
    assert(errno == ENOEXEC);

    const Elf64_Phdr NonPow2Align = MakeLoadHeader(0x400000, 0, 0x10, 0x10, PF_R, 0x3000);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&NonPow2Align, 1}, 0));
    assert(errno == ENOEXEC);

    const Elf64_Phdr BadBiasAlign = MakeLoadHeader(0x400000, 0, 0x10, 0x10, PF_R, 0x10000);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&BadBiasAlign, 1}, 0, 0x1000));
    assert(errno == ENOEXEC);
  }

  // BrkReserve overflow -> EOVERFLOW.
  {
    const Elf64_Phdr Valid = MakeLoadHeader(0x400000, 0, 0, 0x1000, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&Valid, 1}, std::numeric_limits<size_t>::max()));
    assert(errno == EOVERFLOW);
  }

  // Short read (EOF before p_filesz) -> EIO, and p_offset overflow -> EOVERFLOW.
  {
    const Elf64_Phdr PastEOF = MakeLoadHeader(0x400000, 0x1000, 0x2000, 0x2000, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&PastEOF, 1}, 0));
    assert(errno == EIO);

    const uint64_t MaxOffPlus1 = static_cast<uint64_t>(std::numeric_limits<off_t>::max()) + 1ULL;
    const Elf64_Phdr BadOffset = MakeLoadHeader(0x400000, MaxOffPlus1 & ~uint64_t {0xFFF}, 16, 16, PF_R);
    errno = 0;
    assert(!PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&BadOffset, 1}, 0));
    assert(errno == EOVERFLOW);
  }

  // Segment with p_flags == 0 and p_align == 0 loads with Protection == 0.
  {
    const Elf64_Phdr NoPerm = MakeLoadHeader(0x400000, 0, 0, 0x1000, 0, 0);
    const auto Image = PrepareWasmFixedELFImage(FD, std::span<const Elf64_Phdr> {&NoPerm, 1}, 0);
    assert(Image.has_value());
    assert(Image->Mappings.size() == 1);
    assert(Image->Mappings[0].Protection == 0);
  }

  // Valid multi-segment ELF image with LoadBias and non-page-aligned BrkReserve.
  {
    const Elf64_Phdr Segments[2] = {
      MakeLoadHeader(0x400000, 0, 16, 32, PF_R | PF_X, 0x1000),
      MakeLoadHeader(0x402100, 0x1100, 8, 24, PF_R | PF_W, 0x1000),
    };
    const auto Image = PrepareWasmFixedELFImage(FD, Segments, 123, 0x1000000);
    assert(Image.has_value());
    assert(Image->Backing != nullptr);
    assert(Image->Mappings.size() == 3);
    assert(Image->BrkBase == 0x1403000);

    // Segment 0: [0x1400000, 0x1401000) RX
    assert(Image->Mappings[0].Base == 0x1400000);
    assert(Image->Mappings[0].Length == 0x1000);
    assert(Image->Mappings[0].Protection ==
           (FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Execute));

    assert(Image->Mappings[0].BackingBase.has_value());
    const auto* Seg0Bytes = reinterpret_cast<const uint8_t*>(*Image->Mappings[0].BackingBase);
    for (size_t i = 0; i < 16; ++i) {
      assert(Seg0Bytes[i] == static_cast<uint8_t>(0xA0 + i));
    }
    for (size_t i = 16; i < 32; ++i) {
      assert(Seg0Bytes[i] == 0);
    }

    // Segment 1: [0x1402000, 0x1403000) RW
    assert(Image->Mappings[1].Base == 0x1402000);
    assert(Image->Mappings[1].Length == 0x1000);
    assert(Image->Mappings[1].Protection ==
           (FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write));

    assert(Image->Mappings[1].BackingBase.has_value());
    const auto* Seg1Bytes = reinterpret_cast<const uint8_t*>(*Image->Mappings[1].BackingBase);
    for (size_t i = 0; i < 8; ++i) {
      assert(Seg1Bytes[0x100 + i] == static_cast<uint8_t>(0xB0 + i));
    }
    for (size_t i = 8; i < 24; ++i) {
      assert(Seg1Bytes[0x100 + i] == 0);
    }

    // Brk mapping: [0x1403000, 0x1404000) RW
    assert(Image->Mappings[2].Base == 0x1403000);
    assert(Image->Mappings[2].Length == 0x1000);
    assert(Image->Mappings[2].Protection ==
           (FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write));
  }

  std::fclose(File);
  return 0;
}
