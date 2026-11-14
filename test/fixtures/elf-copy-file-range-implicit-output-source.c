// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-copy-file-range-implicit-output-source.c -o /tmp/elf-copy-file-range-implicit-output-source
 */
// Exercise copy_file_range source writeback with an implicit output offset.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PageSize = 4096 };

static int fail(const char* stage) {
  fprintf(stderr, "COPY_RANGE_NULL_OUTPUT_SOURCE_SYNC_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int read_equals(int fd, const char* expected, size_t length) {
  char bytes[64];
  if (length > sizeof(bytes) || pread(fd, bytes, length, 0) != (ssize_t)length) {
    return 0;
  }
  return memcmp(bytes, expected, length) == 0;
}

int main(void) {
  char source_path[] = "/tmp/fex-copy-null-source-XXXXXX";
  char destination_path[] = "/tmp/fex-copy-null-destination-XXXXXX";
  static const char Initial[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  int source = -1;
  int destination = -1;
  char* mapping = MAP_FAILED;
  const char* stage = "create source";
  int result = 1;

  source = mkstemp(source_path);
  if (source < 0) goto cleanup;
  if (write(source, Initial, sizeof(Initial) - 1) != (ssize_t)(sizeof(Initial) - 1)) {
    stage = "seed source";
    goto cleanup;
  }
  mapping = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_SHARED, source, 0);
  if (mapping == MAP_FAILED) {
    stage = "map source shared";
    goto cleanup;
  }
  destination = mkstemp(destination_path);
  if (destination < 0) {
    stage = "create unmapped destination";
    goto cleanup;
  }

  // The implicit-input transfer consumes the source OFD position. A dirty
  // byte outside the copied prefix checks that the source sync covers the
  // valid file, rather than just the requested copy length.
  mapping[5] = 'A';
  mapping[20] = 'Z';
  if (lseek(source, 0, SEEK_SET) != 0 || lseek(destination, 0, SEEK_SET) != 0) {
    stage = "seek before implicit-input copy";
    goto cleanup;
  }
  const ssize_t ImplicitCopy = copy_file_range(source, NULL, destination, NULL, 8, 0);
  if (ImplicitCopy != 8) {
    stage = "implicit-input implicit-output copy";
    if (ImplicitCopy >= 0) errno = EIO;
    goto cleanup;
  }
  if (lseek(source, 0, SEEK_CUR) != 8 || lseek(destination, 0, SEEK_CUR) != 8) {
    stage = "implicit offsets consumed once";
    errno = EIO;
    goto cleanup;
  }
  if (!read_equals(destination, "01234A67", 8)) {
    stage = "dirty implicit-input prefix copied";
    errno = EIO;
    goto cleanup;
  }
  char outside_prefix = 0;
  if (pread(source, &outside_prefix, 1, 20) != 1 || outside_prefix != 'Z') {
    stage = "whole-file dirty source writeback";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }

  // With an explicit source offset and implicit output offset, the source OFD
  // position stays unchanged while another dirty source byte is copied.
  mapping[13] = 'D';
  off_t input_offset = 12;
  if (lseek(destination, 0, SEEK_SET) != 0) {
    stage = "seek before explicit-input copy";
    goto cleanup;
  }
  const ssize_t ExplicitCopy = copy_file_range(source, &input_offset, destination, NULL, 5, 0);
  if (ExplicitCopy != 5 || input_offset != 17 || lseek(source, 0, SEEK_CUR) != 8 ||
      lseek(destination, 0, SEEK_CUR) != 5) {
    stage = "explicit-input implicit-output copy";
    if (ExplicitCopy >= 0) errno = EIO;
    goto cleanup;
  }
  if (!read_equals(destination, "cDefg", 5)) {
    stage = "dirty explicit-input prefix copied";
    errno = EIO;
    goto cleanup;
  }

  result = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (mapping != MAP_FAILED) (void)munmap(mapping, PageSize);
    if (destination >= 0) (void)close(destination);
    if (source >= 0) (void)close(source);
    (void)unlink(source_path);
    (void)unlink(destination_path);
    errno = saved_errno;
  }
  if (result != 0) return fail(stage != NULL ? stage : "unknown");
  puts("COPY_RANGE_NULL_OUTPUT_SOURCE_SYNC_OK");
  return 0;
}
