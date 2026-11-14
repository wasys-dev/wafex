// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

static const unsigned char input[] =
  "owned guest input: zlib zlib zlib zlib zlib zlib zlib zlib;\0binary\xfftail";

static int fail(unsigned code) {
  return (int)(20 + code);
}

int main(void) {
  unsigned char compressed[512];
  unsigned char output[sizeof(input) + 8];
  unsigned char damaged[512];
  unsigned char short_output[4];
  unsigned char short_compressed[8];
  struct {
    uint64_t before;
    uLongf value;
    uint64_t after;
  } length_guard = {0x1122334455667788ULL, sizeof(compressed), 0x8877665544332211ULL};

  if (compressBound(sizeof(input)) < sizeof(input)) return fail(1);
  memset(compressed, 0xa5, sizeof(compressed));
  int result = compress2(compressed, &length_guard.value, input, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_OK || length_guard.value == 0 || length_guard.value >= sizeof(compressed)) return fail(2);
  if (length_guard.before != 0x1122334455667788ULL || length_guard.after != 0x8877665544332211ULL) return fail(3);

  uLongf null_output_size = sizeof(compressed);
  result = compress2(NULL, &null_output_size, input, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_STREAM_ERROR || null_output_size != 0) return fail(13);

  uLongf null_input_size = sizeof(compressed);
  result = compress2(compressed, &null_input_size, NULL, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_STREAM_ERROR || null_input_size != 0) return fail(14);

  uLongf zero_output_size = 0;
  result = compress2(compressed, &zero_output_size, input, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_BUF_ERROR || zero_output_size != 0) return fail(15);

  memset(short_compressed, 0x39, sizeof(short_compressed));
  uLongf short_compressed_size = 4;
  result = compress2(short_compressed + 2, &short_compressed_size, input, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_BUF_ERROR || short_compressed_size > 4) return fail(11);
  if (short_compressed[1] != 0x39 || short_compressed[6] != 0x39) return fail(12);

  memset(output, 0x5a, sizeof(output));
  uLongf output_size = sizeof(input);
  result = uncompress(output + 4, &output_size, compressed, length_guard.value);
  if (result != Z_OK || output_size != sizeof(input) || memcmp(output + 4, input, sizeof(input)) != 0) return fail(4);
  if (output[0] != 0x5a || output[3] != 0x5a || output[sizeof(input) + 4] != 0x5a) return fail(5);

  uLongf null_output_capacity = sizeof(output);
  result = uncompress(NULL, &null_output_capacity, compressed, length_guard.value);
  if (result != Z_STREAM_ERROR || null_output_capacity != 0) return fail(16);

  uLongf null_input_capacity = sizeof(output);
  result = uncompress(output, &null_input_capacity, NULL, length_guard.value);
  if (result != Z_STREAM_ERROR || null_input_capacity != 0) return fail(17);

  uLongf zero_capacity = 0;
  result = uncompress(NULL, &zero_capacity, compressed, length_guard.value);
  if (result != Z_DATA_ERROR || zero_capacity != 0) return fail(18);

  memset(short_output, 0x6b, sizeof(short_output));
  uLongf short_size = sizeof(short_output);
  result = uncompress(short_output, &short_size, compressed, length_guard.value);
  if (result != Z_BUF_ERROR || short_size != sizeof(short_output)) return fail(6);
  if (short_output[0] == 0x6b || short_output[sizeof(short_output) - 1] == 0x6b) return fail(7);

  memcpy(damaged, compressed, length_guard.value);
  damaged[length_guard.value - 1] ^= 0x80;
  memset(output, 0x5a, sizeof(output));
  output_size = sizeof(input) + 4;
  result = uncompress(output + 4, &output_size, damaged, length_guard.value);
  if (result != Z_DATA_ERROR || output_size != sizeof(input)) return fail(8);
  if (memcmp(output + 4, input, sizeof(input)) != 0 || output[3] != 0x5a || output[sizeof(input) + 4] != 0x5a) return fail(9);

  uLongf invalid_level_size = sizeof(compressed);
  result = compress2(compressed, &invalid_level_size, (const Bytef*)(uintptr_t)1, 1, 10);
  if (result != Z_STREAM_ERROR || invalid_level_size != 0) return fail(10);

  puts("LIBZ_THUNK_OK");
  return 7;
}
