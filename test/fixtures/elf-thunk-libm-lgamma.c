// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_lgamma)(double) = lgamma;
static float (*volatile call_lgammaf)(float) = lgammaf;

static uint64_t as_u64(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static uint32_t as_u32(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static void fail(void) {
  static const char message[] = "libm lgamma signgam compatibility failed\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) {
    _exit(2);
  }
  _exit(1);
}

int main(void) {
  volatile int* const sign_slot = &signgam;
  *sign_slot = 37;
  errno = E2BIG;
  if (as_u64(call_lgamma(-0.5)) != UINT64_C(0x3ff43f89a3f0edd6) || *sign_slot != -1 || errno != E2BIG) {
    fail();
  }

  errno = E2BIG;
  if (as_u64(call_lgamma(-1.5)) != UINT64_C(0x3feb858151820f85) || *sign_slot != 1 || errno != E2BIG) {
    fail();
  }

  errno = E2BIG;
  if (as_u32(call_lgammaf(-0.5f)) != UINT32_C(0x3fa1fc4d) || *sign_slot != -1 || errno != E2BIG) {
    fail();
  }

  errno = E2BIG;
  if (as_u32(call_lgammaf(-1.5f)) != UINT32_C(0x3f5c2c0b) || *sign_slot != 1 || errno != E2BIG) {
    fail();
  }

  errno = E2BIG;
  if (as_u64(call_lgamma(-1.0)) != UINT64_C(0x7ff0000000000000) || *sign_slot != 1 || errno != ERANGE) {
    fail();
  }

  static const char message[] = "LIBM_LGAMMA_SIGNGAM_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
