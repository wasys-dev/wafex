// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *   test/fixtures/elf-sendfile-shared-source.c -o /tmp/elf-sendfile-shared-source
 */
// Verify sendfile observes guest-dirty MAP_SHARED source bytes for both an
// explicit offset and the source open-file-description's implicit position.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <unistd.h>

enum { PAGE_SIZE = 4096 };

static int fail(const char* stage) {
  fprintf(stderr, "SENDFILE_SHARED_SOURCE_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int read_exact(int fd, void* data, size_t size) {
  unsigned char* cursor = data;
  while (size != 0) {
    const ssize_t result = read(fd, cursor, size);
    if (result <= 0) return -1;
    cursor += (size_t)result;
    size -= (size_t)result;
  }
  return 0;
}

int main(void) {
  char path[] = "/tmp/fex-sendfile-shared-source-XXXXXX";
  int source = -1;
  int pipefd[2] = {-1, -1};
  unsigned char* mapping = MAP_FAILED;
  int status = 1;
  const char* stage = "unknown";

  source = mkstemp(path);
  if (source < 0) {
    stage = "create source";
    goto cleanup;
  }
  if (ftruncate(source, PAGE_SIZE) != 0 || pwrite(source, "0123456789abcdef", 16, 0) != 16) {
    stage = "initialize source";
    goto cleanup;
  }
  mapping = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, source, 0);
  if (mapping == MAP_FAILED) {
    stage = "map shared source";
    goto cleanup;
  }
  if (mapping[0] != '0' || mapping[8] != '8') {
    stage = "read source mapping";
    errno = EIO;
    goto cleanup;
  }

  // The shared write has not been msync'ed. The output pipe must receive the
  // current guest mapping contents, not the older host file bytes.
  memcpy(mapping, "ABCD", 4);
  if (pipe(pipefd) != 0) {
    stage = "create explicit output pipe";
    goto cleanup;
  }
  off_t explicit_offset = 0;
  const ssize_t explicit_result = sendfile(pipefd[1], source, &explicit_offset, 4);
  if (explicit_result != 4 || explicit_offset != 4) {
    stage = "explicit-offset sendfile";
    if (explicit_result >= 0) errno = EIO;
    goto cleanup;
  }
  char explicit_bytes[4];
  if (read_exact(pipefd[0], explicit_bytes, sizeof(explicit_bytes)) != 0 || memcmp(explicit_bytes, "ABCD", 4) != 0) {
    stage = "explicit-offset shared bytes";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  close(pipefd[0]);
  close(pipefd[1]);
  pipefd[0] = pipefd[1] = -1;

  // NULL offset must preserve kernel-managed OFD positioning. The dirty range
  // includes bytes beyond this transfer too, so the sync covers file contents
  // without trying to infer or move the shared input position.
  memcpy(mapping + 8, "WXYZ", 4);
  if (lseek(source, 8, SEEK_SET) != 8 || pipe(pipefd) != 0) {
    stage = "prepare implicit input position";
    goto cleanup;
  }
  const ssize_t implicit_result = sendfile(pipefd[1], source, NULL, 4);
  if (implicit_result != 4) {
    stage = "implicit-offset sendfile";
    if (implicit_result >= 0) errno = EIO;
    goto cleanup;
  }
  char implicit_bytes[4];
  if (read_exact(pipefd[0], implicit_bytes, sizeof(implicit_bytes)) != 0 || memcmp(implicit_bytes, "WXYZ", 4) != 0) {
    stage = "implicit-offset shared bytes";
    if (errno == 0) errno = EIO;
    goto cleanup;
  }
  if (lseek(source, 0, SEEK_CUR) != 12) {
    stage = "implicit source position";
    errno = EIO;
    goto cleanup;
  }

  status = 0;
  stage = NULL;

cleanup: {
    const int saved_errno = errno;
    if (mapping != MAP_FAILED) (void)munmap(mapping, PAGE_SIZE);
    if (pipefd[0] >= 0) (void)close(pipefd[0]);
    if (pipefd[1] >= 0) (void)close(pipefd[1]);
    if (source >= 0) (void)close(source);
    (void)unlink(path);
    errno = saved_errno;
  }
  if (status != 0) return fail(stage ? stage : "unknown");
#ifdef EXPECT_FEX
  puts("SENDFILE_SHARED_SOURCE_OK");
#else
  puts("NATIVE_SENDFILE_SHARED_SOURCE_OK");
#endif
  return 7;
}
