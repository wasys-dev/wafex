/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <inttypes.h>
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
	const uint64_t integer = UINT64_C(1) << 63;
	const uint64_t quiet = UINT64_C(1) << 62;
	const struct encoding inputs[] = {
		{0, 0}, {1, 0}, {integer - 1, 0}, {integer, 1},
		{integer + 1, 1}, {UINT64_MAX, 0x3ffe}, {integer, 0x3fff},
		{integer + 1, 0x3fff}, {UINT64_MAX, 0x7ffe}, {integer, 0x7fff},
		{integer | quiet | 123, 0x7fff}, {integer | 123, 0x7fff},
		{integer, 0}, {UINT64_MAX, 0}, {0, 1}, {quiet, 1}, {1, 0x7fff},
	};
	long double (*volatile steps[])(long double) = {nextupl, nextdownl};
	const int modes[] = {FE_TONEAREST, FE_DOWNWARD};
	for (size_t mode = 0; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
		if (fesetround(modes[mode])) return 1;
		for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
			for (unsigned sign = 0; sign <= 1; ++sign) {
				struct encoding raw = inputs[i];
				raw.sign_exponent |= (uint16_t)(sign << 15);
				for (size_t direction = 0; direction < sizeof(steps) / sizeof(steps[0]); ++direction) {
					long double value = 0.0L;
					memcpy(&value, &raw, sizeof(raw));
					if (feclearexcept(FE_ALL_EXCEPT)) return 2;
					errno = EDOM;
					value = steps[direction](value);
					int error = errno;
					int flags = fetestexcept(FE_ALL_EXCEPT);
					struct encoding result;
					memcpy(&result, &value, sizeof(result));
					printf("%zu %zu %u %zu %04x %016" PRIx64 " %x %d\n",
					       mode, i, sign, direction, (unsigned)result.sign_exponent,
					       result.significand, flags, error);
				}
			}
		}
	}
	return 0;
}
