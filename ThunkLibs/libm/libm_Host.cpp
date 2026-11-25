// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|libm
$end_info$
*/

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <dlfcn.h>
#include <errno.h>
#include <bit>
#include <cmath>
#include <cstdint>
#include <math.h>

#include "common/Host.h"
#include "FEXWasm/ThunkArguments.h"

#include "thunkgen_host_libm.inl"

// The libm interface defines the standard thunk surface. The Linux64-ABI
// musl SDK provides the host implementations in libc.a, so this host
// library doesn't need a separate libm.so to load.
// The errno profile forwards errno but does not merge host floating-point
// exception flags into the guest environment. The modf/frexp wrappers marshal
// output pointers through the active guest address space, and several wrappers
// adapt guest glibc errno behavior around the real host math functions.
static double fexfn_impl_libm_fabs(double value) {
  return ::fabs(value);
}

static float fexfn_impl_libm_fabsf(float value) {
  return ::fabsf(value);
}

static double fexfn_impl_libm_copysign(double magnitude, double sign) {
  return ::copysign(magnitude, sign);
}

static float fexfn_impl_libm_copysignf(float magnitude, float sign) {
  return ::copysignf(magnitude, sign);
}

static double fexfn_impl_libm_fmin(double left, double right) {
  return ::fmin(left, right);
}

static double fexfn_impl_libm_fmax(double left, double right) {
  return ::fmax(left, right);
}

static float fexfn_impl_libm_fminf(float left, float right) {
  return ::fminf(left, right);
}

static float fexfn_impl_libm_fmaxf(float left, float right) {
  return ::fmaxf(left, right);
}

static double fexfn_impl_libm_fma(double left, double right, double addend) {
  return ::fma(left, right, addend);
}

static float fexfn_impl_libm_fmaf(float left, float right, float addend) {
  return ::fmaf(left, right, addend);
}

static double fexfn_impl_libm_hypot(double left, double right) {
  const int incoming_errno = errno;
  const double result = ::hypot(left, right);
  // glibc reports a range error for finite-input overflow. It preserves errno
  // for subnormal results, even when the operation raises underflow inexact.
  errno = std::isfinite(left) && std::isfinite(right) && std::isinf(result)
            ? ERANGE
            : incoming_errno;
  return result;
}

static float fexfn_impl_libm_hypotf(float left, float right) {
  const int incoming_errno = errno;
  const float result = ::hypotf(left, right);
  errno = std::isfinite(left) && std::isfinite(right) && std::isinf(result)
            ? ERANGE
            : incoming_errno;
  return result;
}

template<typename T>
static bool fexfn_libm_is_nan_bits(T value) {
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    return (bits & 0x7f800000U) == 0x7f800000U && (bits & 0x007fffffU) != 0;
  } else {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
    return (bits & 0x7ff0000000000000ULL) == 0x7ff0000000000000ULL &&
           (bits & 0x000fffffffffffffULL) != 0;
  }
}

template<typename T>
static T fexfn_libm_quiet_nan_bits(T value) {
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value) | 0x00400000U;
    return std::bit_cast<T>(bits);
  } else {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(value) | 0x0008000000000000ULL;
    return std::bit_cast<T>(bits);
  }
}

template<typename T>
static bool fexfn_libm_is_finite_bits(T value) {
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000U) != 0x7f800000U;
  } else {
    return (std::bit_cast<std::uint64_t>(value) & 0x7ff0000000000000ULL) != 0x7ff0000000000000ULL;
  }
}

template<typename T>
static bool fexfn_libm_is_infinite_bits(T value) {
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    return (std::bit_cast<std::uint32_t>(value) & 0x7fffffffU) == 0x7f800000U;
  } else {
    return (std::bit_cast<std::uint64_t>(value) & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL;
  }
}

template<typename T>
static void fexfn_set_fdim_errno(T left, T right, T result, int incoming_errno) {
  // The guest glibc MATH_ERRNO profile reports ERANGE only when finite inputs
  // overflow. Classify with bits after the real libm call so signaling NaNs do
  // not receive extra floating-point operations from this adapter.
  errno = fexfn_libm_is_finite_bits(left) && fexfn_libm_is_finite_bits(right) &&
              fexfn_libm_is_infinite_bits(result)
            ? ERANGE
            : incoming_errno;
}

static double fexfn_impl_libm_fdim(double left, double right) {
  const int incoming_errno = errno;
  const double result = ::fdim(left, right);
  fexfn_set_fdim_errno(left, right, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_fdimf(float left, float right) {
  const int incoming_errno = errno;
  const float result = ::fdimf(left, right);
  fexfn_set_fdim_errno(left, right, result, incoming_errno);
  return result;
}

template<typename T>
static void fexfn_set_nextafter_errno(T input, T result, int incoming_errno) {
  bool finite_nonzero_input {};
  bool subnormal_or_zero_result {};
  bool infinite_result {};
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    const std::uint32_t input_bits = std::bit_cast<std::uint32_t>(input);
    const std::uint32_t result_bits = std::bit_cast<std::uint32_t>(result);
    finite_nonzero_input = (input_bits & 0x7fffffffU) != 0 && (input_bits & 0x7f800000U) != 0x7f800000U;
    subnormal_or_zero_result = (result_bits & 0x7f800000U) == 0;
    infinite_result = (result_bits & 0x7fffffffU) == 0x7f800000U;
  } else {
    const std::uint64_t input_bits = std::bit_cast<std::uint64_t>(input);
    const std::uint64_t result_bits = std::bit_cast<std::uint64_t>(result);
    finite_nonzero_input = (input_bits & 0x7fffffffffffffffULL) != 0 &&
                           (input_bits & 0x7ff0000000000000ULL) != 0x7ff0000000000000ULL;
    subnormal_or_zero_result = (result_bits & 0x7ff0000000000000ULL) == 0;
    infinite_result = (result_bits & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL;
  }

  // glibc nextafter reports ERANGE when a nonzero finite input steps into the
  // subnormal range (including zero) or overflows to infinity. The exact
  // zero-to-minimum-subnormal step is representable and preserves errno.
  errno = finite_nonzero_input && (subnormal_or_zero_result || infinite_result)
            ? ERANGE
            : incoming_errno;
}

static double fexfn_impl_libm_nextafter(double from, double toward) {
  const int incoming_errno = errno;
  // Match glibc's payload selection and avoid replacing a quiet NaN with a
  // host-libm-specific canonical NaN. If both operands are NaNs, `toward` wins.
  if (fexfn_libm_is_nan_bits(toward)) {
    errno = incoming_errno;
    return fexfn_libm_quiet_nan_bits(toward);
  }
  if (fexfn_libm_is_nan_bits(from)) {
    errno = incoming_errno;
    return fexfn_libm_quiet_nan_bits(from);
  }
  if (from == toward) {
    errno = incoming_errno;
    return toward;
  }

  const double result = ::nextafter(from, toward);
  fexfn_set_nextafter_errno(from, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_nextafterf(float from, float toward) {
  const int incoming_errno = errno;
  if (fexfn_libm_is_nan_bits(toward)) {
    errno = incoming_errno;
    return fexfn_libm_quiet_nan_bits(toward);
  }
  if (fexfn_libm_is_nan_bits(from)) {
    errno = incoming_errno;
    return fexfn_libm_quiet_nan_bits(from);
  }
  if (from == toward) {
    errno = incoming_errno;
    return toward;
  }

  const float result = ::nextafterf(from, toward);
  fexfn_set_nextafter_errno(from, result, incoming_errno);
  return result;
}

template<typename T>
static void fexfn_set_remainder_errno(T dividend, T divisor, int incoming_errno) {
  // Guest glibc's MATH_ERRNO contract reports EDOM for a zero divisor or an
  // infinite dividend. NaN operands take precedence and preserve errno, while
  // an infinite divisor with a finite dividend is a valid identity result.
  if (std::isnan(dividend) || std::isnan(divisor)) {
    errno = incoming_errno;
  } else if (divisor == T{} || std::isinf(dividend)) {
    errno = EDOM;
  } else {
    errno = incoming_errno;
  }
}

static double fexfn_impl_libm_fmod(double dividend, double divisor) {
  const int incoming_errno = errno;
  const double result = ::fmod(dividend, divisor);
  fexfn_set_remainder_errno(dividend, divisor, incoming_errno);
  return result;
}

static float fexfn_impl_libm_fmodf(float dividend, float divisor) {
  const int incoming_errno = errno;
  const float result = ::fmodf(dividend, divisor);
  fexfn_set_remainder_errno(dividend, divisor, incoming_errno);
  return result;
}

static double fexfn_impl_libm_remainder(double dividend, double divisor) {
  const int incoming_errno = errno;
  const double result = ::remainder(dividend, divisor);
  fexfn_set_remainder_errno(dividend, divisor, incoming_errno);
  return result;
}

static float fexfn_impl_libm_remainderf(float dividend, float divisor) {
  const int incoming_errno = errno;
  const float result = ::remainderf(dividend, divisor);
  fexfn_set_remainder_errno(dividend, divisor, incoming_errno);
  return result;
}

template<typename T>
static bool fexfn_remquo_writes_quotient(T dividend, T divisor) {
  // glibc leaves quo untouched for NaN operands, a zero divisor, or an
  // infinite dividend. The pinned musl remquo writes zero before these
  // checks, so publish the local quotient only when the result is defined by
  // the ordinary glibc path. A finite dividend with an infinite divisor is
  // valid and writes zero.
  return !std::isnan(dividend) && !std::isnan(divisor) && divisor != T{} && !std::isinf(dividend);
}

static double fexfn_impl_libm_remquo(double dividend, double divisor, guest_layout<int*> quotient_pointer) {
  const int incoming_errno = errno;
  int quotient {};
  const double result = ::remquo(dividend, divisor, &quotient);
  if (fexfn_remquo_writes_quotient(dividend, divisor)) {
    uint64_t guest_quotient_address {};
    if (!FEXWasmValidateThunkResultRange(quotient_pointer.data, 0, sizeof(quotient), &guest_quotient_address) ||
        !FEXWasmWriteThunkResult(guest_quotient_address, &quotient, sizeof(quotient))) {
      // The thunk bridge checks the frame's synchronous fault before it
      // commits this placeholder result to the guest.
      errno = incoming_errno;
      return 0.0;
    }
  }
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_remquof(float dividend, float divisor, guest_layout<int*> quotient_pointer) {
  const int incoming_errno = errno;
  int quotient {};
  const float result = ::remquof(dividend, divisor, &quotient);
  if (fexfn_remquo_writes_quotient(dividend, divisor)) {
    uint64_t guest_quotient_address {};
    if (!FEXWasmValidateThunkResultRange(quotient_pointer.data, 0, sizeof(quotient), &guest_quotient_address) ||
        !FEXWasmWriteThunkResult(guest_quotient_address, &quotient, sizeof(quotient))) {
      errno = incoming_errno;
      return 0.0f;
    }
  }
  errno = incoming_errno;
  return result;
}

static double fexfn_impl_libm_modf(double value, guest_layout<double*> integral_pointer) {
  uint64_t guest_integral_address {};
  if (!FEXWasmValidateThunkResultRange(integral_pointer.data, 0, sizeof(double), &guest_integral_address)) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0;
  }

  double integral_part {};
  const double fractional_part = ::modf(value, &integral_part);
  if (!FEXWasmWriteThunkResult(guest_integral_address, &integral_part, sizeof(integral_part))) {
    return 0.0;
  }
  return fractional_part;
}

static float fexfn_impl_libm_modff(float value, guest_layout<float*> integral_pointer) {
  uint64_t guest_integral_address {};
  if (!FEXWasmValidateThunkResultRange(integral_pointer.data, 0, sizeof(float), &guest_integral_address)) {
    return 0.0f;
  }

  float integral_part {};
  const float fractional_part = ::modff(value, &integral_part);
  if (!FEXWasmWriteThunkResult(guest_integral_address, &integral_part, sizeof(integral_part))) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0f;
  }
  return fractional_part;
}

static_assert(sizeof(int) == sizeof(std::int32_t));

static double fexfn_impl_libm_frexp(double value, guest_layout<int*> exponent_pointer) {
  uint64_t guest_exponent_address {};
  if (!FEXWasmValidateThunkResultRange(exponent_pointer.data, 0, sizeof(int), &guest_exponent_address)) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0;
  }

  int exponent {};
  const double fraction = ::frexp(value, &exponent);
  if (!FEXWasmWriteThunkResult(guest_exponent_address, &exponent, sizeof(exponent))) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0;
  }
  return fraction;
}

static float fexfn_impl_libm_frexpf(float value, guest_layout<int*> exponent_pointer) {
  uint64_t guest_exponent_address {};
  if (!FEXWasmValidateThunkResultRange(exponent_pointer.data, 0, sizeof(int), &guest_exponent_address)) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0f;
  }

  int exponent {};
  const float fraction = ::frexpf(value, &exponent);
  if (!FEXWasmWriteThunkResult(guest_exponent_address, &exponent, sizeof(exponent))) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0f;
  }
  return fraction;
}

static double fexfn_impl_libm_lgamma_r(double value, guest_layout<int*> sign_pointer) {
  uint64_t guest_sign_address {};
  if (!FEXWasmValidateThunkResultRange(sign_pointer.data, 0, sizeof(int), &guest_sign_address)) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0;
  }

  int sign {};
  const double result = ::lgamma_r(value, &sign);
  // This guest profile follows glibc's MATH_ERRNO contract. The pinned musl
  // implementation raises the pole exception for negative integers but does
  // not set ERANGE on that path, while glibc does.
  if (std::isfinite(value) && value < 0.0 && std::trunc(value) == value) {
    errno = ERANGE;
  }
  if (!FEXWasmWriteThunkResult(guest_sign_address, &sign, sizeof(sign))) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0;
  }
  return result;
}

static float fexfn_impl_libm_lgammaf_r(float value, guest_layout<int*> sign_pointer) {
  uint64_t guest_sign_address {};
  if (!FEXWasmValidateThunkResultRange(sign_pointer.data, 0, sizeof(int), &guest_sign_address)) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0f;
  }

  int sign {};
  const float result = ::lgammaf_r(value, &sign);
  // Match the guest glibc errno result for negative integer poles.
  if (std::isfinite(value) && value < 0.0f && std::trunc(value) == value) {
    errno = ERANGE;
  }
  if (!FEXWasmWriteThunkResult(guest_sign_address, &sign, sizeof(sign))) {
    // The thunk bridge checks the frame's synchronous fault before committing
    // this local placeholder result to the guest.
    return 0.0f;
  }
  return result;
}

static double fexfn_impl_libm_sqrt(double value) {
  // Guest glibc exposes MATH_ERRNO for sqrt domain errors, while this host
  // musl profile reports the floating-point exception without setting errno.
  // Keep the standard host result/fenv behavior and adapt only that errno.
  const double result = ::sqrt(value);
  if (value < 0.0) {
    errno = EDOM;
  }
  return result;
}

static float fexfn_impl_libm_sqrtf(float value) {
  // Match the guest glibc MATH_ERRNO contract for negative inputs; NaNs and
  // negative zero compare false and leave the incoming errno unchanged.
  const float result = ::sqrtf(value);
  if (value < 0.0f) {
    errno = EDOM;
  }
  return result;
}

static double fexfn_impl_libm_cbrt(double value) {
  const int incoming_errno = errno;
  const double result = ::cbrt(value);
  // cbrt is defined for negative finite values and has no errno range/domain
  // case in the glibc profile; preserve the caller's errno.
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_cbrtf(float value) {
  const int incoming_errno = errno;
  const float result = ::cbrtf(value);
  errno = incoming_errno;
  return result;
}

static double fexfn_impl_libm_log(double value) {
  // Guest glibc reports MATH_ERRNO for log domain/range errors, while the
  // host musl profile may only report the floating-point exception. Preserve
  // the real SDK result and adapt only errno; do not merge fenv flags here.
  const int incoming_errno = errno;
  const double result = ::log(value);
  if (value < 0.0) {
    errno = EDOM;
  } else if (value == 0.0) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

static float fexfn_impl_libm_logf(float value) {
  const int incoming_errno = errno;
  const float result = ::logf(value);
  if (value < 0.0f) {
    errno = EDOM;
  } else if (value == 0.0f) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

template<typename T>
static int fexfn_log10_errno(T value, int incoming_errno) {
  // Either sign of zero is a pole. NaN compares false and retains errno.
  if (value == T{0}) {
    return ERANGE;
  }
  return value < T{0} ? EDOM : incoming_errno;
}

static double fexfn_impl_libm_log10(double value) {
  const int incoming_errno = errno;
  const double result = ::log10(value);
  errno = fexfn_log10_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_log10f(float value) {
  const int incoming_errno = errno;
  const float result = ::log10f(value);
  errno = fexfn_log10_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_log2(double value) {
  const int incoming_errno = errno;
  const double result = ::log2(value);
  if (value < 0.0) {
    errno = EDOM;
  } else if (value == 0.0) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

static float fexfn_impl_libm_log2f(float value) {
  const int incoming_errno = errno;
  const float result = ::log2f(value);
  if (value < 0.0f) {
    errno = EDOM;
  } else if (value == 0.0f) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

static double fexfn_impl_libm_logb(double value) {
  const int incoming_errno = errno;
  const double result = ::logb(value);
  // In the measured guest glibc profile, logb(+-0) returns -infinity and
  // raises the divide-by-zero floating-point exception without changing errno.
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_logbf(float value) {
  const int incoming_errno = errno;
  const float result = ::logbf(value);
  errno = incoming_errno;
  return result;
}

static int fexfn_impl_libm_ilogb(double value) {
  const int incoming_errno = errno;
  const int result = ::ilogb(value);
  // Guest glibc sets EDOM for zero, NaN, and infinity, while the pinned musl
  // implementation only raises FE_INVALID for those inputs. Keep the SDK's
  // exact integer result (FP_ILOGB0/FP_ILOGBNAN/INT_MAX) and adapt errno only.
  errno = value == 0.0 || !std::isfinite(value) ? EDOM : incoming_errno;
  return result;
}

static int fexfn_impl_libm_ilogbf(float value) {
  const int incoming_errno = errno;
  const int result = ::ilogbf(value);
  errno = value == 0.0f || !std::isfinite(value) ? EDOM : incoming_errno;
  return result;
}

static double fexfn_impl_libm_log1p(double value) {
  const int incoming_errno = errno;
  const double result = ::log1p(value);
  if (value < -1.0) {
    errno = EDOM;
  } else if (value == -1.0) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

static float fexfn_impl_libm_log1pf(float value) {
  const int incoming_errno = errno;
  const float result = ::log1pf(value);
  if (value < -1.0f) {
    errno = EDOM;
  } else if (value == -1.0f) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
  return result;
}

template<typename T>
static void fexfn_set_range_errno(T input, T result, int incoming_errno) {
  // For these glibc math entry points, default-rounding probes set ERANGE for
  // a finite, nonzero input that overflows to infinity or underflows to zero.
  // They preserve errno for zero, infinity, NaN inputs and subnormal results.
  // Guest rounding modes and floating-point exception flags are not synced.
  bool finite_nonzero_input {};
  bool infinite_result {};
  bool zero_result {};
  if constexpr (sizeof(T) == sizeof(std::uint32_t)) {
    const std::uint32_t input_bits = std::bit_cast<std::uint32_t>(input);
    const std::uint32_t result_bits = std::bit_cast<std::uint32_t>(result);
    finite_nonzero_input = (input_bits & 0x7fffffffU) != 0 && (input_bits & 0x7f800000U) != 0x7f800000U;
    infinite_result = (result_bits & 0x7fffffffU) == 0x7f800000U;
    zero_result = (result_bits & 0x7fffffffU) == 0;
  } else {
    const std::uint64_t input_bits = std::bit_cast<std::uint64_t>(input);
    const std::uint64_t result_bits = std::bit_cast<std::uint64_t>(result);
    finite_nonzero_input = (input_bits & 0x7fffffffffffffffULL) != 0 &&
                           (input_bits & 0x7ff0000000000000ULL) != 0x7ff0000000000000ULL;
    infinite_result = (result_bits & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL;
    zero_result = (result_bits & 0x7fffffffffffffffULL) == 0;
  }
  if (finite_nonzero_input && (infinite_result || zero_result)) {
    errno = ERANGE;
  } else {
    errno = incoming_errno;
  }
}

template<typename T>
static void fexfn_set_tgamma_errno(T input, T result, int incoming_errno) {
  if (input == T{}) {
    errno = ERANGE;
  } else if (input < T{} && std::isnan(result)) {
    // The host returns NaN at the negative integer poles and at -infinity.
    errno = EDOM;
  } else {
    fexfn_set_range_errno(input, result, incoming_errno);
  }
}

static double fexfn_impl_libm_tgamma(double value) {
  const int incoming_errno = errno;
  const double result = ::tgamma(value);
  fexfn_set_tgamma_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_tgammaf(float value) {
  const int incoming_errno = errno;
  const float result = ::tgammaf(value);
  fexfn_set_tgamma_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_FEXWasmJ0Bridge(double value) {
  return ::j0(value);
}

static float fexfn_impl_libm_FEXWasmJ0fBridge(float value) {
  return ::j0f(value);
}

template<typename T, typename Fn, typename... Args>
static T fexfn_bessel_j_with_range_errno(T value, Fn function, Args... args) {
  const int incoming_errno = errno;
  const T result = function(args..., value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_FEXWasmJ1Bridge(double value) {
  return fexfn_bessel_j_with_range_errno(value, ::j1);
}

static float fexfn_impl_libm_FEXWasmJ1fBridge(float value) {
  return fexfn_bessel_j_with_range_errno(value, ::j1f);
}

static double fexfn_impl_libm_FEXWasmJnBridge(int32_t order, double value) {
  return fexfn_bessel_j_with_range_errno(value, ::jn, order);
}

static float fexfn_impl_libm_FEXWasmJnfBridge(int32_t order, float value) {
  return fexfn_bessel_j_with_range_errno(value, ::jnf, order);
}

template<typename T, typename Fn, typename... Args>
static T fexfn_bessel_y_with_range_errno(T value, Fn function, Args... args) {
  const int incoming_errno = errno;
  const T result = function(args..., value);
  // The guest already handles domain and pole errors. A finite positive
  // argument can overflow to either infinity, depending on order and parity.
  errno = std::isfinite(value) && std::isinf(result) ? ERANGE : incoming_errno;
  return result;
}

static double fexfn_impl_libm_FEXWasmY0Bridge(double value) {
  return fexfn_bessel_y_with_range_errno(value, ::y0);
}

static float fexfn_impl_libm_FEXWasmY0fBridge(float value) {
  return fexfn_bessel_y_with_range_errno(value, ::y0f);
}

static double fexfn_impl_libm_FEXWasmY1Bridge(double value) {
  return fexfn_bessel_y_with_range_errno(value, ::y1);
}

static float fexfn_impl_libm_FEXWasmY1fBridge(float value) {
  return fexfn_bessel_y_with_range_errno(value, ::y1f);
}

static double fexfn_impl_libm_FEXWasmYnBridge(int32_t order, double value) {
  return fexfn_bessel_y_with_range_errno(value, ::yn, order);
}

static float fexfn_impl_libm_FEXWasmYnfBridge(int32_t order, float value) {
  return fexfn_bessel_y_with_range_errno(value, ::ynf, order);
}

static double fexfn_impl_libm_ldexp(double value, int exponent) {
  const int incoming_errno = errno;
  const double result = ::ldexp(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_ldexpf(float value, int exponent) {
  const int incoming_errno = errno;
  const float result = ::ldexpf(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_scalbn(double value, int exponent) {
  const int incoming_errno = errno;
  const double result = ::scalbn(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_scalbnf(float value, int exponent) {
  const int incoming_errno = errno;
  const float result = ::scalbnf(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_scalbln(double value, long exponent) {
  const int incoming_errno = errno;
  const double result = ::scalbln(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_scalblnf(float value, long exponent) {
  const int incoming_errno = errno;
  const float result = ::scalblnf(value, exponent);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_exp(double value) {
  const int incoming_errno = errno;
  const double result = ::exp(value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_expf(float value) {
  const int incoming_errno = errno;
  const float result = ::expf(value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_exp10(double value) {
  const int incoming_errno = errno;
  const double result = ::exp10(value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_exp10f(float value) {
  const int incoming_errno = errno;
  const float result = ::exp10f(value);
  // In glibc's x86-64 ABI, the single-precision underflow range includes
  // finite inputs whose exact result is below the least positive float.
  // -0x1.66d3e8p5f is the greatest binary32 input below log10(2^-149).
  if (std::isfinite(value) && value <= -0x1.66d3e8p5f) {
    errno = ERANGE;
  } else {
    fexfn_set_range_errno(value, result, incoming_errno);
  }
  return result;
}

static double fexfn_impl_libm_exp2(double value) {
  const int incoming_errno = errno;
  const double result = ::exp2(value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_exp2f(float value) {
  const int incoming_errno = errno;
  const float result = ::exp2f(value);
  fexfn_set_range_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_expm1(double value) {
  const int incoming_errno = errno;
  const double result = ::expm1(value);
  // The tested glibc errno contract reports finite-input overflow here. Tiny
  // exact or inexact subnormal results retain the incoming errno.
  errno = std::isfinite(value) && std::isinf(result) ? ERANGE : incoming_errno;
  return result;
}

static float fexfn_impl_libm_expm1f(float value) {
  const int incoming_errno = errno;
  const float result = ::expm1f(value);
  errno = std::isfinite(value) && std::isinf(result) ? ERANGE : incoming_errno;
  return result;
}

// Glibc may report ERANGE for some inexact nonzero subnormal powf results.
// These adapters do not inspect/merge host fenv state, so that powf errno case
// remains outside the supported compatibility contract.
static double fexfn_impl_libm_pow(double base, double exponent) {
  const int incoming_errno = errno;
  const double result = ::pow(base, exponent);
  if (std::isfinite(base) && std::isfinite(exponent)) {
    if (std::isnan(result)) {
      errno = EDOM;
    } else if (std::isinf(result) || (base != 0.0 && result == 0.0)) {
      errno = ERANGE;
    } else {
      errno = incoming_errno;
    }
  } else {
    errno = incoming_errno;
  }
  return result;
}

static float fexfn_impl_libm_powf(float base, float exponent) {
  const int incoming_errno = errno;
  const float result = ::powf(base, exponent);
  if (std::isfinite(base) && std::isfinite(exponent)) {
    if (std::isnan(result)) {
      errno = EDOM;
    } else if (std::isinf(result) || (base != 0.0f && result == 0.0f)) {
      errno = ERANGE;
    } else {
      errno = incoming_errno;
    }
  } else {
    errno = incoming_errno;
  }
  return result;
}

template<typename T>
static void fexfn_set_trig_errno(T input, int incoming_errno) {
  // The guest glibc MATH_ERRNO contract reports EDOM for an infinite
  // argument. Finite inputs and quiet NaNs preserve the incoming errno.
  errno = std::isinf(input) ? EDOM : incoming_errno;
}

static double fexfn_impl_libm_sin(double value) {
  const int incoming_errno = errno;
  const double result = ::sin(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_cos(double value) {
  const int incoming_errno = errno;
  const double result = ::cos(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_sinf(float value) {
  const int incoming_errno = errno;
  const float result = ::sinf(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_cosf(float value) {
  const int incoming_errno = errno;
  const float result = ::cosf(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_tan(double value) {
  const int incoming_errno = errno;
  const double result = ::tan(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_tanf(float value) {
  const int incoming_errno = errno;
  const float result = ::tanf(value);
  fexfn_set_trig_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_erf(double value) {
  const int incoming_errno = errno;
  const double result = ::erf(value);
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_erff(float value) {
  const int incoming_errno = errno;
  const float result = ::erff(value);
  errno = incoming_errno;
  return result;
}

template<typename T>
static void fexfn_set_erfc_errno(T input, T result, int incoming_errno) {
  // The guest glibc MATH_ERRNO profile reports ERANGE when erfc of a finite
  // positive value underflows all the way to zero. It preserves errno for
  // representable subnormal results and for +infinity (whose zero result is
  // exact). The SDK math result remains the real musl implementation.
  errno = std::isfinite(input) && input > T{} && result == T{} ? ERANGE : incoming_errno;
}

static double fexfn_impl_libm_erfc(double value) {
  const int incoming_errno = errno;
  const double result = ::erfc(value);
  fexfn_set_erfc_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_erfcf(float value) {
  const int incoming_errno = errno;
  const float result = ::erfcf(value);
  fexfn_set_erfc_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_atan(double value) {
  const int incoming_errno = errno;
  const double result = ::atan(value);
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_atanf(float value) {
  const int incoming_errno = errno;
  const float result = ::atanf(value);
  errno = incoming_errno;
  return result;
}

template<typename T>
static void fexfn_set_atan2_errno(T y, T x, T result, int incoming_errno) {
  // glibc reports ERANGE only when finite, nonzero y over finite x rounds the
  // angle all the way to signed zero. Representable subnormal angles and the
  // zero result for an infinite x preserve errno.
  const bool underflowed_to_zero = std::isfinite(y) && std::isfinite(x) && y != T{} && result == T{};
  errno = underflowed_to_zero ? ERANGE : incoming_errno;
}

static double fexfn_impl_libm_atan2(double y, double x) {
  const int incoming_errno = errno;
  const double result = ::atan2(y, x);
  fexfn_set_atan2_errno(y, x, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_atan2f(float y, float x) {
  const int incoming_errno = errno;
  const float result = ::atan2f(y, x);
  fexfn_set_atan2_errno(y, x, result, incoming_errno);
  return result;
}

template<typename T>
static void fexfn_set_hyperbolic_overflow_errno(T input, T result, int incoming_errno) {
  // Native glibc probes report ERANGE when finite sinh/cosh inputs overflow.
  // Zero, infinity, NaN and subnormal results preserve the incoming errno.
  errno = std::isfinite(input) && std::isinf(result) ? ERANGE : incoming_errno;
}

static double fexfn_impl_libm_sinh(double value) {
  const int incoming_errno = errno;
  const double result = ::sinh(value);
  fexfn_set_hyperbolic_overflow_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_sinhf(float value) {
  const int incoming_errno = errno;
  const float result = ::sinhf(value);
  fexfn_set_hyperbolic_overflow_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_cosh(double value) {
  const int incoming_errno = errno;
  const double result = ::cosh(value);
  fexfn_set_hyperbolic_overflow_errno(value, result, incoming_errno);
  return result;
}

static float fexfn_impl_libm_coshf(float value) {
  const int incoming_errno = errno;
  const float result = ::coshf(value);
  fexfn_set_hyperbolic_overflow_errno(value, result, incoming_errno);
  return result;
}

static double fexfn_impl_libm_tanh(double value) {
  const int incoming_errno = errno;
  const double result = ::tanh(value);
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_tanhf(float value) {
  const int incoming_errno = errno;
  const float result = ::tanhf(value);
  errno = incoming_errno;
  return result;
}

template<typename T>
static void fexfn_set_inverse_trig_domain_errno(T value, int incoming_errno) {
  errno = value < T{-1} || value > T{1} ? EDOM : incoming_errno;
}

template<typename T>
static void fexfn_set_acosh_domain_errno(T value, int incoming_errno) {
  errno = value < T{1} ? EDOM : incoming_errno;
}

template<typename T>
static void fexfn_set_atanh_errno(T value, int incoming_errno) {
  if (value == T{1} || value == T{-1}) {
    errno = ERANGE;
  } else if (value < T{-1} || value > T{1}) {
    errno = EDOM;
  } else {
    errno = incoming_errno;
  }
}

static double fexfn_impl_libm_asin(double value) {
  const int incoming_errno = errno;
  const double result = ::asin(value);
  fexfn_set_inverse_trig_domain_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_asinf(float value) {
  const int incoming_errno = errno;
  const float result = ::asinf(value);
  fexfn_set_inverse_trig_domain_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_acos(double value) {
  const int incoming_errno = errno;
  const double result = ::acos(value);
  fexfn_set_inverse_trig_domain_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_acosf(float value) {
  const int incoming_errno = errno;
  const float result = ::acosf(value);
  fexfn_set_inverse_trig_domain_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_asinh(double value) {
  const int incoming_errno = errno;
  const double result = ::asinh(value);
  errno = incoming_errno;
  return result;
}

static float fexfn_impl_libm_asinhf(float value) {
  const int incoming_errno = errno;
  const float result = ::asinhf(value);
  errno = incoming_errno;
  return result;
}

static double fexfn_impl_libm_acosh(double value) {
  const int incoming_errno = errno;
  const double result = ::acosh(value);
  fexfn_set_acosh_domain_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_acoshf(float value) {
  const int incoming_errno = errno;
  const float result = ::acoshf(value);
  fexfn_set_acosh_domain_errno(value, incoming_errno);
  return result;
}

static double fexfn_impl_libm_atanh(double value) {
  const int incoming_errno = errno;
  const double result = ::atanh(value);
  fexfn_set_atanh_errno(value, incoming_errno);
  return result;
}

static float fexfn_impl_libm_atanhf(float value) {
  const int incoming_errno = errno;
  const float result = ::atanhf(value);
  fexfn_set_atanh_errno(value, incoming_errno);
  return result;
}

template<typename T>
static T fexfn_libm_integral_round(T value, T (*operation)(T)) {
  const int incoming_errno = errno;
  const T result = operation(value);
  errno = incoming_errno;
  return result;
}

static double fexfn_impl_libm_floor(double value) {
  return fexfn_libm_integral_round(value, static_cast<double (*)(double)>(&::floor));
}

static float fexfn_impl_libm_floorf(float value) {
  return fexfn_libm_integral_round(value, static_cast<float (*)(float)>(&::floorf));
}

static double fexfn_impl_libm_ceil(double value) {
  return fexfn_libm_integral_round(value, static_cast<double (*)(double)>(&::ceil));
}

static float fexfn_impl_libm_ceilf(float value) {
  return fexfn_libm_integral_round(value, static_cast<float (*)(float)>(&::ceilf));
}

static double fexfn_impl_libm_trunc(double value) {
  return fexfn_libm_integral_round(value, static_cast<double (*)(double)>(&::trunc));
}

static float fexfn_impl_libm_truncf(float value) {
  return fexfn_libm_integral_round(value, static_cast<float (*)(float)>(&::truncf));
}

static double fexfn_impl_libm_round(double value) {
  return fexfn_libm_integral_round(value, static_cast<double (*)(double)>(&::round));
}

static float fexfn_impl_libm_roundf(float value) {
  return fexfn_libm_integral_round(value, static_cast<float (*)(float)>(&::roundf));
}

template<typename Result, typename Input>
static Result fexfn_libm_integer_round(Input value, Result (*operation)(Input)) {
  const int incoming_errno = errno;
  const Result result = operation(value);
  // x86-64 glibc preserves errno for these operations, including values whose
  // result is outside the integer range. The out-of-range result itself is
  // implementation-specific and is not used as a portable guest contract.
  errno = incoming_errno;
  return result;
}

static long fexfn_impl_libm_lround(double value) {
  return fexfn_libm_integer_round(value, static_cast<long (*)(double)>(&::lround));
}

static long fexfn_impl_libm_lroundf(float value) {
  return fexfn_libm_integer_round(value, static_cast<long (*)(float)>(&::lroundf));
}

static long long fexfn_impl_libm_llround(double value) {
  return fexfn_libm_integer_round(value, static_cast<long long (*)(double)>(&::llround));
}

static long long fexfn_impl_libm_llroundf(float value) {
  return fexfn_libm_integer_round(value, static_cast<long long (*)(float)>(&::llroundf));
}

template<typename T>
static bool fexfn_write_sincos_output(guest_layout<T*> output_pointer, T value) {
  uint64_t guest_output_address {};
  return FEXWasmValidateThunkResultRange(output_pointer.data, 0, sizeof(T), &guest_output_address) &&
         FEXWasmWriteThunkResult(guest_output_address, &value, sizeof(T));
}

static void fexfn_impl_libm_sincos(double value, guest_layout<double*> sine_pointer,
                                    guest_layout<double*> cosine_pointer) {
  const int incoming_errno = errno;
  double sine_result {};
  double cosine_result {};
  ::sincos(value, &sine_result, &cosine_result);

  // glibc writes the sine result before the cosine result. Keep the two guest
  // writes ordered and independent so a fault on the second pointer preserves
  // the first result, including when both pointers alias.
  if (!fexfn_write_sincos_output(sine_pointer, sine_result)) {
    errno = incoming_errno;
    return;
  }
  if (!fexfn_write_sincos_output(cosine_pointer, cosine_result)) {
    errno = incoming_errno;
    return;
  }
  fexfn_set_trig_errno(value, incoming_errno);
}

static void fexfn_impl_libm_sincosf(float value, guest_layout<float*> sine_pointer,
                                     guest_layout<float*> cosine_pointer) {
  const int incoming_errno = errno;
  float sine_result {};
  float cosine_result {};
  ::sincosf(value, &sine_result, &cosine_result);

  if (!fexfn_write_sincos_output(sine_pointer, sine_result)) {
    errno = incoming_errno;
    return;
  }
  if (!fexfn_write_sincos_output(cosine_pointer, cosine_result)) {
    errno = incoming_errno;
    return;
  }
  fexfn_set_trig_errno(value, incoming_errno);
}

extern "C" ExportEntry* fexthunks_exports_libm() {
  return exports;
}
