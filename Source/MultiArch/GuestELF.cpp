// SPDX-License-Identifier: MIT
#include "GuestELF.h"

#include <algorithm>
#include <cstring>

namespace Wafex::MultiArch {
namespace {

constexpr uint8_t kElfMagic0 = 0x7F;
constexpr uint8_t kElfMagic1 = 'E';
constexpr uint8_t kElfMagic2 = 'L';
constexpr uint8_t kElfMagic3 = 'F';

constexpr uint8_t kElfClass32 = 1;
constexpr uint8_t kElfClass64 = 2;
constexpr uint8_t kElfData2LSB = 1;

constexpr uint16_t kEtExec = 2;
constexpr uint16_t kEtDyn = 3;

constexpr uint16_t kEmArm = 40;
constexpr uint16_t kEmAarch64 = 183;
constexpr uint16_t kEmRiscv = 243;

constexpr uint32_t kPtLoad = 1;
constexpr uint32_t kPtPhdr = 6;

constexpr uint64_t kAtNull = 0;
constexpr uint64_t kAtPhdr = 3;
constexpr uint64_t kAtPhent = 4;
constexpr uint64_t kAtPhnum = 5;
constexpr uint64_t kAtPagesz = 6;
constexpr uint64_t kAtBase = 7;
constexpr uint64_t kAtEntry = 9;
constexpr uint64_t kAtUid = 11;
constexpr uint64_t kAtEuid = 12;
constexpr uint64_t kAtGid = 13;
constexpr uint64_t kAtEgid = 14;
constexpr uint64_t kAtHwcap = 16;
constexpr uint64_t kAtClktck = 17;
constexpr uint64_t kAtRandom = 25;
constexpr uint64_t kAtExecfn = 31;

template <typename T>
T ReadLE(const uint8_t* P) noexcept {
  T Val {};
  std::memcpy(&Val, P, sizeof(T));
  return Val;
}

template <typename T>
void WriteLE(uint8_t* P, T Val) noexcept {
  std::memcpy(P, &Val, sizeof(T));
}

uint64_t AlignDown(uint64_t V, uint64_t Align) noexcept {
  return V & ~(Align - 1);
}

uint64_t AlignUp(uint64_t V, uint64_t Align) noexcept {
  return (V + Align - 1) & ~(Align - 1);
}

} // namespace

GuestArch DetectELFArch(const uint8_t* Data, size_t Size) noexcept {
  if (Data == nullptr || Size < 20) {
    return GuestArch::Unknown;
  }
  if (Data[0] != kElfMagic0 || Data[1] != kElfMagic1 || Data[2] != kElfMagic2 || Data[3] != kElfMagic3) {
    return GuestArch::Unknown;
  }
  if (Data[5] != kElfData2LSB) {
    return GuestArch::Unknown;
  }
  const uint8_t ElfClass = Data[4];
  const uint16_t Machine = ReadLE<uint16_t>(Data + 18);
  if (ElfClass == kElfClass64) {
    if (Machine == kEmAarch64) {
      return GuestArch::ARM64;
    }
    if (Machine == kEmRiscv) {
      return GuestArch::RISCV64;
    }
  } else if (ElfClass == kElfClass32) {
    if (Machine == kEmArm) {
      return GuestArch::ARM32;
    }
    if (Machine == kEmRiscv) {
      return GuestArch::RISCV32;
    }
  }
  return GuestArch::Unknown;
}

bool LoadStaticELF(const uint8_t* Data,
                   size_t Size,
                   LoadedELFImage& OutImage,
                   const std::vector<std::string>& Argv,
                   const std::vector<std::string>& Envp,
                   size_t GuestMemorySizeBytes,
                   std::string* ErrorOut) {
  auto SetError = [&](const std::string& Msg) {
    if (ErrorOut != nullptr) {
      *ErrorOut = Msg;
    }
    return false;
  };

  const GuestArch Arch = DetectELFArch(Data, Size);
  if (Arch == GuestArch::Unknown) {
    return SetError("Unsupported or invalid ELF architecture");
  }

  const bool Is64 = (Arch == GuestArch::ARM64 || Arch == GuestArch::RISCV64);
  if ((Is64 && Size < 64) || (!Is64 && Size < 52)) {
    return SetError("ELF header truncated");
  }

  const uint16_t ElfType = ReadLE<uint16_t>(Data + 16);
  if (ElfType != kEtExec && ElfType != kEtDyn) {
    return SetError("Only ET_EXEC and ET_DYN ELFs are supported");
  }

  uint64_t Entry = 0;
  uint64_t Phoff = 0;
  uint16_t Phentsize = 0;
  uint16_t Phnum = 0;
  if (Is64) {
    Entry = ReadLE<uint64_t>(Data + 24);
    Phoff = ReadLE<uint64_t>(Data + 32);
    Phentsize = ReadLE<uint16_t>(Data + 54);
    Phnum = ReadLE<uint16_t>(Data + 56);
  } else {
    Entry = ReadLE<uint32_t>(Data + 24);
    Phoff = ReadLE<uint32_t>(Data + 28);
    Phentsize = ReadLE<uint16_t>(Data + 42);
    Phnum = ReadLE<uint16_t>(Data + 44);
  }

  if (Phnum == 0 || Phoff + static_cast<uint64_t>(Phentsize) * Phnum > Size) {
    return SetError("Invalid ELF program header table");
  }

  struct PhdrInfo {
    uint32_t Type {0};
    uint32_t Flags {0};
    uint64_t Offset {0};
    uint64_t VAddr {0};
    uint64_t FileSz {0};
    uint64_t MemSz {0};
  };
  std::vector<PhdrInfo> LoadPhdrs;
  uint64_t MinVAddr = UINT64_MAX;
  uint64_t MaxVAddr = 0;
  uint64_t ExplicitPhdrVAddr = 0;

  for (uint16_t I = 0; I < Phnum; ++I) {
    const uint8_t* P = Data + Phoff + static_cast<size_t>(I) * Phentsize;
    PhdrInfo Info {};
    if (Is64) {
      Info.Type = ReadLE<uint32_t>(P + 0);
      Info.Flags = ReadLE<uint32_t>(P + 4);
      Info.Offset = ReadLE<uint64_t>(P + 8);
      Info.VAddr = ReadLE<uint64_t>(P + 16);
      Info.FileSz = ReadLE<uint64_t>(P + 32);
      Info.MemSz = ReadLE<uint64_t>(P + 40);
    } else {
      Info.Type = ReadLE<uint32_t>(P + 0);
      Info.Offset = ReadLE<uint32_t>(P + 4);
      Info.VAddr = ReadLE<uint32_t>(P + 8);
      Info.FileSz = ReadLE<uint32_t>(P + 16);
      Info.MemSz = ReadLE<uint32_t>(P + 20);
      Info.Flags = ReadLE<uint32_t>(P + 24);
    }
    if (Info.Type == kPtPhdr) {
      ExplicitPhdrVAddr = Info.VAddr;
    } else if (Info.Type == kPtLoad && Info.MemSz > 0) {
      if (Info.FileSz > 0 && (Info.Offset > Size || Info.FileSz > Size - Info.Offset)) {
        return SetError("ELF PT_LOAD segment exceeds file size");
      }
      MinVAddr = std::min(MinVAddr, AlignDown(Info.VAddr, 4096));
      MaxVAddr = std::max(MaxVAddr, AlignUp(Info.VAddr + Info.MemSz, 4096));
      LoadPhdrs.push_back(Info);
    }
  }

  if (LoadPhdrs.empty()) {
    return SetError("ELF has no PT_LOAD segments");
  }

  uint64_t LoadBias = 0;
  if (ElfType == kEtDyn && MinVAddr < 0x10000ULL) {
    LoadBias = 0x100000ULL;
    MinVAddr += LoadBias;
    MaxVAddr += LoadBias;
    if (ExplicitPhdrVAddr != 0) {
      ExplicitPhdrVAddr += LoadBias;
    }
  }

  const uint64_t StackReserve = 1ULL * 1024ULL * 1024ULL;
  uint64_t GuestMemBaseVAddr = 0;
  if (MaxVAddr + StackReserve > GuestMemorySizeBytes) {
    GuestMemBaseVAddr = MinVAddr;
    if ((MaxVAddr - GuestMemBaseVAddr) + StackReserve > GuestMemorySizeBytes) {
      return SetError("ELF image exceeds guest memory window");
    }
  }

  uint64_t ActualMemSize = AlignUp((MaxVAddr - GuestMemBaseVAddr) + 3ULL * 1024ULL * 1024ULL, 65536ULL);
  if (ActualMemSize > GuestMemorySizeBytes) {
    ActualMemSize = GuestMemorySizeBytes;
  }

  OutImage = LoadedELFImage {};
  OutImage.Arch = Arch;
  OutImage.Is64Bit = Is64;
  OutImage.IsPIE = (ElfType == kEtDyn);
  OutImage.LoadBias = LoadBias;
  OutImage.EntryPC = Entry + LoadBias;
  OutImage.PhentSize = Phentsize;
  OutImage.Phnum = Phnum;
  OutImage.GuestMemBaseVAddr = GuestMemBaseVAddr;
  OutImage.Memory.assign(ActualMemSize, 0);

  for (const auto& Seg : LoadPhdrs) {
    const uint64_t SegVAddr = Seg.VAddr + LoadBias;
    const size_t MemOff = static_cast<size_t>(SegVAddr - GuestMemBaseVAddr);
    if (MemOff + Seg.MemSz > ActualMemSize) {
      return SetError("Segment out of guest memory bounds");
    }
    if (Seg.FileSz > 0) {
      std::memcpy(OutImage.Memory.data() + MemOff, Data + Seg.Offset, static_cast<size_t>(Seg.FileSz));
    }
    if (ExplicitPhdrVAddr == 0 && Phoff >= Seg.Offset && Phoff < Seg.Offset + Seg.FileSz) {
      ExplicitPhdrVAddr = SegVAddr + (Phoff - Seg.Offset);
    }
    OutImage.Segments.push_back(ELFCodeSegment {
      SegVAddr,
      Seg.FileSz,
      Seg.MemSz,
      Seg.Flags,
      MemOff,
    });
  }

  OutImage.PhdrVAddr = ExplicitPhdrVAddr;
  OutImage.BrkBase = AlignUp(MaxVAddr, 4096);

  // Build initial Linux user stack at top of guest memory.
  uint64_t StackTop = GuestMemBaseVAddr + ActualMemSize - 4096;
  auto PushBytes = [&](const void* Bytes, size_t Len) -> uint64_t {
    StackTop -= Len;
    std::memcpy(OutImage.Memory.data() + (StackTop - GuestMemBaseVAddr), Bytes, Len);
    return StackTop;
  };
  auto PushString = [&](const std::string& S) -> uint64_t {
    return PushBytes(S.c_str(), S.size() + 1);
  };

  std::vector<uint64_t> ArgPtrs;
  const std::vector<std::string> DefaultArgv = Argv.empty() ? std::vector<std::string>{"guest"} : Argv;
  for (const auto& A : DefaultArgv) {
    ArgPtrs.push_back(PushString(A));
  }
  std::vector<uint64_t> EnvPtrs;
  for (const auto& E : Envp) {
    EnvPtrs.push_back(PushString(E));
  }

  const uint8_t RandomBytes[16] = {
    0x57, 0x41, 0x46, 0x45, 0x58, 0x2d, 0x4d, 0x55,
    0x4c, 0x54, 0x49, 0x41, 0x52, 0x43, 0x48, 0x01,
  };
  const uint64_t RandomVAddr = PushBytes(RandomBytes, sizeof(RandomBytes));
  const uint64_t ExecfnVAddr = ArgPtrs.empty() ? 0 : ArgPtrs[0];

  StackTop = AlignDown(StackTop, 16);

  const size_t WordSize = Is64 ? 8 : 4;
  std::vector<uint64_t> AuxvPairs = {
    kAtPhdr, OutImage.PhdrVAddr,
    kAtPhent, OutImage.PhentSize,
    kAtPhnum, OutImage.Phnum,
    kAtPagesz, 4096,
    kAtBase, 0,
    kAtEntry, OutImage.EntryPC,
    kAtUid, 1000,
    kAtEuid, 1000,
    kAtGid, 1000,
    kAtEgid, 1000,
    kAtHwcap, 0,
    kAtClktck, 100,
    kAtRandom, RandomVAddr,
    kAtExecfn, ExecfnVAddr,
    kAtNull, 0,
  };

  const size_t TotalWords = 1 + ArgPtrs.size() + 1 + EnvPtrs.size() + 1 + AuxvPairs.size();
  StackTop = AlignDown(StackTop - TotalWords * WordSize, 16);

  size_t Cursor = static_cast<size_t>(StackTop - GuestMemBaseVAddr);
  auto WriteWord = [&](uint64_t V) {
    if (Is64) {
      WriteLE<uint64_t>(OutImage.Memory.data() + Cursor, V);
    } else {
      WriteLE<uint32_t>(OutImage.Memory.data() + Cursor, static_cast<uint32_t>(V));
    }
    Cursor += WordSize;
  };

  WriteWord(ArgPtrs.size());
  for (uint64_t P : ArgPtrs) {
    WriteWord(P);
  }
  WriteWord(0);
  for (uint64_t P : EnvPtrs) {
    WriteWord(P);
  }
  WriteWord(0);
  for (uint64_t A : AuxvPairs) {
    WriteWord(A);
  }

  OutImage.StackPointer = StackTop;
  return true;
}

} // namespace Wafex::MultiArch
