// SPDX-License-Identifier: MIT
#include <zlib.h>

int main() {
  char line[16]{};
  gzFile stream = gzdopen(-1, "rb");
  if (stream != nullptr) {
    (void)gzgets(stream, line, sizeof(line));
    (void)gzsetparams(stream, Z_DEFAULT_COMPRESSION, Z_DEFAULT_STRATEGY);
    (void)gzprintf(stream, "%s", line);
    (void)gzclose(stream);
  }
  return 0;
}
