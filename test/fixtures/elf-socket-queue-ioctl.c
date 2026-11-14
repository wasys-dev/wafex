// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 test/fixtures/elf-socket-queue-ioctl.c -o /tmp/elf-socket-queue-ioctl
//   /tmp/elf-socket-queue-ioctl
// The fixture only creates a loopback TCP connection and private anonymous
// memory. It does not access external interfaces or files.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int Fail(const char* Stage) {
  fprintf(stderr, "socket queue ioctl failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

int main(void) {
  int Listener = -1;
  int Client = -1;
  int Accepted = -1;
  void* Mapping = MAP_FAILED;
  int ExitCode = 1;

  Listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (Listener < 0) return Fail("create loopback listener");

  struct sockaddr_in Address = {0};
  Address.sin_family = AF_INET;
  Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Address.sin_port = 0;
  if (bind(Listener, (const struct sockaddr*)&Address, sizeof(Address)) != 0) {
    Fail("bind loopback listener");
    goto Cleanup;
  }

  socklen_t AddressLength = sizeof(Address);
  if (getsockname(Listener, (struct sockaddr*)&Address, &AddressLength) != 0 || listen(Listener, 1) != 0) {
    Fail("prepare loopback listener");
    goto Cleanup;
  }

  Client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (Client < 0) {
    Fail("create loopback client");
    goto Cleanup;
  }
  if (connect(Client, (const struct sockaddr*)&Address, sizeof(Address)) != 0) {
    Fail("connect loopback client");
    goto Cleanup;
  }
  Accepted = accept4(Listener, NULL, NULL, SOCK_CLOEXEC);
  if (Accepted < 0) {
    Fail("accept loopback client");
    goto Cleanup;
  }
  if (send(Client, "queue", 5, 0) != 5) {
    Fail("send loopback payload");
    goto Cleanup;
  }

  int Mark = -1;
  if (ioctl(Accepted, SIOCATMARK, &Mark) != 0 || Mark != 0) {
    Fail("SIOCATMARK output");
    goto Cleanup;
  }

  int Queue = -1;
  if (ioctl(Client, SIOCOUTQ, &Queue) != 0 || Queue < 0) {
    Fail("SIOCOUTQ output");
    goto Cleanup;
  }
  int TtyQueue = -1;
  if (ioctl(Client, TIOCOUTQ, &TtyQueue) != 0 || TtyQueue < 0) {
    Fail("TIOCOUTQ alias output");
    goto Cleanup;
  }
  int NotSent = -1;
  if (ioctl(Client, SIOCOUTQNSD, &NotSent) != 0 || NotSent < 0) {
    Fail("SIOCOUTQNSD output");
    goto Cleanup;
  }

  // A bad output address must not override the host ioctl's fd error.
  errno = 0;
  if (ioctl(-1, SIOCOUTQ, (int*)(uintptr_t)UINTPTR_MAX) != -1 || errno != EBADF) {
    Fail("bad fd precedes bad output pointer");
    goto Cleanup;
  }

  const long PageSize = sysconf(_SC_PAGESIZE);
  if (PageSize <= 0) {
    Fail("query page size");
    goto Cleanup;
  }
  Mapping = mmap(NULL, (size_t)PageSize * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    Fail("allocate output pages");
    goto Cleanup;
  }
  unsigned char* Boundary = (unsigned char*)Mapping + PageSize;
  unsigned char* CrossPageOutput = Boundary - 2;
  CrossPageOutput[0] = 0x5a;
  CrossPageOutput[1] = 0xa5;
  if (mprotect(Boundary, (size_t)PageSize, PROT_READ) != 0) {
    Fail("protect second output page");
    goto Cleanup;
  }

  errno = 0;
  if (ioctl(Client, SIOCOUTQ, (int*)CrossPageOutput) != -1 || errno != EFAULT) {
    Fail("cross-page output copy fault");
    goto Cleanup;
  }
  if (CrossPageOutput[0] != 0x5a || CrossPageOutput[1] != 0xa5) {
    Fail("failed output partially modified writable page");
    goto Cleanup;
  }

  puts("SOCKET_QUEUE_IOCTL_OK");
  ExitCode = 7;

Cleanup:
  if (Mapping != MAP_FAILED) munmap(Mapping, (size_t)sysconf(_SC_PAGESIZE) * 2);
  if (Accepted >= 0) close(Accepted);
  if (Client >= 0) close(Client);
  if (Listener >= 0) close(Listener);
  return ExitCode;
}
