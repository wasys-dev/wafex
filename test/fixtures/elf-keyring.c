/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/keyctl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Run in the isolated Linux-on-Wasm machine, with its own session keyring. */
static long control(long command, long a, long b, long c, long d)
{
  return syscall(SYS_keyctl, command, a, b, c, d, 0L);
}

static void require(int condition, int status)
{
  if (!condition) _exit(status);
}

int main(void)
{
  const unsigned char payload[] = {'a', 0, 'b'};
  const unsigned char updated[] = {'c', 'd', 0, 'e', 'f'};
  unsigned char output[16];
  long ring = control(KEYCTL_JOIN_SESSION_KEYRING, 0L, 0L, 0L, 0L);
  require(ring > 0, 11);
  long key = syscall(SYS_add_key, (long)"user", (long)"wasm-keyring-check",
                     (long)payload, (long)sizeof(payload), ring, 0L);
  require(key > 0, 12);
  require(control(KEYCTL_READ, key, 0L, 0L, 0L) == sizeof(payload), 13);
  memset(output, 0x71, sizeof(output));
  require(control(KEYCTL_READ, key, (long)output, 1L, 0L) == sizeof(payload) && output[0] == 0x71, 14);
  require(control(KEYCTL_READ, key, (long)output, sizeof(output), 0L) == sizeof(payload) &&
            !memcmp(output, payload, sizeof(payload)), 15);
  long found = control(KEYCTL_SEARCH, ring, (long)"user", (long)"wasm-keyring-check", 0L);
  require(found == key, 16);
  require(control(KEYCTL_UPDATE, key, (long)updated, sizeof(updated), 0L) == 0, 17);
  require(control(KEYCTL_READ, key, (long)output, sizeof(output), 0L) == sizeof(updated) &&
            !memcmp(output, updated, sizeof(updated)), 18);
  long described = control(KEYCTL_DESCRIBE, key, 0L, 0L, 0L);
  require(described > 0, 19);
  require(control(KEYCTL_UNLINK, key, ring, 0L, 0L) == 0, 20);
  errno = 0;
  require(control(KEYCTL_SEARCH, ring, (long)"user", (long)"wasm-keyring-check", 0L) == -1 && errno == ENOKEY, 21);
  require(control(KEYCTL_CLEAR, ring, 0L, 0L, 0L) == 0, 22);
  const char token[] = "KEYRING_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 23);
  return 7;
}
