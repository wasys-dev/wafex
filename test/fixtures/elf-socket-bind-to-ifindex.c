// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-socket-bind-to-ifindex.c -o /tmp/elf-socket-bind-to-ifindex
//   /tmp/elf-socket-bind-to-ifindex
#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

static int Fail(int Stage) {
  fprintf(stderr, "SO_BINDTOIFINDEX fixture failure: stage=%d errno=%d\n", Stage, errno);
  return Stage;
}

int main(void) {
  const unsigned int LoopbackIndex = if_nametoindex("lo");
  if (LoopbackIndex == 0 || LoopbackIndex > INT32_MAX) return Fail(10);

  const int SocketFD = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (SocketFD < 0) return Fail(11);

  const int BindIndex = (int)LoopbackIndex;
  if (setsockopt(SocketFD, SOL_SOCKET, SO_BINDTOIFINDEX, &BindIndex, sizeof(BindIndex)) != 0) {
    const int Error = errno;
    close(SocketFD);
    errno = Error;
    return Fail(12);
  }

  int BoundIndex = 0;
  socklen_t Length = sizeof(BoundIndex);
  if (getsockopt(SocketFD, SOL_SOCKET, SO_BINDTOIFINDEX, &BoundIndex, &Length) != 0 ||
      Length != sizeof(BoundIndex) || BoundIndex != BindIndex) {
    close(SocketFD);
    return Fail(13);
  }

  const int UnbindIndex = 0;
  if (setsockopt(SocketFD, SOL_SOCKET, SO_BINDTOIFINDEX, &UnbindIndex, sizeof(UnbindIndex)) != 0) {
    const int Error = errno;
    close(SocketFD);
    if (Error == EPERM) {
      puts("SO_BINDTOIFINDEX_BOUND_READBACK_OK_UNBIND_EPERM");
      return 8;
    }
    errno = Error;
    return Fail(14);
  }
  BoundIndex = -1;
  Length = sizeof(BoundIndex);
  if (getsockopt(SocketFD, SOL_SOCKET, SO_BINDTOIFINDEX, &BoundIndex, &Length) != 0 ||
      Length != sizeof(BoundIndex) || BoundIndex != 0) {
    close(SocketFD);
    return Fail(15);
  }

  close(SocketFD);
  puts("SO_BINDTOIFINDEX_OK");
  return 7;
}
