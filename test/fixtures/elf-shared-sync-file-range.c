// SPDX-License-Identifier: MIT
// Build with -DEXPECT_FEX for the extent checks specific to managed mappings.
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { page_size = 4096 };

static int fail(const char *stage) {
  fprintf(stderr, "sync_file_range %s, errno %d\n", stage, errno);
  return 1;
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 64;
  char path[4096];
  const int path_length = snprintf(path, sizeof path, "%s/fex-sync-file-range.XXXXXX", argv[1]);
  if (path_length < 0 || (size_t)path_length >= sizeof path)
    return fail("format sparse file path");
  const int fd = mkstemp(path);
  if (fd < 0 || unlink(path) != 0)
    return fail("create sparse file");

  const off_t first = 8 * page_size;
  // Exercise the high argument words on the i386 syscall path.
  const off_t selected = INT64_C(0x100000000) + first;
  const off_t tail = selected + 8 * page_size;
  const off_t size = tail + 200;
  if (ftruncate(fd, size) != 0)
    return fail("size sparse file");

  volatile unsigned char *left = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, first);
  volatile unsigned char *middle = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, selected);
  volatile unsigned char *right = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, tail);
  if (left == MAP_FAILED || middle == MAP_FAILED || right == MAP_FAILED)
    return fail("map sparse pages");
  if (lseek(fd, 0, SEEK_DATA) != -1 || errno != ENXIO)
    return fail("initial file must be sparse");
  left[17] = 0x31;
  middle[17] = 0x51;
  right[17] = 0x71;
  right[300] = 0xA1;

  if (sync_file_range(-1, -1, -1, ~0U) != -1 || errno != EBADF ||
      sync_file_range(fd, -1, 1, SYNC_FILE_RANGE_WRITE) != -1 || errno != EINVAL ||
      sync_file_range(fd, INT64_MAX - 1, 2, SYNC_FILE_RANGE_WRITE) != -1 || errno != EINVAL ||
      sync_file_range(fd, 0, 0, ~0U) != -1 || errno != EINVAL)
    return fail("argument ordering");
  if (sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WAIT_AFTER) != 0)
    return fail("wait without write");
#ifdef EXPECT_FEX
  if (lseek(fd, 0, SEEK_DATA) != -1 || errno != ENXIO)
    return fail("wait submitted mapped writes");
#endif

  if (sync_file_range(fd, selected + 251, 1, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER) != 0)
    return fail("write selected page");
  // Verify host-file visibility before any read or munmap can write back.
  if (lseek(fd, selected, SEEK_DATA) != selected)
    return fail("selected page absent");
#ifdef EXPECT_FEX
  if (lseek(fd, 0, SEEK_DATA) != selected || lseek(fd, tail, SEEK_DATA) != -1 || errno != ENXIO)
    return fail("write touched another page");
#endif

  if (sync_file_range(fd, tail + 19, 0, SYNC_FILE_RANGE_WRITE) != 0 || lseek(fd, tail, SEEK_DATA) != tail)
    return fail("write through EOF");
  struct stat status;
  if (fstat(fd, &status) != 0 || status.st_size != size)
    return fail("write past EOF");
  unsigned char byte;
  if (pread(fd, &byte, 1, selected + 17) != 1 || byte != 0x51 ||
      pread(fd, &byte, 1, tail + 17) != 1 || byte != 0x71)
    return fail("staged data mismatch");

  if (munmap((void *)left, page_size) != 0 || munmap((void *)middle, page_size) != 0 ||
      munmap((void *)right, page_size) != 0 || close(fd) != 0)
    return fail("cleanup");
  puts("X86_SYNC_FILE_RANGE_WRITE_OK");
  return 7;
}
