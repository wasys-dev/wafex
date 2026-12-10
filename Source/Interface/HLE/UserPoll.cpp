// SPDX-License-Identifier: MIT
#include "FEXWasm/UserPoll.h"

#if !defined(__wasm__) || __SIZEOF_POINTER__ != 8
#error "UserPoll.cpp is only for the wasm64 execution runtime"
#endif

extern "C" int32_t FEXWasmUserPollCheckpoint()
  __attribute__((import_module("linux_user_poll_v1"), import_name("checkpoint")));
extern "C" int32_t FEXWasmUserPollNeeded()
  __attribute__((import_module("linux_user_poll_v1"), import_name("poll_needed")));

extern "C" __attribute__((export_name("__wasm_user_poll_abi"))) int32_t __wasm_user_poll_abi() {
  return 1;
}

namespace FEXCore::CPU {
int32_t FEXWasmUserPoll() {
  if (__builtin_expect(::FEXWasmUserPollNeeded() == 0, 1)) {
    return 0;
  }
  return ::FEXWasmUserPollCheckpoint();
}
} // namespace FEXCore::CPU
