// SPDX-License-Identifier: MIT
// Build with: cc -O2 test/fixtures/elf-terminal-flush-break.c -o /tmp/elf-terminal-flush-break
// Run only with the private Linux/FEX test environment: this fixture owns a
// fresh PTY pair and never changes the invoking terminal.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int Fail(const char* Stage) {
  fprintf(stderr, "terminal flush/break failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

int main(void) {
  int Master = -1;
  int Slave = -1;
  int ExitCode = 1;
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
  if (tcsetattr(Slave, TCSANOW, &Settings) != 0) {
    Fail("set PTY raw mode");
    goto Cleanup;
  }

  // Input sent by the master is available to the slave in raw mode. The
  // x86-64 ioctl third argument is an unsigned long, not an int: a high-bit
  // selector must reach the kernel unchanged and fail validation without
  // flushing the pending input.
  static const char Input[] = "drop-input";
  if (write(Master, Input, sizeof(Input) - 1) != (ssize_t)(sizeof(Input) - 1)) {
    Fail("write PTY input");
    goto Cleanup;
  }
  errno = 0;
  if (ioctl(Slave, TCFLSH, (unsigned long)TCIFLUSH | (1UL << 32)) != -1 || errno != EINVAL) {
    Fail("TCFLSH preserves the high bits of its x86-64 argument");
    goto Cleanup;
  }
  char ReadBack[sizeof(Input) - 1];
  if (read(Slave, ReadBack, sizeof(ReadBack)) != (ssize_t)sizeof(ReadBack) ||
      memcmp(ReadBack, Input, sizeof(ReadBack)) != 0) {
    Fail("invalid high-bit TCFLSH did not preserve pending input");
    goto Cleanup;
  }

  if (write(Master, Input, sizeof(Input) - 1) != (ssize_t)(sizeof(Input) - 1)) {
    Fail("write PTY input for valid flush");
    goto Cleanup;
  }
  if (ioctl(Slave, TCFLSH, TCIFLUSH) != 0) {
    Fail("flush PTY input");
    goto Cleanup;
  }
  char Byte;
  errno = 0;
  if (read(Slave, &Byte, 1) != -1 || errno != EAGAIN) {
    Fail("input queue is empty after TCFLSH(TCIFLUSH)");
    goto Cleanup;
  }

  errno = 0;
  if (ioctl(Slave, TCFLSH, TCIFLUSH) != 0) {
    Fail("TCFLSH accepts the input-flush selector");
    goto Cleanup;
  }

  errno = 0;
  if (ioctl(Slave, TCFLSH, 3) != -1 || errno != EINVAL) {
    Fail("invalid TCFLSH selector reaches tty validation");
    goto Cleanup;
  }

  // Exercise the output-flush selector on this private PTY. PTY output can be
  // delivered to the master immediately, so the fixture does not assume that
  // TCOFLUSH can retract bytes already delivered to the peer's line discipline.
  static const char Output[] = "pty-output";
  if (write(Slave, Output, sizeof(Output) - 1) != (ssize_t)(sizeof(Output) - 1)) {
    Fail("write PTY output");
    goto Cleanup;
  }
  if (ioctl(Slave, TCFLSH, TCOFLUSH) != 0) {
    Fail("invoke TCFLSH(TCOFLUSH)");
    goto Cleanup;
  }

  // A nonzero machine-word TCSBRK argument performs the tty check without
  // sending a break. The high bit is significant because the kernel tests
  // the original unsigned long (zero would request a timed break).
  if (ioctl(Slave, TCSBRK, 1UL << 32) != 0) {
    Fail("TCSBRK preserves the high-bit nonzero argument");
    goto Cleanup;
  }

  // Invalid descriptors take precedence over the command's scalar argument.
  errno = 0;
  if (ioctl(-1, TCFLSH, 3) != -1 || errno != EBADF) {
    Fail("TCFLSH bad-fd precedence");
    goto Cleanup;
  }
  errno = 0;
  if (ioctl(-1, TCSBRK, 1) != -1 || errno != EBADF) {
    Fail("TCSBRK bad-fd precedence");
    goto Cleanup;
  }

  puts("TERMINAL_FLUSH_BREAK_OK");
  ExitCode = 7;

Cleanup:
  if (Slave >= 0) close(Slave);
  if (Master >= 0) close(Master);
  return ExitCode;
}
