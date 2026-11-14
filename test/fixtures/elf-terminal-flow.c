// SPDX-License-Identifier: MIT
// Build with: cc -O2 test/fixtures/elf-terminal-flow.c -o /tmp/elf-terminal-flow
// Use only with the private Linux/FEX test environment. The fixture creates
// and closes its own PTY pair; it never changes the invoking terminal.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int Fail(const char* Stage) {
  fprintf(stderr, "terminal flow failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static int ReadByteWithin(int FD, unsigned char Expected, const char* Stage) {
  struct pollfd PollFD = {.fd = FD, .events = POLLIN, .revents = 0};
  int Ready;
  do {
    Ready = poll(&PollFD, 1, 1000);
  } while (Ready < 0 && errno == EINTR);
  if (Ready != 1 || !(PollFD.revents & POLLIN)) {
    if (Ready == 0) errno = ETIMEDOUT;
    else if (Ready > 0) errno = EIO;
    return Fail(Stage);
  }
  unsigned char Value = 0;
  const ssize_t Received = read(FD, &Value, 1);
  if (Received != 1) {
    if (Received >= 0) errno = EIO;
    return Fail(Stage);
  }
  if (Value != Expected) {
    errno = EIO;
    return Fail(Stage);
  }
  return 0;
}

int main(void) {
  int Master = -1;
  int Slave = -1;
  int ExitCode = 1;
  int OutputStopped = 0;
  char SlavePath[128];

  Master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
  if (Master < 0) return Fail("open private PTY master");
  if (grantpt(Master) != 0 || unlockpt(Master) != 0) {
    Fail("grant/unlock private PTY");
    goto Cleanup;
  }
  if (ptsname_r(Master, SlavePath, sizeof(SlavePath)) != 0) {
    Fail("resolve private PTY slave");
    goto Cleanup;
  }
  Slave = open(SlavePath, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
  if (Slave < 0) {
    Fail("open private PTY slave");
    goto Cleanup;
  }

  struct termios Settings;
  if (tcgetattr(Slave, &Settings) != 0) {
    Fail("read PTY settings");
    goto Cleanup;
  }
  cfmakeraw(&Settings);
  Settings.c_iflag |= IXON;
  Settings.c_cc[VSTOP] = 0x13;
  Settings.c_cc[VSTART] = 0x11;
  if (tcsetattr(Slave, TCSANOW, &Settings) != 0) {
    Fail("set PTY flow-control characters");
    goto Cleanup;
  }

  // TCIOFF and TCION ask the line discipline to send the configured control
  // characters. Reading the PTY master observes the actual bytes.
  if (ioctl(Slave, TCXONC, TCIOFF) != 0) {
    Fail("TCIOFF");
    goto Cleanup;
  }
  if (ReadByteWithin(Master, 0x13, "observe TCIOFF stop character") != 0) {
    goto Cleanup;
  }
  if (ioctl(Slave, TCXONC, TCION) != 0) {
    Fail("TCION");
    goto Cleanup;
  }
  if (ReadByteWithin(Master, 0x11, "observe TCION start character") != 0) {
    goto Cleanup;
  }

  // TCOOFF must stop writes without blocking this process; after TCOON the
  // same private PTY accepts and delivers output again.
  if (ioctl(Slave, TCXONC, TCOOFF) != 0) {
    Fail("TCOOFF");
    goto Cleanup;
  }
  OutputStopped = 1;
  errno = 0;
  if (write(Slave, "x", 1) != -1 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
    Fail("TCOOFF stops nonblocking PTY output");
    goto Cleanup;
  }
  if (ioctl(Slave, TCXONC, TCOON) != 0) {
    Fail("TCOON");
    goto Cleanup;
  }
  OutputStopped = 0;
  if (write(Slave, "r", 1) != 1) {
    Fail("write after TCOON");
    goto Cleanup;
  }
  if (ReadByteWithin(Master, 'r', "observe output after TCOON") != 0) {
    goto Cleanup;
  }

  // TCXONC switches on the entire x86-64 unsigned-long argument. A selector
  // with bit 32 set is invalid, must not be truncated to TCOOFF, and must
  // leave output flowing.
  errno = 0;
  if (ioctl(Slave, TCXONC, 1UL << 32) != -1 || errno != EINVAL) {
    Fail("TCXONC preserves high selector bits");
    goto Cleanup;
  }
  if (write(Slave, "h", 1) != 1) {
    Fail("write after invalid high selector");
    goto Cleanup;
  }
  if (ReadByteWithin(Master, 'h', "high selector did not stop output") != 0) {
    goto Cleanup;
  }

  errno = 0;
  if (ioctl(Slave, TCXONC, 4) != -1 || errno != EINVAL) {
    Fail("invalid TCXONC selector");
    goto Cleanup;
  }
  errno = 0;
  if (ioctl(-1, TCXONC, TCOOFF) != -1 || errno != EBADF) {
    Fail("TCXONC bad-fd precedence");
    goto Cleanup;
  }

  puts("TERMINAL_FLOW_OK");
  ExitCode = 7;

Cleanup:
  if (OutputStopped && Slave >= 0) (void)ioctl(Slave, TCXONC, TCOON);
  if (Slave >= 0) close(Slave);
  if (Master >= 0) close(Master);
  return ExitCode;
}
