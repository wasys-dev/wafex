// SPDX-License-Identifier: MIT
// Build with: cc -O2 -Wall -Wextra -static-pie -Wl,--build-id=none
//   test/fixtures/elf-tty-ptpeer.c -o /tmp/elf-tty-ptpeer
// Exercises TIOCGPTPEER's scalar open-flags argument and the returned slave
// descriptor using a private PTY pair.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#ifndef TIOCGPTPEER
#define TIOCGPTPEER 0x5441
#endif

static int fail(int Code, const char *Step) {
  fprintf(stderr, "TIOCGPTPEER %s failed: errno=%d\n", Step, errno);
  return Code;
}

static int transfer(int From, int To, char Byte, const char *Step, int Code) {
  struct pollfd Poll = { .fd = To, .events = POLLIN };
  char Received = 0;
  if (write(From, &Byte, 1) != 1) {
    return fail(Code, "write");
  }
  int Ready;
  do {
    Ready = poll(&Poll, 1, 1000);
  } while (Ready < 0 && errno == EINTR);
  if (Ready != 1 || !(Poll.revents & POLLIN)) {
    return fail(Code, Step);
  }
  if (read(To, &Received, 1) != 1 || Received != Byte) {
    return fail(Code, "read");
  }
  return 0;
}

int main(void) {
  int Master = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (Master < 0) {
    return fail(1, "open /dev/ptmx");
  }

  int Unlock = 0;
  if (ioctl(Master, TIOCSPTLCK, &Unlock) != 0) {
    close(Master);
    return fail(2, "TIOCSPTLCK");
  }

  int Peer = ioctl(Master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (Peer < 0) {
    close(Master);
    return fail(3, "TIOCGPTPEER");
  }

  int DescriptorFlags = fcntl(Peer, F_GETFD);
  if (DescriptorFlags < 0 || !(DescriptorFlags & FD_CLOEXEC)) {
    close(Peer);
    close(Master);
    return fail(4, "FD_CLOEXEC");
  }

  struct termios Termios;
  if (tcgetattr(Peer, &Termios) != 0) {
    close(Peer);
    close(Master);
    return fail(5, "tcgetattr");
  }
  cfmakeraw(&Termios);
  if (tcsetattr(Peer, TCSANOW, &Termios) != 0) {
    close(Peer);
    close(Master);
    return fail(6, "tcsetattr");
  }

  int Result = transfer(Master, Peer, 'M', "master-to-peer", 7);
  if (Result == 0) {
    Result = transfer(Peer, Master, 'S', "peer-to-master", 8);
  }

  int PeerClose = close(Peer);
  int MasterClose = close(Master);
  if (Result != 0) {
    return Result;
  }
  if (PeerClose != 0 || MasterClose != 0) {
    return fail(9, "close");
  }

  static const char Success[] = "TIOCGPTPEER_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) {
    return fail(10, "stdout");
  }
  return 7;
}
