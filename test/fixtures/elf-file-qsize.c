/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <asm/ioctls.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

_Static_assert(FIOQSIZE == 0x5460, "x86-64 FIOQSIZE ABI value");
_Static_assert(sizeof(int64_t) == 8, "FIOQSIZE uses a signed 64-bit result");

#ifndef FIOQSIZE_WORK_DIRECTORY
#define FIOQSIZE_WORK_DIRECTORY "/tmp"
#endif

#define REQUIRE(condition, status)                                                                                                       \
  do {                                                                                                                                   \
    if (!(condition)) {                                                                                                                  \
      result = (status);                                                                                                                 \
      goto cleanup;                                                                                                                      \
    }                                                                                                                                    \
  } while (0)

int main(void) {
  int result = 0;
  int file_fd = -1;
  int directory_fd = -1;
  int pipe_fds[2] = {-1, -1};
  char file_path[] = FIOQSIZE_WORK_DIRECTORY "/elf-file-qsize-XXXXXX";
  char directory_path[] = FIOQSIZE_WORK_DIRECTORY "/elf-file-qsize-dir-XXXXXX";
  unsigned char data[4096];
  memset(data, 0x5a, sizeof(data));

  file_fd = mkstemp(file_path);
  REQUIRE(file_fd >= 0, 10);
  REQUIRE(ftruncate(file_fd, 16 * 1024 * 1024) == 0, 11);
  REQUIRE(pwrite(file_fd, data, sizeof(data), 0) == (ssize_t)sizeof(data), 12);
  REQUIRE(fsync(file_fd) == 0, 13);

  struct stat file_stat = {0};
  REQUIRE(fstat(file_fd, &file_stat) == 0, 14);
  REQUIRE(file_stat.st_blocks > 0, 15);
  int64_t file_bytes = -1;
  REQUIRE(ioctl(file_fd, FIOQSIZE, &file_bytes) == 0, 16);
  if (file_bytes != (int64_t)file_stat.st_blocks * 512) {
    dprintf(STDERR_FILENO, "FIOQSIZE=%lld st_blocks=%lld st_size=%lld\n", (long long)file_bytes,
            (long long)file_stat.st_blocks, (long long)file_stat.st_size);
  }
  REQUIRE(file_bytes == (int64_t)file_stat.st_blocks * 512, 17);
  REQUIRE(file_bytes < file_stat.st_size, 18);

  errno = 0;
  REQUIRE(ioctl(file_fd, FIOQSIZE, (void*)(uintptr_t)UINTPTR_MAX) == -1 && errno == EFAULT, 19);

  REQUIRE(mkdtemp(directory_path) != NULL, 20);
  directory_fd = open(directory_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  REQUIRE(directory_fd >= 0, 21);
  struct stat directory_stat = {0};
  REQUIRE(fstat(directory_fd, &directory_stat) == 0, 22);
  int64_t directory_bytes = -1;
  REQUIRE(ioctl(directory_fd, FIOQSIZE, &directory_bytes) == 0, 23);
  REQUIRE(directory_bytes == (int64_t)directory_stat.st_blocks * 512, 24);

  REQUIRE(pipe(pipe_fds) == 0, 25);
  errno = 0;
  REQUIRE(ioctl(pipe_fds[0], FIOQSIZE, (void*)(uintptr_t)UINTPTR_MAX) == -1 && errno == ENOTTY, 26);

  errno = 0;
  REQUIRE(ioctl(-1, FIOQSIZE, (void*)(uintptr_t)UINTPTR_MAX) == -1 && errno == EBADF, 27);

cleanup:
  if (pipe_fds[0] >= 0) close(pipe_fds[0]);
  if (pipe_fds[1] >= 0) close(pipe_fds[1]);
  if (directory_fd >= 0) close(directory_fd);
  if (directory_path[0] != '\0') rmdir(directory_path);
  if (file_fd >= 0) close(file_fd);
  if (file_path[0] != '\0') unlink(file_path);
  if (result != 0) return result;

  static const char passed[] = "FIOQSIZE_OK\n";
  return write(STDOUT_FILENO, passed, sizeof(passed) - 1) == sizeof(passed) - 1 ? 7 : 28;
}
