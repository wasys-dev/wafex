// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IPV6_DONTFRAG
#define IPV6_DONTFRAG 62
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPV6_DONTFRAG: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int exercise(int fd, int other) {
  int enabling = -9;
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &enabling, sizeof(enabling)) != 0 ||
      !check_option(fd, 1) || !check_option(other, 0))
    return fail("normalize the signed word to one without changing the other socket");

  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t length = 2;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, prefix, &length) != 0 ||
      length != 2 || prefix[0] != 1 || prefix[1] != 0 || prefix[2] != 0xc3)
    return fail("write exactly a two-byte prefix");

  void *inaccessible = (void *)UINTPTR_MAX;
  length = 8;
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, inaccessible, &length) != -1 ||
      errno != EFAULT || length != sizeof(int))
    return fail("publish the clamped length before reporting a bad output address");
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, inaccessible, (socklen_t)-1) != -1 ||
      errno != EINVAL ||
      setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, inaccessible, sizeof(int)) != -1 ||
      errno != EFAULT || !check_option(fd, 1))
    return fail("reject a negative length before a complete payload fault and preserve state");

  for (length = 0; length < sizeof(int); ++length) {
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, &enabling, sizeof(enabling)) != 0 ||
        setsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, inaccessible, length) != 0 ||
        !check_option(fd, 0) || !check_option(other, 0))
      return fail("interpret short inputs as zero without touching the pointer");
  }
  return 0;
}

int main(void) {
  void *inaccessible = (void *)UINTPTR_MAX;
  if (setsockopt(-1, IPPROTO_IPV6, IPV6_DONTFRAG, inaccessible, (socklen_t)-1) != -1 || errno != EBADF)
    return fail("reject an invalid descriptor before length checking");
  int udp = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (udp < 0 || tcp < 0 || !check_option(udp, 0) || !check_option(tcp, 0))
    return fail("inspect both socket defaults");
  if (exercise(udp, tcp) || exercise(tcp, udp)) return 1;
  int ipv4 = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int value = 1;
  socklen_t length = sizeof(value);
  if (ipv4 < 0 || setsockopt(ipv4, IPPROTO_IPV6, IPV6_DONTFRAG, &value, sizeof(value)) != -1 ||
      errno != ENOPROTOOPT || getsockopt(ipv4, IPPROTO_IPV6, IPV6_DONTFRAG, &value, &length) != -1 ||
      errno != EOPNOTSUPP || value != 1 || length != sizeof(value))
    return fail("preserve unsupported protocol errors for an IPv4 socket");
  if (close(ipv4) != 0) return fail("close IPv4 socket");
  if (close(udp) != 0 || close(tcp) != 0) return fail("close both sockets");
  puts("IPV6_DONTFRAG_OK");
  return 0;
}
