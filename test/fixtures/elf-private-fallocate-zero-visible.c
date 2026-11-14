// SPDX-License-Identifier: MIT
// Native oracle for file allocation updates to clean and COW private aliases.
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

enum { PAGE = 4096, FILE_SIZE = 2 * PAGE };

static int fail(const char* stage) {
  fprintf(stderr, "PRIVATE_FALLOCATE_ZERO_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

int main(void) {
  char path[] = "/tmp/fex-private-fallocate-zero-XXXXXX";
  const int fd = mkstemp(path);
  if (fd < 0) return fail("mkstemp");
  if (unlink(path) != 0) {
    const int saved = errno;
    close(fd);
    errno = saved;
    return fail("unlink");
  }

  int status = 1;
  const char* stage = "unknown";
  unsigned char initial[FILE_SIZE];
  unsigned char readback[PAGE];
  unsigned char* clean = MAP_FAILED;
  unsigned char* cow = MAP_FAILED;
  for (unsigned i = 0; i < sizeof(initial); ++i) initial[i] = (unsigned char)(0x41U + (i * 17U) % 0x70U);
  if (ftruncate(fd, sizeof(initial)) != 0) {
    stage = "ftruncate";
    goto cleanup;
  }
  if (pwrite(fd, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    stage = "seed";
    goto cleanup;
  }

  clean = mmap(NULL, sizeof(initial), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  cow = mmap(NULL, sizeof(initial), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if (clean == MAP_FAILED || cow == MAP_FAILED) {
    stage = "map aliases";
    goto cleanup;
  }
  if (memcmp(clean, initial, sizeof(initial)) != 0 || memcmp(cow, initial, sizeof(initial)) != 0) {
    stage = "fault clean pages";
    errno = EIO;
    goto cleanup;
  }
  cow[13] = 0xC1;                  // COW the first guest page.
  cow[PAGE + 311] = 0xD2;          // COW the second guest page.

  const unsigned punch_begin = 101;
  const unsigned punch_length = 37;
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, punch_begin, punch_length) != 0) {
    stage = "punch";
    goto cleanup;
  }
  for (unsigned i = punch_begin; i < punch_begin + punch_length; ++i) {
    if (clean[i] != 0 || cow[i] != initial[i]) {
      stage = "punch clean/COW bytes";
      errno = EIO;
      goto cleanup;
    }
  }
  if (clean[punch_begin - 1] != initial[punch_begin - 1] ||
      clean[punch_begin + punch_length] != initial[punch_begin + punch_length] || cow[13] != 0xC1) {
    stage = "punch boundaries/COW byte";
    errno = EIO;
    goto cleanup;
  }

  const unsigned zero_begin = PAGE + 205;
  const unsigned zero_length = 51;
  if (fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, zero_begin, zero_length) != 0) {
    stage = "zero-range keep-size";
    goto cleanup;
  }
  for (unsigned i = zero_begin; i < zero_begin + zero_length; ++i) {
    if (clean[i] != 0 || cow[i] != initial[i]) {
      stage = "zero clean/COW bytes";
      errno = EIO;
      goto cleanup;
    }
  }
  if (clean[zero_begin - 1] != initial[zero_begin - 1] ||
      clean[zero_begin + zero_length] != initial[zero_begin + zero_length] || cow[PAGE + 311] != 0xD2) {
    stage = "zero boundaries/COW byte";
    errno = EIO;
    goto cleanup;
  }

  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != (off_t)FILE_SIZE) {
    stage = "size preservation";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  if (pread(fd, readback, PAGE, 0) != PAGE) {
    stage = "readback page 0";
    goto cleanup;
  }
  for (unsigned i = punch_begin; i < punch_begin + punch_length; ++i) {
    if (readback[i] != 0) {
      stage = "punch host bytes";
      errno = EIO;
      goto cleanup;
    }
  }
  if (pread(fd, readback, PAGE, PAGE) != PAGE) {
    stage = "readback page 1";
    goto cleanup;
  }
  for (unsigned i = zero_begin - PAGE; i < zero_begin - PAGE + zero_length; ++i) {
    if (readback[i] != 0) {
      stage = "zero host bytes";
      errno = EIO;
      goto cleanup;
    }
  }

  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (clean != MAP_FAILED) (void)munmap(clean, sizeof(initial));
    if (cow != MAP_FAILED) (void)munmap(cow, sizeof(initial));
    (void)close(fd);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FEX_PRIVATE_FALLOCATE_ZERO_OK");
#else
  puts("NATIVE_PRIVATE_FALLOCATE_ZERO_OK");
#endif
  return 7;
}
