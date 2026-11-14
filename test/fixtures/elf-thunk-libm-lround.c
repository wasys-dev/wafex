// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>

_Static_assert(sizeof(long) == 8, "fixture requires the x86-64 guest long ABI");
_Static_assert(sizeof(long long) == 8, "fixture requires 64-bit long long");

static long (*volatile call_lround)(double) = lround;
static long (*volatile call_lroundf)(float) = lroundf;
static long long (*volatile call_llround)(double) = llround;
static long long (*volatile call_llroundf)(float) = llroundf;
static int (*volatile call_fesetround)(int) = fesetround;

static void fail(void) {
  static const char message[] = "libm lround thunk check failed\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) {
    _exit(2);
  }
  _exit(1);
}

static void check_lround_values(void) {
  errno = E2BIG;
  if (call_lround(2.5) != 3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_lround(-2.5) != -3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_lround(4294967296.5) != 4294967297L || errno != E2BIG) fail();

  errno = E2BIG;
  if (call_lroundf(2.5f) != 3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_lroundf(-2.5f) != -3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_lroundf(4294967296.0f) != 4294967296L || errno != E2BIG) fail();

  errno = E2BIG;
  if (call_llround(2.5) != 3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_llround(-2.5) != -3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_llround(4294967296.5) != 4294967297LL || errno != E2BIG) fail();

  errno = E2BIG;
  if (call_llroundf(2.5f) != 3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_llroundf(-2.5f) != -3 || errno != E2BIG) fail();
  errno = E2BIG;
  if (call_llroundf(4294967296.0f) != 4294967296LL || errno != E2BIG) fail();
}

static void check_rounding_mode_independence(void) {
  if (call_fesetround(FE_DOWNWARD) != 0) fail();
  if (call_lround(2.5) != 3 || call_lround(-2.5) != -3 ||
      call_llround(2.5) != 3 || call_llround(-2.5) != -3) fail();
  if (call_fesetround(FE_UPWARD) != 0) fail();
  if (call_lroundf(2.5f) != 3 || call_lroundf(-2.5f) != -3 ||
      call_llroundf(2.5f) != 3 || call_llroundf(-2.5f) != -3) fail();
  if (call_fesetround(FE_TONEAREST) != 0) fail();
}

int main(void) {
  check_lround_values();
  check_rounding_mode_independence();

  static const char message[] = "LIBM_LROUND_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
