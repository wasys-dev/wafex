/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

static long control(long command, long arg2, long arg3, long arg4, long arg5) {
  return syscall(SYS_keyctl, command, arg2, arg3, arg4, arg5, 0L);
}

static long add_key(const char* type, const char* description, const void* payload, size_t payload_size, long ring) {
  return syscall(SYS_add_key, (long)type, (long)description, (long)payload, (long)payload_size, ring, 0L);
}

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

int main(void) {
  static const unsigned char first_payload[] = {0x11};
  static const unsigned char second_payload[] = {0x22};

  const long session = control(KEYCTL_JOIN_SESSION_KEYRING, 0, 0, 0, 0);
  require(session > 0, 11);
  const long from = add_key("keyring", "key-move-from", 0, 0, session);
  const long to = add_key("keyring", "key-move-to", 0, 0, session);
  require(from > 0 && to > 0, 12);

  const long first = add_key("user", "key-move-match", first_payload, sizeof(first_payload), from);
  require(first > 0, 13);
  require(control(KEYCTL_MOVE, first, from, to, 0) == 0, 14);

  errno = 0;
  require(control(KEYCTL_SEARCH, from, (long)"user", (long)"key-move-match", 0) == -1 && errno == ENOKEY, 15);
  require(control(KEYCTL_SEARCH, to, (long)"user", (long)"key-move-match", 0) == first, 16);

  const long second = add_key("user", "key-move-match", second_payload, sizeof(second_payload), from);
  require(second > 0 && second != first, 17);
  errno = 0;
  require(control(KEYCTL_MOVE, second, from, to, KEYCTL_MOVE_EXCL) == -1 && errno == EEXIST, 18);
  require(control(KEYCTL_SEARCH, from, (long)"user", (long)"key-move-match", 0) == second, 19);
  require(control(KEYCTL_SEARCH, to, (long)"user", (long)"key-move-match", 0) == first, 20);

  require(control(KEYCTL_MOVE, second, from, to, 0) == 0, 21);
  errno = 0;
  require(control(KEYCTL_SEARCH, from, (long)"user", (long)"key-move-match", 0) == -1 && errno == ENOKEY, 22);
  require(control(KEYCTL_SEARCH, to, (long)"user", (long)"key-move-match", 0) == second, 23);

  errno = 0;
  require(control(KEYCTL_MOVE, 0x7ffffffeL, 0x7ffffffeL, 0x7ffffffeL, 2) == -1 && errno == EINVAL, 24);

  const char token[] = "KEY_MOVE_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 25);
  return 7;
}
