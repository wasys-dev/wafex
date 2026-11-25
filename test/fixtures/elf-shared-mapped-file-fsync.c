// SPDX-License-Identifier: MIT
// Run on an extent-reporting filesystem such as ext4. SEEK_DATA is the first
// file observation after the sync, before a read or unmap can write back.
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

enum { page_size = 4096, page_offset = 8 * page_size, byte_offset = 101 };

static int check_sync(const char *directory, int (*sync_file)(int), int read_only) {
  char path[4096];
  const int length = snprintf(path, sizeof path, "%s/fex-mapped-sync.XXXXXX", directory);
  if (length < 0 || (size_t)length >= sizeof path)
    return 1;
  const int fd = mkstemp(path);
  if (fd < 0)
    return 1;
  const int sync_fd = read_only ? open(path, O_RDONLY | O_CLOEXEC) : fd;
  const int path_fd = open(path, O_PATH | O_CLOEXEC);
  if (sync_fd < 0 || path_fd < 0 || unlink(path) != 0)
    return 2;
  if (ftruncate(fd, 2 * page_offset) != 0)
    return 3;

  volatile unsigned char *mapped = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page_offset);
  if (mapped == MAP_FAILED)
    return 4;
  if (lseek(fd, 0, SEEK_DATA) != -1 || errno != ENXIO)
    return 5;
  if (sync_file(path_fd) != -1 || errno != EBADF)
    return 6;
  mapped[byte_offset] = 0xA7;
  if (sync_file(sync_fd) != 0)
    return 7;
  if (lseek(fd, 0, SEEK_DATA) != page_offset)
    return 8;

  unsigned char actual = 0;
  if (pread(fd, &actual, 1, page_offset + byte_offset) != 1 || actual != 0xA7)
    return 9;
  if (munmap((void *)mapped, page_size) != 0 || close(path_fd) != 0 ||
      (read_only && close(sync_fd) != 0) || close(fd) != 0)
    return 10;
  return 0;
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 64;
  const int file_result = check_sync(argv[1], fsync, 0);
  if (file_result != 0) {
    fprintf(stderr, "mapped fsync stage %d, errno %d\n", file_result, errno);
    return 1;
  }
  const int data_result = check_sync(argv[1], fdatasync, 1);
  if (data_result != 0) {
    fprintf(stderr, "mapped fdatasync stage %d, errno %d\n", data_result, errno);
    return 2;
  }
  int fds[2];
  if (pipe(fds) != 0 || fsync(fds[0]) != -1 || errno != EINVAL ||
      fdatasync(fds[1]) != -1 || errno != EINVAL || close(fds[0]) != 0 || close(fds[1]) != 0)
    return 3;
  puts("X86_MAPPED_FILE_FSYNC_OK");
  return 7;
}
