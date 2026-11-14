/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static long control(long command, long arg2, long arg3, long arg4, long arg5) {
  return syscall(SYS_keyctl, command, arg2, arg3, arg4, arg5, 0L);
}

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

int main(void) {
  /* ID zero explicitly clears request-key authority and succeeds even when
   * no request-key authorization context is active. */
  require(control(KEYCTL_ASSUME_AUTHORITY, 0, 0, 0, 0) == 0, 11);

  errno = 0;
  require(control(KEYCTL_NEGATE, 0x7ffffffeL, 30, -1, 0) == -1 && errno == EPERM, 12);

  errno = 0;
  require(control(KEYCTL_REJECT, 0x7ffffffeL, 30, EKEYREJECTED, -1) == -1 && errno == EPERM, 13);

  /* Reject validates its scalar error before checking for an active
   * authorization context. */
  errno = 0;
  require(control(KEYCTL_REJECT, 0x7ffffffeL, 30, 0, -1) == -1 && errno == EINVAL, 14);

  const char token[] = "KEY_AUTH_COMMANDS_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 15);
  return 7;
}
