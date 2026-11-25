// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { WINDOW = 32768, PAYLOAD = 2 * WINDOW + 173, TAIL = 13, CHUNK = 1739 };
static unsigned char decoded[PAYLOAD], encoded[PAYLOAD + 128], window[WINDOW];

struct input {
  unsigned supplied, end, calls;
};

struct output {
  unsigned count, calls;
  int reject, mismatch;
};

struct allocator {
  unsigned allocations, frees;
};

static void require(int ok, const char* stage) {
  if (!ok) {
    fprintf(stderr, "inflateBack: %s\n", stage);
    exit(1);
  }
}

static unsigned back_input(void* opaque, z_const unsigned char** bytes) {
  struct input* input = opaque;
  ++input->calls;
  const unsigned left = input->end - input->supplied;
  const unsigned size = left < CHUNK ? left : CHUNK;
  *bytes = encoded + input->supplied;
  input->supplied += size;
  return size;
}

static int back_output(void* opaque, unsigned char* bytes, unsigned size) {
  struct output* output = opaque;
  ++output->calls;
  if (bytes != window || !size || size > WINDOW || size > sizeof(decoded) - output->count ||
      memcmp(bytes, decoded + output->count, size) != 0) {
    output->mismatch = 1;
    return 1;
  }
  output->count += size;
  return output->reject;
}

static void* back_allocate(void* opaque, unsigned count, unsigned size) {
  struct allocator* owner = opaque;
  void* result = calloc(count, size);
  if (result) {
    ++owner->allocations;
  }
  return result;
}

static void back_free(void* opaque, void* value) {
  struct allocator* owner = opaque;
  ++owner->frees;
  free(value);
}

int main(void) {
  uint32_t random = 1;
  for (unsigned i = 0; i < sizeof(decoded); ++i) {
    random = random * UINT32_C(1664525) + UINT32_C(1013904223);
    decoded[i] = (unsigned char)(random >> 24);
  }
  z_stream encoder = {0};
  require(deflateInit2(&encoder, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK, "init raw encoder");
  encoder.next_in = decoded;
  encoder.avail_in = sizeof(decoded);
  encoder.next_out = encoded;
  encoder.avail_out = sizeof(encoded) - TAIL;
  require(deflate(&encoder, Z_FINISH) == Z_STREAM_END, "create raw member");
  const unsigned member = (unsigned)encoder.total_out;
  require(deflateEnd(&encoder) == Z_OK, "end raw encoder");
  memset(encoded + member, 0x5a, TAIL);

  struct allocator owner = {0};
  z_stream stream = { .zalloc = back_allocate, .zfree = back_free, .opaque = &owner };
  require(inflateBackInit_(&stream, 15, window, "0", sizeof(stream)) == Z_VERSION_ERROR, "reject version");
  require(inflateBackInit(&stream, 7, window) == Z_STREAM_ERROR, "reject short window bits");
  require(inflateBackInit(&stream, 15, window) == Z_OK && owner.allocations == 1 && owner.frees == 0,
          "initialize caller window with custom allocator");
  struct internal_state* const state = stream.state;

  struct input input = { .supplied = 19, .end = member + TAIL };
  struct output output = {0};
  stream.next_in = encoded;
  stream.avail_in = input.supplied;
  require(inflateBack(&stream, back_input, &input, back_output, &output) == Z_STREAM_END,
          "decompress initial bytes and callback chunks");
  require(input.calls > 1 && output.calls == 3 && output.count == PAYLOAD && !output.mismatch,
          "write two full windows and the final partial window");
  require(stream.next_in == encoded + member && stream.avail_in == TAIL && !stream.msg && stream.state == state,
          "retain exact trailing input in the last chunk");

  input = (struct input){0};
  output = (struct output){0};
  stream.next_in = encoded;
  stream.avail_in = 19;
  require(inflateBack(&stream, back_input, &input, back_output, &output) == Z_BUF_ERROR,
          "input callback refusal returns buffer error");
  require(input.calls == 1 && output.calls == 1 && output.count > 0 && !output.mismatch &&
          !stream.next_in && !stream.avail_in, "input refusal clears next_in and emits partial window");

  input = (struct input){0};
  output = (struct output){ .reject = 17 };
  stream.next_in = encoded;
  stream.avail_in = member + TAIL;
  require(inflateBack(&stream, back_input, &input, back_output, &output) == Z_BUF_ERROR &&
          input.calls == 0 && output.calls == 1 && output.count == WINDOW && !output.mismatch,
          "output callback refusal returns buffer error");
  require(stream.next_in >= encoded && stream.next_in <= encoded + member &&
          stream.next_in + stream.avail_in == encoded + member + TAIL,
          "output refusal retains the original input buffer origin");

  unsigned char malformed[] = {7, 0xaa};
  output = (struct output){0};
  stream.next_in = malformed;
  stream.avail_in = sizeof(malformed);
  require(inflateBack(&stream, back_input, &input, back_output, &output) == Z_DATA_ERROR && stream.msg &&
          strcmp(stream.msg, "invalid block type") == 0 && stream.next_in == malformed + 1 &&
          stream.avail_in == 1 && output.calls == 0, "publish native raw decode error and unused input");

  require(inflateBackEnd(&stream) == Z_OK && !stream.state && owner.allocations == owner.frees,
          "release custom native state");
  require(inflateBackEnd(&stream) == Z_STREAM_ERROR, "reject repeated end");
  puts("LIBZ_INFLATE_BACK_OK");
  return 7;
}
