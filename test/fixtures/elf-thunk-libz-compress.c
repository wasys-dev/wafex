// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

int main(void) {
  static const Bytef input[] = "a repeated input, a repeated input, a repeated input";
  const uLong input_size = sizeof(input) - 1;
  Bytef compressed[128], reference[128], restored[sizeof(input)];
  uLongf compressed_size = sizeof(compressed);
  uLongf reference_size = sizeof(reference);
  uLongf restored_size = sizeof(restored);

  errno = EDOM;
  if (compress(compressed, &compressed_size, input, input_size) != Z_OK || errno != EDOM ||
      compress2(reference, &reference_size, input, input_size, Z_DEFAULT_COMPRESSION) != Z_OK ||
      compressed_size != reference_size || memcmp(compressed, reference, compressed_size) != 0)
    return 1;
  if (uncompress(restored, &restored_size, compressed, compressed_size) != Z_OK ||
      restored_size != input_size || memcmp(restored, input, restored_size) != 0)
    return 2;

  compressed[0] = 0xff;
  compressed[1] = 0xff;
  compressed_size = 1;
  errno = ERANGE;
  if (compress(compressed, &compressed_size, input, input_size) != Z_BUF_ERROR || errno != ERANGE ||
      compressed_size != 1 || compressed[0] != reference[0] || compressed[1] != 0xff)
    return 3;

  compressed_size = sizeof(compressed);
  restored_size = sizeof(restored);
  errno = EAGAIN;
  if (compress(compressed, &compressed_size, Z_NULL, 0) != Z_OK || errno != EAGAIN ||
      compressed_size == 0 || uncompress(restored, &restored_size, compressed, compressed_size) != Z_OK || restored_size != 0)
    return 4;

  puts("X86_LIBZ_COMPRESS_OK");
  return 0;
}
