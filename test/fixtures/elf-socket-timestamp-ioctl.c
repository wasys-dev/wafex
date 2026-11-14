// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 test/fixtures/elf-socket-timestamp-ioctl.c -o /tmp/elf-socket-timestamp-ioctl
//   /tmp/elf-socket-timestamp-ioctl
// Uses only a private UDP loopback pair and anonymous memory.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sockios.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

struct WireTime {
  int64_t Sec;
  int64_t Subsec;
};

static int Fail(const char* Stage) {
  fprintf(stderr, "socket timestamp ioctl failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

int main(void) {
  const int Receiver = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (Receiver < 0) return Fail("create receiver");
  const int Sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (Sender < 0) {
    close(Receiver);
    return Fail("create sender");
  }

  struct sockaddr_in Destination = {0};
  Destination.sin_family = AF_INET;
  Destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Destination.sin_port = 0;
  if (bind(Receiver, (const struct sockaddr*)&Destination, sizeof(Destination)) != 0) {
    close(Sender);
    close(Receiver);
    return Fail("bind receiver");
  }
  socklen_t DestinationLength = sizeof(Destination);
  if (getsockname(Receiver, (struct sockaddr*)&Destination, &DestinationLength) != 0) {
    close(Sender);
    close(Receiver);
    return Fail("query receiver address");
  }

  struct WireTime Timestamp = {0};
  errno = 0;
  if (ioctl(Receiver, SIOCGSTAMP_OLD, &Timestamp) != -1 || errno != ENOENT) {
    close(Sender);
    close(Receiver);
    return Fail("no received datagram returns ENOENT");
  }
  errno = 0;
  if (ioctl(Receiver, SIOCGSTAMP_OLD, (void*)(uintptr_t)UINTPTR_MAX) != -1 || errno != ENOENT) {
    close(Sender);
    close(Receiver);
    return Fail("kernel ENOENT precedes invalid output copy");
  }

  static const char Payload[] = "stamp";
  if (sendto(Sender, Payload, sizeof(Payload), 0, (const struct sockaddr*)&Destination, sizeof(Destination)) !=
      (ssize_t)sizeof(Payload)) {
    close(Sender);
    close(Receiver);
    return Fail("send loopback datagram");
  }
  struct pollfd PollFD = {.fd = Receiver, .events = POLLIN};
  if (poll(&PollFD, 1, 3000) != 1 || !(PollFD.revents & POLLIN)) {
    close(Sender);
    close(Receiver);
    return Fail("wait for loopback datagram");
  }
  char Received[sizeof(Payload)] = {0};
  if (recv(Receiver, Received, sizeof(Received), 0) != (ssize_t)sizeof(Received) ||
      memcmp(Received, Payload, sizeof(Payload)) != 0) {
    close(Sender);
    close(Receiver);
    return Fail("receive loopback datagram");
  }

  struct WireTime OldTimeval = {0};
  struct WireTime NewTimeval = {0};
  struct WireTime OldTimespec = {0};
  struct WireTime NewTimespec = {0};
  if (ioctl(Receiver, SIOCGSTAMP_OLD, &OldTimeval) != 0 ||
      ioctl(Receiver, SIOCGSTAMP_NEW, &NewTimeval) != 0 ||
      ioctl(Receiver, SIOCGSTAMPNS_OLD, &OldTimespec) != 0 ||
      ioctl(Receiver, SIOCGSTAMPNS_NEW, &NewTimespec) != 0) {
    close(Sender);
    close(Receiver);
    return Fail("read old/new timestamp ioctl forms");
  }
  if (OldTimeval.Sec <= 0 || OldTimeval.Sec != NewTimeval.Sec ||
      OldTimespec.Sec != OldTimeval.Sec || NewTimespec.Sec != OldTimeval.Sec ||
      OldTimeval.Subsec < 0 || OldTimeval.Subsec >= 1000000 || OldTimeval.Subsec != NewTimeval.Subsec ||
      OldTimespec.Subsec < 0 || OldTimespec.Subsec >= 1000000000 || OldTimespec.Subsec != NewTimespec.Subsec ||
      OldTimeval.Subsec != OldTimespec.Subsec / 1000) {
    close(Sender);
    close(Receiver);
    errno = 0;
    return Fail("old/new timeval and timespec64 layout conversion");
  }

  // The ioctl itself succeeds into an owned host object, then guest copyout
  // must reject a read-only destination with EFAULT.
  static const struct WireTime ReadOnlyOutput = {0};
  errno = 0;
  if (ioctl(Receiver, SIOCGSTAMPNS_NEW, (void*)&ReadOnlyOutput) != -1 || errno != EFAULT) {
    close(Sender);
    close(Receiver);
    return Fail("read-only timestamp output");
  }

  close(Sender);
  close(Receiver);
  puts("SOCKET_TIMESTAMP_IOCTL_OK");
  return 7;
}
