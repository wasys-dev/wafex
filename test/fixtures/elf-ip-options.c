// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-ip-options.c -o /tmp/elf-ip-options
//   /tmp/elf-ip-options
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int Fail(int Stage) {
  fprintf(stderr, "IP_OPTIONS fixture failure: stage=%d errno=%d\n", Stage, errno);
  return Stage;
}

int main(void) {
  const int FD = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (FD < 0) return Fail(10);

  const unsigned char NOP = IPOPT_NOP;
  if (setsockopt(FD, IPPROTO_IP, IP_OPTIONS, &NOP, sizeof(NOP)) != 0) {
    close(FD);
    return Fail(11);
  }

  unsigned char Options[40] = {};
  socklen_t Length = sizeof(Options);
  if (getsockopt(FD, IPPROTO_IP, IP_OPTIONS, Options, &Length) != 0 || Length != 4 ||
      Options[0] != IPOPT_NOP || Options[1] != IPOPT_END || Options[2] != IPOPT_END || Options[3] != IPOPT_END) {
    close(FD);
    return Fail(12);
  }

  unsigned char ShortOptions[2] = {};
  Length = sizeof(ShortOptions);
  if (getsockopt(FD, IPPROTO_IP, IP_OPTIONS, ShortOptions, &Length) != 0 || Length != sizeof(ShortOptions) ||
      ShortOptions[0] != IPOPT_NOP || ShortOptions[1] != IPOPT_END) {
    close(FD);
    return Fail(13);
  }

  // Linux updates optlen before copying the option payload.
  Length = 1;
  errno = 0;
  if (getsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, &Length) != -1 || errno != EFAULT || Length != 1) {
    close(FD);
    return Fail(14);
  }

  // A zero output capacity still reports the required length and never
  // touches optval.
  Length = 0;
  errno = 0;
  if (getsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, &Length) != 0 || Length != 0 || errno != 0) {
    close(FD);
    return Fail(15);
  }

  errno = 0;
  if (setsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, 41) != -1 || errno != EINVAL) {
    close(FD);
    return Fail(16);
  }

  errno = 0;
  if (setsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, 1) != -1 || errno != EFAULT) {
    close(FD);
    return Fail(17);
  }

  // RR with an undersized option length is copied first, then rejected by the
  // kernel's real IPv4 option parser.
  const unsigned char InvalidRoute[] = {IPOPT_RR, 1};
  errno = 0;
  if (setsockopt(FD, IPPROTO_IP, IP_OPTIONS, InvalidRoute, sizeof(InvalidRoute)) != -1 || errno != EINVAL) {
    close(FD);
    return Fail(18);
  }

  // Empty input clears IP_OPTIONS without reading optval. With no options,
  // getsockopt updates optlen to zero and leaves optval untouched.
  if (setsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, 0) != 0) {
    close(FD);
    return Fail(19);
  }
  Length = sizeof(Options);
  errno = 0;
  if (getsockopt(FD, IPPROTO_IP, IP_OPTIONS, (void*)(uintptr_t)UINTPTR_MAX, &Length) != 0 || Length != 0 || errno != 0) {
    close(FD);
    return Fail(20);
  }

  close(FD);
  puts("IP_OPTIONS_OK");
  return 7;
}
