/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static long keyctl(long command, long arg2, long arg3, long arg4, long arg5) {
  return syscall(SYS_keyctl, command, arg2, arg3, arg4, arg5, 0L);
}

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

int main(void) {
  const unsigned char payload[] = {0x61, 0x00, 0x62};
  const long ring = keyctl(KEYCTL_JOIN_SESSION_KEYRING, 0, 0, 0, 0);
  require(ring > 0, 11);

  const long key = syscall(SYS_add_key, (long)"user", (long)"security-label-probe", (long)payload,
                           (long)sizeof(payload), ring, 0L);
  require(key > 0, 12);

  const long required = keyctl(KEYCTL_GET_SECURITY, key, 0, 0, 0);
  require(required > 0, 13);
  require(keyctl(KEYCTL_GET_SECURITY, key, 0, 128, 0) == required, 14);

  char* full = malloc((size_t)required);
  require(full != NULL, 15);
  memset(full, 0xa5, (size_t)required);
  require(keyctl(KEYCTL_GET_SECURITY, key, (long)full, required, 0) == required, 16);
  require(full[required - 1] == '\0', 17);

  unsigned char short_output[2] = {0xa5, 0xa5};
  require(keyctl(KEYCTL_GET_SECURITY, key, (long)short_output, 1, 0) == required, 18);
  require(short_output[0] == (unsigned char)full[0] && short_output[1] == 0xa5, 19);

  unsigned char untouched = 0xa5;
  require(keyctl(KEYCTL_GET_SECURITY, key, (long)&untouched, 0, 0) == required && untouched == 0xa5, 20);

  errno = 0;
  require(keyctl(KEYCTL_GET_SECURITY, 0x7ffffffeL, (long)UINTPTR_MAX, 16, 0) == -1 && errno == ENOKEY, 21);

  errno = 0;
  require(keyctl(KEYCTL_GET_SECURITY, key, (long)UINTPTR_MAX, 1, 0) == -1 && errno == EFAULT, 22);

  free(full);
  const char token[] = "KEY_SECURITY_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 23);
  return 7;
}
