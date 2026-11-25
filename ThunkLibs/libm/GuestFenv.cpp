// SPDX-License-Identifier: MIT
/*
 * Guest x86-64 floating-point environment entry points.
 *
 * The accepted modes and x87/MXCSR update sequence follow the pinned musl
 * implementation at HighCWu/musl d485dfd92bc6c6f94b7d1a8a10103f67e25209e8:
 * src/fenv/fesetround.c and src/fenv/x86_64/fenv.s. These instructions must
 * execute in the guest CPU state; they must not use the Wasm host fenv.
 */

#include <fenv.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace {
// The glibc x86-64 ABI omits the architecture's denormal-operand flag.
constexpr uint32_t PublicExceptions = FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW | FE_UNDERFLOW | FE_INEXACT;
static_assert(PublicExceptions == 0x3d);

uint16_t ReadX87ExceptionControl() noexcept {
  uint16_t Control;
  __asm__ volatile("fstcw %0" : "=m"(Control));
  return Control;
}

int UpdateExceptionMasks(int Excepts, bool Enable) noexcept {
  const uint32_t Mask = static_cast<uint32_t>(Excepts) & PublicExceptions;
  const uint16_t Previous = ReadX87ExceptionControl();
  const auto Control = static_cast<uint16_t>(Enable ? Previous & ~Mask : Previous | Mask);
  __asm__ volatile("fldcw %0" : : "m"(Control) : "memory");

  uint32_t MXCSR;
  __asm__ volatile("stmxcsr %0" : "=m"(MXCSR));
  const uint32_t SSEMask = Mask << 7;
  MXCSR = Enable ? MXCSR & ~SSEMask : MXCSR | SSEMask;
  __asm__ volatile("ldmxcsr %0" : : "m"(MXCSR) : "memory");

  // glibc reports the previous x87 trap mask even if MXCSR differed.
  return static_cast<int>(~static_cast<uint32_t>(Previous) & PublicExceptions);
}

// FNSTENV/FLDENV use the 28-byte environment in x86-64 mode. The low
// 16 bits at byte offset 4 are FSW; restore all other words unchanged.
struct X87Environment {
  uint32_t Control;
  uint16_t Status;
  uint16_t Reserved;
  uint32_t Remaining[5];
};
static_assert(sizeof(X87Environment) == 28 && offsetof(X87Environment, Status) == 4);

// x86-64 glibc uses the same signed 64-bit conversion for long and long long.
static_assert(sizeof(long) == sizeof(int64_t) && sizeof(long long) == sizeof(int64_t));

int64_t RoundToInteger(double value) noexcept {
  int64_t result;
  __asm__ volatile("cvtsd2si %1, %0" : "=r"(result) : "x"(value));
  return result;
}

int64_t RoundToInteger(float value) noexcept {
  int64_t result;
  __asm__ volatile("cvtss2si %1, %0" : "=r"(result) : "x"(value));
  return result;
}
}

extern "C" {

__attribute__((visibility("default"))) int fegetround(void) noexcept {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return static_cast<int>((mxcsr >> 3) & 0x0c00);
}

__attribute__((visibility("default"))) int fesetround(int round) noexcept {
  if (round != FE_TONEAREST && round != FE_DOWNWARD && round != FE_UPWARD &&
      round != FE_TOWARDZERO) {
    return -1;
  }

  uint16_t x87_control;
  __asm__ volatile("fnstcw %0" : "=m"(x87_control));
  x87_control = static_cast<uint16_t>((x87_control & ~0x0c00u) | round);
  __asm__ volatile("fldcw %0" : : "m"(x87_control) : "memory");

  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  mxcsr = (mxcsr & ~0x6000u) | (static_cast<uint32_t>(round) << 3);
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  return 0;
}

__attribute__((visibility("default"))) int fetestexcept(int excepts) noexcept {
  uint16_t x87_status;
  uint32_t mxcsr;
  __asm__ volatile("fnstsw %0" : "=m"(x87_status));
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  return static_cast<int>((x87_status | mxcsr) & PublicExceptions & static_cast<uint32_t>(excepts));
}

__attribute__((visibility("default"))) int feclearexcept(int excepts) noexcept {
  const uint32_t mask = PublicExceptions & static_cast<uint32_t>(excepts);
  if (mask == 0) {
    return 0;
  }

  X87Environment environment;
  __asm__ volatile("fnstenv %0" : "=m"(environment) : : "memory");
  environment.Status = static_cast<uint16_t>(environment.Status & ~mask);
  __asm__ volatile("fldenv %0" : : "m"(environment) : "memory");

  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  mxcsr &= ~mask;
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  return 0;
}

__attribute__((visibility("default"))) int feenableexcept(int excepts) noexcept {
  return UpdateExceptionMasks(excepts, true);
}

__attribute__((visibility("default"))) int fedisableexcept(int excepts) noexcept {
  return UpdateExceptionMasks(excepts, false);
}

__attribute__((visibility("default"))) int fegetexcept(void) noexcept {
  return static_cast<int>(~static_cast<uint32_t>(ReadX87ExceptionControl()) & PublicExceptions);
}

// FEX exposes SSE4.1 to x86-64 programs. Immediate bits 2 and 3 select
// MXCSR.RC and suppress the precision exception, respectively.
__attribute__((visibility("default"))) double nearbyint(double value) noexcept {
  __asm__ volatile("roundsd $12, %0, %0" : "+x"(value));
  return value;
}

__attribute__((visibility("default"))) float nearbyintf(float value) noexcept {
  __asm__ volatile("roundss $12, %0, %0" : "+x"(value));
  return value;
}

// Only bit 2 is set for rint: use MXCSR.RC and report inexact rounding.
__attribute__((visibility("default"))) double rint(double value) noexcept {
  __asm__ volatile("roundsd $4, %0, %0" : "+x"(value));
  return value;
}

__attribute__((visibility("default"))) float rintf(float value) noexcept {
  __asm__ volatile("roundss $4, %0, %0" : "+x"(value));
  return value;
}

__attribute__((visibility("default"))) long lrint(double value) noexcept {
  return RoundToInteger(value);
}

__attribute__((visibility("default"))) long lrintf(float value) noexcept {
  return RoundToInteger(value);
}

__attribute__((visibility("default"))) long long llrint(double value) noexcept {
  return RoundToInteger(value);
}

__attribute__((visibility("default"))) long long llrintf(float value) noexcept {
  return RoundToInteger(value);
}

}
