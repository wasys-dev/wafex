/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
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
		long double value;
		int exponent;
	} inputs[] = {
		{0x1.0000000000000002p0L, 2},
		{-0x1.0000000000000002p0L, -2},
		{-0.0L, 42}, {INFINITY, -42}, {NAN, 1},
		{LDBL_MIN, -1}, {LDBL_MIN, 1}, {LDBL_TRUE_MIN, 63},
		{LDBL_TRUE_MIN * 3, -1}, {-LDBL_TRUE_MIN, INT_MIN},
		{LDBL_MAX, 1}, {-LDBL_MAX, INT_MAX},
	};
	long double (*volatile ld)(long double, int) = ldexpl;
	long double (*volatile bn)(long double, int) = scalbnl;
	long double (*volatile bln)(long double, long) = scalblnl;
	const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
	for (size_t mode = 0; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
		if (fesetround(modes[mode])) return 1;
		for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
			for (unsigned api = 0; api < 3; ++api) {
				const int exponent = inputs[i].exponent;
				if (feclearexcept(FE_ALL_EXCEPT)) return 2;
				errno = EDOM;
				long double result;
				if (api == 0) {
					result = ld(inputs[i].value, exponent);
				} else if (api == 1) {
					result = bn(inputs[i].value, exponent);
				} else {
					const long wide = exponent == INT_MIN ? LONG_MIN : exponent == INT_MAX ? LONG_MAX : exponent;
					result = bln(inputs[i].value, wide);
				}
				int error = errno;
				int flags = fetestexcept(FE_ALL_EXCEPT);
				struct encoding raw;
				memcpy(&raw, &result, sizeof(raw));
				printf("%zu %zu %u %04x %016" PRIx64 " %x %d\n",
				       mode, i, api, (unsigned)raw.sign_exponent, raw.significand, flags, error);
			}
		}
	}
	return 0;
}
