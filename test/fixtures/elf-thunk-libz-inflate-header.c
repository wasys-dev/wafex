// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* A gzip member containing "verified gzip payload", with all header fields. */
static unsigned char full[] = {
  0x1f, 0x8b, 0x08, 0x1f, 0x98, 0xba, 0xdc, 0xfe, 0x02, 0x03,
  0x04, 0x00, 'a', 'b', 'c', 'd',
  'f', 'i', 'l', 'e', '.', 'b', 'i', 'n', 0,
  's', 'a', 'm', 'p', 'l', 'e', '-', 'c', 'o', 'm', 'm', 'e', 'n', 't', 0,
  0x93, 0x25,
  0x2b, 0x4b, 0x2d, 0xca, 0x4c, 0xcb, 0x4c, 0x4d, 0x51, 0x48,
  0xaf, 0xca, 0x2c, 0x50, 0x28, 0x48, 0xac, 0xcc, 0xc9, 0x4f,
  0x4c, 0x01, 0x00, 0xa2, 0x8a, 0xb5, 0x54, 0x15, 0x00, 0x00, 0x00,
};

static const char payload[] = "verified gzip payload";
enum { HEADER_END = 42, BEFORE_NAME_END = 18 };

struct result {
  gz_header header;
  unsigned char extra[8];
  unsigned char name[16];
  unsigned char comment[20];
};

static void require(int result, const char* stage) {
  if (!result) {
    fprintf(stderr, "inflate header: %s\n", stage);
    exit(1);
  }
}

static void prepare(struct result* result) {
  memset(result, 0x5a, sizeof(*result));
  result->header.extra = result->extra;
  result->header.extra_max = 2;
  result->header.name = result->name;
  result->header.name_max = 4;
  result->header.comment = result->comment;
  result->header.comm_max = sizeof(result->comment);
}

static int feed(z_stream* stream, unsigned char* bytes, unsigned count) {
  stream->next_in = bytes;
  stream->avail_in = count;
  return inflate(stream, Z_NO_FLUSH);
}

static void verify_payload(const z_stream* stream, const unsigned char* decoded) {
  require(stream->total_out == sizeof(payload) - 1 &&
          memcmp(decoded, payload, sizeof(payload) - 1) == 0, "decompressed payload");
}

static void verify_full(const struct result* result, int hcrc_valid) {
  const gz_header* header = &result->header;
  require(header->text == 1 && header->time == 0xfedcba98UL &&
          header->xflags == 2 && header->os == 3 && header->extra_len == 4, "fixed gzip metadata");
  require(header->extra == result->extra && header->name == result->name &&
          header->comment == result->comment, "retain buffer addresses");
  require(memcmp(result->extra, "abZ", 3) == 0 && memcmp(result->name, "fileZ", 5) == 0 &&
          memcmp(result->comment, "sample-comment\0Z", 16) == 0, "truncate without overrun");
  require(hcrc_valid ? header->hcrc == 1 && header->done == 1
                    : header->hcrc == 0x5a5a5a5a && header->done == 0, "header CRC publication");
}

int main(void) {
  z_stream stream = {0};
  struct result result;
  unsigned char decoded[64];
  prepare(&result);
  require(inflateInit2(&stream, 47) == Z_OK, "initialize gzip/zlib decoder");
  require(inflateGetHeader(&stream, &result.header) == Z_OK &&
          result.header.done == 0 && result.header.os == 0x5a5a5a5a, "register header");
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  for (unsigned i = 0; i < BEFORE_NAME_END; ++i) {
    require(feed(&stream, full + i, 1) == Z_OK, "feed partial gzip envelope");
    require(result.header.done == 0, "partial header remains incomplete");
    if (i == 2 || i == 3) {
      require(result.header.text == (i == 2 ? 0x5a5a5a5a : 1), "text awaits complete flags");
    }
    if (i == 10 || i == 11) {
      require(result.header.extra_len == (i == 10 ? 0x5a5a5a5aU : 4U), "split extra length");
    }
  }
  require(memcmp(result.name, "fiZ", 3) == 0, "partial name is visible before completion");
  z_stream copy = {0};
  require(inflateCopy(&copy, &stream) == Z_OK, "copy while collecting name");
  require(inflateResetKeep(&stream) == Z_OK && inflateEnd(&stream) == Z_OK, "reset and end source");
  require(feed(&copy, full + BEFORE_NAME_END, sizeof(full) - BEFORE_NAME_END) == Z_STREAM_END,
          "finish copied envelope and payload in one call");
  verify_payload(&copy, decoded);
  verify_full(&result, 1);
  require(inflateReset(&copy) == Z_OK, "reset copied stream");
  result.header.done = 23;
  copy.next_out = decoded;
  copy.avail_out = sizeof(decoded);
  require(feed(&copy, full, sizeof(full)) == Z_STREAM_END &&
          result.header.done == 23, "reset detaches previous output");
  require(inflateEnd(&copy) == Z_OK, "end copied stream");

  unsigned char changed[sizeof(full)];
  memcpy(changed, full, sizeof(full));
  changed[HEADER_END - 1] ^= 1;
  stream = (z_stream){0};
  prepare(&result);
  require(inflateInit2(&stream, 47) == Z_OK && inflateGetHeader(&stream, &result.header) == Z_OK,
          "register header for corrupt CRC");
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  require(feed(&stream, changed, sizeof(changed)) == Z_DATA_ERROR && stream.avail_in == sizeof(changed) - HEADER_END &&
          stream.total_out == 0 && stream.msg && strcmp(stream.msg, "header crc mismatch") == 0,
          "bad header CRC leaves payload unread");
  verify_full(&result, 0);

  memcpy(changed, full, 10);
  changed[3] = 28;
  memset(changed + 10, 0, 4);
  memcpy(changed + 14, full + HEADER_END, sizeof(full) - HEADER_END);
  prepare(&result);
  require(inflateReset2(&stream, 47) == Z_OK && inflateGetHeader(&stream, &result.header) == Z_OK,
          "register empty optional fields");
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  require(feed(&stream, changed, 14 + sizeof(full) - HEADER_END) == Z_STREAM_END, "decode empty fields");
  require(result.header.done == 1 && result.header.hcrc == 0 && result.header.extra_len == 0 &&
          result.header.extra == result.extra && result.extra[0] == 'Z' &&
          result.name[0] == 0 && result.comment[0] == 0 &&
          result.name[1] == 'Z' && result.comment[1] == 'Z', "empty fields write exact lengths");
  verify_payload(&stream, decoded);

  changed[3] = 0;
  memcpy(changed + 10, full + HEADER_END, sizeof(full) - HEADER_END);
  prepare(&result);
  require(inflateReset(&stream) == Z_OK && inflateGetHeader(&stream, &result.header) == Z_OK, "register absent fields");
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  require(feed(&stream, changed, 10 + sizeof(full) - HEADER_END) == Z_STREAM_END, "decode absent fields");
  require(!result.header.extra && !result.header.name && !result.header.comment &&
          result.header.extra_len == 0x5a5a5a5aU && result.header.done == 1, "absent fields clear only pointers");

  uLongf size = sizeof(changed);
  require(compress2(changed, &size, (const unsigned char*)payload, sizeof(payload) - 1, 6) == Z_OK,
          "encode zlib wrapper");
  prepare(&result);
  require(inflateReset(&stream) == Z_OK && inflateGetHeader(&stream, &result.header) == Z_OK, "register for zlib wrapper");
  stream.next_out = decoded;
  stream.avail_out = sizeof(decoded);
  require(feed(&stream, changed, size) == Z_STREAM_END, "decode zlib wrapper");
  require(result.header.done == -1 && result.header.os == 0x5a5a5a5a && result.header.name == result.name,
          "zlib wrapper reports no gzip header");
  verify_payload(&stream, decoded);
  require(inflateEnd(&stream) == Z_OK, "end decoder");
  puts("LIBZ_INFLATE_HEADER_OK");
  return 7;
}
