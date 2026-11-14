// SPDX-License-Identifier: MIT
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

struct guarded_double {
  uint64_t before;
  double integral;
  uint64_t after;
};

struct guarded_float {
  uint32_t before;
  float integral;
  uint32_t after;
};

static double (*volatile call_modf)(double, double*) = modf;
static float (*volatile call_modff)(float, float*) = modff;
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
  static const char message[] = "libm modf thunk pointer semantics failed\n";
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

int main(void) {
  unsigned char* output_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (output_page == MAP_FAILED) {
    fail();
  }
  struct guarded_double* double_output = (struct guarded_double*)output_page;
  struct guarded_float* float_output = (struct guarded_float*)(output_page + 64);
  *double_output = (struct guarded_double){
    .before = UINT64_C(0x13579bdf2468ace0),
    .integral = 99.0,
    .after = UINT64_C(0xfedcba9876543210),
  };
  *float_output = (struct guarded_float){
    .before = UINT32_C(0x13579bdf),
    .integral = 99.0f,
    .after = UINT32_C(0xfedcba98),
  };

  double fraction = call_modf(-3.75, &double_output->integral);
  if (as_u64(fraction) != UINT64_C(0xbfe8000000000000) ||
      as_u64(double_output->integral) != UINT64_C(0xc008000000000000) ||
      double_output->before != UINT64_C(0x13579bdf2468ace0) ||
      double_output->after != UINT64_C(0xfedcba9876543210)) {
    fail();
  }

  union {
    uint64_t u;
    double f;
  } double_negative_zero = {.u = UINT64_C(0x8000000000000000)};
  fraction = call_modf(double_negative_zero.f, &double_output->integral);
  if (as_u64(fraction) != UINT64_C(0x8000000000000000) ||
      as_u64(double_output->integral) != UINT64_C(0x8000000000000000) ||
      double_output->before != UINT64_C(0x13579bdf2468ace0) ||
      double_output->after != UINT64_C(0xfedcba9876543210)) {
    fail();
  }

  union {
    uint64_t u;
    double f;
  } double_infinity = {.u = UINT64_C(0x7ff0000000000000)};
  fraction = call_modf(double_infinity.f, &double_output->integral);
  if (as_u64(fraction) != UINT64_C(0x0000000000000000) ||
      as_u64(double_output->integral) != UINT64_C(0x7ff0000000000000) ||
      double_output->before != UINT64_C(0x13579bdf2468ace0) ||
      double_output->after != UINT64_C(0xfedcba9876543210)) {
    fail();
  }

  union {
    uint64_t u;
    double f;
  } double_nan = {.u = UINT64_C(0xfff8123456789abc)};
  fraction = call_modf(double_nan.f, &double_output->integral);
  if (as_u64(fraction) != double_nan.u || as_u64(double_output->integral) != double_nan.u ||
      double_output->before != UINT64_C(0x13579bdf2468ace0) ||
      double_output->after != UINT64_C(0xfedcba9876543210)) {
    fail();
  }

  union {
    uint32_t u;
    float f;
  } float_negative_zero = {.u = UINT32_C(0x80000000)};
  float float_fraction = call_modff(-3.75f, &float_output->integral);
  if (as_u32(float_fraction) != UINT32_C(0xbf400000) ||
      as_u32(float_output->integral) != UINT32_C(0xc0400000) ||
      float_output->before != UINT32_C(0x13579bdf) || float_output->after != UINT32_C(0xfedcba98)) {
    fail();
  }

  float_fraction = call_modff(float_negative_zero.f, &float_output->integral);
  if (as_u32(float_fraction) != UINT32_C(0x80000000) ||
      as_u32(float_output->integral) != UINT32_C(0x80000000) ||
      float_output->before != UINT32_C(0x13579bdf) || float_output->after != UINT32_C(0xfedcba98)) {
    fail();
  }

  union {
    uint32_t u;
    float f;
  } float_infinity = {.u = UINT32_C(0x7f800000)};
  float_fraction = call_modff(float_infinity.f, &float_output->integral);
  if (as_u32(float_fraction) != UINT32_C(0x00000000) ||
      as_u32(float_output->integral) != UINT32_C(0x7f800000) ||
      float_output->before != UINT32_C(0x13579bdf) || float_output->after != UINT32_C(0xfedcba98)) {
    fail();
  }

  union {
    uint32_t u;
    float f;
  } float_nan = {.u = UINT32_C(0xffc12345)};
  float_fraction = call_modff(float_nan.f, &float_output->integral);
  if (as_u32(float_fraction) != float_nan.u || as_u32(float_output->integral) != float_nan.u ||
      float_output->before != UINT32_C(0x13579bdf) || float_output->after != UINT32_C(0xfedcba98)) {
    fail();
  }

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
    (void)call_modf(1.25, (double*)bad_page);
    fail();
  }
  if (!saw_expected_fault || munmap(bad_page, 4096) != 0 || munmap(output_page, 4096) != 0) {
    fail();
  }

  static const char message[] = "LIBM_MODF_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
