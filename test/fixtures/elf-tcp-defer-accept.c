// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int report(const char *step) {
  perror(step);
  return 1;
}

int main(void) {
  const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  const int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (listener < 0 || client < 0) return report("socket");

  int seconds = 16;
  if (setsockopt(listener, IPPROTO_TCP, TCP_DEFER_ACCEPT, &seconds, sizeof(seconds)))
    return report("set TCP_DEFER_ACCEPT");
  seconds = 0;
  socklen_t length = sizeof(seconds);
  if (getsockopt(listener, IPPROTO_TCP, TCP_DEFER_ACCEPT, &seconds, &length) ||
      length != sizeof(seconds) || seconds < 16)
    return report("get rounded TCP_DEFER_ACCEPT");

  struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
  length = sizeof(address);
  if (bind(listener, (const struct sockaddr *)&address, sizeof(address)) ||
      listen(listener, 4) ||
      getsockname(listener, (struct sockaddr *)&address, &length))
    return report("establish loopback connection");
  if (connect(client, (const struct sockaddr *)&address, length)) {
    if (errno != EINPROGRESS) return report("start loopback connect");
    struct pollfd connecting = { .fd = client, .events = POLLOUT };
    if (poll(&connecting, 1, 2000) != 1 || !(connecting.revents & POLLOUT))
      return report("complete loopback connect");
    int error = 0;
    socklen_t error_length = sizeof(error);
    if (getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &error_length) || error != 0) {
      if (error != 0) errno = error;
      return report("loopback connection status");
    }
  }
  struct pollfd watched = { .fd = listener, .events = POLLIN };
  if (poll(&watched, 1, 0) != 0 || watched.revents != 0)
    return report("bare connection must not make listener readable");
  char ch = 'Q';
  if (send(client, &ch, 1, 0) != 1 || poll(&watched, 1, 2000) != 1 ||
      !(watched.revents & POLLIN))
    return report("listener becomes readable after payload");
  const int accepted = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
  ch = 0;
  if (accepted < 0 || recv(accepted, &ch, 1, MSG_DONTWAIT) != 1 || ch != 'Q')
    return report("receive payload from accepted connection");
  seconds = 0;
  length = sizeof(seconds);
  if (setsockopt(listener, IPPROTO_TCP, TCP_DEFER_ACCEPT, &seconds, length) ||
      getsockopt(listener, IPPROTO_TCP, TCP_DEFER_ACCEPT, &seconds, &length) ||
      seconds != 0)
    return report("disable TCP_DEFER_ACCEPT");
  if (close(accepted) || close(client) || close(listener)) return report("close sockets");
  puts("TCP_DEFER_ACCEPT_DATA_READY_OK");
  return 0;
}
