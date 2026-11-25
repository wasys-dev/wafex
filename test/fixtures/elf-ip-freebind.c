// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IP_FREEBIND
#define IP_FREEBIND 15
#endif
#ifndef IPV6_FREEBIND
#define IPV6_FREEBIND 78
#endif

static int fail(int family, const char *stage) {
  fprintf(stderr, "FREEBIND family=%d: %s (errno=%d)\n", family, stage, errno);
  return 1;
}

static int check_option(int fd, int level, int option, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, level, option, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int check_address(const struct sockaddr *expected, const struct sockaddr_storage *actual) {
  if (actual->ss_family != expected->sa_family) return 0;
  if (actual->ss_family == AF_INET) {
    const struct sockaddr_in *want = (const struct sockaddr_in *)expected;
    const struct sockaddr_in *got = (const struct sockaddr_in *)actual;
    return got->sin_port != 0 && want->sin_addr.s_addr == got->sin_addr.s_addr;
  }
  const struct sockaddr_in6 *want = (const struct sockaddr_in6 *)expected;
  const struct sockaddr_in6 *got = (const struct sockaddr_in6 *)actual;
  return got->sin6_port != 0 && memcmp(&want->sin6_addr, &got->sin6_addr, sizeof(got->sin6_addr)) == 0;
}

static int exercise(const struct sockaddr *addr, socklen_t size, int level, int option) {
  const int family = addr->sa_family;
  int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return fail(family, "create local stream socket");
  if (!check_option(fd, level, option, 0) ||
      bind(fd, addr, size) != -1 || errno != EADDRNOTAVAIL)
    return fail(family, "default rejects binding a nonlocal address");

  unsigned char byte = 7;
  if (family == AF_INET) {
    if (setsockopt(fd, level, option, &byte, 0) != -1 || errno != EINVAL ||
        setsockopt(fd, level, option, &byte, sizeof(byte)) != 0)
      return fail(family, "IPv4 permits one byte and rejects zero-length input");
  } else {
    int enabled = -7;
    if (setsockopt(fd, level, option, &byte, sizeof(byte)) != -1 || errno != EINVAL ||
        setsockopt(fd, level, option, &enabled, sizeof(enabled)) != 0)
      return fail(family, "IPv6 requires a word and accepts a nonzero value");
  }
  if (!check_option(fd, level, option, 1))
    return fail(family, "read the normalized enabled state");

  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t requested = 2;
  if (getsockopt(fd, level, option, prefix, &requested) != 0 || prefix[0] != 1 ||
      prefix[2] != 0xc3 || (family == AF_INET && (requested != 1 || prefix[1] != 0xb2)) ||
      (family == AF_INET6 && (requested != 2 || prefix[1] != 0)))
    return fail(family, "short get copies only the kernel's returned prefix");

  struct sockaddr_storage actual = {0};
  socklen_t actual_size = sizeof(actual);
  if (bind(fd, addr, size) != 0 || getsockname(fd, (struct sockaddr *)&actual, &actual_size) != 0 ||
      actual_size != size || !check_address(addr, &actual))
    return fail(family, "bind and read back the exact nonlocal address");
  int disabled = 0;
  if (setsockopt(fd, level, option, &disabled, sizeof(disabled)) != 0 ||
      !check_option(fd, level, option, 0) || close(fd) != 0)
    return fail(family, "disable and close without transmitting");
  return 0;
}

int main(void) {
  struct sockaddr_in ipv4 = {.sin_family = AF_INET};
  struct sockaddr_in6 ipv6 = {.sin6_family = AF_INET6};
  if (inet_pton(AF_INET, "198.51.100.47", &ipv4.sin_addr) != 1 ||
      inet_pton(AF_INET6, "2001:db8:1::47", &ipv6.sin6_addr) != 1)
    return fail(AF_UNSPEC, "parse documentation addresses");
  if (exercise((const struct sockaddr *)&ipv4, sizeof(ipv4), IPPROTO_IP, IP_FREEBIND) ||
      exercise((const struct sockaddr *)&ipv6, sizeof(ipv6), IPPROTO_IPV6, IPV6_FREEBIND))
    return 1;
  puts("IP_FREEBIND_OK");
  return 0;
}
