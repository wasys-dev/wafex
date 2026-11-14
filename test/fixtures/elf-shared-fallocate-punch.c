// SPDX-License-Identifier: MIT
// Verifies that a shared-file hole punch is visible through aliases and reads.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PAGE_SIZE_GUEST = 4096, FILE_SIZE = 3 * PAGE_SIZE_GUEST };

static int fail(const char* stage) {
  fprintf(stderr, "FALLOCATE_PUNCH_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int verify_partial_eof_tail(void) {
  char path[] = "/tmp/fex-fallocate-eof-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    return fail("eof-mkstemp");
  }
  if (unlink(path) != 0) {
    const int saved = errno;
    close(fd);
    errno = saved;
    return fail("eof-unlink");
  }

  int result = 1;
  const char* stage = "eof-unknown";
  int saved_errno = EIO;
  unsigned char initial[1024] = {};
  unsigned char* first = MAP_FAILED;
  unsigned char* second = MAP_FAILED;
  if (ftruncate(fd, sizeof(initial)) != 0) {
    stage = "eof-ftruncate";
    saved_errno = errno;
    goto cleanup;
  }
  if (pwrite(fd, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    stage = "eof-seed";
    saved_errno = errno ? errno : EIO;
    goto cleanup;
  }
  first = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  second = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (first == MAP_FAILED || second == MAP_FAILED) {
    stage = "eof-mmap";
    saved_errno = errno;
    goto cleanup;
  }

  // Linux permits stores to a final partial file page. Hole punching through
  // EOF clears the affected tail page while preserving the file size.
  first[2048] = 0x77;
  if (second[2048] != 0x77) {
    stage = "eof-tail-alias";
    saved_errno = EIO;
    goto cleanup;
  }
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, PAGE_SIZE_GUEST) != 0) {
    stage = "eof-fallocate";
    saved_errno = errno;
    goto cleanup;
  }
  if (first[2048] != 0 || second[2048] != 0) {
    stage = "eof-tail-zero";
    saved_errno = EIO;
    goto cleanup;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != (off_t)sizeof(initial)) {
    stage = "eof-size";
    saved_errno = errno ? errno : EIO;
    goto cleanup;
  }
  result = 0;

cleanup:
  if (first != MAP_FAILED) {
    munmap(first, PAGE_SIZE_GUEST);
  }
  if (second != MAP_FAILED) {
    munmap(second, PAGE_SIZE_GUEST);
  }
  close(fd);
  if (result != 0) {
    errno = saved_errno;
    return fail(stage);
  }
  return 0;
}

static int verify_zero_range(int fd, unsigned char* first, unsigned char* second) {
  const unsigned keep_offset = PAGE_SIZE_GUEST + 700;
  const unsigned keep_length = 32;
  const unsigned grow_offset = 2 * PAGE_SIZE_GUEST + 100;
  const unsigned grow_length = 24;
  struct stat before;
  struct stat after;

  first[keep_offset - 1] = 0x61;
  first[keep_offset + keep_length] = 0x62;
  first[grow_offset - 1] = 0x63;
  first[grow_offset + grow_length] = 0x64;
  if (second[keep_offset - 1] != 0x61 || second[keep_offset + keep_length] != 0x62 ||
      second[grow_offset - 1] != 0x63 || second[grow_offset + grow_length] != 0x64) {
    errno = EIO;
    return fail("zero-alias-seed");
  }
  if (fstat(fd, &before) != 0) {
    return fail("zero-size-before");
  }
  if (fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, keep_offset, keep_length) != 0) {
    return fail("zero-keep");
  }
  for (unsigned i = 0; i < keep_length; ++i) {
    if (first[keep_offset + i] != 0 || second[keep_offset + i] != 0) {
      errno = EIO;
      return fail("zero-keep-alias");
    }
  }
  unsigned char keep_readback[keep_length];
  if (pread(fd, keep_readback, sizeof(keep_readback), keep_offset) != (ssize_t)sizeof(keep_readback)) {
    return fail("zero-keep-pread");
  }
  for (unsigned i = 0; i < keep_length; ++i) {
    if (keep_readback[i] != 0) {
      errno = EIO;
      return fail("zero-keep-file");
    }
  }
  if (first[keep_offset - 1] != 0x61 || first[keep_offset + keep_length] != 0x62) {
    errno = EIO;
    return fail("zero-keep-neighbors");
  }

  // ZERO_RANGE without KEEP_SIZE has identical byte effects when its end is
  // already within i_size; this exercises it without entering size-growth
  // mapping transactions.
  if (fallocate(fd, FALLOC_FL_ZERO_RANGE, grow_offset, grow_length) != 0) {
    return fail("zero-range");
  }
  for (unsigned i = 0; i < grow_length; ++i) {
    if (first[grow_offset + i] != 0 || second[grow_offset + i] != 0) {
      errno = EIO;
      return fail("zero-range-alias");
    }
  }
  unsigned char grow_readback[grow_length];
  if (pread(fd, grow_readback, sizeof(grow_readback), grow_offset) != (ssize_t)sizeof(grow_readback)) {
    return fail("zero-range-pread");
  }
  for (unsigned i = 0; i < grow_length; ++i) {
    if (grow_readback[i] != 0) {
      errno = EIO;
      return fail("zero-range-file");
    }
  }
  if (first[grow_offset - 1] != 0x63 || first[grow_offset + grow_length] != 0x64) {
    errno = EIO;
    return fail("zero-range-neighbors");
  }
  if (fstat(fd, &after) != 0) {
    return fail("zero-size-after-stat");
  }
  if (after.st_size != before.st_size) {
    errno = EIO;
    return fail("zero-size-after");
  }
  return 0;
}

int main(void) {
  char path[] = "/tmp/fex-fallocate-punch-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    return fail("mkstemp");
  }
  if (unlink(path) != 0) {
    close(fd);
    return fail("unlink");
  }

  unsigned char initial[FILE_SIZE];
  memset(initial, 0x5a, sizeof(initial));
  if (ftruncate(fd, FILE_SIZE) != 0) {
    close(fd);
    return fail("ftruncate");
  }
  if (pwrite(fd, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    close(fd);
    return fail("seed");
  }

  unsigned char* first = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  unsigned char* second = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (first == MAP_FAILED || second == MAP_FAILED) {
    if (first != MAP_FAILED) {
      munmap(first, FILE_SIZE);
    }
    if (second != MAP_FAILED) {
      munmap(second, FILE_SIZE);
    }
    close(fd);
    return fail("mmap");
  }

  // Establish initialized shared backing and ensure the two aliases agree.
  first[PAGE_SIZE_GUEST + 99] = 0x31;
  first[PAGE_SIZE_GUEST + 150] = 0x32;
  if (second[PAGE_SIZE_GUEST + 99] != 0x31 || second[PAGE_SIZE_GUEST + 150] != 0x32) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("alias-seed");
  }

  errno = 0;
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, PAGE_SIZE_GUEST + 100, 50) != 0) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("fallocate");
  }

  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != FILE_SIZE) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("size");
  }
  for (unsigned i = 100; i < 150; ++i) {
    if (first[PAGE_SIZE_GUEST + i] != 0 || second[PAGE_SIZE_GUEST + i] != 0) {
      munmap(first, FILE_SIZE);
      munmap(second, FILE_SIZE);
      close(fd);
      return fail("alias-zero");
    }
  }
  if (first[PAGE_SIZE_GUEST + 99] != 0x31 || second[PAGE_SIZE_GUEST + 150] != 0x32) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("neighbors");
  }

  unsigned char readback[FILE_SIZE];
  if (pread(fd, readback, sizeof(readback), 0) != (ssize_t)sizeof(readback)) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("pread");
  }
  for (unsigned i = 100; i < 150; ++i) {
    if (readback[PAGE_SIZE_GUEST + i] != 0) {
      munmap(first, FILE_SIZE);
      munmap(second, FILE_SIZE);
      close(fd);
      return fail("file-zero");
    }
  }
  if (readback[PAGE_SIZE_GUEST + 99] != 0x31 || readback[PAGE_SIZE_GUEST + 150] != 0x32) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return fail("file-neighbors");
  }

  if (verify_zero_range(fd, first, second) != 0) {
    munmap(first, FILE_SIZE);
    munmap(second, FILE_SIZE);
    close(fd);
    return 1;
  }

  munmap(first, FILE_SIZE);
  munmap(second, FILE_SIZE);
  close(fd);
  if (verify_partial_eof_tail() != 0) {
    return 1;
  }
  puts("FALLOCATE_PUNCH_SHARED_OK");
  return 7;
}
