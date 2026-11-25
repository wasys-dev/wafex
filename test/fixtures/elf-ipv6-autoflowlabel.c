// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef IPV6_AUTOFLOWLABEL
#define IPV6_AUTOFLOWLABEL 70
#endif

static int fail(const char *stage) {
  fprintf(stderr, "IPV6_AUTOFLOWLABEL: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int get_option(int fd) {
  int value = -1;
  socklen_t length = sizeof(value);
  if (getsockopt(fd, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, &value, &length) != 0 ||
      length != sizeof(value) || (value != 0 && value != 1))
    return -1;
  return value;
}

static int set_option(int fd, int value) {
  return setsockopt(fd, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, &value, sizeof(value));
}

int main(void) {
  int first = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int second = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (first < 0 || second < 0) return fail("open two independent sockets");
  const int initial_first = get_option(first);
  const int initial_second = get_option(second);
  if (initial_first < 0 || initial_second < 0) return fail("read configured defaults");

  if (set_option(first, -7) != 0 || get_option(first) != 1 ||
      get_option(second) != initial_second)
    return fail("normalize a nonzero word on just one socket");
  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t length = 2;
  if (getsockopt(first, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, prefix, &length) != 0 ||
      length != 2 || prefix[0] != 1 || prefix[1] != 0 || prefix[2] != 0xc3)
    return fail("copy exactly the requested short output");

  void *unreadable = (void *)UINTPTR_MAX;
  length = 8;
  if (getsockopt(first, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, unreadable, &length) != -1 ||
      errno != EFAULT || length != sizeof(int))
    return fail("update optlen before a payload copy fault");
  if (setsockopt(first, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, unreadable, sizeof(int)) != -1 ||
      errno != EFAULT || get_option(first) != 1)
    return fail("fault on an unreadable complete input without changing state");

  for (length = 0; length < sizeof(int); ++length) {
    if (set_option(first, 1) != 0 ||
        setsockopt(first, IPPROTO_IPV6, IPV6_AUTOFLOWLABEL, unreadable, length) != 0 ||
        get_option(first) != 0)
      return fail("interpret short inputs as zero without touching the pointer");
  }
  if (get_option(second) != initial_second ||
      set_option(first, initial_first) != 0 || get_option(first) != initial_first)
    return fail("restore the observed value while leaving the second socket unchanged");
  if (close(first) != 0 || close(second) != 0) return fail("close both sockets");
  puts("IPV6_AUTOFLOWLABEL_OK");
  return 0;
}
