// SPDX-License-Identifier: MIT
/*
$info$
tags: tool|wasm64
desc: HostApp -- host-native driver for the wasm64 prototype. Emits acceptance
case #1 (same-generation static return_call block chain) with the project's
own CodeEmitter and writes the module for the node harness to execute. This
proves the emitter output is engine-loadable end to end, independent of any
emscripten-style toolchain.
$end_info$
*/

#include <CodeEmitter/Emitter.h>

#include <FEXCore/fextl/vector.h>

#include <cstdio>
#include <cstring>

namespace {

/**
 * Case #1 module layout:
 *
 *   (type $block (func (param i64) (result i64)))          -- uniform ABI
 *   (func $block (type $block)                             -- chain node
 *     (if (i64.eqz (local.get 0))
 *       (then (return (i64.const 2))))                     -- exit_reason=2
 *     (return_call $block (i64.sub (local.get 0) (i64.const 1))))
 *   (func $run (export "run") (param $start i64) (result i64)
 *     (call $block (local.get $start)))
 *
 * run(N) tail-chains N frames and returns 2 -- the stack must stay flat.
 */
int EmitChainCase(char const* Path) {
  using namespace CodeEmitter;

  ModuleBuilder Builder;
  FunctionType const BlockABI = BlockABIType();
  uint32_t TypeIndex = Builder.GetOrAddType(BlockABI);

  uint32_t BlockFunc = Builder.AddFunction(TypeIndex);
  uint32_t RunFunc = Builder.AddFunction(TypeIndex);
  if (!Builder.ExportFunction(RunFunc, "run")) {
    fprintf(stderr, "cannot export run function\n");
    return 1;
  }

  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I64Eqz();
    FE.If();
    FE.I64Const(2);
    FE.Return();
    FE.End();
    FE.LocalGet(0);
    FE.I64Const(1);
    FE.I64Sub();
    FE.ReturnCall(BlockFunc);
    if (!Builder.SetCodeBody(BlockFunc, FE.Finish())) {
      fprintf(stderr, "cannot set block function body\n");
      return 1;
    }
  }
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.Call(BlockFunc);
    if (!Builder.SetCodeBody(RunFunc, FE.Finish())) {
      fprintf(stderr, "cannot set run function body\n");
      return 1;
    }
  }

  fextl::vector<uint8_t> Module = Builder.Finalize();
  if (Module.empty()) {
    fprintf(stderr, "module finalization failed\n");
    return 1;
  }
  FILE* File = fopen(Path, "wb");
  if (!File) {
    fprintf(stderr, "cannot open %s\n", Path);
    return 1;
  }
  const size_t Written = fwrite(Module.data(), 1, Module.size(), File);
  const int CloseStatus = fclose(File);
  if (Written != Module.size() || CloseStatus != 0) {
    fprintf(stderr, "failed writing %s\n", Path);
    return 1;
  }
  fprintf(stderr, "wrote %s (%zu bytes)\n", Path, Module.size());
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  char const* Path = argc > 1 ? argv[1] : "test_chain.wasm";
  return EmitChainCase(Path);
}
