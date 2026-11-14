// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct guarded_quotient {
  uint64_t before;
  int quotient;
  uint32_t after;
};

static double (*volatile call_remquo)(double, double, int*) = remquo;
static float (*volatile call_remquof)(float, float, int*) = remquof;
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
  static const char message[] = "libm remquo thunk pointer or result semantics failed\n";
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

static void check_double(struct guarded_quotient* output, double dividend, double divisor, uint64_t expected_result,
                         int expected_quotient, int expected_errno) {
  output->quotient = INT32_MIN;
  errno = E2BIG;
  const double result = call_remquo(dividend, divisor, &output->quotient);
  if (as_u64(result) != expected_result || output->quotient != expected_quotient || errno != expected_errno ||
      output->before != UINT64_C(0x13579bdf2468ace0) || output->after != UINT32_C(0xfedcba98)) {
    fail();
  }
}

static void check_float(struct guarded_quotient* output, float dividend, float divisor, uint32_t expected_result,
                        int expected_quotient, int expected_errno) {
  output->quotient = INT32_MIN;
  errno = E2BIG;
  const float result = call_remquof(dividend, divisor, &output->quotient);
  if (as_u32(result) != expected_result || output->quotient != expected_quotient || errno != expected_errno ||
      output->before != UINT64_C(0x2468ace013579bdf) || output->after != UINT32_C(0x89abcdef)) {
    fail();
  }
}

static void check_double_invalid(struct guarded_quotient* output, double dividend, double divisor) {
  const int original_quotient = INT32_C(0x12345678);
  output->quotient = original_quotient;
  errno = E2BIG;
  const double result = call_remquo(dividend, divisor, &output->quotient);
  if (!isnan(result) || output->quotient != original_quotient || errno != E2BIG ||
      output->before != UINT64_C(0x13579bdf2468ace0) || output->after != UINT32_C(0xfedcba98)) {
    fail();
  }
}

static void check_float_invalid(struct guarded_quotient* output, float dividend, float divisor) {
  const int original_quotient = INT32_C(0x12345678);
  output->quotient = original_quotient;
  errno = E2BIG;
  const float result = call_remquof(dividend, divisor, &output->quotient);
  if (!isnan(result) || output->quotient != original_quotient || errno != E2BIG ||
      output->before != UINT64_C(0x2468ace013579bdf) || output->after != UINT32_C(0x89abcdef)) {
    fail();
  }
}

int main(void) {
  unsigned char* output_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (output_page == MAP_FAILED) {
    fail();
  }
  struct guarded_quotient* double_output = (struct guarded_quotient*)output_page;
  struct guarded_quotient* float_output = (struct guarded_quotient*)(output_page + 64);
  *double_output = (struct guarded_quotient){
    .before = UINT64_C(0x13579bdf2468ace0), .quotient = INT32_MIN, .after = UINT32_C(0xfedcba98),
  };
  *float_output = (struct guarded_quotient){
    .before = UINT64_C(0x2468ace013579bdf), .quotient = INT32_MIN, .after = UINT32_C(0x89abcdef),
  };

  check_double(double_output, 7.0, 2.0, UINT64_C(0xbff0000000000000), 4, E2BIG);
  check_double(double_output, 5.0, 2.0, UINT64_C(0x3ff0000000000000), 2, E2BIG);
  check_double(double_output, -7.0, 2.0, UINT64_C(0x3ff0000000000000), -4, E2BIG);
  check_double(double_output, 7.0, -2.0, UINT64_C(0xbff0000000000000), -4, E2BIG);
  check_double(double_output, -3.25, INFINITY, UINT64_C(0xc00a000000000000), 0, E2BIG);
  check_double(double_output, from_u64(UINT64_C(0x8000000000000000)), 2.0,
               UINT64_C(0x8000000000000000), 0, E2BIG);

  const double qnan64 = from_u64(UINT64_C(0x7ff8000000000042));
  const double infinity64 = from_u64(UINT64_C(0x7ff0000000000000));
  check_double_invalid(double_output, 5.0, 0.0);
  check_double_invalid(double_output, infinity64, 2.0);
  check_double_invalid(double_output, qnan64, 2.0);
  check_double_invalid(double_output, 5.0, qnan64);
  check_double_invalid(double_output, infinity64, qnan64);

  check_float(float_output, 7.0f, 2.0f, UINT32_C(0xbf800000), 4, E2BIG);
  check_float(float_output, 5.0f, 2.0f, UINT32_C(0x3f800000), 2, E2BIG);
  check_float(float_output, -7.0f, 2.0f, UINT32_C(0x3f800000), -4, E2BIG);
  check_float(float_output, 7.0f, -2.0f, UINT32_C(0xbf800000), -4, E2BIG);
  check_float(float_output, -3.25f, INFINITY, UINT32_C(0xc0500000), 0, E2BIG);
  check_float(float_output, from_u32(UINT32_C(0x80000000)), 2.0f, UINT32_C(0x80000000), 0, E2BIG);

  const float qnan32 = from_u32(UINT32_C(0x7fc00042));
  const float infinity32 = from_u32(UINT32_C(0x7f800000));
  check_float_invalid(float_output, 5.0f, 0.0f);
  check_float_invalid(float_output, infinity32, 2.0f);
  check_float_invalid(float_output, qnan32, 2.0f);
  check_float_invalid(float_output, 5.0f, qnan32);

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

  // glibc leaves quo untouched on a domain error; an inaccessible quo must
  // therefore not fault for these inputs.
  saw_expected_fault = 0;
  if (sigsetjmp(fault_resume, 1) == 0) {
    errno = E2BIG;
    if (!isnan(call_remquo(1.0, 0.0, (int*)bad_page)) || errno != E2BIG) {
      fail();
    }
  } else {
    fail();
  }
  if (saw_expected_fault) {
    fail();
  }

  // A valid result writes the quotient and must report a guest write fault.
  saw_expected_fault = 0;
  if (sigsetjmp(fault_resume, 1) == 0) {
    (void)call_remquo(7.0, 2.0, (int*)bad_page);
    fail();
  }
  if (!saw_expected_fault || munmap(bad_page, 4096) != 0 || munmap(output_page, 4096) != 0) {
    fail();
  }

  static const char message[] = "LIBM_REMQUO_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
