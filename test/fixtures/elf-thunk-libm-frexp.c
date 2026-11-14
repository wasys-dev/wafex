// SPDX-License-Identifier: MIT
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

struct guarded_double_exponent {
  uint64_t before;
  int exponent;
  uint32_t after;
};

struct guarded_float_exponent {
  uint32_t before;
  int exponent;
  uint32_t after;
};

static double (*volatile call_frexp)(double, int*) = frexp;
static float (*volatile call_frexpf)(float, int*) = frexpf;
static sigjmp_buf fault_resume;
static volatile sig_atomic_t saw_expected_fault;
static volatile uintptr_t expected_fault_address;

static uint64_t as_u64(double value) {
  union {
    double f;
    uint64_t u;
  } bits = {.f = value};
  return bits.u;
}

static uint32_t as_u32(float value) {
  union {
    float f;
    uint32_t u;
  } bits = {.f = value};
  return bits.u;
}

static void fail(void) {
  static const char message[] = "libm frexp thunk pointer semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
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

static void check_double(struct guarded_double_exponent* output, double value, uint64_t expected_fraction,
                         int expected_exponent) {
  output->exponent = INT32_MIN;
  const double fraction = call_frexp(value, &output->exponent);
  if (as_u64(fraction) != expected_fraction || output->exponent != expected_exponent ||
      output->before != UINT64_C(0x13579bdf2468ace0) || output->after != UINT32_C(0xfedcba98)) {
    fail();
  }
}

static void check_float(struct guarded_float_exponent* output, float value, uint32_t expected_fraction,
                        int expected_exponent) {
  output->exponent = INT32_MIN;
  const float fraction = call_frexpf(value, &output->exponent);
  if (as_u32(fraction) != expected_fraction || output->exponent != expected_exponent ||
      output->before != UINT32_C(0x2468ace0) || output->after != UINT32_C(0x13579bdf)) {
    fail();
  }
}

int main(void) {
  unsigned char* output_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (output_page == MAP_FAILED) {
    fail();
  }
  struct guarded_double_exponent* double_output = (struct guarded_double_exponent*)output_page;
  struct guarded_float_exponent* float_output = (struct guarded_float_exponent*)(output_page + 64);
  *double_output = (struct guarded_double_exponent){
    .before = UINT64_C(0x13579bdf2468ace0),
    .exponent = INT32_MIN,
    .after = UINT32_C(0xfedcba98),
  };
  *float_output = (struct guarded_float_exponent){
    .before = UINT32_C(0x2468ace0),
    .exponent = INT32_MIN,
    .after = UINT32_C(0x13579bdf),
  };

  check_double(double_output, 12.0, UINT64_C(0x3fe8000000000000), 4);
  check_double(double_output, -9.5, UINT64_C(0xbfe3000000000000), 4);

  union {
    uint64_t u;
    double f;
  } double_subnormal = {.u = UINT64_C(1)};
  check_double(double_output, double_subnormal.f, UINT64_C(0x3fe0000000000000), -1073);

  union {
    uint64_t u;
    double f;
  } double_negative_zero = {.u = UINT64_C(0x8000000000000000)};
  check_double(double_output, double_negative_zero.f, UINT64_C(0x8000000000000000), 0);
  union {
    uint64_t u;
    double f;
  } double_positive_zero = {.u = UINT64_C(0x0000000000000000)};
  check_double(double_output, double_positive_zero.f, UINT64_C(0x0000000000000000), 0);

  check_float(float_output, 5.0f, UINT32_C(0x3f200000), 3);
  check_float(float_output, -10.0f, UINT32_C(0xbf200000), 4);

  union {
    uint32_t u;
    float f;
  } float_subnormal = {.u = UINT32_C(1)};
  check_float(float_output, float_subnormal.f, UINT32_C(0x3f000000), -148);

  union {
    uint32_t u;
    float f;
  } float_negative_zero = {.u = UINT32_C(0x80000000)};
  check_float(float_output, float_negative_zero.f, UINT32_C(0x80000000), 0);
  union {
    uint32_t u;
    float f;
  } float_positive_zero = {.u = UINT32_C(0x00000000)};
  check_float(float_output, float_positive_zero.f, UINT32_C(0x00000000), 0);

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
    (void)call_frexp(1.25, (int*)bad_page);
    fail();
  }
  if (!saw_expected_fault || munmap(bad_page, 4096) != 0 || munmap(output_page, 4096) != 0) {
    fail();
  }

  static const char message[] = "LIBM_FREXP_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
