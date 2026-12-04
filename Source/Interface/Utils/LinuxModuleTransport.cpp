// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Transactional memfd admission and standard dlopen/dlsym publication.
$end_info$
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "Interface/Utils/LinuxModuleTransport.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

namespace FEXCore::CPU {

namespace {

bool ReadULEB32(uint8_t const*& Cursor, uint8_t const* End, uint32_t& Value) {
  Value = 0;
  for (uint32_t Shift = 0; Shift < 35; Shift += 7) {
    if (Cursor == End) {
      return false;
    }
    uint8_t Byte = *Cursor++;
    if (Shift == 28 && (Byte & 0xF0) != 0) {
      return false;
    }
    Value |= static_cast<uint32_t>(Byte & 0x7F) << Shift;
    if ((Byte & 0x80) == 0) {
      return true;
    }
  }
  return false;
}

bool ReadULEB64(uint8_t const*& Cursor, uint8_t const* End, uint64_t& Value) {
  Value = 0;
  for (uint32_t Shift = 0; Shift < 64; Shift += 7) {
    if (Cursor == End) {
      return false;
    }
    uint8_t Byte = *Cursor++;
    if (Shift == 63 && (Byte & 0xFE) != 0) {
      return false;
    }
    Value |= static_cast<uint64_t>(Byte & 0x7F) << Shift;
    if ((Byte & 0x80) == 0) {
      return true;
    }
  }
  return false;
}

bool SkipName(uint8_t const*& Cursor, uint8_t const* End) {
  uint32_t NameSize = 0;
  if (!ReadULEB32(Cursor, End, NameSize) ||
      static_cast<size_t>(End - Cursor) < NameSize) {
    return false;
  }
  Cursor += NameSize;
  return true;
}

bool SkipLimits(uint8_t const*& Cursor, uint8_t const* End) {
  uint32_t Flags = 0;
  if (!ReadULEB32(Cursor, End, Flags) || (Flags & ~uint32_t{0x07}) != 0) {
    return false;
  }

  const bool IsMemory64 = (Flags & 0x04) != 0;
  uint64_t Limit = 0;
  auto ReadLimit = [&]() {
    if (IsMemory64) {
      return ReadULEB64(Cursor, End, Limit);
    }
    uint32_t Limit32 = 0;
    if (!ReadULEB32(Cursor, End, Limit32)) {
      return false;
    }
    Limit = Limit32;
    return true;
  };

  if (!ReadLimit()) {
    return false;
  }
  if ((Flags & 0x01) != 0 && !ReadLimit()) {
    return false;
  }
  return true;
}

bool ReadImportedFunctionCount(uint8_t const*& Cursor, uint8_t const* End,
                               uint32_t& FunctionCount) {
  uint32_t ImportCount = 0;
  if (!ReadULEB32(Cursor, End, ImportCount)) {
    return false;
  }
  FunctionCount = 0;
  for (uint32_t I = 0; I < ImportCount; ++I) {
    if (!SkipName(Cursor, End) || !SkipName(Cursor, End) || Cursor == End) {
      return false;
    }
    const uint8_t Kind = *Cursor++;
    switch (Kind) {
    case 0: { // function
      uint32_t TypeIndex = 0;
      if (!ReadULEB32(Cursor, End, TypeIndex) || FunctionCount == UINT32_MAX) {
        return false;
      }
      ++FunctionCount;
      break;
    }
    case 1: // table
      if (Cursor == End) {
        return false;
      }
      ++Cursor; // element reference type
      if (!SkipLimits(Cursor, End)) {
        return false;
      }
      break;
    case 2: // memory
      if (!SkipLimits(Cursor, End)) {
        return false;
      }
      break;
    case 3: // global
      if (static_cast<size_t>(End - Cursor) < 2) {
        return false;
      }
      Cursor += 2; // value type and mutability
      break;
    case 4: { // tag
      uint32_t TypeIndex = 0;
      if (Cursor == End) {
        return false;
      }
      ++Cursor; // attribute
      if (!ReadULEB32(Cursor, End, TypeIndex)) {
        return false;
      }
      break;
    }
    default:
      return false;
    }
  }
  return Cursor == End;
}

size_t MakeBlockName(uint32_t Index, char* Out, size_t Capacity) {
  if (Capacity < 2) {
    return 0;
  }
  char Digits[10];
  size_t DigitCount = 0;
  do {
    Digits[DigitCount++] = static_cast<char>('0' + (Index % 10));
    Index /= 10;
  } while (Index != 0 && DigitCount < sizeof(Digits));
  if (DigitCount + 1 > Capacity) {
    return 0;
  }
  Out[0] = 'b';
  for (size_t I = 0; I < DigitCount; ++I) {
    Out[I + 1] = Digits[DigitCount - I - 1];
  }
  return DigitCount + 1;
}

/**
 * Check the generated module's exact export sequence before dlopen can
 * publish any functions. CodeManager emits one bN export per definition;
 * imported functions occupy the leading function indices.
 */
bool HasExpectedBlockExports(uint8_t const* Bytes, size_t Size,
                             size_t FunctionCount) {
  static constexpr uint8_t Magic[] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
  if (Bytes == nullptr || Size < sizeof(Magic) || FunctionCount == 0 ||
      FunctionCount > std::numeric_limits<uint32_t>::max() ||
      std::memcmp(Bytes, Magic, sizeof(Magic)) != 0) {
    return false;
  }

  uint8_t const* Cursor = Bytes + sizeof(Magic);
  uint8_t const* End = Bytes + Size;
  bool FoundExports = false;
  bool FoundImports = false;
  uint32_t ImportedFunctionCount = 0;
  while (Cursor != End) {
    uint8_t SectionID = *Cursor++;
    uint32_t SectionSize = 0;
    if (!ReadULEB32(Cursor, End, SectionSize) || static_cast<size_t>(End - Cursor) < SectionSize) {
      return false;
    }
    uint8_t const* SectionEnd = Cursor + SectionSize;
    if (SectionID == 2) {
      if (FoundImports || FoundExports ||
          !ReadImportedFunctionCount(Cursor, SectionEnd,
                                     ImportedFunctionCount)) {
        return false;
      }
      FoundImports = true;
    } else if (SectionID == 7) {
      if (FoundExports) {
        return false;
      }
      FoundExports = true;
      uint32_t ExportCount = 0;
      if (!ReadULEB32(Cursor, SectionEnd, ExportCount) || ExportCount != FunctionCount) {
        return false;
      }
      for (uint32_t I = 0; I < ExportCount; ++I) {
        uint32_t NameSize = 0;
        if (!ReadULEB32(Cursor, SectionEnd, NameSize) ||
            static_cast<size_t>(SectionEnd - Cursor) < static_cast<size_t>(NameSize) + 1) {
          return false;
        }
        char ExpectedName[12];
        size_t ExpectedSize = MakeBlockName(I, ExpectedName, sizeof(ExpectedName));
        if (ExpectedSize != NameSize || std::memcmp(Cursor, ExpectedName, ExpectedSize) != 0) {
          return false;
        }
        Cursor += NameSize;
        uint8_t Kind = *Cursor++;
        uint32_t FunctionIndex = 0;
        const uint64_t ExpectedFunctionIndex =
            static_cast<uint64_t>(ImportedFunctionCount) + I;
        if (ExpectedFunctionIndex > std::numeric_limits<uint32_t>::max() ||
            Kind != 0 || !ReadULEB32(Cursor, SectionEnd, FunctionIndex) ||
            FunctionIndex != ExpectedFunctionIndex) {
          return false;
        }
      }
      if (Cursor != SectionEnd) {
        return false;
      }
    }
    Cursor = SectionEnd;
  }
  return FoundExports;
}

bool WriteAll(int FD, uint8_t const* Bytes, size_t Size) {
  while (Size != 0) {
    ssize_t Written = write(FD, Bytes, Size);
    if (Written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (Written == 0) {
      errno = EIO;
      return false;
    }
    Bytes += Written;
    Size -= static_cast<size_t>(Written);
  }
  return true;
}

} // namespace

LinuxModuleTransport::LinuxModuleTransport(Config Config_)
  : Cfg{Config_} {}

LinuxModuleTransport::~LinuxModuleTransport() {
  for (auto& [Generation, Record] : Modules) {
    (void)Generation;
    if (Record.Handle != nullptr) {
      if (dlclose(Record.Handle) == 0) {
        // The pinned musl loader keeps admitted Wasm objects resident. A zero
        // dlclose result therefore does not prove that their table slots or
        // code have been reclaimed.
        Record.CloseSucceeded = true;
      }
    }
  }
}

BatchModuleCodeManager::Config LinuxModuleTransport::MakeCodeManagerConfig(uint32_t BlocksPerGeneration) {
  BatchModuleCodeManager::Config Result;
  Result.BlocksPerGeneration = BlocksPerGeneration;
  Result.Commit = CommitAdapter;
  Result.Release = ReleaseAdapter;
  Result.UserData = this;
  Result.MaximumMemoryPages = Cfg.MaximumMemoryPages;
  return Result;
}

bool LinuxModuleTransport::CommitAdapter(void* UserData, uint32_t Generation, uint8_t const* ModuleBytes,
                                         size_t Size, uint64_t* TableSlots, size_t FunctionCount) {
  if (UserData == nullptr) {
    return false;
  }
  return static_cast<LinuxModuleTransport*>(UserData)->Commit(Generation, ModuleBytes, Size, TableSlots,
                                                              FunctionCount);
}

CodeReleaseResult LinuxModuleTransport::ReleaseAdapter(void* UserData, uint32_t Generation,
                                                       uint64_t const* TableSlots, size_t FunctionCount) {
  if (UserData == nullptr) {
    return CodeReleaseResult::Unsupported;
  }
  return static_cast<LinuxModuleTransport*>(UserData)->Release(Generation, TableSlots, FunctionCount);
}

bool LinuxModuleTransport::Commit(uint32_t Generation, uint8_t const* ModuleBytes, size_t Size,
                                 uint64_t* TableSlots, size_t FunctionCount) {
  if (Cfg.MaximumMemoryPages == 0) {
    std::fprintf(stderr, "linux module transport: generation %u rejected: maximum memory pages is zero\n", Generation);
    return false;
  }
  if (TableSlots == nullptr) {
    std::fprintf(stderr, "linux module transport: generation %u rejected: null table-slot output\n", Generation);
    return false;
  }
  if (FunctionCount == 0 || FunctionCount > std::numeric_limits<uint32_t>::max()) {
    std::fprintf(stderr, "linux module transport: generation %u rejected: invalid function count (%zu)\n",
                 Generation, FunctionCount);
    return false;
  }
  if (!HasExpectedBlockExports(ModuleBytes, Size, FunctionCount)) {
    std::fprintf(stderr, "linux module transport: generation %u rejected: generated-module preflight failed (size=%zu functions=%zu)\n",
                 Generation, Size, FunctionCount);
    return false;
  }
  if (Modules.contains(Generation)) {
    std::fprintf(stderr, "linux module transport: generation %u rejected: generation is already published\n", Generation);
    return false;
  }

  auto RecordIt = Modules.end();
  try {
    auto [It, Inserted] = Modules.try_emplace(Generation);
    if (!Inserted) {
      std::fprintf(stderr, "linux module transport: generation %u record allocation collided with an existing generation\n", Generation);
      return false;
    }
    RecordIt = It;
  } catch (...) {
    std::fprintf(stderr, "linux module transport: generation %u failed to allocate a module record\n", Generation);
    return false;
  }
  ModuleRecord& Record = RecordIt->second;
  try {
    Record.Slots.resize(FunctionCount);
  } catch (...) {
    std::fprintf(stderr, "linux module transport: generation %u failed to allocate %zu table-slot records\n", Generation, FunctionCount);
    Modules.erase(RecordIt);
    return false;
  }

  char Name[48];
  int NameSize = std::snprintf(Name, sizeof(Name), "fex-wasm-jit-%u", Generation);
  if (NameSize < 0 || static_cast<size_t>(NameSize) >= sizeof(Name)) {
    std::fprintf(stderr, "linux module transport: generation %u could not format memfd name\n", Generation);
    Modules.erase(RecordIt);
    return false;
  }

  int FD = memfd_create(Name, MFD_CLOEXEC);
  if (FD < 0) {
    const int Error = errno;
    std::fprintf(stderr, "linux module transport: memfd_create generation %u failed: %s (errno=%d)\n", Generation,
                 std::strerror(Error), Error);
    Modules.erase(RecordIt);
    return false;
  }
  if (!WriteAll(FD, ModuleBytes, Size)) {
    const int Error = errno;
    std::fprintf(stderr, "linux module transport: writing generation %u memfd failed: %s (errno=%d)\n", Generation,
                 std::strerror(Error), Error);
    close(FD);
    Modules.erase(RecordIt);
    return false;
  }
  if (lseek(FD, 0, SEEK_SET) < 0) {
    const int Error = errno;
    std::fprintf(stderr, "linux module transport: rewinding generation %u memfd failed: %s (errno=%d)\n", Generation,
                 std::strerror(Error), Error);
    close(FD);
    Modules.erase(RecordIt);
    return false;
  }

  char Path[64];
  int PathSize = std::snprintf(Path, sizeof(Path), "/proc/self/fd/%d", FD);
  if (PathSize < 0 || static_cast<size_t>(PathSize) >= sizeof(Path)) {
    std::fprintf(stderr, "linux module transport: generation %u could not format memfd loader path\n", Generation);
    close(FD);
    Modules.erase(RecordIt);
    return false;
  }

  dlerror();
  void* Handle = dlopen(Path, RTLD_NOW | RTLD_LOCAL);
  if (Handle == nullptr) {
    char const* Error = dlerror();
    std::fprintf(stderr, "linux module transport: dlopen generation %u failed: %s\n", Generation,
                 Error == nullptr ? "unknown loader error" : Error);
    close(FD);
    Modules.erase(RecordIt);
    return false;
  }
  if (close(FD) != 0) {
    std::fprintf(stderr, "linux module transport: closing memfd for generation %u failed: %s\n",
                 Generation, std::strerror(errno));
    dlerror();
    if (dlclose(Handle) != 0) {
      char const* CloseError = dlerror();
      std::fprintf(stderr, "linux module transport: dlclose rollback for generation %u failed: %s\n",
                   Generation, CloseError == nullptr ? "unknown loader error" : CloseError);
      Record.Handle = Handle;
      __builtin_trap();
    }
    Modules.erase(RecordIt);
    return false;
  }

  // Export names were validated before dlopen. A failure here means the
  // loader could not resolve the validated export after admitting the module.
  // Do not expose any output slots until all symbols have resolved, and roll
  // back the loader reference before reporting this transaction as failed.
  for (size_t I = 0; I < FunctionCount; ++I) {
    char SymbolName[12];
    size_t SymbolSize = MakeBlockName(static_cast<uint32_t>(I), SymbolName, sizeof(SymbolName));
    SymbolName[SymbolSize] = '\0';
    dlerror();
    void* Address = dlsym(Handle, SymbolName);
    char const* Error = dlerror();
    if (Address == nullptr || Error != nullptr) {
      std::fprintf(stderr, "linux module transport: dlsym generation %u symbol %s failed: %s\n", Generation,
                   SymbolName, Error == nullptr ? "null symbol" : Error);
      dlerror();
      if (dlclose(Handle) != 0) {
        char const* CloseError = dlerror();
        std::fprintf(stderr, "linux module transport: dlclose rollback for generation %u failed: %s\n",
                     Generation, CloseError == nullptr ? "unknown loader error" : CloseError);
        Record.Handle = Handle;
        __builtin_trap();
      }
      Modules.erase(RecordIt);
      return false;
    }
    Record.Slots[I] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Address));
  }

  Record.Handle = Handle;
  for (size_t I = 0; I < FunctionCount; ++I) {
    TableSlots[I] = Record.Slots[I];
  }
  return true;
}

CodeReleaseResult LinuxModuleTransport::Release(uint32_t Generation, uint64_t const* TableSlots,
                                                size_t FunctionCount) {
  auto RecordIt = Modules.find(Generation);
  if (RecordIt == Modules.end() || TableSlots == nullptr || RecordIt->second.Slots.size() != FunctionCount) {
    return CodeReleaseResult::Unsupported;
  }

  ModuleRecord& Record = RecordIt->second;
  for (size_t I = 0; I < FunctionCount; ++I) {
    if (TableSlots[I] != Record.Slots[I]) {
      return CodeReleaseResult::Unsupported;
    }
  }
  if (Record.CloseSucceeded) {
    return CodeReleaseResult::Deferred;
  }
  if (Record.Handle == nullptr) {
    return CodeReleaseResult::Unsupported;
  }

  dlerror();
  if (dlclose(Record.Handle) != 0) {
    char const* Error = dlerror();
    std::fprintf(stderr, "linux module transport: dlclose generation %u failed: %s\n", Generation,
                 Error == nullptr ? "unknown loader error" : Error);
    return CodeReleaseResult::Unsupported;
  }

  Record.Handle = nullptr;
  Record.CloseSucceeded = true;
  // The SDK's musl loader deliberately retains admitted modules. Keep their
  // real slots recorded and report deferred retirement instead of claiming
  // that dlclose reclaimed them.
  return CodeReleaseResult::Deferred;
}

} // namespace FEXCore::CPU
