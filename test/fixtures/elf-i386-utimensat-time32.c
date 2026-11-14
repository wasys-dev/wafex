// SPDX-License-Identifier: MIT
// Exercise the i386 utimensat timespec32 input ABI and validation ordering.
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct old_timespec32 {
  int32_t tv_sec;
  int32_t tv_nsec;
};

_Static_assert(sizeof(struct old_timespec32) == 8, "i386 old_timespec32 ABI");

static int CheckTimes(int FD, int32_t AtimeSec, int32_t AtimeNsec, int32_t MtimeSec, int32_t MtimeNsec) {
  struct stat64 Result;
  if (fstat64(FD, &Result) != 0) {
    return 1;
  }
  return Result.st_atim.tv_sec != AtimeSec || Result.st_atim.tv_nsec != AtimeNsec ||
         Result.st_mtim.tv_sec != MtimeSec || Result.st_mtim.tv_nsec != MtimeNsec;
}

int main(void) {
  char Path[] = "/tmp/fex-i386-utimensat-XXXXXX";
  const int FD = mkstemp(Path);
  if (FD < 0) {
    return 21;
  }

  const struct old_timespec32 Explicit[2] = {{12345, 987654321}, {23456, 123456789}};
  if (syscall(SYS_utimensat, AT_FDCWD, Path, Explicit, 0) != 0 ||
      CheckTimes(FD, 12345, 987654321, 23456, 123456789)) {
    return 22;
  }

  const time_t BeforeNow = time(NULL);
  const struct old_timespec32 NowOmit[2] = {{INT32_MAX, UTIME_NOW}, {INT32_MIN, UTIME_OMIT}};
  if (syscall(SYS_utimensat, AT_FDCWD, Path, NowOmit, 0) != 0) {
    return 23;
  }
  struct stat64 Result;
  if (fstat64(FD, &Result) != 0 || Result.st_atim.tv_sec < BeforeNow || Result.st_atim.tv_nsec < 0 ||
      Result.st_atim.tv_nsec >= 1000000000 || Result.st_mtim.tv_sec != 23456 || Result.st_mtim.tv_nsec != 123456789) {
    return 24;
  }

  const struct old_timespec32 BothOmit[2] = {{INT32_MAX, UTIME_OMIT}, {INT32_MAX, UTIME_OMIT}};
  errno = 0;
  if (syscall(SYS_utimensat, -999, (const char*)1, BothOmit, 0x7fffffff) != 0) {
    return 25;
  }

  const time_t BeforeTouch = time(NULL);
  if (syscall(SYS_utimensat, AT_FDCWD, Path, NULL, 0) != 0 || fstat64(FD, &Result) != 0 ||
      Result.st_atim.tv_sec < BeforeTouch || Result.st_atim.tv_nsec < 0 || Result.st_atim.tv_nsec >= 1000000000 ||
      Result.st_atim.tv_sec != Result.st_mtim.tv_sec || Result.st_atim.tv_nsec != Result.st_mtim.tv_nsec) {
    return 26;
  }

  const struct old_timespec32 FDTime[2] = {{34567, 7654321}, {45678, 87654321}};
  if (syscall(SYS_utimensat, FD, NULL, FDTime, 0) != 0 || CheckTimes(FD, 34567, 7654321, 45678, 87654321)) {
    return 27;
  }

  const struct old_timespec32 InvalidNsec[2] = {{1, 1000000000}, {2, 0}};
  errno = 0;
  if (syscall(SYS_utimensat, AT_FDCWD, (const char*)1, InvalidNsec, 0x40000000) != -1 || errno != EINVAL) {
    return 28;
  }
  errno = 0;
  if (syscall(SYS_utimensat, AT_FDCWD, Path, InvalidNsec, 0) != -1 || errno != EINVAL) {
    return 29;
  }

  errno = 0;
  if (syscall(SYS_utimensat, AT_FDCWD, (const char*)1, (const void*)1, 0) != -1 || errno != EFAULT) {
    return 30;
  }
  errno = 0;
  if (syscall(SYS_utimensat, AT_FDCWD, NULL, NULL, 0) != -1 || errno != EFAULT) {
    return 31;
  }

  if (close(FD) != 0 || unlink(Path) != 0) {
    return 32;
  }
  puts("UTIMENSAT32_OK");
  return 7;
}
