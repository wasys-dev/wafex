// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <zlib.h>

static unsigned char checksum_input[10003];

static int fail(unsigned code) {
  return (int)(30 + code);
}

int main(void) {
  for (size_t i = 0; i < sizeof(checksum_input); ++i) {
    checksum_input[i] = (unsigned char)((i * 37u + (i >> 3)) & 0xffu);
  }

  const uInt input_size = (uInt)sizeof(checksum_input);
  if (crc32(0, checksum_input, input_size) != 0xa685479eUL) return fail(1);
  if (adler32(1, checksum_input, input_size) != 0x1f867583UL) return fail(2);
  if (crc32(0x12345678UL, checksum_input, input_size) != 0xc1acbff1UL) return fail(3);
  if (adler32(0x12345678UL, checksum_input, input_size) != 0x838ccbfaUL) return fail(4);

  // zlib defines NULL as the reset request, regardless of the supplied len.
  // The thunk must not try to snapshot or dereference a NULL guest pointer.
  if (crc32(0x12345678UL, NULL, input_size) != 0) return fail(5);
  if (adler32(0x12345678UL, NULL, input_size) != 1) return fail(6);

  // A non-NULL buffer and zero length preserve the existing checksum seed.
  if (crc32(0x12345678UL, checksum_input, 0) != 0x12345678UL) return fail(7);
  if (adler32(0x12345678UL, checksum_input, 0) != 0x12345678UL) return fail(8);

  if (crc32_z(0x12345678UL, checksum_input, sizeof(checksum_input)) != 0xc1acbff1UL) return fail(9);
  if (adler32_z(0x12345678UL, checksum_input, sizeof(checksum_input)) != 0x838ccbfaUL) return fail(10);
  const z_size_t large_size = UINT64_C(0x100000001);
  if (crc32_z(0x12345678UL, NULL, large_size) != 0) return fail(11);
  if (adler32_z(0x12345678UL, NULL, large_size) != 1) return fail(12);
  if (crc32_z(0x12345678UL, checksum_input, 0) != 0x12345678UL) return fail(13);
  if (adler32_z(0x12345678UL, checksum_input, 0) != 0x12345678UL) return fail(14);

  puts("LIBZ_CHECKSUM_THUNK_OK");
  return 7;
}
