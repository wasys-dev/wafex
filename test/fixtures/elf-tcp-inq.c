// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef TCP_INQ
#define TCP_INQ 36
#endif
#ifndef TCP_CM_INQ
#define TCP_CM_INQ TCP_INQ
#endif

static int fail(const char *stage) {
  fprintf(stderr, "TCP_INQ: %s (errno=%d)\n", stage, errno);
  return 1;
}

static int check_option(int fd, int expected) {
  int value = -1;
  socklen_t length = sizeof(value);
  return getsockopt(fd, IPPROTO_TCP, TCP_INQ, &value, &length) == 0 &&
    length == sizeof(value) && value == expected;
}

int main(void) {
  int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (listener < 0) return fail("create listener");
  struct sockaddr_in addr = {
    .sin_family = AF_INET,
    .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };
  socklen_t addr_len = sizeof(addr);
  if (bind(listener, (const struct sockaddr *)&addr, sizeof(addr)) ||
      getsockname(listener, (struct sockaddr *)&addr, &addr_len) || listen(listener, 1))
    return fail("bind and listen on a loopback port");
  int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (client < 0 || connect(client, (const struct sockaddr *)&addr, sizeof(addr)))
    return fail("connect loopback peer");
  int server = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
  if (server < 0 || close(listener)) return fail("accept loopback peer");
  const struct timeval timeout = {.tv_sec = 2};
  if (setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)))
    return fail("bound receive wait");

  int enabled = 1;
  if (!check_option(server, 0) ||
      setsockopt(server, IPPROTO_TCP, TCP_INQ, &enabled, sizeof(enabled)) ||
      !check_option(server, 1))
    return fail("enable and get option");
  int invalid = 2;
  if (setsockopt(server, IPPROTO_TCP, TCP_INQ, &invalid, sizeof(invalid)) != -1 || errno != EINVAL)
    return fail("reject invalid option value");
  unsigned char short_value[2] = {0xa5, 0x5a};
  socklen_t short_len = 1;
  if (getsockopt(server, IPPROTO_TCP, TCP_INQ, short_value, &short_len) ||
      short_len != 1 || short_value[0] != 1 || short_value[1] != 0x5a)
    return fail("copy exact short get prefix");

  static const unsigned char payload[] = {0x19, 0, 0xff, 0x7a, 0x21, 0x9e, 0x6c, 0x0b, 0xdf};
  unsigned char queued[sizeof(payload)];
  if (send(client, payload, sizeof(payload), 0) != sizeof(payload) ||
      recv(server, queued, sizeof(queued), MSG_PEEK | MSG_WAITALL) != sizeof(queued) ||
      memcmp(queued, payload, sizeof(payload)))
    return fail("queue an exact payload without consuming it");

  unsigned char a[2], b[3];
  struct iovec parts[] = {{.iov_base = a, .iov_len = sizeof(a)}, {.iov_base = b, .iov_len = sizeof(b)}};
  union {
    struct cmsghdr alignment;
    unsigned char bytes[CMSG_SPACE(sizeof(int))];
  } control = {0};
  struct msghdr msg = {
    .msg_iov = parts,
    .msg_iovlen = sizeof(parts) / sizeof(parts[0]),
    .msg_control = control.bytes,
    .msg_controllen = sizeof(control.bytes),
  };
  if (recvmsg(server, &msg, MSG_WAITALL) != sizeof(a) + sizeof(b) ||
      memcmp(a, payload, sizeof(a)) || memcmp(b, payload + sizeof(a), sizeof(b)) ||
      (msg.msg_flags & MSG_CTRUNC))
    return fail("read exact split prefix");
  struct cmsghdr *item = CMSG_FIRSTHDR(&msg);
  if (item == NULL || item->cmsg_level != IPPROTO_TCP || item->cmsg_type != TCP_CM_INQ ||
      item->cmsg_len != CMSG_LEN(sizeof(int)) || CMSG_NXTHDR(&msg, item) != NULL)
    return fail("receive exactly one TCP_CM_INQ header");
  int remaining = -1;
  memcpy(&remaining, CMSG_DATA(item), sizeof(remaining));
  if (remaining != sizeof(payload) - sizeof(a) - sizeof(b))
    return fail("receive queue byte count");

  enabled = 0;
  if (setsockopt(server, IPPROTO_TCP, TCP_INQ, &enabled, sizeof(enabled)) || !check_option(server, 0))
    return fail("disable and get option");
  parts[0].iov_base = queued;
  parts[0].iov_len = (size_t)remaining;
  msg.msg_iovlen = 1;
  msg.msg_controllen = sizeof(control.bytes);
  if (recvmsg(server, &msg, MSG_WAITALL) != remaining ||
      memcmp(queued, payload + sizeof(a) + sizeof(b), (size_t)remaining) ||
      msg.msg_controllen != 0 || (msg.msg_flags & MSG_CTRUNC))
    return fail("receive remainder without ancillary data after disabling");
  if (close(client) || close(server)) return fail("close both peers");
  puts("TCP_INQ_OK");
  return 0;
}
