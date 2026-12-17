// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/UserPoll.h"

#if !defined(__wasm__) || __SIZEOF_POINTER__ != 8
#error "UserPoll.cpp is only for the wasm64 execution runtime"
#endif

extern "C" int32_t WafexUserPollCheckpoint()
  __attribute__((import_module("linux_user_poll"), import_name("checkpoint")));
extern "C" int32_t WafexUserPollNeeded()
  __attribute__((import_module("linux_user_poll"), import_name("poll_needed")));

extern "C" __attribute__((export_name("__wasm_user_poll_abi"))) int32_t __wasm_user_poll_abi() {
  return 2;
}

namespace FEXCore::CPU {
int32_t WafexUserPoll() {
  if (__builtin_expect(::WafexUserPollNeeded() == 0, 1)) {
    return 0;
  }
  return ::WafexUserPollCheckpoint();
}
} // namespace FEXCore::CPU
