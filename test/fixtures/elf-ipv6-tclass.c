// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IPV6_TCLASS
#define IPV6_TCLASS 67
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPV6_TCLASS: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int set_option(int fd, int value) {
  return setsockopt(fd, IPPROTO_IPV6, IPV6_TCLASS, &value, sizeof(value));
}

int main(void) {
  int udp = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (udp < 0 || tcp < 0 || !check_option(udp, 0) || !check_option(tcp, 0))
    return fail("open independent sockets with default traffic classes");
  if (set_option(udp, 0xa7) != 0 || !check_option(udp, 0xa7) || !check_option(tcp, 0))
    return fail("set all UDP traffic class bits without changing TCP");
  if (set_option(tcp, 0x5f) != 0 || !check_option(tcp, 0x5c) || !check_option(udp, 0xa7))
    return fail("set TCP traffic class while preserving its ECN bits and UDP state");

  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t wanted = 2;
  if (getsockopt(udp, IPPROTO_IPV6, IPV6_TCLASS, prefix, &wanted) != 0 ||
      wanted != 2 || prefix[0] != 0xa7 || prefix[1] != 0 || prefix[2] != 0xc3)
    return fail("short get copies exactly the requested prefix");
  unsigned char short_input = 0x13;
  if (setsockopt(udp, IPPROTO_IPV6, IPV6_TCLASS, &short_input, sizeof(short_input)) != -1 ||
      errno != EINVAL || set_option(udp, -2) != -1 || errno != EINVAL ||
      set_option(udp, 256) != -1 || errno != EINVAL || !check_option(udp, 0xa7))
    return fail("reject short and out-of-range inputs without changing the option");

  if (set_option(udp, -1) != 0 || !check_option(udp, 0) || !check_option(tcp, 0x5c) ||
      set_option(tcp, -1) != 0 || !check_option(tcp, 0))
    return fail("reset each traffic class independently via -1");
  if (close(udp) != 0 || close(tcp) != 0) return fail("close sockets");
  puts("IPV6_TCLASS_OK");
  return 0;
}
