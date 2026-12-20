// SPDX-License-Identifier: MIT
// Build with either aarch64-linux-gnu-gcc or x86_64-linux-gnu-gcc -static -O2.
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void) {
  int ep = epoll_create1(EPOLL_CLOEXEC);
  assert(ep >= 0);
  const uint64_t cookies[] = {0x123456789abcdef0ULL, 0xfedcba9876543210ULL};
  int fd[2];
  for (int i = 0; i < 2; ++i) {
    fd[i] = eventfd(1, EFD_NONBLOCK);
    assert(fd[i] >= 0);
    struct epoll_event event;
    memset(&event, 0xa5, sizeof event);
    event.events = EPOLLIN;
    event.data.u64 = cookies[i];
    assert(epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &event) == 0);
  }
  for (int i = 0; i < 3; ++i) {
    struct epoll_event out[3];
    memset(out, 0x5a, sizeof out);
    int n;
    if (i == 0) n = epoll_wait(ep, out, 2, 0);
    else if (i == 1) n = epoll_pwait(ep, out, 2, 0, NULL);
    else {
      struct timespec timeout = {0};
      n = syscall(SYS_epoll_pwait2, ep, out, 2, &timeout, NULL, 8);
    }
    assert(n == 2);
    assert(out[0].events == EPOLLIN && out[1].events == EPOLLIN);
    assert((out[0].data.u64 == cookies[0] && out[1].data.u64 == cookies[1]) ||
           (out[1].data.u64 == cookies[0] && out[0].data.u64 == cookies[1]));
    assert(out[2].events == 0x5a5a5a5au && out[2].data.u64 == 0x5a5a5a5a5a5a5a5aULL);
  }
  for (int i = 0; i < 2; ++i) {
    assert(epoll_ctl(ep, EPOLL_CTL_DEL, fd[i], NULL) == 0);
    close(fd[i]);
  }
  close(ep);
  puts("epoll event layout checks passed");
}
