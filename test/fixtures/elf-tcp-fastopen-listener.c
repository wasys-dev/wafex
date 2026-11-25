// SPDX-License-Identifier: MIT
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

_Static_assert(sizeof(socklen_t) == sizeof(uint32_t), "x86 Linux socket length ABI");
_Static_assert(sizeof(int) == sizeof(int32_t), "x86 Linux socket integer ABI");

static int check_option(int fd, int level, int option, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  if (getsockopt(fd, level, option, &value, &length) != 0) {
    perror("getsockopt");
    return 0;
  }
  if (length != sizeof(value) || value != expected) {
    fprintf(stderr, "socket option %d: got value %d length %u, expected %d length %zu\n",
            option, value, (unsigned)length, expected, sizeof(value));
    return 0;
  }
  return 1;
}

int main(void) {
  int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (listener < 0) {
    perror("socket");
    return 1;
  }
  const struct sockaddr_in address = {
      .sin_family = AF_INET,
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };
  const int initial = 5;
  if (bind(listener, (const struct sockaddr *)&address, sizeof(address)) != 0 ||
      setsockopt(listener, IPPROTO_TCP, TCP_FASTOPEN, &initial, sizeof(initial)) != 0 ||
      listen(listener, 16) != 0) {
    perror("bind, set TCP_FASTOPEN or listen");
    return 2;
  }
  if (!check_option(listener, IPPROTO_TCP, TCP_FASTOPEN, initial)) {
    return 3;
  }

  const int updated = 7;
  if (setsockopt(listener, IPPROTO_TCP, TCP_FASTOPEN, &updated, sizeof(updated)) != 0) {
    perror("update TCP_FASTOPEN");
    return 4;
  }
  if (!check_option(listener, IPPROTO_TCP, TCP_FASTOPEN, updated)) {
    return 5;
  }
  const int negative = -1;
  errno = 0;
  if (setsockopt(listener, IPPROTO_TCP, TCP_FASTOPEN, &negative, sizeof(negative)) != -1 || errno != EINVAL) {
    fputs("negative TCP_FASTOPEN backlog did not return EINVAL\n", stderr);
    return 6;
  }
  if (!check_option(listener, IPPROTO_TCP, TCP_FASTOPEN, updated) ||
      !check_option(listener, SOL_SOCKET, SO_ACCEPTCONN, 1)) {
    return 7;
  }
  if (close(listener) != 0) {
    perror("close listener");
    return 8;
  }
  puts("TCP_FASTOPEN_LISTENER_OK");
  return 0;
}
