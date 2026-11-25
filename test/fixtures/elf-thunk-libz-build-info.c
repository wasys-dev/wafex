// SPDX-License-Identifier: MIT
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

int main(void) {
  errno = EDOM;
  const uLong flags = zlibCompileFlags();
  // x86-64 zlib uses a 32-bit uInt and 64-bit uLong, voidpf and z_off_t.
  if ((flags & 0xffUL) != 0xa9UL || zlibCompileFlags() != flags || errno != EDOM) {
    fprintf(stderr, "unexpected zlib compile flags: %#lx\n", flags);
    return 1;
  }
  static const struct {
    int code;
    const char* text;
  } expected[] = {
    {Z_NEED_DICT, "need dictionary"},
    {Z_STREAM_END, "stream end"},
    {Z_OK, ""},
    {Z_ERRNO, "file error"},
    {Z_STREAM_ERROR, "stream error"},
    {Z_DATA_ERROR, "data error"},
    {Z_MEM_ERROR, "insufficient memory"},
    {Z_BUF_ERROR, "buffer error"},
    {Z_VERSION_ERROR, "incompatible version"},
    {INT_MIN, ""},
    {INT_MAX, ""},
  };
  for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
    const char* text = zError(expected[i].code);
    if (!text || strcmp(text, expected[i].text) || text != zError(expected[i].code) || errno != EDOM) {
      fprintf(stderr, "unexpected zError result for %d\n", expected[i].code);
      return 2;
    }
  }
  printf("LIBZ_BUILD_INFO_OK flags=%#lx\n", flags);
  return 7;
}
