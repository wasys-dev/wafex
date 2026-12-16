// SPDX-License-Identifier: MIT
#define NAPI_VERSION 8
#include <node_api.h>

#include "AArch64Jit.h"
#include "Arm32Jit.h"
#include "GuestArch.h"
#include "GuestELF.h"
#include "RiscVJit.h"
#include "WasmJitCommon.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct CachedElfState {
  Wafex::MultiArch::GuestArch Arch {Wafex::MultiArch::GuestArch::Unknown};
  uint64_t BaseVAddr {0};
  std::vector<uint8_t> Memory;
  std::vector<Wafex::MultiArch::ExecRange> ExecRanges;
  std::unordered_set<uint64_t> CompiledPCs;
};

std::mutex g_Mutex;
uint32_t g_NextHandle = 1;
std::unordered_map<uint32_t, std::unique_ptr<CachedElfState>> g_Handles;

napi_value MakeUint8ArrayCopy(napi_env env, const uint8_t* data, size_t len) {
  void* dst = nullptr;
  napi_value ab = nullptr;
  napi_create_arraybuffer(env, len, &dst, &ab);
  if (len > 0 && dst != nullptr && data != nullptr) {
    std::memcpy(dst, data, len);
  }
  napi_value u8 = nullptr;
  napi_create_typedarray(env, napi_uint8_array, len, ab, 0, &u8);
  return u8;
}

void SetStringProp(napi_env env, napi_value obj, const char* key, const char* val) {
  napi_value v = nullptr;
  napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &v);
  napi_set_named_property(env, obj, key, v);
}

void SetU64StringProp(napi_env env, napi_value obj, const char* key, uint64_t val) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(val));
  SetStringProp(env, obj, key, buf);
}

void SetU64NumberProp(napi_env env, napi_value obj, const char* key, uint64_t val) {
  napi_value v = nullptr;
  napi_create_int64(env, static_cast<int64_t>(val), &v);
  napi_set_named_property(env, obj, key, v);
}

napi_value CompileElfNapi(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  if (argc < 1) {
    napi_throw_error(env, nullptr, "compileElf expects (elfBytes: Uint8Array)");
    return nullptr;
  }

  napi_typedarray_type taType;
  size_t len = 0;
  void* data = nullptr;
  napi_value ab = nullptr;
  size_t offset = 0;
  if (napi_get_typedarray_info(env, args[0], &taType, &len, &data, &ab, &offset) != napi_ok ||
      taType != napi_uint8_array) {
    napi_throw_type_error(env, nullptr, "Expected Uint8Array for elfBytes");
    return nullptr;
  }

  Wafex::MultiArch::LoadedELFImage Image;
  std::string Err;
  if (!Wafex::MultiArch::LoadStaticELF(
        static_cast<const uint8_t*>(data), len, Image, {"guest"}, {}, 32ULL * 1024ULL * 1024ULL, &Err)) {
    napi_throw_error(env, nullptr, Err.c_str());
    return nullptr;
  }

  Wafex::MultiArch::CompiledWasmProgram Program;
  Wafex::MultiArch::WasmJitOptions Opts;
  Opts.MaxRegionBlocks = 256;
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
      Err = "Unsupported guest arch";
      break;
  }
  if (!Compiled) {
    napi_throw_error(env, nullptr, Err.c_str());
    return nullptr;
  }

  // Build sparse segments array
  napi_value sparseArr = nullptr;
  napi_create_array(env, &sparseArr);
  uint32_t sparseIdx = 0;
  auto PushSeg = [&](uint64_t off, uint32_t segLen) {
    napi_value segObj = nullptr;
    napi_create_object(env, &segObj);
    SetU64NumberProp(env, segObj, "offset", off);
    napi_set_named_property(env, segObj, "bytes", MakeUint8ArrayCopy(env, Image.Memory.data() + off, segLen));
    napi_set_element(env, sparseArr, sparseIdx++, segObj);
  };
  for (const auto& Seg : Image.Segments) {
    if (Seg.FileSize > 0 && Seg.MemoryOffset < Image.Memory.size()) {
      const uint64_t Avail = Image.Memory.size() - Seg.MemoryOffset;
      const uint32_t SegLen = static_cast<uint32_t>(std::min<uint64_t>(Seg.FileSize, Avail));
      if (SegLen > 0) PushSeg(Seg.MemoryOffset, SegLen);
    }
  }
  const uint64_t StackOff = Image.StackPointer - Image.GuestMemBaseVAddr;
  if (StackOff < Image.Memory.size()) {
    PushSeg(StackOff, static_cast<uint32_t>(Image.Memory.size() - StackOff));
  }

  napi_value metaObj = nullptr;
  napi_create_object(env, &metaObj);
  SetStringProp(env, metaObj, "arch", Wafex::MultiArch::GuestArchName(Image.Arch));
  SetU64StringProp(env, metaObj, "entryPC", Image.EntryPC);
  SetU64StringProp(env, metaObj, "stackPointer", Image.StackPointer);
  SetU64StringProp(env, metaObj, "brkBase", Image.BrkBase);
  SetU64StringProp(env, metaObj, "guestMemBaseVAddr", Image.GuestMemBaseVAddr);
  SetU64NumberProp(env, metaObj, "guestMemSize", Image.Memory.size());
  SetU64NumberProp(env, metaObj, "blockCount", Program.BlockPCs.size());
  SetU64NumberProp(env, metaObj, "totalInsns", Program.TotalInsns);

  auto State = std::make_unique<CachedElfState>();
  State->Arch = Image.Arch;
  State->BaseVAddr = Image.GuestMemBaseVAddr;
  State->Memory = std::move(Image.Memory);
  State->ExecRanges = std::move(Opts.ExecRanges);
  State->CompiledPCs.insert(Program.BlockPCs.begin(), Program.BlockPCs.end());

  uint32_t handleId = 0;
  {
    std::lock_guard<std::mutex> Lock(g_Mutex);
    handleId = g_NextHandle++;
    g_Handles.emplace(handleId, std::move(State));
  }

  napi_value result = nullptr;
  napi_create_object(env, &result);
  napi_value handleVal = nullptr;
  napi_create_uint32(env, handleId, &handleVal);
  napi_set_named_property(env, result, "handleId", handleVal);
  napi_set_named_property(env, result, "meta", metaObj);
  napi_set_named_property(env, result, "wasmBytes",
                          MakeUint8ArrayCopy(env, Program.WasmModuleBytes.data(), Program.WasmModuleBytes.size()));
  napi_set_named_property(env, result, "sparseSegments", sparseArr);
  return result;
}

napi_value CompileRegionNapi(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value args[2];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  if (argc < 2) {
    napi_throw_error(env, nullptr, "compileRegion expects (handleId: number, pc: bigint)");
    return nullptr;
  }

  uint32_t handleId = 0;
  napi_get_value_uint32(env, args[0], &handleId);
  uint64_t pc = 0;
  bool lossless = false;
  if (napi_get_value_bigint_uint64(env, args[1], &pc, &lossless) != napi_ok) {
    napi_throw_type_error(env, nullptr, "Expected bigint for pc");
    return nullptr;
  }

  CachedElfState* State = nullptr;
  std::unordered_set<uint64_t> SkipSnapshot;
  {
    std::lock_guard<std::mutex> Lock(g_Mutex);
    auto It = g_Handles.find(handleId);
    if (It == g_Handles.end()) {
      napi_throw_error(env, nullptr, "Invalid MultiArch handleId");
      return nullptr;
    }
    State = It->second.get();
    SkipSnapshot = State->CompiledPCs;
  }

  Wafex::MultiArch::CompiledWasmProgram Program;
  Wafex::MultiArch::WasmJitOptions Opts;
  Opts.MaxRegionBlocks = 64;
  Opts.ExecRanges = State->ExecRanges;
  Opts.SkipPCs = &SkipSnapshot;
  std::string Err;
  bool Ok = false;
  switch (State->Arch) {
    case Wafex::MultiArch::GuestArch::ARM64:
      Ok = Wafex::MultiArch::CompileAArch64Region(
        State->Memory.data(), State->Memory.size(), State->BaseVAddr, pc, {}, Program, Opts, &Err);
      break;
    case Wafex::MultiArch::GuestArch::RISCV64:
    case Wafex::MultiArch::GuestArch::RISCV32:
      Ok = Wafex::MultiArch::CompileRiscVRegion(
        State->Arch, State->Memory.data(), State->Memory.size(), State->BaseVAddr, pc, {}, Program, Opts, &Err);
      break;
    case Wafex::MultiArch::GuestArch::ARM32:
      Ok = Wafex::MultiArch::CompileArm32Region(
        State->Memory.data(), State->Memory.size(), State->BaseVAddr, pc, {}, Program, Opts, &Err);
      break;
    default:
      Err = "Unsupported arch";
      break;
  }
  if (!Ok) {
    napi_throw_error(env, nullptr, Err.c_str());
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> Lock(g_Mutex);
    auto It = g_Handles.find(handleId);
    if (It != g_Handles.end()) {
      It->second->CompiledPCs.insert(Program.BlockPCs.begin(), Program.BlockPCs.end());
    }
  }
  return MakeUint8ArrayCopy(env, Program.WasmModuleBytes.data(), Program.WasmModuleBytes.size());
}

napi_value ReleaseHandleNapi(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
  if (argc >= 1) {
    uint32_t handleId = 0;
    napi_get_value_uint32(env, args[0], &handleId);
    std::lock_guard<std::mutex> Lock(g_Mutex);
    g_Handles.erase(handleId);
  }
  napi_value undef = nullptr;
  napi_get_undefined(env, &undef);
  return undef;
}

napi_value InitModule(napi_env env, napi_value exports) {
  napi_property_descriptor desc[] = {
    {"compileElf", nullptr, CompileElfNapi, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"compileRegion", nullptr, CompileRegionNapi, nullptr, nullptr, nullptr, napi_default, nullptr},
    {"releaseHandle", nullptr, ReleaseHandleNapi, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  napi_define_properties(env, exports, 3, desc);
  return exports;
}

} // namespace

NAPI_MODULE_INIT() {
  return InitModule(env, exports);
}
