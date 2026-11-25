// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_PEEK_OFF
#define SO_PEEK_OFF 42
#endif

static int fail(const char *stage) {
  fprintf(stderr, "SO_PEEK_OFF: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_offset(int fd, int expected) {
  int offset = -2;
  socklen_t size = sizeof(offset);
  return getsockopt(fd, SOL_SOCKET, SO_PEEK_OFF, &offset, &size) == 0 &&
    size == sizeof(offset) && offset == expected;
}

static int check_bytes(int fd, int flags, const unsigned char *expected, size_t length) {
  unsigned char bytes[8];
  return length <= sizeof(bytes) &&
    recv(fd, bytes, length, flags | MSG_DONTWAIT) == (ssize_t)length &&
    memcmp(bytes, expected, length) == 0;
}

int main(void) {
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0)
    return fail("create stream pair");
  int receiver = sockets[0];
  int sender = sockets[1];
  static const unsigned char payload[] = {0x11, 0, 0xff, 0x33, 0x44, 0xa7};
  if (send(sender, payload, sizeof(payload), 0) != sizeof(payload))
    return fail("queue payload");

  int offset = 2;
  if (!check_offset(receiver, -1) ||
      setsockopt(receiver, SOL_SOCKET, SO_PEEK_OFF, &offset, sizeof(offset)) != 0 ||
      !check_offset(receiver, 2))
    return fail("set the initial cursor");
  if (!check_bytes(receiver, MSG_PEEK, payload + 2, 2) || !check_offset(receiver, 4) ||
      !check_bytes(receiver, MSG_PEEK, payload + 4, 1) || !check_offset(receiver, 5))
    return fail("advance the cursor across peeks");
  if (!check_bytes(receiver, 0, payload, 2) || !check_offset(receiver, 3) ||
      !check_bytes(receiver, MSG_PEEK, payload + 5, 1) || !check_offset(receiver, 4))
    return fail("ordinary read moves the cursor back relative to the queue");

  offset = -1;
  if (setsockopt(receiver, SOL_SOCKET, SO_PEEK_OFF, &offset, sizeof(offset)) != 0 ||
      !check_offset(receiver, -1) ||
      !check_bytes(receiver, MSG_PEEK, payload + 2, 2) ||
      !check_bytes(receiver, MSG_PEEK, payload + 2, 2) || !check_offset(receiver, -1))
    return fail("restore ordinary non-advancing peeks");
  if (!check_bytes(receiver, 0, payload + 2, sizeof(payload) - 2) ||
      close(sender) != 0 || close(receiver) != 0)
    return fail("drain the exact remaining payload and close");
  puts("SO_PEEK_OFF_OK");
  return 0;
}
