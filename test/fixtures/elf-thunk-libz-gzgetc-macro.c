// SPDX-License-Identifier: MIT
// Compile with unmodified zlib 1.2.5.2 headers and link against libz.so.1.
// Check the resulting ELF relocates gzgetc_@ZLIB_1.2.5.2.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <zlib.h>

static int read_stream(const char *path) {
  gzFile reader = gzopen(path, "rb");
  if (!reader)
    return 4;

  int status = 0;
  int error = Z_OK;
  if (gztell(reader) != 0 || gzgetc(reader) != 'a' || gztell(reader) != 1 ||
      gzgetc(reader) != 0xff || gztell(reader) != 2)
    status = 5;
  else if (gzungetc('x', reader) != 'x' || gztell(reader) != 1 ||
           gzgetc(reader) != 'x' || gztell(reader) != 2 ||
           gzgetc(reader) != 'z' || gztell(reader) != 3)
    status = 6;
  else if (gzgetc(reader) != -1 || !gzeof(reader) || gztell(reader) != 3 ||
           !gzerror(reader, &error) || error != Z_OK)
    status = 7;

  if (gzclose(reader) != Z_OK && status == 0)
    status = 8;
  return status;
}

int main(void) {
  char path[] = "/tmp/fex-gzgetc-macro.XXXXXX";
  const int fd = mkstemp(path);
  if (fd < 0)
    return 1;
  gzFile writer = gzdopen(fd, "wb");
  if (!writer) {
    close(fd);
    unlink(path);
    return 2;
  }

  const unsigned char input[] = {'a', 0xff, 'z'};
  const int written = gzwrite(writer, input, sizeof(input));
  const int closed = gzclose(writer);
  const int status = written == sizeof(input) && closed == Z_OK ? read_stream(path) : 3;
  unlink(path);
  if (status != 0)
    return status;
  puts("X86_LIBZ_GZGETC_MACRO_OK");
  return 0;
}
