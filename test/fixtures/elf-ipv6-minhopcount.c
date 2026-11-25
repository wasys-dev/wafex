// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IPV6_MINHOPCOUNT
#define IPV6_MINHOPCOUNT 73
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPV6_MINHOPCOUNT: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int exercise(int fd, int other) {
  int value = 255;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &value, sizeof(value)) != 0 ||
      !check_option(fd, 255) || !check_option(other, 0))
    return fail("set the upper bound without changing the other socket");

  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t length = 2;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, prefix, &length) != 0 ||
      length != 2 || prefix[0] != 255 || prefix[1] != 0 || prefix[2] != 0xc3)
    return fail("write exactly a two-byte prefix");

  void *inaccessible = (void *)UINTPTR_MAX;
  length = 8;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, inaccessible, &length) != -1 ||
      errno != EFAULT || length != sizeof(int))
    return fail("publish the clamped length before reporting a bad output address");

  value = -1;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &value, sizeof(value)) != -1 || errno != EINVAL)
    return fail("reject a negative hop count");
  value = 256;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &value, sizeof(value)) != -1 || errno != EINVAL)
    return fail("reject a hop count above 255");
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, inaccessible, sizeof(int)) != -1 || errno != EFAULT)
    return fail("read a full-length input");
  for (length = 0; length < sizeof(int); ++length) {
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, inaccessible, length) != -1 || errno != EINVAL)
      return fail("reject short inputs without touching the pointer");
  }
  if (!check_option(fd, 255))
    return fail("preserve the threshold after failed updates");

  value = 0;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &value, sizeof(value)) != 0 ||
      !check_option(fd, 0) || !check_option(other, 0))
    return fail("reset the threshold to zero");
  return 0;
}

int main(void) {
  int udp = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (udp < 0 || tcp < 0 || !check_option(udp, 0) || !check_option(tcp, 0))
    return fail("inspect both socket defaults");
  if (exercise(udp, tcp) || exercise(tcp, udp)) return 1;
  if (close(udp) != 0 || close(tcp) != 0) return fail("close both sockets");
  puts("IPV6_MINHOPCOUNT_OK");
  return 0;
}
