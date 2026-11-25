// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IP_BIND_ADDRESS_NO_PORT
#define IP_BIND_ADDRESS_NO_PORT 24
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IP_BIND_ADDRESS_NO_PORT: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int get_address(int fd, struct sockaddr_in *address) {
  socklen_t length = sizeof(*address);
  return getsockname(fd, (struct sockaddr *)address, &length) == 0 &&
    length == sizeof(*address) && address->sin_family == AF_INET &&
    address->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
}

int main(void) {
  const struct sockaddr_in loopback = {
    .sin_family = AF_INET,
    .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };
  const struct sockaddr *source = (const struct sockaddr *)&loopback;
  int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  int ordinary = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (listener < 0 || client < 0 || ordinary < 0) return fail("open three local sockets");

  if (!check_option(client, 0) || !check_option(ordinary, 0))
    return fail("default option is disabled");
  unsigned char enable_byte = 7;
  if (setsockopt(client, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &enable_byte, sizeof(enable_byte)) != 0 ||
      !check_option(client, 1) || !check_option(ordinary, 0))
    return fail("one-byte nonzero enables only one socket");
  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t length = 2;
  if (getsockopt(client, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, prefix, &length) != 0 ||
      length != 1 || prefix[0] != 1 || prefix[1] != 0xb2 || prefix[2] != 0xc3)
    return fail("short output returns exactly one byte");
  int enable_word = -7;
  if (setsockopt(client, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &enable_word, (socklen_t)-1) != -1 ||
      errno != EINVAL || !check_option(client, 1))
    return fail("invalid signed length leaves option unchanged");
  if (setsockopt(client, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, NULL, 0) != 0 || !check_option(client, 0) ||
      setsockopt(client, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &enable_word, sizeof(enable_word)) != 0 ||
      !check_option(client, 1))
    return fail("zero-length reset and full signed word enable");

  struct sockaddr_in destination, delayed, assigned;
  if (bind(listener, source, sizeof(loopback)) != 0 || !get_address(listener, &destination) ||
      destination.sin_port == 0 || listen(listener, 1) != 0)
    return fail("listen on a kernel-selected loopback port");
  if (bind(client, source, sizeof(loopback)) != 0 || !get_address(client, &delayed) || delayed.sin_port != 0)
    return fail("source bind leaves the enabled socket's port unallocated");
  if (bind(ordinary, source, sizeof(loopback)) != 0 || !get_address(ordinary, &assigned) ||
      assigned.sin_port == 0 || !check_option(ordinary, 0))
    return fail("ordinary source bind allocates its own port");

  if (connect(client, (const struct sockaddr *)&destination, sizeof(destination)) != 0 ||
      !get_address(client, &delayed) || delayed.sin_port == 0 || delayed.sin_port == assigned.sin_port)
    return fail("connect allocates the enabled socket's own port");
  struct sockaddr_in peer;
  length = sizeof(peer);
  int accepted = accept4(listener, (struct sockaddr *)&peer, &length, SOCK_CLOEXEC);
  if (accepted < 0 || length != sizeof(peer) || peer.sin_family != AF_INET ||
      peer.sin_addr.s_addr != delayed.sin_addr.s_addr || peer.sin_port != delayed.sin_port)
    return fail("listener observes the same allocated source port");

  if (close(accepted) != 0 || close(listener) != 0 || close(ordinary) != 0 || close(client) != 0)
    return fail("close all loopback sockets");
  puts("IP_BIND_ADDRESS_NO_PORT_OK");
  return 0;
}
