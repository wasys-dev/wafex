// SPDX-License-Identifier: MIT
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

void RequireTrue(bool Cond, const char* Expr, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", Line, Expr);
    std::exit(1);
  }
}

#define REQUIRE(expr) RequireTrue((expr), #expr, __LINE__)

template<typename T>
__attribute__((noinline)) T EmulateNativeFnmsub(T A, T B, T C) {
  constexpr T NegZero = -T {0};
  return (NegZero - C) - (A * B);
}

#if defined(__x86_64__) && defined(__FMA__)
__attribute__((noinline)) float HardwareFnmsub32(float A, float B, float C) {
  float R = A;
  __asm__ volatile("vfnmsub213ss %2, %1, %0" : "+x"(R) : "x"(B), "x"(C));
  return R;
}

__attribute__((noinline)) double HardwareFnmsub64(double A, double B, double C) {
  double R = A;
  __asm__ volatile("vfnmsub213sd %2, %1, %0" : "+x"(R) : "x"(B), "x"(C));
  return R;
}
#endif

} // namespace

int main() {
  const float Z32[2] {+0.0f, -0.0f};
  const double Z64[2] {+0.0, -0.0};

  for (float A : Z32) {
    for (float B : Z32) {
      for (float C : Z32) {
        const uint32_t Got = std::bit_cast<uint32_t>(EmulateNativeFnmsub(A, B, C));
        const uint32_t Ref = std::bit_cast<uint32_t>(std::fma(-A, B, -C));
        REQUIRE(Got == Ref);
#if defined(__x86_64__) && defined(__FMA__)
        REQUIRE(Got == std::bit_cast<uint32_t>(HardwareFnmsub32(A, B, C)));
#endif
      }
    }
  }

  for (double A : Z64) {
    for (double B : Z64) {
      for (double C : Z64) {
        const uint64_t Got = std::bit_cast<uint64_t>(EmulateNativeFnmsub(A, B, C));
        const uint64_t Ref = std::bit_cast<uint64_t>(std::fma(-A, B, -C));
        REQUIRE(Got == Ref);
#if defined(__x86_64__) && defined(__FMA__)
        REQUIRE(Got == std::bit_cast<uint64_t>(HardwareFnmsub64(A, B, C)));
#endif
      }
    }
  }

  REQUIRE(EmulateNativeFnmsub(2.0f, 3.0f, 4.0f) == -10.0f);
  REQUIRE(EmulateNativeFnmsub(2.0, 3.0, 4.0) == -10.0);

  std::printf("PASS FusedPackedSignZero cases=18\n");
  return 0;
}
