// SPDX-License-Identifier: MIT
#include "AArch64Jit.h"
#include "Arm32Jit.h"
#include "GuestArch.h"
#include "GuestELF.h"
#include "RiscVJit.h"
#include "WasmJitCommon.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

std::vector<uint8_t> ReadFileBytes(const char* Path) {
  std::ifstream In(Path, std::ios::binary | std::ios::ate);
  if (!In) {
    return {};
  }
  const auto Size = In.tellg();
  if (Size <= 0) {
    return {};
  }
  std::vector<uint8_t> Buf(static_cast<size_t>(Size));
  In.seekg(0, std::ios::beg);
  In.read(reinterpret_cast<char*>(Buf.data()), Size);
  return Buf;
}

bool WriteFileBytes(const char* Path, const std::vector<uint8_t>& Data) {
  std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
  if (!Out) {
    return false;
  }
  Out.write(reinterpret_cast<const char*>(Data.data()), static_cast<std::streamsize>(Data.size()));
  return Out.good();
}

} // namespace

int main(int argc, char** argv) {
  if (argc >= 5 && std::strcmp(argv[1], "--compile-elf") == 0) {
    const char* ElfPath = argv[2];
    const char* OutWasmPath = argv[3];
    const char* OutMemPath = argv[4];
    const char* OutMetaPath = argc >= 6 ? argv[5] : nullptr;

    const auto ElfBytes = ReadFileBytes(ElfPath);
    if (ElfBytes.empty()) {
      std::fprintf(stderr, "Failed to read ELF: %s\n", ElfPath);
      return 1;
    }

    Wafex::MultiArch::LoadedELFImage Image;
    std::string Err;
    if (!Wafex::MultiArch::LoadStaticELF(ElfBytes.data(), ElfBytes.size(), Image, {ElfPath}, {"PATH=/bin"},
                                         32ULL * 1024ULL * 1024ULL, &Err)) {
      std::fprintf(stderr, "LoadStaticELF failed: %s\n", Err.c_str());
      return 1;
    }

    Wafex::MultiArch::CompiledWasmProgram Program;
    Wafex::MultiArch::WasmJitOptions Opts;
    for (const auto& Seg : Image.Segments) {
      if ((Seg.Flags & 1U) != 0 && Seg.MemSize > 0) {
        Opts.ExecRanges.push_back({Seg.GuestVAddr, Seg.GuestVAddr + Seg.MemSize});
      }
    }
    bool Compiled = false;
    switch (Image.Arch) {
      case Wafex::MultiArch::GuestArch::ARM64:
        Compiled = Wafex::MultiArch::CompileAArch64Region(
          Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
        break;
      case Wafex::MultiArch::GuestArch::RISCV64:
      case Wafex::MultiArch::GuestArch::RISCV32:
        Compiled = Wafex::MultiArch::CompileRiscVRegion(
          Image.Arch, Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
        break;
      case Wafex::MultiArch::GuestArch::ARM32:
        Compiled = Wafex::MultiArch::CompileArm32Region(
          Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
        break;
      default:
        Err = std::string("Unsupported arch in --compile-elf: ") + Wafex::MultiArch::GuestArchName(Image.Arch);
        break;
    }
    if (!Compiled) {
      std::fprintf(stderr, "CompileRegion (%s) failed: %s\n",
                   Wafex::MultiArch::GuestArchName(Image.Arch), Err.c_str());
      return 1;
    }

    if (!WriteFileBytes(OutWasmPath, Program.WasmModuleBytes) || !WriteFileBytes(OutMemPath, Image.Memory)) {
      std::fprintf(stderr, "Failed to write output artifacts\n");
      return 1;
    }

    if (OutMetaPath != nullptr) {
      std::FILE* F = std::fopen(OutMetaPath, "wb");
      if (F == nullptr) {
        std::fprintf(stderr, "Failed to write metadata: %s\n", OutMetaPath);
        return 1;
      }
      std::fprintf(F,
                   "{\n"
                   "  \"arch\": \"%s\",\n"
                   "  \"entryPC\": \"%llu\",\n"
                   "  \"stackPointer\": \"%llu\",\n"
                   "  \"brkBase\": \"%llu\",\n"
                   "  \"guestMemBaseVAddr\": \"%llu\",\n"
                   "  \"guestMemSize\": %zu,\n"
                   "  \"blockCount\": %zu,\n"
                   "  \"totalInsns\": %llu\n"
                   "}\n",
                   Wafex::MultiArch::GuestArchName(Image.Arch),
                   static_cast<unsigned long long>(Image.EntryPC),
                   static_cast<unsigned long long>(Image.StackPointer),
                   static_cast<unsigned long long>(Image.BrkBase),
                   static_cast<unsigned long long>(Image.GuestMemBaseVAddr),
                   Image.Memory.size(),
                   Program.BlockPCs.size(),
                   static_cast<unsigned long long>(Program.TotalInsns));
      std::fclose(F);
    }

    std::printf("Compiled %s: %zu blocks, %llu insns, wasm=%zu bytes\n",
                Wafex::MultiArch::GuestArchName(Image.Arch),
                Program.BlockPCs.size(),
                static_cast<unsigned long long>(Program.TotalInsns),
                Program.WasmModuleBytes.size());
    return 0;
  }

  if (argc >= 7 && std::strcmp(argv[1], "--compile-block") == 0) {
    const char* ArchStr = argv[2];
    const char* MemPath = argv[3];
    const uint64_t BaseVAddr = std::strtoull(argv[4], nullptr, 0);
    const uint64_t PC = std::strtoull(argv[5], nullptr, 0);
    const char* OutWasmPath = argv[6];

    const auto MemBytes = ReadFileBytes(MemPath);
    if (MemBytes.empty()) {
      std::fprintf(stderr, "Failed to read memory image: %s\n", MemPath);
      return 1;
    }

    std::string Err;
    Wafex::MultiArch::CompiledWasmBlock Block;
    Wafex::MultiArch::WasmJitOptions Opts;
    bool Ok = false;
    if (std::strcmp(ArchStr, "arm64") == 0) {
      Ok = Wafex::MultiArch::CompileAArch64Block(MemBytes.data(), MemBytes.size(), BaseVAddr, PC, Block, Opts, &Err);
    } else if (std::strcmp(ArchStr, "riscv64") == 0) {
      Ok = Wafex::MultiArch::CompileRiscVBlock(
        Wafex::MultiArch::GuestArch::RISCV64, MemBytes.data(), MemBytes.size(), BaseVAddr, PC, Block, Opts, &Err);
    } else if (std::strcmp(ArchStr, "riscv32") == 0) {
      Ok = Wafex::MultiArch::CompileRiscVBlock(
        Wafex::MultiArch::GuestArch::RISCV32, MemBytes.data(), MemBytes.size(), BaseVAddr, PC, Block, Opts, &Err);
    } else if (std::strcmp(ArchStr, "arm32") == 0) {
      Ok = Wafex::MultiArch::CompileArm32Block(MemBytes.data(), MemBytes.size(), BaseVAddr, PC, Block, Opts, &Err);
    } else {
      Err = std::string("Unsupported arch: ") + ArchStr;
    }
    if (!Ok) {
      std::fprintf(stderr, "CompileBlock failed at 0x%llx: %s\n", static_cast<unsigned long long>(PC), Err.c_str());
      return 1;
    }
    if (!WriteFileBytes(OutWasmPath, Block.WasmModuleBytes)) {
      std::fprintf(stderr, "Failed to write block wasm: %s\n", OutWasmPath);
      return 1;
    }
    return 0;
  }

  if (argc >= 7 && std::strcmp(argv[1], "--compile-region") == 0) {
    const char* ArchStr = argv[2];
    const char* MemPath = argv[3];
    const uint64_t BaseVAddr = std::strtoull(argv[4], nullptr, 0);
    const uint64_t PC = std::strtoull(argv[5], nullptr, 0);
    const char* OutWasmPath = argv[6];

    const auto MemBytes = ReadFileBytes(MemPath);
    if (MemBytes.empty()) {
      std::fprintf(stderr, "Failed to read memory image: %s\n", MemPath);
      return 1;
    }

    std::string Err;
    Wafex::MultiArch::CompiledWasmProgram Program;
    Wafex::MultiArch::WasmJitOptions Opts;
    Opts.MaxRegionBlocks = 256;
    bool Ok = false;
    if (std::strcmp(ArchStr, "arm64") == 0) {
      Ok = Wafex::MultiArch::CompileAArch64Region(MemBytes.data(), MemBytes.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
    } else if (std::strcmp(ArchStr, "riscv64") == 0) {
      Ok = Wafex::MultiArch::CompileRiscVRegion(
        Wafex::MultiArch::GuestArch::RISCV64, MemBytes.data(), MemBytes.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
    } else if (std::strcmp(ArchStr, "riscv32") == 0) {
      Ok = Wafex::MultiArch::CompileRiscVRegion(
        Wafex::MultiArch::GuestArch::RISCV32, MemBytes.data(), MemBytes.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
    } else if (std::strcmp(ArchStr, "arm32") == 0) {
      Ok = Wafex::MultiArch::CompileArm32Region(MemBytes.data(), MemBytes.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
    } else {
      Err = std::string("Unsupported arch: ") + ArchStr;
    }
    if (!Ok) {
      std::fprintf(stderr, "CompileRegion failed at 0x%llx: %s\n", static_cast<unsigned long long>(PC), Err.c_str());
      return 1;
    }
    if (!WriteFileBytes(OutWasmPath, Program.WasmModuleBytes)) {
      std::fprintf(stderr, "Failed to write region wasm: %s\n", OutWasmPath);
      return 1;
    }
    return 0;
  }

  if (argc >= 2 && std::strcmp(argv[1], "--server") == 0) {
    struct CachedImage {
      Wafex::MultiArch::GuestArch Arch {Wafex::MultiArch::GuestArch::Unknown};
      uint64_t BaseVAddr {0};
      std::vector<uint8_t> Memory;
      std::vector<Wafex::MultiArch::ExecRange> ExecRanges;
    };
    std::unordered_map<std::string, CachedImage> Cache;
    char LineBuf[4096];
    while (std::fgets(LineBuf, sizeof(LineBuf), stdin) != nullptr) {
      std::istringstream Iss(LineBuf);
      std::string Cmd;
      if (!(Iss >> Cmd)) continue;
      if (Cmd == "QUIT") break;
      if (Cmd == "ELF" || Cmd == "ELF_SPARSE") {
        const bool Sparse = (Cmd == "ELF_SPARSE");
        std::string InElf, OutWasm, OutMem, OutMeta;
        if (!(Iss >> InElf >> OutWasm >> OutMem >> OutMeta)) {
          std::printf("ERR bad_args\n");
          std::fflush(stdout);
          continue;
        }
        const auto ElfBytes = ReadFileBytes(InElf.c_str());
        if (ElfBytes.empty()) {
          std::printf("ERR read_elf\n");
          std::fflush(stdout);
          continue;
        }
        Wafex::MultiArch::LoadedELFImage Image;
        std::string Err;
        if (!Wafex::MultiArch::LoadStaticELF(ElfBytes.data(), ElfBytes.size(), Image, {InElf}, {}, 32ULL * 1024ULL * 1024ULL, &Err)) {
          std::printf("ERR %s\n", Err.c_str());
          std::fflush(stdout);
          continue;
        }
        Wafex::MultiArch::CompiledWasmProgram Program;
        Wafex::MultiArch::WasmJitOptions Opts;
        for (const auto& Seg : Image.Segments) {
          if ((Seg.Flags & 1U) != 0 && Seg.MemSize > 0) {
            Opts.ExecRanges.push_back({Seg.GuestVAddr, Seg.GuestVAddr + Seg.MemSize});
          }
        }
        bool Compiled = false;
        switch (Image.Arch) {
          case Wafex::MultiArch::GuestArch::ARM64:
            Compiled = Wafex::MultiArch::CompileAArch64Region(
              Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
            break;
          case Wafex::MultiArch::GuestArch::RISCV64:
          case Wafex::MultiArch::GuestArch::RISCV32:
            Compiled = Wafex::MultiArch::CompileRiscVRegion(
              Image.Arch, Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
            break;
          case Wafex::MultiArch::GuestArch::ARM32:
            Compiled = Wafex::MultiArch::CompileArm32Region(
              Image.Memory.data(), Image.Memory.size(), Image.GuestMemBaseVAddr, Image.EntryPC, {}, Program, Opts, &Err);
            break;
          default:
            Err = "Unsupported arch";
            break;
        }
        bool MemOk = false;
        if (Compiled) {
          if (!Sparse) {
            MemOk = WriteFileBytes(OutMem.c_str(), Image.Memory);
          } else {
            // Write sparse segments: [u32 count] + count * ([u64 off, u32 len, u8[len]])
            std::vector<std::pair<uint64_t, uint32_t>> Chunks;
            for (const auto& Seg : Image.Segments) {
              if (Seg.FileSize > 0 && Seg.MemoryOffset < Image.Memory.size()) {
                const uint64_t Avail = Image.Memory.size() - Seg.MemoryOffset;
                const uint32_t Len = static_cast<uint32_t>(std::min<uint64_t>(Seg.FileSize, Avail));
                if (Len > 0) Chunks.emplace_back(Seg.MemoryOffset, Len);
              }
            }
            const uint64_t StackOff = Image.StackPointer - Image.GuestMemBaseVAddr;
            if (StackOff < Image.Memory.size()) {
              Chunks.emplace_back(StackOff, static_cast<uint32_t>(Image.Memory.size() - StackOff));
            }
            std::FILE* MF = std::fopen(OutMem.c_str(), "wb");
            if (MF) {
              const uint32_t Cnt = static_cast<uint32_t>(Chunks.size());
              std::fwrite(&Cnt, sizeof(Cnt), 1, MF);
              for (const auto& [Off, Len] : Chunks) {
                std::fwrite(&Off, sizeof(Off), 1, MF);
                std::fwrite(&Len, sizeof(Len), 1, MF);
                std::fwrite(Image.Memory.data() + Off, 1, Len, MF);
              }
              std::fclose(MF);
              MemOk = true;
            }
          }
        }
        if (!Compiled || !WriteFileBytes(OutWasm.c_str(), Program.WasmModuleBytes) || !MemOk) {
          std::printf("ERR %s\n", Err.empty() ? "write_failed" : Err.c_str());
          std::fflush(stdout);
          continue;
        }
        std::FILE* F = std::fopen(OutMeta.c_str(), "wb");
        if (F) {
          std::fprintf(F,
                       "{\"arch\":\"%s\",\"entryPC\":\"%llu\",\"stackPointer\":\"%llu\",\"brkBase\":\"%llu\",\"guestMemBaseVAddr\":\"%llu\",\"guestMemSize\":%zu,\"blockCount\":%zu,\"totalInsns\":%llu}\n",
                       Wafex::MultiArch::GuestArchName(Image.Arch),
                       static_cast<unsigned long long>(Image.EntryPC),
                       static_cast<unsigned long long>(Image.StackPointer),
                       static_cast<unsigned long long>(Image.BrkBase),
                       static_cast<unsigned long long>(Image.GuestMemBaseVAddr),
                       Image.Memory.size(),
                       Program.BlockPCs.size(),
                       static_cast<unsigned long long>(Program.TotalInsns));
          std::fclose(F);
        }
        CachedImage Entry;
        Entry.Arch = Image.Arch;
        Entry.BaseVAddr = Image.GuestMemBaseVAddr;
        Entry.Memory = std::move(Image.Memory);
        Entry.ExecRanges = std::move(Opts.ExecRanges);
        Cache[OutMem] = std::move(Entry);
        std::printf("OK\n");
        std::fflush(stdout);
        continue;
      }
      if (Cmd == "REGION") {
        std::string ArchStr, MemPath, BaseStr, PCStr, OutWasm;
        if (!(Iss >> ArchStr >> MemPath >> BaseStr >> PCStr >> OutWasm)) {
          std::printf("ERR bad_args\n");
          std::fflush(stdout);
          continue;
        }
        const uint64_t BaseVAddr = std::strtoull(BaseStr.c_str(), nullptr, 0);
        const uint64_t PC = std::strtoull(PCStr.c_str(), nullptr, 0);
        auto It = Cache.find(MemPath);
        if (It == Cache.end()) {
          CachedImage Entry;
          Entry.BaseVAddr = BaseVAddr;
          Entry.Memory = ReadFileBytes(MemPath.c_str());
          It = Cache.emplace(MemPath, std::move(Entry)).first;
        }
        const auto& Cached = It->second;
        Wafex::MultiArch::CompiledWasmProgram Program;
        Wafex::MultiArch::WasmJitOptions Opts;
        Opts.MaxRegionBlocks = 256;
        Opts.ExecRanges = Cached.ExecRanges;
        std::string Err;
        bool Ok = false;
        if (ArchStr == "arm64") {
          Ok = Wafex::MultiArch::CompileAArch64Region(Cached.Memory.data(), Cached.Memory.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
        } else if (ArchStr == "riscv64") {
          Ok = Wafex::MultiArch::CompileRiscVRegion(Wafex::MultiArch::GuestArch::RISCV64, Cached.Memory.data(), Cached.Memory.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
        } else if (ArchStr == "riscv32") {
          Ok = Wafex::MultiArch::CompileRiscVRegion(Wafex::MultiArch::GuestArch::RISCV32, Cached.Memory.data(), Cached.Memory.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
        } else if (ArchStr == "arm32") {
          Ok = Wafex::MultiArch::CompileArm32Region(Cached.Memory.data(), Cached.Memory.size(), BaseVAddr, PC, {}, Program, Opts, &Err);
        }
        if (!Ok || !WriteFileBytes(OutWasm.c_str(), Program.WasmModuleBytes)) {
          std::printf("ERR %s\n", Err.empty() ? "compile_region_failed" : Err.c_str());
          std::fflush(stdout);
          continue;
        }
        std::printf("OK\n");
        std::fflush(stdout);
        continue;
      }
      std::printf("ERR unknown_cmd\n");
      std::fflush(stdout);
    }
    return 0;
  }

  std::fprintf(stderr,
               "Usage:\n"
               "  wafex-multiarch --compile-elf <in.elf> <out.wasm> <out.mem> [out.meta.json]\n"
               "  wafex-multiarch --compile-block <arch> <mem.bin> <baseVaddr> <pc> <out.wasm>\n"
               "  wafex-multiarch --compile-region <arch> <mem.bin> <baseVaddr> <pc> <out.wasm>\n"
               "  wafex-multiarch --server\n");
  return 2;
}
