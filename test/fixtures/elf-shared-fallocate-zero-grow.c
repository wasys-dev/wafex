// SPDX-License-Identifier: MIT
// Verifies ZERO_RANGE growth publishes new shared-file pages to all aliases.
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

enum { PAGE = 4096, INITIAL_SIZE = PAGE + 128 };

static int fail(const char* stage) {
  fprintf(stderr, "FALLOCATE_ZERO_GROW_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

int main(void) {
  char path[] = "/tmp/fex-fallocate-zero-grow-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return fail("mkstemp");
  if (unlink(path) != 0) {
    const int saved = errno;
    close(fd);
    errno = saved;
    return fail("unlink");
  }

  int status = 1;
  const char* stage = "unknown";
  unsigned char initial[INITIAL_SIZE];
  unsigned char verify[PAGE + 64];
  unsigned char* first = MAP_FAILED;
  unsigned char* second = MAP_FAILED;
  for (unsigned i = 0; i < sizeof(initial); ++i) initial[i] = (unsigned char)(0x30U + (i % 0x40U));

  if (ftruncate(fd, sizeof(initial)) != 0) {
    stage = "ftruncate";
    goto cleanup;
  }
  if (pwrite(fd, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    stage = "seed";
    goto cleanup;
  }

  first = mmap(NULL, 3U * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  second = mmap(NULL, 3U * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (first == MAP_FAILED || second == MAP_FAILED) {
    stage = "mmap aliases";
    goto cleanup;
  }
  if (memcmp(first, initial, sizeof(initial)) != 0 || memcmp(second, initial, sizeof(initial)) != 0) {
    stage = "initial aliases";
    errno = EIO;
    goto cleanup;
  }

  const off_t zero_offset = PAGE + 64;
  const off_t zero_length = PAGE;
  const off_t expected_size = zero_offset + zero_length;
  if (fallocate(fd, FALLOC_FL_ZERO_RANGE, zero_offset, zero_length) != 0) {
    stage = "fallocate zero range";
    goto cleanup;
  }

  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != expected_size) {
    stage = "grown size";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  if (first[zero_offset - 1] != initial[zero_offset - 1] || second[zero_offset - 1] != initial[zero_offset - 1]) {
    stage = "left neighbor";
    errno = EIO;
    goto cleanup;
  }
  for (off_t offset = zero_offset; offset < expected_size; ++offset) {
    if (first[offset] != 0 || second[offset] != 0) {
      stage = "zeroed aliases";
      errno = EIO;
      goto cleanup;
    }
  }

  // The range grew through an EOF BusError page. Both mappings now address
  // the same shared backing, and msync persists a write through either alias.
  const off_t shared_offset = 2 * PAGE + 12;
  first[shared_offset] = 0xD3;
  if (second[shared_offset] != 0xD3) {
    stage = "new-page alias";
    errno = EIO;
    goto cleanup;
  }
  if (msync(first + 2U * PAGE, PAGE, MS_SYNC) != 0) {
    stage = "msync";
    goto cleanup;
  }
  if (pread(fd, verify, sizeof(verify), PAGE) != (ssize_t)sizeof(verify)) {
    stage = "pread grown bytes";
    goto cleanup;
  }
  for (unsigned i = 0; i < sizeof(verify); ++i) {
    const unsigned char expected = i < 64 ? initial[PAGE + i] : (i == PAGE + 12 ? 0xD3 : 0);
    if (verify[i] != expected) {
      stage = "file contents";
      fprintf(stderr, "FALLOCATE_ZERO_GROW_MISMATCH:index=%u got=%02x expected=%02x\n", i, verify[i], expected);
      errno = EIO;
      goto cleanup;
    }
  }

  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (first != MAP_FAILED) (void)munmap(first, 3U * PAGE);
    if (second != MAP_FAILED) (void)munmap(second, 3U * PAGE);
    (void)close(fd);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FEX_FALLOCATE_ZERO_GROW_OK");
#else
  puts("NATIVE_FALLOCATE_ZERO_GROW_OK");
#endif
  return 7;
}
