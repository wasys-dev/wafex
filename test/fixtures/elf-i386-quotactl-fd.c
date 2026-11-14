// SPDX-License-Identifier: MIT
// Native i386 reference for the generic quotactl_fd compat ABI. It only
// performs read-only quota queries; filesystems without active quotas report
// their real kernel error with the conventional skip status 77.
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/quota.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_quotactl_fd
#define SYS_quotactl_fd 443
#endif

_Static_assert(sizeof(struct if_dqblk) == 68, "i386 compat if_dqblk size");
_Static_assert(offsetof(struct if_dqblk, dqb_valid) == 64, "i386 compat dqb_valid offset");
_Static_assert(sizeof(struct if_dqinfo) == 24, "i386 compat if_dqinfo size");
_Static_assert(sizeof(struct if_nextdqblk) == 72, "i386 compat if_nextdqblk size");
_Static_assert(offsetof(struct if_nextdqblk, dqb_id) == 68, "i386 compat dqb_id offset");

struct DqblkWithTail {
  struct if_dqblk Dq;
  uint32_t Tail;
};

struct NextDqblkWithTail {
  struct if_nextdqblk Dq;
  uint32_t Tail;
};

_Static_assert(offsetof(struct DqblkWithTail, Tail) == 68, "68-byte old quota output boundary");
_Static_assert(offsetof(struct NextDqblkWithTail, Tail) == 72, "72-byte next quota output boundary");

static long QuotaCall(unsigned int FD, unsigned int Command, unsigned int ID, void* Argument) {
  errno = 0;
  return syscall(SYS_quotactl_fd, FD, Command, ID, Argument);
}

static int ReportUnavailable(int Error) {
  printf("QUOTA_I386_UNAVAILABLE errno=%d\n", Error);
  return 77;
}

int main(void) {
  int FD = open("/", O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    fprintf(stderr, "QUOTA_I386_FAIL open errno=%d\n", errno);
    return 1;
  }

  // quotactl_fd checks its descriptor before dereferencing addr. This probe
  // is read-only and must fail with EBADF without touching the sentinel.
  if (QuotaCall(UINT32_MAX, QCMD(Q_SETQUOTA, USRQUOTA), 0, (void*)UINTPTR_MAX) != -1 || errno != EBADF) {
    fprintf(stderr, "QUOTA_I386_FAIL fd-order errno=%d\n", errno);
    close(FD);
    return 1;
  }

  uint32_t Format = 0;
  if (QuotaCall((unsigned int)FD, QCMD(Q_GETFMT, USRQUOTA), 0, &Format) != 0) {
    const int Error = errno;
    close(FD);
    return ReportUnavailable(Error);
  }

  struct if_dqinfo Info;
  if (QuotaCall((unsigned int)FD, QCMD(Q_GETINFO, USRQUOTA), 0, &Info) != 0) {
    fprintf(stderr, "QUOTA_I386_FAIL getinfo errno=%d\n", errno);
    close(FD);
    return 1;
  }

  struct DqblkWithTail Dq = {.Tail = 0xdecafbad};
  if (QuotaCall((unsigned int)FD, QCMD(Q_GETQUOTA, USRQUOTA), (unsigned int)getuid(), &Dq.Dq) != 0) {
    fprintf(stderr, "QUOTA_I386_FAIL getquota errno=%d\n", errno);
    close(FD);
    return 1;
  }
  if (Dq.Tail != 0xdecafbad) {
    fprintf(stderr, "QUOTA_I386_FAIL getquota-copy-size\n");
    close(FD);
    return 1;
  }

  struct NextDqblkWithTail Next = {.Tail = 0xdecafbad};
  if (QuotaCall((unsigned int)FD, QCMD(Q_GETNEXTQUOTA, USRQUOTA), 0, &Next.Dq) != 0) {
    fprintf(stderr, "QUOTA_I386_FAIL getnextquota errno=%d\n", errno);
    close(FD);
    return 1;
  }
  if (Next.Tail != 0xdecafbad) {
    fprintf(stderr, "QUOTA_I386_FAIL getnextquota-copy-size\n");
    close(FD);
    return 1;
  }

  close(FD);
  puts("QUOTA_I386_OK");
  return 0;
}
