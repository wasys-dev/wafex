// SPDX-License-Identifier: MIT
// Run only inside the disposable Linux on Wasm test machine.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int fail(const char *stage) {
  perror(stage);
  return 1;
}

int main(void) {
  char root[] = "/tmp/fex-chroot.XXXXXX";
  if (!mkdtemp(root))
    return fail("mkdtemp");
  const int dir = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  if (dir < 0)
    return fail("open test root");
  int file = openat(dir, "fex-chroot-marker", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (file < 0 || write(file, "C", 1) != 1 || close(file) != 0 || close(dir) != 0)
    return fail("create marker");

  if (chroot(root) != 0)
    return fail("chroot");
  if (chdir("/") != 0)
    return fail("chdir");

  file = open("/fex-chroot-marker", O_RDONLY | O_CLOEXEC);
  if (file < 0)
    return fail("open marker from new root");
  char marker;
  if (read(file, &marker, 1) != 1 || marker != 'C')
    return fail("read marker from new root");
  if (close(file) != 0 || unlink("/fex-chroot-marker") != 0)
    return fail("remove marker");

  static const char success[] = "LEGACY_CHROOT_OK\n";
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != sizeof(success) - 1)
    return fail("write success");
  return 7;
}
