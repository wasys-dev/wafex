// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IPV6_UNICAST_IF
#define IPV6_UNICAST_IF 76
#endif
#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPV6_UNICAST_IF: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, uint32_t expected) {
  uint32_t value = UINT32_MAX;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int exercise(int fd, int other, uint32_t loopback) {
  uint32_t selected = htonl(loopback);
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, &selected, sizeof(selected)) != 0 ||
      !check_option(fd, selected) || !check_option(other, 0))
    return fail("select the network-order index without changing the other socket");

  unsigned char prefix[] = {0xa1, 0xb2, 0xc3, 0xd4};
  socklen_t length = 3;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, prefix, &length) != 0 ||
      length != 3 || memcmp(prefix, &selected, 3) != 0 || prefix[3] != 0xd4)
    return fail("return exactly a three-byte network-order prefix");

  void *inaccessible = (void *)UINTPTR_MAX;
  length = 8;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, inaccessible, &length) != -1 ||
      errno != EFAULT || length != sizeof(selected))
    return fail("publish the clamped length before reporting a bad output address");
  uint32_t oversized[] = {selected, 0};
  uint32_t absent = UINT32_MAX;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, inaccessible, 3) != -1 ||
      errno != EINVAL ||
      setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, inaccessible, 5) != -1 ||
      errno != EFAULT ||
      setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, oversized, 5) != -1 ||
      errno != EINVAL ||
      setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, &absent, sizeof(absent)) != -1 ||
      errno != EADDRNOTAVAIL ||
      !check_option(fd, selected))
    return fail("enforce exact input length and an existing interface without changing the selection");

  selected = 0;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_IF, &selected, sizeof(selected)) != 0 ||
      !check_option(fd, 0))
    return fail("reset the selected interface");
  return 0;
}

int main(void) {
  uint32_t loopback = if_nametoindex("lo");
  if (loopback == 0) return fail("look up the loopback interface");
  int udp = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (udp < 0 || tcp < 0 || !check_option(udp, 0) || !check_option(tcp, 0))
    return fail("inspect both socket defaults");
  if (exercise(udp, tcp, loopback) || exercise(tcp, udp, loopback)) return 1;

  uint32_t selected = htonl(loopback);
  if (setsockopt(udp, SOL_SOCKET, SO_BINDTOIFINDEX, &loopback, sizeof(loopback)) != 0 ||
      setsockopt(udp, IPPROTO_IPV6, IPV6_UNICAST_IF, &selected, sizeof(selected)) != -1 ||
      errno != EINVAL || !check_option(udp, 0))
    return fail("reject a selection on a device-bound socket");

  if (close(udp) != 0 || close(tcp) != 0) return fail("close both sockets");
  puts("IPV6_UNICAST_IF_OK");
  return 0;
}
