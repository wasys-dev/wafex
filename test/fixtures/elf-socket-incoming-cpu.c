// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_INCOMING_CPU
#define SO_INCOMING_CPU 49
#endif
#ifndef SO_INCOMING_NAPI_ID
#define SO_INCOMING_NAPI_ID 56
#endif

static int fail(const char *stage) {
  fprintf(stderr, "SO_INCOMING_CPU/SO_INCOMING_NAPI_ID: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int option, int expected) {
  int value = -2;
  socklen_t length = sizeof(value);
  return getsockopt(fd, SOL_SOCKET, option, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

static int check_get_length(int fd, int option, int expected) {
  unsigned char prefix[] = {0xa1, 0xb2, 0xc3};
  socklen_t length = 2;
  if (getsockopt(fd, SOL_SOCKET, option, prefix, &length) != 0 ||
      length != 2 || memcmp(prefix, &expected, 2) != 0 || prefix[2] != 0xc3)
    return fail("return exactly the requested integer prefix");

  length = 8;
  void *inaccessible = (void *)UINTPTR_MAX;
  if (getsockopt(fd, SOL_SOCKET, option, inaccessible, &length) != -1 ||
      errno != EFAULT || length != 8)
    return fail("leave optlen untouched on value copy failure");
  return 0;
}

int main(void) {
  int receiver = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (receiver < 0 || sender < 0 || !check_option(receiver, SO_INCOMING_CPU, -1) ||
      !check_option(sender, SO_INCOMING_CPU, -1) || !check_option(receiver, SO_INCOMING_NAPI_ID, 0))
    return fail("read CPU and NAPI defaults on new sockets");

  struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct sockaddr *endpoint = (struct sockaddr *)&address;
  socklen_t length = sizeof(address);
  const unsigned char payload = 0x81;
  if (bind(receiver, endpoint, sizeof(address)) != 0 ||
      getsockname(receiver, endpoint, &length) != 0 || length != sizeof(address) ||
      sendto(sender, &payload, 1, 0, endpoint, length) != 1)
    return fail("send one local datagram over loopback");
  struct pollfd ready = {.fd = receiver, .events = POLLIN};
  unsigned char received = 0;
  if (poll(&ready, 1, 1000) != 1 || !(ready.revents & POLLIN) ||
      recv(receiver, &received, 1, MSG_DONTWAIT) != 1 || received != payload ||
      !check_option(receiver, SO_INCOMING_NAPI_ID, 0) ||
      check_get_length(receiver, SO_INCOMING_NAPI_ID, 0))
    return fail("read zero NAPI ID after receiving on loopback");

  const int cpu[] = {0x1234, 0};
  if (setsockopt(receiver, SOL_SOCKET, SO_INCOMING_CPU, cpu, sizeof(cpu)) != 0 ||
      !check_option(receiver, SO_INCOMING_CPU, cpu[0]) ||
      !check_option(sender, SO_INCOMING_CPU, -1) ||
      check_get_length(receiver, SO_INCOMING_CPU, cpu[0]))
    return fail("set the first integer and keep the other socket unchanged");

  void *inaccessible = (void *)UINTPTR_MAX;
  if (setsockopt(receiver, SOL_SOCKET, SO_INCOMING_CPU, inaccessible, 3) != -1 || errno != EINVAL ||
      setsockopt(receiver, SOL_SOCKET, SO_INCOMING_CPU, inaccessible, sizeof(int)) != -1 || errno != EFAULT ||
      !check_option(receiver, SO_INCOMING_CPU, cpu[0]))
    return fail("preserve integer input validation order and state on failure");

  const int reset = -1;
  if (setsockopt(receiver, SOL_SOCKET, SO_INCOMING_CPU, &reset, sizeof(reset)) != 0 ||
      !check_option(receiver, SO_INCOMING_CPU, reset))
    return fail("restore CPU selection to the signed default");
  if (close(receiver) != 0 || close(sender) != 0) return fail("close sockets");
  puts("SO_INCOMING_CPU_AND_NAPI_ID_OK");
  return 0;
}
