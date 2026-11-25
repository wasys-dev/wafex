// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_DONTNEED_LOCKED
#define MADV_DONTNEED_LOCKED 24
#endif

static int fail(const char *stage) {
  fprintf(stderr, "MADV_DONTNEED_LOCKED: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int has_bytes(const unsigned char *address, size_t length, unsigned char value) {
  for (size_t i = 0; i < length; ++i) {
    if (address[i] != value) return 0;
  }
  return 1;
}

int main(void) {
  long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) return fail("read page size");
  size_t page = (size_t)page_size;
  unsigned char *area = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (area == MAP_FAILED) return fail("map three private anonymous pages");
  memset(area, 0xa1, page);
  memset(area + page, 0xb2, page);
  memset(area + 2 * page, 0xc3, page);

  if (madvise(area + page, 1, MADV_DONTNEED_LOCKED) != 0) {
#ifdef FEX_NATIVE_REFERENCE
    if (errno == EINVAL) {
      if (munmap(area, 3 * page) != 0) return fail("unmap unsupported native reference");
      puts("MADV_DONTNEED_LOCKED_NATIVE_UNSUPPORTED");
      return 77;
    }
#endif
    return fail("discard a nonlocked page");
  }
  if (!has_bytes(area, page, 0xa1) || !has_bytes(area + page, page, 0) ||
      !has_bytes(area + 2 * page, page, 0xc3))
    return fail("round the requested length and retain both adjacent pages");

  if (madvise(area + 1, page, MADV_DONTNEED_LOCKED) != -1 || errno != EINVAL ||
      !has_bytes(area, page, 0xa1))
    return fail("reject an unaligned address without altering its page");

  if (munmap(area + page, page) != 0) return fail("unmap the middle page");
  if (madvise(area, 3 * page, MADV_DONTNEED_LOCKED) != -1 || errno != ENOMEM ||
      !has_bytes(area, page, 0) || !has_bytes(area + 2 * page, page, 0))
    return fail("discard both mapped pages and report the unmapped hole");
  if (munmap(area, 3 * page) != 0) return fail("release the remaining mappings");
  puts("MADV_DONTNEED_LOCKED_OK");
  return 0;
}
