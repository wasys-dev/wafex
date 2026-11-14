// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

static const unsigned char input[] =
  "uncompress2 reports consumed input, including trailing data: "
  "zlib zlib zlib\0binary\xfftail";

static int fail(unsigned code) {
  return (int)(40 + code);
}

int main(void) {
  unsigned char compressed[512];
  unsigned char padded[516];
  unsigned char output[sizeof(input) + 16];
  unsigned char alias_output[32];
  struct {
    uint64_t before;
    uLong value;
    uint64_t after;
  } source_guard = {0x1122334455667788ULL, 0, 0x8877665544332211ULL};
  struct {
    uint64_t before;
    uLongf value;
    uint64_t after;
  } output_guard = {0x123456789abcdef0ULL, sizeof(output), 0x0fedcba987654321ULL};

  uLongf compressed_size = sizeof(compressed);
  int result = compress2(compressed, &compressed_size, input, sizeof(input), Z_BEST_COMPRESSION);
  if (result != Z_OK || compressed_size == 0 || compressed_size + 2 > sizeof(padded)) return fail(1);
  memcpy(padded, compressed, compressed_size);
  padded[compressed_size] = 0xde;
  padded[compressed_size + 1] = 0xad;

  memset(output, 0x5a, sizeof(output));
  source_guard.value = compressed_size + 2;
  result = uncompress2(output + 8, &output_guard.value, padded, &source_guard.value);
  if (result != Z_OK || source_guard.value != compressed_size || output_guard.value != sizeof(input)) return fail(2);
  if (memcmp(output + 8, input, sizeof(input)) != 0) return fail(3);
  if (output[7] != 0x5a || output[8 + sizeof(input)] != 0x5a) return fail(4);
  if (source_guard.before != 0x1122334455667788ULL || source_guard.after != 0x8877665544332211ULL ||
      output_guard.before != 0x123456789abcdef0ULL || output_guard.after != 0x0fedcba987654321ULL) return fail(5);

  // The two length pointers may alias. zlib reads sourceLen first, then its
  // final destLen write wins when the initial output capacity is nonzero.
  static const unsigned char small_input[] = "x";
  unsigned char small_compressed[64];
  uLongf small_compressed_size = sizeof(small_compressed);
  if (compress2(small_compressed, &small_compressed_size, small_input, sizeof(small_input), Z_BEST_COMPRESSION) != Z_OK) return fail(6);
  memset(alias_output, 0, sizeof(alias_output));
  uLong shared_length = small_compressed_size;
  result = uncompress2(alias_output, &shared_length, small_compressed, &shared_length);
  if (result != Z_OK || shared_length != sizeof(small_input) ||
      memcmp(alias_output, small_input, sizeof(small_input)) != 0) return fail(7);

  // NULL destination is checked by zlib before it reads the input pointer.
  // This invalid guest address must therefore not be snapshotted by the thunk.
  uLong null_output_source_length = compressed_size;
  uLongf null_output_length = sizeof(output);
  result = uncompress2(NULL, &null_output_length, (const Bytef*)(uintptr_t)1, &null_output_source_length);
  if (result != Z_STREAM_ERROR || null_output_length != 0 || null_output_source_length != 0) return fail(8);

  uLong null_input_source_length = compressed_size;
  uLongf null_input_output_length = sizeof(output);
  result = uncompress2(output, &null_input_output_length, NULL, &null_input_source_length);
  if (result != Z_STREAM_ERROR || null_input_output_length != 0 || null_input_source_length != 0) return fail(9);

  // With no output capacity zlib uses an internal one-byte buffer and leaves
  // destLen unchanged, while sourceLen still reports bytes consumed.
  uLong zero_capacity_source_length = compressed_size;
  uLongf zero_capacity_output_length = 0;
  result = uncompress2(NULL, &zero_capacity_output_length, compressed, &zero_capacity_source_length);
  if (result != Z_DATA_ERROR || zero_capacity_output_length != 0 || zero_capacity_source_length == 0) return fail(10);

  puts("LIBZ_UNCOMPRESS2_THUNK_OK");
  return 7;
}
