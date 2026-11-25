// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static void require(int result, const char* stage) {
  if (!result) {
    fprintf(stderr, "deflate header: %s\n", stage);
    exit(1);
  }
}

static unsigned char input[] = "gzip header snapshot and copy";
static unsigned char extra[] = {0x42, 0x43, 0x02, 0x00, 0x11, 0x22};
static unsigned char name[] = "original.bin";
static unsigned char comment[] = "original gzip comment";
static unsigned char second_name[] = "replacement.bin";

static size_t compress_stream(z_stream* stream, unsigned char* output, unsigned capacity) {
  stream->next_in = input;
  stream->avail_in = sizeof(input);
  stream->next_out = output;
  stream->avail_out = capacity;
  require(deflate(stream, Z_FINISH) == Z_STREAM_END, "finish compressed stream");
  require(stream->avail_in == 0, "consume payload");
  return capacity - stream->avail_out;
}

static void verify_payload(unsigned char* encoded, size_t size) {
  unsigned char decoded[128];
  z_stream stream = {0};
  require(inflateInit2(&stream, 31) == Z_OK, "init gzip decoder");
  stream.next_in = encoded;
  stream.avail_in = (unsigned)size;
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  require(inflate(&stream, Z_FINISH) == Z_STREAM_END, "decompress emitted member");
  require(stream.total_out == sizeof(input) && memcmp(decoded, input, sizeof(input)) == 0,
          "round-trip payload");
  require(inflateEnd(&stream) == Z_OK, "end gzip decoder");
}

int main(void) {
  gz_header original = {
    .text = 1,
    .time = 0x12345678deadbeefUL,
    .xflags = 0xab,
    .os = 13,
    .extra = extra,
    .extra_len = sizeof(extra),
    .name = name,
    .comment = comment,
    .hcrc = 1,
  };
  gz_header replacement = { .name = second_name, .os = 7 };
  z_stream plain = {0};
  require(deflateSetHeader(NULL, &original) == Z_STREAM_ERROR, "reject null stream");
  require(deflateInit(&plain, Z_BEST_SPEED) == Z_OK, "init zlib stream");
  require(deflateSetHeader(&plain, &original) == Z_STREAM_ERROR, "reject non-gzip wrapper");
  require(deflateSetHeader(&plain, NULL) == Z_STREAM_ERROR, "reject non-gzip clearing");
  require(deflateEnd(&plain) == Z_OK, "end zlib stream");

  z_stream source = {0};
  require(deflateInit2(&source, Z_BEST_SPEED, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY) == Z_OK,
          "init gzip stream");
  require(deflateSetHeader(&source, &original) == Z_OK, "set gzip header");
  z_stream copy = {0};
  require(deflateCopy(&copy, &source) == Z_OK, "copy gzip stream");
  require(deflateSetHeader(&source, &replacement) == Z_OK, "replace source header");
  unsigned char encoded[512];
  const size_t changed_size = compress_stream(&source, encoded, sizeof(encoded));
  require(encoded[3] == 8 && encoded[9] == 7 &&
          memcmp(encoded + 10, second_name, sizeof(second_name)) == 0, "replacement header");
  verify_payload(encoded, changed_size);
  require(deflateEnd(&source) == Z_OK, "end source before using copied header");

  const size_t original_size = compress_stream(&copy, encoded, sizeof(encoded));
  static const unsigned char expected_fixed[] = {
    0x1f, 0x8b, 0x08, 0x1f, 0xef, 0xbe, 0xad, 0xde, 0x04, 0x0d,
    sizeof(extra), 0,
  };
  size_t position = sizeof(expected_fixed);
  require(memcmp(encoded, expected_fixed, position) == 0, "fixed gzip header bytes");
  require(memcmp(encoded + position, extra, sizeof(extra)) == 0, "extra field");
  position += sizeof(extra);
  require(memcmp(encoded + position, name, sizeof(name)) == 0, "name field");
  position += sizeof(name);
  require(memcmp(encoded + position, comment, sizeof(comment)) == 0, "comment field");
  position += sizeof(comment);
  const unsigned header_crc = (unsigned)crc32(0, encoded, (uInt)position);
  require(encoded[position] == (header_crc & 255) &&
          encoded[position + 1] == ((header_crc >> 8) & 255), "header CRC");
  verify_payload(encoded, original_size);

  require(deflateReset(&copy) == Z_OK, "reset copied stream");
  unsigned char replay[512];
  const size_t replay_size = compress_stream(&copy, replay, sizeof(replay));
  require(replay_size == original_size && memcmp(replay, encoded, replay_size) == 0,
          "pinned reset retains the original header");

  require(deflateReset(&copy) == Z_OK, "reset copied stream before clearing");
  require(deflateSetHeader(&copy, NULL) == Z_OK, "clear gzip header");
  const size_t cleared_size = compress_stream(&copy, replay, sizeof(replay));
  require(replay[3] == 0 && replay[4] == 0 && replay[5] == 0 &&
          replay[6] == 0 && replay[7] == 0, "cleared header uses default flags and time");
  verify_payload(replay, cleared_size);
  require(deflateEnd(&copy) == Z_OK, "end copied stream");
  puts("LIBZ_DEFLATE_HEADER_OK");
  return 7;
}
