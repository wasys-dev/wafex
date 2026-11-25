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

#ifndef IP_UNICAST_IF
#define IP_UNICAST_IF 50
#endif
#ifndef IP_LOCAL_PORT_RANGE
#define IP_LOCAL_PORT_RANGE 51
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPv4 interface and port range: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int option, uint32_t expected) {
  uint32_t value = UINT32_MAX;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_IP, option, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int exercise_option(int fd, int option, uint32_t setting, uint32_t invalid, int invalid_errno) {
  unsigned char prefix[] = {0xa1, 0xb2, 0xc3, 0xd4};
  socklen_t length = 3;
  if (!check_option(fd, option, 0) ||
      getsockopt(fd, IPPROTO_IP, option, prefix, &length) != 0 ||
      length != 1 || prefix[0] != 0 || prefix[1] != 0xb2 ||
      setsockopt(fd, IPPROTO_IP, option, &setting, sizeof(setting)) != 0 ||
      !check_option(fd, option, setting))
    return fail("read the default and set the full 32-bit option");

  length = 3;
  if (getsockopt(fd, IPPROTO_IP, option, prefix, &length) != 0 ||
      length != 3 || memcmp(prefix, &setting, 3) != 0 || prefix[3] != 0xd4)
    return fail("return exactly the three-byte prefix of the full word");

  void *inaccessible = (void *)UINTPTR_MAX;
  length = 8;
  if (getsockopt(fd, IPPROTO_IP, option, inaccessible, &length) != -1 ||
      errno != EFAULT || length != sizeof(setting))
    return fail("publish the clamped length before a value copy failure");
  uint32_t oversized[] = {setting, 0};
  if (setsockopt(fd, IPPROTO_IP, option, inaccessible, 0) != -1 || errno != EINVAL ||
      setsockopt(fd, IPPROTO_IP, option, inaccessible, 2) != -1 || errno != EFAULT ||
      setsockopt(fd, IPPROTO_IP, option, inaccessible, 5) != -1 || errno != EFAULT ||
      setsockopt(fd, IPPROTO_IP, option, &setting, 2) != -1 || errno != EINVAL ||
      setsockopt(fd, IPPROTO_IP, option, oversized, 5) != -1 || errno != EINVAL ||
      setsockopt(fd, IPPROTO_IP, option, &invalid, sizeof(invalid)) != -1 || errno != invalid_errno ||
      !check_option(fd, option, setting))
    return fail("preserve scalar-copy and validation order without changing the option");
  return 0;
}

int main(void) {
  uint32_t loopback = if_nametoindex("lo");
  if (loopback == 0) return fail("look up the loopback interface");
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int unrelated = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0 || unrelated < 0) return fail("open two IPv4 sockets");

  // This interval lies within Linux's default namespace-wide ephemeral range.
  const uint32_t low = 40000, high = 40255;
  if (exercise_option(fd, IP_UNICAST_IF, htonl(loopback), UINT32_MAX, EADDRNOTAVAIL) ||
      exercise_option(fd, IP_LOCAL_PORT_RANGE, (high << 16) | low, (low << 16) | high, EINVAL))
    return 1;
  if (!check_option(unrelated, IP_UNICAST_IF, 0) ||
      !check_option(unrelated, IP_LOCAL_PORT_RANGE, 0))
    return fail("leave the other socket unaffected");

  struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(fd, (const struct sockaddr *)&address, sizeof(address)) != 0)
    return fail("bind a kernel-selected loopback port");
  socklen_t length = sizeof(address);
  if (getsockname(fd, (struct sockaddr *)&address, &length) != 0 ||
      length != sizeof(address) || address.sin_family != AF_INET ||
      address.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
      ntohs(address.sin_port) < low || ntohs(address.sin_port) > high)
    return fail("allocate a port within the per-socket range");

  uint32_t reset = 0;
  if (setsockopt(fd, IPPROTO_IP, IP_UNICAST_IF, &reset, sizeof(reset)) != 0 ||
      setsockopt(fd, IPPROTO_IP, IP_LOCAL_PORT_RANGE, &reset, sizeof(reset)) != 0 ||
      !check_option(fd, IP_UNICAST_IF, 0) || !check_option(fd, IP_LOCAL_PORT_RANGE, 0))
    return fail("clear the interface selection and port range");
  if (close(fd) != 0 || close(unrelated) != 0) return fail("close both sockets");
  puts("IPV4_UNICAST_INTERFACE_AND_PORT_RANGE_OK");
  return 0;
}
