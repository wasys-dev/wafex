// SPDX-License-Identifier: MIT
#include "api.h"

#include <cstdint>
#include <unistd.h>

namespace {
[[noreturn]] void Fail() {
  static constexpr char Message[] = "guest object thunk mismatch\n";
  if (write(STDERR_FILENO, Message, sizeof(Message) - 1) != static_cast<ssize_t>(sizeof(Message) - 1)) {
    _exit(2);
  }
  _exit(1);
}
} // namespace

int main() {
  if (GetDoubledValue(21) != 42) {
    Fail();
  }

  // OpaqueType is incomplete here. The value is only passed through the
  // generated thunks, never dereferenced or interpreted by guest code.
  OpaqueType* Opaque = MakeOpaqueType(0x1234);
  if (ReadOpaqueTypeData(Opaque) != 0x1234) {
    DestroyOpaqueType(Opaque);
    Fail();
  }
  DestroyOpaqueType(Opaque);

  // Use the union and accessor exactly as declared by the real GuestLibs API.
  UnionType Value = MakeUnionType(0x1, 0x2, 0x3, 0x4);
  if (GetUnionTypeA(&Value) != UINT32_C(0x04030201)) {
    Fail();
  }

  static constexpr char Success[] = "guest object thunks passed\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != static_cast<ssize_t>(sizeof(Success) - 1)) {
    _exit(2);
  }
  return 0;
}
