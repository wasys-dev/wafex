// SPDX-License-Identifier: MIT
// Verifies a very large sparse hole punch with only one cached shared page.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PAGE = 4096 };
static const off_t FILE_SIZE = (off_t)1 << 40;

static int fail(const char* stage) {
  fprintf(stderr, "FALLOCATE_SPARSE_RANGE_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

int main(void) {
  char path[] = "/tmp/fex-fallocate-sparse-range-XXXXXX";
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
  unsigned char* page = MAP_FAILED;
  const off_t page_offset = FILE_SIZE - PAGE;
  if (ftruncate(fd, FILE_SIZE) != 0) {
    stage = "sparse ftruncate";
    goto cleanup;
  }
  page = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page_offset);
  if (page == MAP_FAILED) {
    stage = "map one far page";
    goto cleanup;
  }
  page[101] = 0xA7;
  if (msync(page, PAGE, MS_SYNC) != 0) {
    stage = "seed one cache page";
    goto cleanup;
  }

  // The file is sparse; this changes no data outside the one allocated page.
  // The cache update must walk the retained host chunks, not every 4 KiB in
  // this 1 TiB request while holding the guest-memory guard.
  if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, FILE_SIZE) != 0) {
    stage = "large sparse punch";
    goto cleanup;
  }
  if (page[101] != 0) {
    stage = "cached page cleared";
    errno = EIO;
    goto cleanup;
  }
  unsigned char readback = 0xFF;
  if (pread(fd, &readback, sizeof(readback), page_offset + 101) != (ssize_t)sizeof(readback) || readback != 0) {
    stage = "file page cleared";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != FILE_SIZE) {
    stage = "keep size";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (page != MAP_FAILED) (void)munmap(page, PAGE);
    (void)close(fd);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FEX_FALLOCATE_SPARSE_RANGE_OK");
#else
  puts("NATIVE_FALLOCATE_SPARSE_RANGE_OK");
#endif
  return 7;
}
