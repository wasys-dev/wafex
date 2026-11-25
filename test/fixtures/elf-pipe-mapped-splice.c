// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
  FILE_SIZE = 4096,
  EXPLICIT_OFFSET = 127,
  IMPLICIT_OFFSET = 509,
  DIRTY_OFFSET = 1000,
};

static const char incoming[] = "mapped pipe output";

int main(void) {
  int fd = memfd_create("mapped-output", MFD_CLOEXEC);
  int pipe_fds[2];
  if (fd < 0 || ftruncate(fd, FILE_SIZE) != 0 || pipe(pipe_fds) != 0) {
    perror("setup");
    return 1;
  }
  char *shared = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const char *private = mmap(NULL, FILE_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  char *cow = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if (shared == MAP_FAILED || private == MAP_FAILED || cow == MAP_FAILED ||
      shared[EXPLICIT_OFFSET] != 0 || private[EXPLICIT_OFFSET] != 0 ||
      private[IMPLICIT_OFFSET] != 0) {
    fputs("failed to initialize the mapped destination\n", stderr);
    return 2;
  }

  shared[DIRTY_OFFSET] = 67;
  cow[DIRTY_OFFSET] = 71;
  off64_t explicit = EXPLICIT_OFFSET;
  errno = 0;
  if (splice(pipe_fds[0], NULL, fd, &explicit, sizeof(incoming), SPLICE_F_NONBLOCK) != -1 ||
      errno != EAGAIN || explicit != EXPLICIT_OFFSET) {
    fputs("empty pipe did not return EAGAIN with unchanged offset\n", stderr);
    return 3;
  }
  if (write(pipe_fds[1], incoming, sizeof(incoming)) != sizeof(incoming) ||
      lseek(fd, IMPLICIT_OFFSET, SEEK_SET) != IMPLICIT_OFFSET ||
      splice(pipe_fds[0], NULL, fd, &explicit, sizeof(incoming), 0) != sizeof(incoming) ||
      explicit != EXPLICIT_OFFSET + sizeof(incoming) || lseek(fd, 0, SEEK_CUR) != IMPLICIT_OFFSET) {
    perror("splice with explicit offset");
    return 4;
  }
  if (memcmp(shared + EXPLICIT_OFFSET, incoming, sizeof(incoming)) != 0 ||
      memcmp(private + EXPLICIT_OFFSET, incoming, sizeof(incoming)) != 0 ||
      shared[DIRTY_OFFSET] != 67 || cow[DIRTY_OFFSET] != 71 || cow[EXPLICIT_OFFSET] != 0) {
    fputs("explicit splice produced stale mappings or modified private COW bytes\n", stderr);
    return 5;
  }
  if (write(pipe_fds[1], incoming, sizeof(incoming)) != sizeof(incoming) ||
      splice(pipe_fds[0], NULL, fd, NULL, sizeof(incoming), 0) != sizeof(incoming) ||
      lseek(fd, 0, SEEK_CUR) != IMPLICIT_OFFSET + sizeof(incoming)) {
    perror("splice with shared file position");
    return 6;
  }
  if (memcmp(shared + IMPLICIT_OFFSET, incoming, sizeof(incoming)) != 0 ||
      memcmp(private + IMPLICIT_OFFSET, incoming, sizeof(incoming)) != 0 ||
      shared[DIRTY_OFFSET] != 67 || cow[DIRTY_OFFSET] != 71 || cow[IMPLICIT_OFFSET] != 0) {
    fputs("implicit splice produced stale mappings or modified private COW bytes\n", stderr);
    return 7;
  }
  if (munmap(shared, FILE_SIZE) != 0 || munmap((void *)private, FILE_SIZE) != 0 || munmap(cow, FILE_SIZE) != 0 ||
      close(pipe_fds[0]) != 0 || close(pipe_fds[1]) != 0 || close(fd) != 0) {
    perror("cleanup");
    return 8;
  }
  puts("PIPE_TO_MAPPED_FILE_SPLICE_OK");
  return 0;
}
