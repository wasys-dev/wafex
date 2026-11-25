// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int check_roundtrip(int fd, int option, int setting, const char *name) {
  int value = 0;
  socklen_t length = sizeof(value);
  if (setsockopt(fd, IPPROTO_TCP, option, &setting, sizeof(setting)) != 0 ||
      getsockopt(fd, IPPROTO_TCP, option, &value, &length) != 0 ||
      length != sizeof(value) || value != setting) {
    fprintf(stderr, "%s failed: value=%d length=%u errno=%d\n", name, value, length, errno);
    return 1;
  }
  return 0;
}

int main(void) {
  const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (fd < 0) return 1;
  if (check_roundtrip(fd, TCP_SYNCNT, 3, "TCP_SYNCNT") ||
      check_roundtrip(fd, TCP_LINGER2, 17, "TCP_LINGER2") ||
      check_roundtrip(fd, TCP_WINDOW_CLAMP, 32768, "TCP_WINDOW_CLAMP")) return 2;
  int invalid = 0;
  if (setsockopt(fd, IPPROTO_TCP, TCP_SYNCNT, &invalid, sizeof(invalid)) != -1 ||
      errno != EINVAL) return 3;
  if (check_roundtrip(fd, TCP_LINGER2, -1, "negative TCP_LINGER2")) return 4;
  if (close(fd)) return 5;
  puts("TCP_CONNECTION_TUNING_OK");
  return 0;
}
