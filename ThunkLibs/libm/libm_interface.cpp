// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <math.h>
#include <stdint.h>

#include <common/GeneratorInterface.h>

template<auto>
struct fex_gen_config {};

template<typename>
struct fex_gen_type {};

template<auto, int, typename = void>
struct fex_gen_param {};

using FabsDouble = double (*)(double);
using CopySignDouble = double (*)(double, double);
using MinMaxDouble = double (*)(double, double);
using BinaryDoubleMath = double (*)(double, double);
using BinaryFloatMath = float (*)(float, float);
using FmaDouble = double (*)(double, double, double);
using FmaFloat = float (*)(float, float, float);
using NextAfterDouble = double (*)(double, double);
using NextAfterFloat = float (*)(float, float);
using RemquoDouble = double (*)(double, double, int*);
using RemquoFloat = float (*)(float, float, int*);
using ModfDouble = double (*)(double, double*);
using ModfFloat = float (*)(float, float*);
using FrexpDouble = double (*)(double, int*);
using FrexpFloat = float (*)(float, int*);
using LgammaDouble = double (*)(double, int*);
using LgammaFloat = float (*)(float, int*);
using TgammaDouble = double (*)(double);
using SqrtDouble = double (*)(double);
using LogDouble = double (*)(double);
using LogbDouble = double (*)(double);
using LogbFloat = float (*)(float);
using ILogbDouble = int (*)(double);
using ILogbFloat = int (*)(float);
using ScaleDouble = double (*)(double, int);
using ScaleFloat = float (*)(float, int);
using ScaleLongDouble = double (*)(double, long);
using ScaleLongFloat = float (*)(float, long);
using ExpDouble = double (*)(double);
using ErfDouble = double (*)(double);
using ErfFloat = float (*)(float);
using PowDouble = double (*)(double, double);
using PowFloat = float (*)(float, float);
using TrigDouble = double (*)(double);
using TrigFloat = float (*)(float);
using IntegralRoundDouble = double (*)(double);
using IntegralRoundFloat = float (*)(float);
using LRoundDouble = long (*)(double);
using LRoundFloat = long (*)(float);
using LLRoundDouble = long long (*)(double);
using LLRoundFloat = long long (*)(float);
using AtanDouble = double (*)(double);
using AtanFloat = float (*)(float);
using Atan2Double = double (*)(double, double);
using Atan2Float = float (*)(float, float);
using HyperbolicDouble = double (*)(double);
using HyperbolicFloat = float (*)(float);
using SinCosDouble = void (*)(double, double*, double*);
using SinCosFloat = void (*)(float, float*, float*);

static_assert(sizeof(long) == 8 && sizeof(long long) == 8,
              "the libm thunk profile requires the x86-64/wasm64 Linux integer ABI");

template<>
struct fex_gen_config<static_cast<FabsDouble>(&::fabs)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fabsf> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<CopySignDouble>(&::copysign)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::copysignf> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<MinMaxDouble>(&::fmin)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<MinMaxDouble>(&::fmax)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fminf> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<&::fmaxf> : fexgen::custom_host_impl {};

template<>
struct fex_gen_config<static_cast<BinaryDoubleMath>(&::fdim)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryFloatMath>(&::fdimf)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryDoubleMath>(&::fmod)> : fexgen::custom_host_impl,
                                                                 fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryFloatMath>(&::fmodf)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryDoubleMath>(&::remainder)> : fexgen::custom_host_impl,
                                                                     fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryFloatMath>(&::remainderf)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<FmaDouble>(&::fma)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<FmaFloat>(&::fmaf)> : fexgen::custom_host_impl,
                                                        fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogDouble>(&::log1p)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::log1pf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<NextAfterDouble>(&::nextafter)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<NextAfterFloat>(&::nextafterf)> : fexgen::custom_host_impl,
                                                                   fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<RemquoDouble>(&::remquo)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<RemquoDouble>(&::remquo), 2, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<RemquoFloat>(&::remquof)> : fexgen::custom_host_impl,
                                                              fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<RemquoFloat>(&::remquof), 2, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<ModfDouble>(&::modf)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<ModfDouble>(&::modf), 1, double*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<ModfFloat>(&::modff)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<ModfFloat>(&::modff), 1, float*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<FrexpDouble>(&::frexp)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<FrexpDouble>(&::frexp), 1, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<FrexpFloat>(&::frexpf)> : fexgen::custom_host_impl {};

template<>
struct fex_gen_param<static_cast<FrexpFloat>(&::frexpf), 1, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<LgammaDouble>(&::lgamma_r)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<LgammaDouble>(&::lgamma_r), 1, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<LgammaFloat>(&::lgammaf_r)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<LgammaFloat>(&::lgammaf_r), 1, int*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<TgammaDouble>(&::tgamma)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::tgammaf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

// The public guest wrappers handle NaNs and Y domain/pole exceptions before
// entering the generated errno-preserving scalar bridge.
extern "C" {
double FEXWasmJ0Bridge(double);
float FEXWasmJ0fBridge(float);
double FEXWasmJ1Bridge(double);
float FEXWasmJ1fBridge(float);
double FEXWasmJnBridge(int32_t, double);
float FEXWasmJnfBridge(int32_t, float);
double FEXWasmY0Bridge(double);
float FEXWasmY0fBridge(float);
double FEXWasmY1Bridge(double);
float FEXWasmY1fBridge(float);
double FEXWasmYnBridge(int32_t, double);
float FEXWasmYnfBridge(int32_t, float);
}

template<>
struct fex_gen_config<&FEXWasmJ0Bridge> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&FEXWasmJ0fBridge> : fexgen::custom_host_impl {};
template<>
struct fex_gen_config<&FEXWasmJ1Bridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmJ1fBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmJnBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmJnfBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmY0Bridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmY0fBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmY1Bridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmY1fBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmYnBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};
template<>
struct fex_gen_config<&FEXWasmYnfBridge> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<SqrtDouble>(&::sqrt)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::sqrtf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<SqrtDouble>(&::cbrt)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::cbrtf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogDouble>(&::log)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::logf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogDouble>(&::log10)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::log10f> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogDouble>(&::log2)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::log2f> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogbDouble>(&::logb)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LogbFloat>(&::logbf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ILogbDouble>(&::ilogb)> : fexgen::custom_host_impl,
                                                            fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ILogbFloat>(&::ilogbf)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ScaleDouble>(&::ldexp)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::ldexpf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ScaleDouble>(&::scalbn)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ScaleFloat>(&::scalbnf)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ScaleLongDouble>(&::scalbln)> : fexgen::custom_host_impl,
                                                                  fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ScaleLongFloat>(&::scalblnf)> : fexgen::custom_host_impl,
                                                                 fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ExpDouble>(&::exp)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::expf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ExpDouble>(&::exp10)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::exp10f> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ExpDouble>(&::exp2)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::exp2f> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ErfDouble>(&::erf)> : fexgen::custom_host_impl,
                                                        fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ErfFloat>(&::erff)> : fexgen::custom_host_impl,
                                                        fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ErfDouble>(&::erfc)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ErfFloat>(&::erfcf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<ExpDouble>(&::expm1)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::expm1f> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryDoubleMath>(&::hypot)> : fexgen::custom_host_impl,
                                                                 fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<BinaryFloatMath>(&::hypotf)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<PowDouble>(&::pow)> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<&::powf> : fexgen::custom_host_impl, fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::sin)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::cos)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::tan)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::sinf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::cosf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::tanf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundDouble>(&::floor)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundFloat>(&::floorf)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundDouble>(&::ceil)> : fexgen::custom_host_impl,
                                                                   fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundFloat>(&::ceilf)> : fexgen::custom_host_impl,
                                                                   fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundDouble>(&::trunc)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundFloat>(&::truncf)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundDouble>(&::round)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<IntegralRoundFloat>(&::roundf)> : fexgen::custom_host_impl,
                                                                    fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LRoundDouble>(&::lround)> : fexgen::custom_host_impl,
                                                              fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LRoundFloat>(&::lroundf)> : fexgen::custom_host_impl,
                                                             fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LLRoundDouble>(&::llround)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<LLRoundFloat>(&::llroundf)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<AtanDouble>(&::atan)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<AtanFloat>(&::atanf)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<Atan2Double>(&::atan2)> : fexgen::custom_host_impl,
                                                            fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<Atan2Float>(&::atan2f)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::asin)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::asinf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::acos)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::acosf)> : fexgen::custom_host_impl,
                                                         fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::asinh)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::asinhf)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::acosh)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::acoshf)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigDouble>(&::atanh)> : fexgen::custom_host_impl,
                                                           fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<TrigFloat>(&::atanhf)> : fexgen::custom_host_impl,
                                                          fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicDouble>(&::sinh)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicFloat>(&::sinhf)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicDouble>(&::cosh)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicFloat>(&::coshf)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicDouble>(&::tanh)> : fexgen::custom_host_impl,
                                                                fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<HyperbolicFloat>(&::tanhf)> : fexgen::custom_host_impl,
                                                               fexgen::propagate_errno {};

template<>
struct fex_gen_config<static_cast<SinCosDouble>(&::sincos)> : fexgen::custom_host_impl,
                                                              fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<SinCosDouble>(&::sincos), 1, double*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<SinCosDouble>(&::sincos), 2, double*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_config<static_cast<SinCosFloat>(&::sincosf)> : fexgen::custom_host_impl,
                                                             fexgen::propagate_errno {};

template<>
struct fex_gen_param<static_cast<SinCosFloat>(&::sincosf), 1, float*> : fexgen::ptr_passthrough {};

template<>
struct fex_gen_param<static_cast<SinCosFloat>(&::sincosf), 2, float*> : fexgen::ptr_passthrough {};
