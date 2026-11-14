// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-ioctl-fasync.c -o /tmp/elf-ioctl-fasync
//   /tmp/elf-ioctl-fasync
#define _GNU_SOURCE
#include <asm/ioctls.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int Fail(int Stage) {
  fprintf(stderr, "FIOASYNC fixture failure: stage=%d errno=%d\n", Stage, errno);
  return Stage;
}

int main(void) {
  int Sockets[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, Sockets) != 0) return Fail(10);

  int Async = 1;
  if (ioctl(Sockets[0], FIOASYNC, &Async) != 0) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(11);
  }
  int Status = fcntl(Sockets[0], F_GETFL);
  if (Status < 0 || (Status & O_ASYNC) == 0) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(12);
  }

  Async = 0;
  if (ioctl(Sockets[0], FIOASYNC, &Async) != 0) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(13);
  }
  Status = fcntl(Sockets[0], F_GETFL);
  if (Status < 0 || (Status & O_ASYNC) != 0) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(14);
  }

  errno = 0;
  if (ioctl(Sockets[0], FIOASYNC, (int*)(uintptr_t)UINTPTR_MAX) != -1 || errno != EFAULT) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(15);
  }

  errno = 0;
  if (ioctl(-1, FIOASYNC, &Async) != -1 || errno != EBADF) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(16);
  }

  errno = 0;
  if (ioctl(-1, FIOASYNC, (int*)(uintptr_t)UINTPTR_MAX) != -1 || errno != EBADF) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(17);
  }

  errno = 0;
  if (ioctl(-1, FIONBIO, (int*)(uintptr_t)UINTPTR_MAX) != -1 || errno != EBADF) {
    close(Sockets[0]);
    close(Sockets[1]);
    return Fail(18);
  }

  close(Sockets[0]);
  close(Sockets[1]);
  puts("FIOASYNC_OK");
  return 7;
}
