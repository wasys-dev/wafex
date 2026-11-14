// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct guarded_sign {
  uint64_t before;
  int sign;
  uint32_t after;
};

static double (*volatile call_lgamma_r)(double, int*) = lgamma_r;
static float (*volatile call_lgammaf_r)(float, int*) = lgammaf_r;
static sigjmp_buf fault_resume;
static volatile sig_atomic_t saw_expected_fault;
static volatile uintptr_t expected_fault_address;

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

static double from_u64(uint64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static float from_u32(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static void fail(void) {
  static const char message[] = "libm lgamma_r thunk result or pointer semantics failed\n";
  if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0) {
    _exit(2);
  }
  _exit(1);
}

static void handle_segv(int signal_number, siginfo_t* info, void* context) {
  (void)context;
  if (signal_number != SIGSEGV || (uintptr_t)info->si_addr != expected_fault_address) {
    _exit(2);
  }
  saw_expected_fault = 1;
  siglongjmp(fault_resume, 1);
}

static void check_double(struct guarded_sign* output, double value, uint64_t expected_result, int expected_sign,
                         int expected_errno) {
  output->sign = INT32_MIN;
  errno = E2BIG;
  const double result = call_lgamma_r(value, &output->sign);
  if (as_u64(result) != expected_result || output->sign != expected_sign || errno != expected_errno ||
      output->before != UINT64_C(0x13579bdf2468ace0) || output->after != UINT32_C(0xfedcba98)) {
    fail();
  }
}

static void check_double_nan(struct guarded_sign* output, double value) {
  output->sign = INT32_MIN;
  errno = E2BIG;
  const double result = call_lgamma_r(value, &output->sign);
  if (!isnan(result) || output->sign != 1 || errno != E2BIG ||
      output->before != UINT64_C(0x13579bdf2468ace0) || output->after != UINT32_C(0xfedcba98)) {
    fail();
  }
}

static void check_float(struct guarded_sign* output, float value, uint32_t expected_result, int expected_sign,
                        int expected_errno) {
  output->sign = INT32_MIN;
  errno = E2BIG;
  const float result = call_lgammaf_r(value, &output->sign);
  if (as_u32(result) != expected_result || output->sign != expected_sign || errno != expected_errno ||
      output->before != UINT64_C(0x2468ace013579bdf) || output->after != UINT32_C(0x89abcdef)) {
    fail();
  }
}

static void check_float_nan(struct guarded_sign* output, float value) {
  output->sign = INT32_MIN;
  errno = E2BIG;
  const float result = call_lgammaf_r(value, &output->sign);
  if (!isnan(result) || output->sign != 1 || errno != E2BIG ||
      output->before != UINT64_C(0x2468ace013579bdf) || output->after != UINT32_C(0x89abcdef)) {
    fail();
  }
}

int main(void) {
  struct guarded_sign double_output = {
    .before = UINT64_C(0x13579bdf2468ace0), .sign = INT32_MIN, .after = UINT32_C(0xfedcba98),
  };
  struct guarded_sign float_output = {
    .before = UINT64_C(0x2468ace013579bdf), .sign = INT32_MIN, .after = UINT32_C(0x89abcdef),
  };

  check_double(&double_output, 0.5, UINT64_C(0x3fe250d048e7a1bd), 1, E2BIG);
  check_double(&double_output, 2.5, UINT64_C(0x3fd2383e809a67e8), 1, E2BIG);
  check_double(&double_output, -0.5, UINT64_C(0x3ff43f89a3f0edd6), -1, E2BIG);
  check_double(&double_output, -1.5, UINT64_C(0x3feb858151820f85), 1, E2BIG);
  check_double(&double_output, 0.0, UINT64_C(0x7ff0000000000000), 1, ERANGE);
  check_double(&double_output, -0.0, UINT64_C(0x7ff0000000000000), -1, ERANGE);
  check_double(&double_output, -1.0, UINT64_C(0x7ff0000000000000), 1, ERANGE);
  check_double(&double_output, -2.0, UINT64_C(0x7ff0000000000000), 1, ERANGE);
  check_double(&double_output, INFINITY, UINT64_C(0x7ff0000000000000), 1, E2BIG);
  check_double(&double_output, -INFINITY, UINT64_C(0x7ff0000000000000), 1, E2BIG);
  check_double_nan(&double_output, from_u64(UINT64_C(0x7ff8000000000042)));

  check_float(&float_output, 0.5f, UINT32_C(0x3f128682), 1, E2BIG);
  check_float(&float_output, 2.5f, UINT32_C(0x3e91c1f4), 1, E2BIG);
  check_float(&float_output, -0.5f, UINT32_C(0x3fa1fc4d), -1, E2BIG);
  check_float(&float_output, -1.5f, UINT32_C(0x3f5c2c0b), 1, E2BIG);
  check_float(&float_output, 0.0f, UINT32_C(0x7f800000), 1, ERANGE);
  check_float(&float_output, -0.0f, UINT32_C(0x7f800000), -1, ERANGE);
  check_float(&float_output, -1.0f, UINT32_C(0x7f800000), 1, ERANGE);
  check_float(&float_output, -2.0f, UINT32_C(0x7f800000), 1, ERANGE);
  check_float(&float_output, INFINITY, UINT32_C(0x7f800000), 1, E2BIG);
  check_float(&float_output, -INFINITY, UINT32_C(0x7f800000), 1, E2BIG);
  check_float_nan(&float_output, from_u32(UINT32_C(0x7fc00042)));

  struct sigaction action = {};
  action.sa_sigaction = handle_segv;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGSEGV, &action, NULL) != 0) {
    fail();
  }
  void* bad_page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (bad_page == MAP_FAILED) {
    fail();
  }
  expected_fault_address = (uintptr_t)bad_page;
  saw_expected_fault = 0;
  if (sigsetjmp(fault_resume, 1) == 0) {
    (void)call_lgamma_r(0.5, (int*)bad_page);
    fail();
  }
  if (!saw_expected_fault || munmap(bad_page, 4096) != 0) {
    fail();
  }

  static const char message[] = "LIBM_LGAMMA_R_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
