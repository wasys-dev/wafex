/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static long keyctl(long command, long key, long arg3, long arg4, long ring) {
  return syscall(SYS_keyctl, command, key, arg3, arg4, ring, 0L);
}

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

int main(void) {
  struct iovec faulting_payload = {.iov_base = (void*)0, .iov_len = 1};
  struct iovec negative_payload = {.iov_base = (void*)UINTPTR_MAX, .iov_len = (size_t)-1};
  struct iovec oversized_payload = {.iov_base = (void*)1, .iov_len = 1024 * 1024};
  struct iovec out_of_range_payload = {.iov_base = (void*)UINTPTR_MAX, .iov_len = 1};
  const long missing_key = 0x7ffffffeL;

  /* Linux rejects the segment count before dereferencing the iovec pointer. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, 1L, 1025L, -1L) == -1 && errno == EINVAL, 11);

  /* The descriptor array is imported before key authorization. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, 1L, 1L, -1L) == -1 && errno == EFAULT, 12);

  /* Payload pages are copied only after key authorization succeeds. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, (long)&faulting_payload, 1L, -1L) == -1 && errno == EPERM, 13);

  /* The iovec signed length check precedes base-address access_ok, even for
   * the one-element fast path. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, (long)&negative_payload, 1L, -1L) == -1 && errno == EINVAL, 22);

  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, (long)&out_of_range_payload, 1L, -1L) == -1 && errno == EFAULT, 14);

  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, (long)&oversized_payload, 1L, -1L) == -1 && errno == EINVAL, 15);

  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE, missing_key, 1L, 1L, -1L) == -1 && errno == EPERM, 16);

  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE, missing_key, (long)UINTPTR_MAX, 1L, -1L) == -1 && errno == EFAULT, 17);

  /* Null payload and zero-length payloads skip user import in keyctl. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE, missing_key, 1L, 0L, -1L) == -1 && errno == EPERM, 18);
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE_IOV, missing_key, 1L, 0L, -1L) == -1 && errno == EPERM, 19);

  /* The common keyctl path rejects payloads above 1 MiB - 1. */
  errno = 0;
  require(keyctl(KEYCTL_INSTANTIATE, missing_key, (long)&faulting_payload, 1024L * 1024L, -1L) == -1 && errno == EINVAL, 20);

  const char token[] = "KEY_INSTANTIATE_IMPORT_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 21);
  return 7;
}
