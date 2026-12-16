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
#include <string>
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

  std::fprintf(stderr,
               "Usage:\n"
               "  wafex-multiarch --compile-elf <in.elf> <out.wasm> <out.mem> [out.meta.json]\n"
               "  wafex-multiarch --compile-block <arch> <mem.bin> <baseVaddr> <pc> <out.wasm>\n");
  return 2;
}
