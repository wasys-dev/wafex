// SPDX-License-Identifier: MIT
#include "api.h"

#include <cstdint>
#include <unistd.h>

#if !defined(GUEST_THUNK_LIBRARY)
#error "This fixture must use the guest thunk ABI declarations"
#endif

namespace {
[[noreturn]] void Fail(unsigned int Stage) {
  char Message[] = "THUNK_REPACK_FAIL_00\n";
  Message[18] = static_cast<char>('0' + (Stage / 10) % 10);
  Message[19] = static_cast<char>('0' + Stage % 10);
  if (write(STDERR_FILENO, Message, sizeof(Message) - 1) != static_cast<ssize_t>(sizeof(Message) - 1)) {
    _exit(2);
  }
  _exit(1);
}

void Require(bool Condition, unsigned int Stage) {
  if (!Condition) {
    Fail(Stage);
  }
}
} // namespace

int main() {
  constexpr std::uint32_t A = UINT32_C(0x11223344);
  constexpr std::uint32_t B = UINT32_C(0x55667788);
  ReorderingType Value = MakeReorderingType(A, B);

  // The guest declaration reverses the member order from the host library.
  Require(Value.a == A && Value.b == B, 1);
  Require(GetReorderingTypeMember(&Value, 0) == A, 2);
  Require(GetReorderingTypeMember(&Value, 1) == B, 3);

  ModifyReorderingTypeMembers(&Value);
  Require(Value.a == A + 1 && Value.b == B + 2, 4);
  Require(GetReorderingTypeMember(&Value, 0) == A + 1, 5);
  Require(GetReorderingTypeMember(&Value, 1) == B + 2, 6);

  CustomRepackedType Custom {};
  Require(RanCustomRepack(&Custom) == 1, 7);
  Require(Custom.custom_repack_invoked == 1, 8);

  const int Divergent = FunctionWithDivergentSignature(
    static_cast<DivType>(0x12), static_cast<DivType>(0x34),
    static_cast<DivType>(0x56), static_cast<DivType>(0x78));
  Require(Divergent == 0x12345678, 9);

  static constexpr char Success[] = "THUNK_REPACK_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != static_cast<ssize_t>(sizeof(Success) - 1)) {
    _exit(2);
  }
  return 0;
}
