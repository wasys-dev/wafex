// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <zlib.h>

int main(void) {
  static const unsigned char input[] = "123456789";
  errno = EDOM;
  const z_crc_t *table = get_crc_table();
  if (!table || table != get_crc_table() || errno != EDOM) {
    return 1;
  }

  uint32_t crc = UINT32_MAX;
  for (unsigned i = 0; i < sizeof(input) - 1; ++i) {
    crc = (crc >> 8) ^ table[(crc ^ input[i]) & 0xff];
  }
  if ((crc ^ UINT32_MAX) != UINT32_C(0xcbf43926)) {
    return 2;
  }
  puts("ZLIB_GUEST_CRC_TABLE_OK");
  return 0;
}
