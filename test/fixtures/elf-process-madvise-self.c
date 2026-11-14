/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/mman.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#error "The target Linux ABI must provide pidfd_open"
#endif
#ifndef SYS_process_madvise
#error "The target Linux ABI must provide process_madvise"
#endif

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

int main(void) {
  const size_t page_size = 4096;
  int pidfd = (int)syscall(SYS_pidfd_open, (long)getpid(), 0L);
  require(pidfd >= 0, 11);

  struct iovec empty_vector = {.iov_base = 0, .iov_len = 0};
  long result = syscall(SYS_process_madvise, (long)pidfd, (long)&empty_vector, 1L, MADV_NORMAL, 0L);
  require(result == 0, 21);
  result = syscall(SYS_process_madvise, (long)pidfd, (long)UINTPTR_MAX, 0L, MADV_NORMAL, 0L);
  require(result == 0, 22);

  unsigned char* page = mmap(0, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  require(page != MAP_FAILED, 12);
  memset(page, 0x5a, page_size);

  struct iovec vector = {.iov_base = page, .iov_len = page_size};
  result = syscall(SYS_process_madvise, (long)pidfd, (long)&vector, 1L, MADV_DONTNEED, 0L);
  require(result == (long)page_size, 13);
  for (size_t index = 0; index < page_size; ++index) {
    require(page[index] == 0, 14);
  }

  /* Flags are rejected before the vector pointer is imported. */
  errno = 0;
  result = syscall(SYS_process_madvise, (long)pidfd, (long)UINTPTR_MAX, 1L, MADV_NORMAL, 1L);
  require(result == -1 && errno == EINVAL, 15);

  /* import_iovec rejects a negative signed iov_len before checking pidfd or
   * dereferencing the iov_base, including for one vector. */
  struct iovec negative_length = {.iov_base = (void*)UINTPTR_MAX, .iov_len = (size_t)-1};
  errno = 0;
  result = syscall(SYS_process_madvise, -1L, (long)&negative_length, 1L, MADV_NORMAL, 0L);
  require(result == -1 && errno == EINVAL, 19);

  struct iovec negative_length_bad_base = {.iov_base = (void*)UINTPTR_MAX, .iov_len = (size_t)-1};
  errno = 0;
  result = syscall(SYS_process_madvise, (long)pidfd, (long)&negative_length_bad_base, 1L, MADV_NORMAL, 0L);
  require(result == -1 && errno == EINVAL, 20);

  require(munmap(page, page_size) == 0, 16);
  require(close(pidfd) == 0, 17);
  const char token[] = "PROCESS_MADVISE_SELF_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 18);
  return 7;
}
