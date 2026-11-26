/* SPDX-License-Identifier: MIT */
#include <float.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

struct __attribute__((packed)) encoding {
	uint64_t significand;
	uint16_t sign_exponent;
};

_Static_assert(sizeof(long double) == 16 && LDBL_MANT_DIG == 64, "SysV x86-64 long double");
_Static_assert(sizeof(struct encoding) == 10, "x87 encoding");

int main(void)
{
	const struct {
		long double value, scale;
	} inputs[] = {
		{1.5L, 2.75L}, {-1.5L, -2.75L}, {-0.0L, 0x1p500L},
		{1.0L, LDBL_TRUE_MIN}, {LDBL_MIN, -1.0L}, {LDBL_TRUE_MIN, 63.0L},
		{LDBL_TRUE_MIN * 3, -1.0L}, {-LDBL_TRUE_MIN, -0x1p500L},
		{LDBL_MAX, 1.0L}, {-LDBL_MAX, 0x1p500L}, {LDBL_TRUE_MIN, 16445.0L},
		{LDBL_MAX, -16445.0L}, {0x1.0000000000000002p0L, -0.75L},
	};
	for (unsigned mode = 0; mode < 4; ++mode) {
		const uint16_t control = (uint16_t)(0x037f | (mode << 10));
		__asm__ volatile("fldcw %0" : : "m"(control));
		for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
			long double result;
			uint16_t status;
			__asm__ volatile("fnclex\n\tfldt %3\n\tfldt %2\n\tfscale\n\tfnstsw %1\n\tfstp %%st(1)"
			                 : "=t"(result), "=a"(status)
			                 : "m"(inputs[i].value), "m"(inputs[i].scale) : "st(1)");
			struct encoding raw;
			memcpy(&raw, &result, sizeof(raw));
			printf("%u %zu %04x %016" PRIx64 " %02x\n", mode, i,
			       (unsigned)raw.sign_exponent, raw.significand, (unsigned)(status & 0x3f));
		}
	}
	return 0;
}
