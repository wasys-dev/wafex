// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { PAYLOAD_SIZE = 2048 };

struct allocator {
  unsigned allocated;
  unsigned freed;
};

static void require(int condition, const char* stage) {
  if (!condition) {
    fprintf(stderr, "deflate reset keep: %s\n", stage);
    exit(1);
  }
}

static voidpf allocate(voidpf opaque, uInt items, uInt size) {
  struct allocator* count = opaque;
  void* result = calloc(items, size);
  if (result) {
    ++count->allocated;
  }
  return result;
}

static void deallocate(voidpf opaque, voidpf address) {
  struct allocator* count = opaque;
  ++count->freed;
  free(address);
}

static unsigned compress_raw(z_stream* stream, unsigned char* input, unsigned char* output, unsigned capacity) {
  stream->next_in = input;
  stream->avail_in = PAYLOAD_SIZE;
  stream->next_out = output;
  stream->avail_out = capacity;
  require(deflate(stream, Z_FINISH) == Z_STREAM_END && stream->avail_in == 0, "finish raw stream");
  require(stream->total_in == PAYLOAD_SIZE && stream->total_out == capacity - stream->avail_out,
          "fresh byte accounting");
  return capacity - stream->avail_out;
}

static void decode_raw(unsigned char* input, unsigned size, const unsigned char* dictionary,
                       unsigned length, const unsigned char* expected) {
  z_stream stream = {0};
  unsigned char output[PAYLOAD_SIZE + 1];
  require(inflateInit2(&stream, -15) == Z_OK, "initialize raw decoder");
  if (dictionary) {
    require(inflateSetDictionary(&stream, dictionary, length) == Z_OK, "restore raw decoder history");
  }
  stream.next_in = input;
  stream.avail_in = size;
  stream.next_out = output;
  stream.avail_out = sizeof(output);
  require(inflate(&stream, Z_FINISH) == Z_STREAM_END && stream.avail_in == 0 &&
          stream.total_out == PAYLOAD_SIZE && memcmp(expected, output, PAYLOAD_SIZE) == 0, "decode raw stream");
  require(inflateEnd(&stream) == Z_OK, "end raw decoder");
}

int main(void) {
  unsigned char payload[PAYLOAD_SIZE];
  uint32_t seed = 1;
  for (unsigned i = 0; i < sizeof(payload); ++i) {
    seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
    payload[i] = (unsigned char)(seed >> 24);
  }
  unsigned char encoded[PAYLOAD_SIZE + 64];
  unsigned char history[PAYLOAD_SIZE + 64];
  unsigned char retained[sizeof(history)];
  unsigned char preset[32];
  memset(preset, 0xa1, sizeof(preset));

  struct allocator count = {0};
  z_stream stream = { .zalloc = allocate, .zfree = deallocate, .opaque = &count };
  require(deflateResetKeep(NULL) == Z_STREAM_ERROR && deflateResetKeep(&stream) == Z_STREAM_ERROR,
          "reject absent state");
  require(deflateInit2(&stream, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK, "initialize raw deflater");
  require(count.allocated > 0 && count.freed == 0, "use requested allocator");
  struct internal_state* const state = stream.state;
  const unsigned allocations = count.allocated;

  uInt retained_length = 0;
  require(deflateSetDictionary(&stream, preset, sizeof(preset)) == Z_OK && deflateResetKeep(&stream) == Z_OK,
          "reset stream with preset dictionary");
  require(deflateGetDictionary(&stream, retained, &retained_length) == Z_OK &&
          retained_length == sizeof(preset) && memcmp(retained, preset, sizeof(preset)) == 0,
          "retain preset bytes before first deflate");

  unsigned size = compress_raw(&stream, payload, encoded, sizeof(encoded));
  decode_raw(encoded, size, preset, sizeof(preset), payload);
  uInt history_length = 0;
  require(deflateGetDictionary(&stream, history, &history_length) == Z_OK &&
          history_length == sizeof(preset) + sizeof(payload) &&
          memcmp(history, preset, sizeof(preset)) == 0 &&
          memcmp(history + sizeof(preset), payload, sizeof(payload)) == 0, "capture prior stream history");

  Bytef* const next_in = stream.next_in;
  Bytef* const next_out = stream.next_out;
  const uInt avail_out = stream.avail_out;
  stream.msg = (char*)"old diagnostic";
  require(deflateResetKeep(&stream) == Z_OK && stream.state == state && stream.zalloc == allocate &&
          stream.zfree == deallocate && stream.opaque == &count && count.allocated == allocations &&
          count.freed == 0, "retain state and allocator across keep reset");
  require(stream.total_in == 0 && stream.total_out == 0 && stream.msg == NULL &&
          stream.data_type == Z_UNKNOWN && stream.adler == 1 && stream.next_in == next_in &&
          stream.next_out == next_out && stream.avail_in == 0 && stream.avail_out == avail_out,
          "reset accounting and leave caller buffers in place");
  require(deflateGetDictionary(&stream, retained, &retained_length) == Z_OK &&
          retained_length == history_length && memcmp(retained, history, history_length) == 0,
          "retain previous raw stream history");
  require(deflatePrime(&stream, 3, 5) == Z_OK, "stage unfinished output bits");
  unsigned pending = 0;
  int bits = 0;
  require(deflatePending(&stream, &pending, &bits) == Z_OK && bits == 3, "find staged bits");
  require(deflateResetKeep(&stream) == Z_OK && deflatePending(&stream, &pending, &bits) == Z_OK &&
          pending == 0 && bits == 0, "discard pending output bits");

  const unsigned history_size = compress_raw(&stream, payload, encoded, sizeof(encoded));
  decode_raw(encoded, history_size, history, history_length, payload);
  require(deflateReset(&stream) == Z_OK && stream.state == state &&
          deflateGetDictionary(&stream, retained, &retained_length) == Z_OK && retained_length == 0,
          "ordinary reset clears history");
  size = compress_raw(&stream, payload, encoded, sizeof(encoded));
  require(history_size < size, "retained history is used by the next compression");
  decode_raw(encoded, size, NULL, 0, payload);

  require(deflateEnd(&stream) == Z_OK && count.freed == count.allocated &&
          deflateResetKeep(&stream) == Z_STREAM_ERROR, "close the allocator lifecycle");
  puts("LIBZ_DEFLATE_RESET_KEEP_OK");
  return 7;
}
