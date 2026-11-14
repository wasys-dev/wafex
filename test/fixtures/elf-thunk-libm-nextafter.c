// SPDX-License-Identifier: MIT
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static double (*volatile call_nextafter)(double, double) = nextafter;
static float (*volatile call_nextafterf)(float, float) = nextafterf;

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

static int check_double(void) {
  union {
    uint64_t bits;
    double value;
  } qnan = {.bits = UINT64_C(0x7ff8123456789abc)},
    snan = {.bits = UINT64_C(0x7ff0123456789abc)},
    qnan_toward = {.bits = UINT64_C(0xfff8abcdef012345)},
    negative_zero = {.bits = UINT64_C(0x8000000000000000)},
    max_finite = {.bits = UINT64_C(0x7fefffffffffffff)},
    min_normal = {.bits = UINT64_C(0x0010000000000000)},
    min_subnormal = {.bits = UINT64_C(0x0000000000000001)};

  errno = E2BIG;
  if (bits64(call_nextafter(0.0, negative_zero.value)) != negative_zero.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(negative_zero.value, 0.0)) != 0 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(qnan.value, 1.0)) != qnan.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(snan.value, 1.0)) != UINT64_C(0x7ff8123456789abc) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(1.0, qnan_toward.value)) != qnan_toward.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(qnan.value, qnan_toward.value)) != qnan_toward.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(1.0, 2.0)) != UINT64_C(0x3ff0000000000001) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(max_finite.value, INFINITY)) != UINT64_C(0x7ff0000000000000) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(0.0, 1.0)) != min_subnormal.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(min_normal.value, 0.0)) != UINT64_C(0x000fffffffffffff) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits64(call_nextafter(min_subnormal.value, 0.0)) != 0 || errno != ERANGE) {
    return 0;
  }
  return 1;
}

static int check_float(void) {
  union {
    uint32_t bits;
    float value;
  } qnan = {.bits = UINT32_C(0x7fc12345)},
    snan = {.bits = UINT32_C(0x7f812345)},
    qnan_toward = {.bits = UINT32_C(0xffc54321)},
    negative_zero = {.bits = UINT32_C(0x80000000)},
    max_finite = {.bits = UINT32_C(0x7f7fffff)},
    min_normal = {.bits = UINT32_C(0x00800000)},
    min_subnormal = {.bits = UINT32_C(0x00000001)};

  errno = E2BIG;
  if (bits32(call_nextafterf(0.0f, negative_zero.value)) != negative_zero.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(negative_zero.value, 0.0f)) != 0 || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(qnan.value, 1.0f)) != qnan.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(snan.value, 1.0f)) != UINT32_C(0x7fc12345) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(1.0f, qnan_toward.value)) != qnan_toward.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(qnan.value, qnan_toward.value)) != qnan_toward.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(1.0f, 2.0f)) != UINT32_C(0x3f800001) || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(max_finite.value, INFINITY)) != UINT32_C(0x7f800000) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(0.0f, 1.0f)) != min_subnormal.bits || errno != E2BIG) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(min_normal.value, 0.0f)) != UINT32_C(0x007fffff) || errno != ERANGE) {
    return 0;
  }
  errno = E2BIG;
  if (bits32(call_nextafterf(min_subnormal.value, 0.0f)) != 0 || errno != ERANGE) {
    return 0;
  }
  return 1;
}

static void fail(void) {
  static const char message[] = "libm nextafter thunk semantics failed\n";
  const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
  if (written < 0) {
    _exit(2);
  }
  _exit(1);
}

int main(void) {
  if (!check_double() || !check_float()) {
    fail();
  }

  static const char message[] = "LIBM_NEXTAFTER_THUNK_OK\n";
  if (write(STDOUT_FILENO, message, sizeof(message) - 1) != (ssize_t)(sizeof(message) - 1)) {
    _exit(2);
  }
  _exit(7);
}
