// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void (*volatile call_sincos)(double, double*, double*) = sincos;
static void (*volatile call_sincosf)(float, float*, float*) = sincosf;
static sigjmp_buf fault_resume;
static volatile sig_atomic_t saw_expected_fault;
static volatile uintptr_t expected_fault_address;

static uint64_t bits64(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static uint32_t bits32(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static double from_bits64(uint64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static float from_bits32(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

static uint64_t ordered64(uint64_t bits) {
  return bits >> 63 ? ~bits : bits | (UINT64_C(1) << 63);
}

static uint32_t ordered32(uint32_t bits) {
  return bits >> 31 ? ~bits : bits | (UINT32_C(1) << 31);
}

static int close64(double actual, double expected, uint64_t max_ulp) {
  const uint64_t left = ordered64(bits64(actual));
  const uint64_t right = ordered64(bits64(expected));
  return left > right ? left - right <= max_ulp : right - left <= max_ulp;
}

static int close32(float actual, float expected, uint32_t max_ulp) {
  const uint32_t left = ordered32(bits32(actual));
  const uint32_t right = ordered32(bits32(expected));
  return left > right ? left - right <= max_ulp : right - left <= max_ulp;
}

static void fail(void) {
  static const char message[] = "libm sincos thunk output or errno semantics failed\n";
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

static void check_values_and_aliases(void) {
  const double qnan64 = from_bits64(UINT64_C(0x7ff8123456789abc));
  const float qnan32 = from_bits32(UINT32_C(0x7fc12345));
  const double infinity64 = from_bits64(UINT64_C(0x7ff0000000000000));
  const float infinity32 = from_bits32(UINT32_C(0x7f800000));
  double sine64 = 0.0;
  double cosine64 = 0.0;
  float sine32 = 0.0f;
  float cosine32 = 0.0f;

  errno = E2BIG;
  call_sincos(0.5, &sine64, &cosine64);
  if (!close64(sine64, 0x1.eaee8744b05fp-2, 4) || !close64(cosine64, 0x1.c1528065b7d5p-1, 4) ||
      errno != E2BIG) {
    fail();
  }
  double alias64 = 0.0;
  call_sincos(0.5, &alias64, &alias64);
  if (bits64(alias64) != bits64(cosine64)) {
    fail();
  }

  errno = E2BIG;
  call_sincosf(0.5f, &sine32, &cosine32);
  if (!close32(sine32, 0x1.eaee88p-2f, 4) || !close32(cosine32, 0x1.c1528p-1f, 4) || errno != E2BIG) {
    fail();
  }
  float alias32 = 0.0f;
  call_sincosf(0.5f, &alias32, &alias32);
  if (bits32(alias32) != bits32(cosine32)) {
    fail();
  }

  errno = E2BIG;
  call_sincos(qnan64, &sine64, &cosine64);
  if (!isnan(sine64) || !isnan(cosine64) || errno != E2BIG) {
    fail();
  }
  errno = E2BIG;
  call_sincosf(qnan32, &sine32, &cosine32);
  if (!isnan(sine32) || !isnan(cosine32) || errno != E2BIG) {
    fail();
  }

  errno = 0;
  call_sincos(infinity64, &sine64, &cosine64);
  if (!isnan(sine64) || !isnan(cosine64) || errno != EDOM) {
    fail();
  }
  errno = 0;
  call_sincosf(-infinity32, &sine32, &cosine32);
  if (!isnan(sine32) || !isnan(cosine32) || errno != EDOM) {
    fail();
  }
}

static void check_output_fault_order(void) {
  struct sigaction action = {};
  action.sa_sigaction = handle_segv;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGSEGV, &action, NULL) != 0) {
    fail();
  }

  double* valid = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* inaccessible = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (valid == MAP_FAILED || inaccessible == MAP_FAILED) {
    fail();
  }
  expected_fault_address = (uintptr_t)inaccessible;

  valid[0] = 123.0;
  saw_expected_fault = 0;
  if (sigsetjmp(fault_resume, 1) == 0) {
    call_sincos(0.5, (double*)inaccessible, &valid[0]);
    fail();
  }
  if (!saw_expected_fault || valid[0] != 123.0) {
    fail();
  }

  valid[0] = 123.0;
  saw_expected_fault = 0;
  if (sigsetjmp(fault_resume, 1) == 0) {
    call_sincos(0.5, &valid[0], (double*)inaccessible);
    fail();
  }
  if (!saw_expected_fault || !close64(valid[0], 0x1.eaee8744b05fp-2, 4)) {
    fail();
  }

  if (munmap(inaccessible, 4096) != 0 || munmap(valid, 4096) != 0) {
    fail();
  }
}

int main(void) {
  check_values_and_aliases();
  check_output_fault_order();

  static const char message[] = "LIBM_SINCOS_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
