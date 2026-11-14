// SPDX-License-Identifier: MIT
// Native oracle for positioned writes updating clean private mappings only.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum { PAGE = 4096, FILE_SIZE = 2 * PAGE };

static int fail(const char* stage) {
  fprintf(stderr, "PRIVATE_PWRITE_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

int main(void) {
  char path[] = "/tmp/fex-private-pwrite-XXXXXX";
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
  unsigned char readback[64];
  unsigned char* clean_rw = MAP_FAILED;
  unsigned char* clean_ro = MAP_FAILED;
  unsigned char* cow = MAP_FAILED;
  for (unsigned i = 0; i < sizeof(initial); ++i) initial[i] = (unsigned char)(0x21U + (i * 23U) % 0xB0U);
  if (ftruncate(fd, sizeof(initial)) != 0) {
    stage = "ftruncate";
    goto cleanup;
  }
  if (pwrite(fd, initial, sizeof(initial), 0) != (ssize_t)sizeof(initial)) {
    stage = "seed";
    goto cleanup;
  }

  clean_rw = mmap(NULL, sizeof(initial), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  clean_ro = mmap(NULL, sizeof(initial), PROT_READ, MAP_PRIVATE, fd, 0);
  cow = mmap(NULL, sizeof(initial), PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if (clean_rw == MAP_FAILED || clean_ro == MAP_FAILED || cow == MAP_FAILED) {
    stage = "map aliases";
    goto cleanup;
  }
  if (memcmp(clean_rw, initial, sizeof(initial)) != 0 || memcmp(clean_ro, initial, sizeof(initial)) != 0 ||
      memcmp(cow, initial, sizeof(initial)) != 0) {
    stage = "fault clean pages";
    errno = EIO;
    goto cleanup;
  }
  cow[9] = 0xE1;
  cow[PAGE + 11] = 0xE2;

  unsigned char first_write[16];
  for (unsigned i = 0; i < sizeof(first_write); ++i) first_write[i] = (unsigned char)(0xA0U + i);
  if (pwrite(fd, first_write, sizeof(first_write), 101) != (ssize_t)sizeof(first_write)) {
    stage = "positioned pwrite";
    goto cleanup;
  }
  if (memcmp(clean_rw + 101, first_write, sizeof(first_write)) != 0 ||
      memcmp(clean_ro + 101, first_write, sizeof(first_write)) != 0 ||
      memcmp(cow + 101, initial + 101, sizeof(first_write)) != 0 || cow[9] != 0xE1) {
    stage = "pwrite clean/COW aliases";
    errno = EIO;
    goto cleanup;
  }
  if (clean_rw[100] != initial[100] || clean_rw[117] != initial[117]) {
    stage = "pwrite boundaries";
    errno = EIO;
    goto cleanup;
  }

  unsigned char vector_a[7] = {0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37};
  unsigned char vector_b[9] = {0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59};
  struct iovec vectors[2] = {{.iov_base = vector_a, .iov_len = sizeof(vector_a)},
                             {.iov_base = vector_b, .iov_len = sizeof(vector_b)}};
  if (pwritev(fd, vectors, 2, PAGE + 203) != (ssize_t)(sizeof(vector_a) + sizeof(vector_b))) {
    stage = "positioned pwritev";
    goto cleanup;
  }
  if (memcmp(clean_rw + PAGE + 203, vector_a, sizeof(vector_a)) != 0 ||
      memcmp(clean_rw + PAGE + 203 + sizeof(vector_a), vector_b, sizeof(vector_b)) != 0 ||
      memcmp(clean_ro + PAGE + 203, vector_a, sizeof(vector_a)) != 0 ||
      memcmp(clean_ro + PAGE + 203 + sizeof(vector_a), vector_b, sizeof(vector_b)) != 0 ||
      memcmp(cow + PAGE + 203, initial + PAGE + 203, sizeof(vector_a) + sizeof(vector_b)) != 0 || cow[PAGE + 11] != 0xE2) {
    stage = "pwritev clean/COW aliases";
    errno = EIO;
    goto cleanup;
  }

  // A file-size limit gives regular pwrite a deterministic short prefix at
  // EOF. The part actually written lies inside the current file mapping.
  if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR) {
    stage = "ignore SIGXFSZ";
    goto cleanup;
  }
  struct rlimit limit = {.rlim_cur = FILE_SIZE, .rlim_max = FILE_SIZE};
  if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
    stage = "set file-size limit";
    goto cleanup;
  }
  unsigned char tail[32];
  memset(tail, 0x6D, sizeof(tail));
  const ssize_t short_result = pwrite(fd, tail, sizeof(tail), FILE_SIZE - 16);
  if (short_result != 16) {
    stage = "short pwrite result";
    errno = EIO;
    goto cleanup;
  }
  if (memcmp(clean_rw + FILE_SIZE - 16, tail, 16) != 0 || memcmp(clean_ro + FILE_SIZE - 16, tail, 16) != 0 ||
      memcmp(cow + FILE_SIZE - 16, initial + FILE_SIZE - 16, 16) != 0) {
    stage = "short-prefix clean/COW aliases";
    errno = EIO;
    goto cleanup;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size != FILE_SIZE) {
    stage = "short-write file size";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  if (pread(fd, readback, 16, FILE_SIZE - 16) != 16 || memcmp(readback, tail, 16) != 0) {
    stage = "short-prefix file bytes";
    goto cleanup;
  }

  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (clean_rw != MAP_FAILED) (void)munmap(clean_rw, sizeof(initial));
    if (clean_ro != MAP_FAILED) (void)munmap(clean_ro, sizeof(initial));
    if (cow != MAP_FAILED) (void)munmap(cow, sizeof(initial));
    (void)close(fd);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("FEX_PRIVATE_PWRITE_OK");
#else
  puts("NATIVE_PRIVATE_PWRITE_OK");
#endif
  return 7;
}
