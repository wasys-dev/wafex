/* SPDX-License-Identifier: MIT */
#include <inttypes.h>
#include <stdio.h>
struct __attribute__((packed)) ext80 { uint64_t significand; uint16_t exponent; };
int main(void)
{
	const uint64_t bit = UINT64_C(1) << 63;
	const struct ext80 values[] = {
		{0, 0x8000}, {1, 0}, {bit, 0xbfff}, {bit, 0x7fff}, {bit, 0xffff},
		{bit | (bit >> 1) | 5, 0x7fff}, {bit | 9, 0xffff},
		{bit >> 1, 0x3fff}, {1, 0x7fff},
	};
	for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
		for (unsigned j = 0; j < sizeof(values) / sizeof(values[0]); ++j) {
			struct ext80 result;
			uint16_t status;
			__asm__ volatile("fnclex\n\tfldt %3\n\tfldt %2\n\tfscale\n\tfnstsw %1\n\tfstpt %0\n\tfstp %%st(0)"
			                 : "=m"(result), "=a"(status)
			                 : "m"(values[i]), "m"(values[j]) : "st", "st(1)");
			printf("%u%u %04x %016" PRIx64 " %02x\n", i, j,
			       (unsigned)result.exponent, result.significand, (unsigned)(status & 0x3f));
		}
	}
	return 0;
}
