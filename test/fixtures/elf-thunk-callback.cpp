// SPDX-License-Identifier: MIT
#include "thunk-callback-library/api.h"

#include <cstdint>
#include <unistd.h>

#if !defined(GUEST_THUNK_LIBRARY)
#error "This fixture must use the guest thunk ABI declarations"
#endif

namespace {
volatile std::uint32_t CallbackCalls;

int GuestCallbackFn(int Left, int Right) {
  CallbackCalls = CallbackCalls + 1;
  // Keep the guest callback nontrivial and verify the result returns through
  // CallbackReturn to the interrupted x86 call site.
  const std::uint32_t Mixed = (static_cast<std::uint32_t>(Left) * 17U) ^
    (static_cast<std::uint32_t>(Right) * 29U);
  return static_cast<int>(Mixed) - Left * 3 + Right * 5;
}

[[noreturn]] void Fail(unsigned int Stage) {
  char Message[] = "THUNK_CALLBACK_FAIL_00\n";
  Message[20] = static_cast<char>('0' + (Stage / 10) % 10);
  Message[21] = static_cast<char>('0' + Stage % 10);
  if (write(STDERR_FILENO, Message, sizeof(Message) - 1) != static_cast<ssize_t>(sizeof(Message) - 1)) {
    _exit(2);
  }
  _exit(1);
}
} // namespace

int main() {
  constexpr int Left = 11;
  constexpr int Right = 7;
  const std::uint32_t Mixed = (static_cast<std::uint32_t>(Left) * 17U) ^
    (static_cast<std::uint32_t>(Right) * 29U);
  const int CallbackResult = static_cast<int>(Mixed) - Left * 3 + Right * 5;
  const int Expected = CallbackResult * 3 + Left - (Right * 2);

  static constexpr char Start[] = "THUNK_CALLBACK_CALL\n";
  if (write(STDOUT_FILENO, Start, sizeof(Start) - 1) != static_cast<ssize_t>(sizeof(Start) - 1)) {
    _exit(2);
  }
  const int Result = ApplyCallback(&GuestCallbackFn, Left, Right);
  if (CallbackCalls != 1) {
    Fail(1);
  }
  if (Result != Expected) {
    Fail(2);
  }

  static constexpr char Success[] = "THUNK_CALLBACK_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != static_cast<ssize_t>(sizeof(Success) - 1)) {
    _exit(2);
  }
  return 0;
}
