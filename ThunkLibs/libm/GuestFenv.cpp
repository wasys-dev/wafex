// SPDX-License-Identifier: MIT
/*
 * Guest x86-64 floating-point environment entry points.
 *
 * The accepted modes and x87/MXCSR update sequence follow the pinned musl
 * implementation at wasys-dev/musl d485dfd92bc6c6f94b7d1a8a10103f67e25209e8:
 * src/fenv/fesetround.c and src/fenv/x86_64/fenv.s. These instructions must
 * execute in the guest CPU state; they must not use the Wasm host fenv.
 */

#ifndef __STDC_WANT_IEC_60559_BFP_EXT__
#define __STDC_WANT_IEC_60559_BFP_EXT__ 1
#endif
#include <fenv.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace {
// The glibc x86-64 ABI omits the architecture's denormal-operand flag.
constexpr uint32_t PublicExceptions = FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW | FE_UNDERFLOW | FE_INEXACT;
static_assert(PublicExceptions == 0x3d);
static_assert(sizeof(fexcept_t) == sizeof(uint16_t));
constexpr uint32_t DenormalException = 0x02;
constexpr uint32_t HardwareExceptions = PublicExceptions | DenormalException;
constexpr uint32_t X87ExtendedPrecision = 0x0300;
constexpr uint32_t X87SavedControls = HardwareExceptions | X87ExtendedPrecision | 0x0c00;
constexpr unsigned SSEExceptionMaskShift = 7;
// The second sentinel belongs to the glibc x86 ABI, even when the x86 build
// sysroot's <fenv.h> does not expose the GNU FE_NOMASK_ENV macro.
constexpr uintptr_t NoMaskEnvironment = UINTPTR_MAX - 1;
static_assert(sizeof(fenv_t) == 32 && offsetof(fenv_t, __control_word) == 0 &&
              offsetof(fenv_t, __status_word) == 4 && offsetof(fenv_t, __mxcsr) == 28);
static_assert(sizeof(femode_t) == 8 && offsetof(femode_t, __control_word) == 0 &&
              offsetof(femode_t, __glibc_reserved) == 2 && offsetof(femode_t, __mxcsr) == 4);
constexpr uintptr_t DefaultMode = UINTPTR_MAX;
constexpr uint16_t DefaultX87Control = 0x037f;
constexpr uint32_t DefaultMXCSRControl = 0x1f80;
constexpr uint32_t MXCSRStickyFlags = 0x3f;

void SaveEnvironment(fenv_t& Environment) noexcept {
  __asm__ volatile("fnstenv %0\n\tstmxcsr %1"
                   : "=m"(Environment), "=m"(Environment.__mxcsr) : : "memory");
}

void RestoreEnvironment(const fenv_t& Environment) noexcept {
  __asm__ volatile("fldenv %0\n\tldmxcsr %1"
                   : : "m"(Environment), "m"(Environment.__mxcsr) : "memory");
}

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

uint32_t ReadExceptionFlags() noexcept {
  uint16_t X87Status;
  uint32_t MXCSR;
  __asm__ volatile("fnstsw %0" : "=m"(X87Status));
  __asm__ volatile("stmxcsr %0" : "=m"(MXCSR));
  return X87Status | MXCSR;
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
  uint16_t control;
  __asm__ volatile("fnstcw %0" : "=m"(control));
  return control & 0x0c00;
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
  return static_cast<int>(ReadExceptionFlags() & PublicExceptions & static_cast<uint32_t>(excepts));
}

static int GuestFERaiseExcept(int excepts) noexcept {
  const uint32_t mask = static_cast<uint32_t>(excepts) & PublicExceptions;
  const float zero = 0.0f;
  if (mask & FE_INVALID) {
    float dividend = 0.0f;
    __asm__ volatile("divss %1, %0" : "+x"(dividend) : "x"(zero));
  }
  if (mask & FE_DIVBYZERO) {
    float dividend = 1.0f;
    __asm__ volatile("divss %1, %0" : "+x"(dividend) : "x"(zero));
  }

  // Setting these x87 status bits avoids the incidental inexact flag from
  // forcing an arithmetic overflow or underflow. FWAIT delivers any
  // unmasked exception before the next requested flag is raised.
  constexpr uint32_t x87_flags[] = {FE_OVERFLOW, FE_UNDERFLOW, FE_INEXACT};
  for (const uint32_t flag : x87_flags) {
    if (mask & flag) {
      X87Environment environment;
      __asm__ volatile("fnstenv %0" : "=m"(environment) : : "memory");
      environment.Status = static_cast<uint16_t>(environment.Status | flag);
      __asm__ volatile("fldenv %0\n\tfwait" : : "m"(environment) : "memory");
    }
  }
  return 0;
}

__attribute__((visibility("default"))) int feraiseexcept(int excepts) noexcept {
  return GuestFERaiseExcept(excepts);
}

__attribute__((visibility("default"))) int fegetexceptflag(fexcept_t* flag, int excepts) noexcept {
  if (flag == nullptr) {
    return -1;
  }
  *flag = static_cast<fexcept_t>(ReadExceptionFlags() & PublicExceptions & static_cast<uint32_t>(excepts));
  return 0;
}

__attribute__((visibility("default"))) int fetestexceptflag(const fexcept_t* flag, int excepts) noexcept {
  if (flag == nullptr) {
    return 0;
  }
  return static_cast<int>(static_cast<uint32_t>(*flag) & PublicExceptions & static_cast<uint32_t>(excepts));
}

__attribute__((visibility("default"))) int fesetexcept(int excepts) noexcept {
  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  // Set sticky status without executing an arithmetic operation. In contrast
  // to raising exceptions, LDMXCSR does not trap even with matching unmasked
  // exceptions. Leave all x87 state and existing SSE flags/controls intact.
  mxcsr |= static_cast<uint32_t>(excepts) & PublicExceptions;
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  return 0;
}

__attribute__((visibility("default"))) int fesetexceptflag(const fexcept_t* flag, int excepts) noexcept {
  if (flag == nullptr) {
    return -1;
  }
  const uint32_t mask = PublicExceptions & static_cast<uint32_t>(excepts);
  const uint32_t selected = static_cast<uint32_t>(*flag) & mask;
  X87Environment environment;
  __asm__ volatile("fnstenv %0" : "=m"(environment) : : "memory");
  // Remove selected zero flags from x87, leaving every existing set bit
  // that is still requested. Install new flags only in SSE, where writing
  // status through LDMXCSR does not raise an exception.
  environment.Status = static_cast<uint16_t>(environment.Status & ~(mask & ~selected));
  __asm__ volatile("fldenv %0" : : "m"(environment) : "memory");

  uint32_t mxcsr;
  __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
  mxcsr = (mxcsr & ~mask) | selected;
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");
  return 0;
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

__attribute__((visibility("default"))) int fegetenv(fenv_t* environment) noexcept {
  if (environment == nullptr) {
    return -1;
  }
  // FNSTENV masks x87 exceptions on native hardware. Undo that side effect.
  __asm__ volatile("fnstenv %0\n\tfldenv %0\n\tstmxcsr %1"
                   : "=m"(*environment), "=m"(environment->__mxcsr) : : "memory");
  return 0;
}

static int GuestFESetEnv(const fenv_t* environment) noexcept {
  if (environment == nullptr) {
    return -1;
  }
  fenv_t current;
  SaveEnvironment(current);

  const bool defaultEnvironment = environment == FE_DFL_ENV;
  if (defaultEnvironment || reinterpret_cast<uintptr_t>(environment) == NoMaskEnvironment) {
    const auto exceptionMasks = defaultEnvironment ? HardwareExceptions : DenormalException;
    current.__control_word = (current.__control_word & ~X87SavedControls) | X87ExtendedPrecision | exceptionMasks;
    current.__status_word &= ~HardwareExceptions;
    current.__eip = current.__data_offset = 0;
    current.__cs_selector = current.__opcode = current.__data_selector = 0;
    // Reset all defined MXCSR controls and flags; leave the reserved high word.
    current.__mxcsr = (current.__mxcsr & ~0xffffu) | (exceptionMasks << SSEExceptionMaskShift);
  } else {
    // Import the control and status fields prescribed by the x86 glibc ABI
    // while retaining the live x87 stack TOP, tags, condition and reserved bits.
    current.__control_word = (current.__control_word & ~X87SavedControls) |
      (environment->__control_word & X87SavedControls);
    current.__status_word = (current.__status_word & ~HardwareExceptions) |
      (environment->__status_word & HardwareExceptions);
    current.__eip = environment->__eip;
    current.__cs_selector = environment->__cs_selector;
    current.__opcode = environment->__opcode;
    current.__data_offset = environment->__data_offset;
    current.__data_selector = environment->__data_selector;
    current.__mxcsr = environment->__mxcsr;
  }

  RestoreEnvironment(current);
  return 0;
}

__attribute__((visibility("default"))) int fesetenv(const fenv_t* environment) noexcept {
  return GuestFESetEnv(environment);
}

__attribute__((visibility("default"))) int fegetmode(femode_t* mode) noexcept {
  if (mode == nullptr) {
    return -1;
  }
  // Match glibc's x86-64 layout: bytes 2-3 are reserved and left untouched.
  __asm__ volatile("fnstcw %0\n\tstmxcsr %1"
                   : "=m"(mode->__control_word), "=m"(mode->__mxcsr) : : "memory");
  return 0;
}

__attribute__((visibility("default"))) int fesetmode(const femode_t* mode) noexcept {
  if (mode == nullptr) {
    return -1;
  }
  uint32_t MXCSR;
  __asm__ volatile("stmxcsr %0" : "=m"(MXCSR));
  const uint32_t StickyFlags = MXCSR & MXCSRStickyFlags;

  uint16_t X87Control;
  if (reinterpret_cast<uintptr_t>(mode) == DefaultMode) {
    X87Control = DefaultX87Control;
    MXCSR = DefaultMXCSRControl | StickyFlags;
  } else {
    X87Control = mode->__control_word;
    MXCSR = (mode->__mxcsr & ~MXCSRStickyFlags) | StickyFlags;
  }

  // FLDCW changes only control modes, preserving x87 status and stack state.
  __asm__ volatile("fldcw %0\n\tldmxcsr %1"
                   : : "m"(X87Control), "m"(MXCSR) : "memory");
  return 0;
}

__attribute__((visibility("default"))) int feupdateenv(const fenv_t* environment) noexcept {
  // Restore the requested environment, then re-raise public exceptions that
  // were already pending in either x87 status or MXCSR.
  const int excepts = static_cast<int>(ReadExceptionFlags() & PublicExceptions);
  if (GuestFESetEnv(environment) != 0) {
    return -1;
  }
  GuestFERaiseExcept(excepts);
  return 0;
}

__attribute__((visibility("default"))) int feholdexcept(fenv_t* environment) noexcept {
  if (environment == nullptr) {
    return -1;
  }
  SaveEnvironment(*environment);
  // Explicitly mask exceptions as the guest FNSTENV implementation can save
  // the image without making the native instruction's FCW side effect.
  const auto x87Masked = static_cast<uint16_t>(environment->__control_word | HardwareExceptions);
  const uint32_t sseMasked = (environment->__mxcsr & ~HardwareExceptions) |
    (HardwareExceptions << SSEExceptionMaskShift);
  __asm__ volatile("fldcw %0\n\tfnclex\n\tldmxcsr %1"
                   : : "m"(x87Masked), "m"(sseMasked) : "memory");
  return 0;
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
