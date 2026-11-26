/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <stdio.h>

struct __attribute__((packed)) ext80 {
	uint64_t significand;
	uint16_t exponent;
};

static uint16_t status(struct ext80 left, struct ext80 right)
{
	uint16_t result;
	__asm__ volatile("fnclex\n\tfldt %2\n\tfldt %1\n\tfucompp\n\tfnstsw %0"
	                 : "=a"(result) : "m"(left), "m"(right) : "st", "st(1)", "cc");
	return result & 0x4541;
}

int main(void)
{
	const uint64_t integer = UINT64_C(1) << 63;
	const struct ext80 values[] = {
		{0, 0x3fff}, {1, 0x7fff}, {integer >> 1, 1},
		{integer, 0x3fff}, {integer, 0x4000}, {1, 0},
	};
	for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
		printf("%04x %04x\n", status(values[i], values[3]), status(values[3], values[i]));
	}
	return 0;
}
