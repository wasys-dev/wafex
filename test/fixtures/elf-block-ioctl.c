// SPDX-License-Identifier: MIT
// Build with:
//   cc -O2 test/fixtures/elf-block-ioctl.c -o /tmp/elf-block-ioctl
// A target run uses either:
//   /tmp/elf-block-ioctl --regular /path/to/ordinary-file
//   /tmp/elf-block-ioctl --block /path/to/virtual-block-device
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int Fail(const char* Stage) {
  fprintf(stderr, "block ioctl failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static int CheckRegularFile(const char* Path) {
  const int FD = open(Path, O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    return Fail("open regular-file probe");
  }
  struct stat Status = {0};
  if (fstat(FD, &Status) != 0 || !S_ISREG(Status.st_mode)) {
    close(FD);
    return Fail("regular-file probe is not a regular file");
  }

  const unsigned int Commands[] = {
    BLKGETSIZE64,
    BLKGETSIZE,
    BLKSSZGET,
    BLKPBSZGET,
    BLKIOMIN,
    BLKIOOPT,
    BLKALIGNOFF,
    BLKROGET,
  };
  for (unsigned int Index = 0; Index < sizeof(Commands) / sizeof(Commands[0]); ++Index) {
    unsigned long Output = 0;
    errno = 0;
    if (ioctl(FD, Commands[Index], &Output) != -1 || errno != ENOTTY) {
      close(FD);
      return Fail("block query on regular file must return ENOTTY");
    }
  }
  if (close(FD) != 0) {
    return Fail("close regular-file probe");
  }
  puts("BLOCK_IOCTL_REGULAR_ENOTTY_OK");
  return 7;
}

static int CheckBlockDevice(const char* Path) {
  const int FD = open(Path, O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    return Fail("open virtual block device");
  }
  struct stat Status = {0};
  if (fstat(FD, &Status) != 0 || !S_ISBLK(Status.st_mode)) {
    close(FD);
    return Fail("query path is not a block device");
  }

  uint64_t ByteSize = 0;
  unsigned long SectorCount = 0;
  int LogicalSectorSize = 0;
  unsigned int PhysicalSectorSize = 0;
  unsigned int IoMinimum = 0;
  unsigned int IoOptimal = 0;
  int AlignmentOffset = 0;
  int ReadOnly = 0;
  if (ioctl(FD, BLKGETSIZE64, &ByteSize) != 0 ||
      ioctl(FD, BLKGETSIZE, &SectorCount) != 0 ||
      ioctl(FD, BLKSSZGET, &LogicalSectorSize) != 0 ||
      ioctl(FD, BLKPBSZGET, &PhysicalSectorSize) != 0 ||
      ioctl(FD, BLKIOMIN, &IoMinimum) != 0 ||
      ioctl(FD, BLKIOOPT, &IoOptimal) != 0 ||
      ioctl(FD, BLKALIGNOFF, &AlignmentOffset) != 0 ||
      ioctl(FD, BLKROGET, &ReadOnly) != 0) {
    close(FD);
    return Fail("read-only geometry ioctl");
  }

  if (ByteSize == 0 || LogicalSectorSize <= 0 || PhysicalSectorSize == 0 ||
      ReadOnly < 0 || ReadOnly > 1 ||
      SectorCount > UINT64_MAX / 512 || ByteSize != (uint64_t)SectorCount * 512) {
    close(FD);
    return Fail("block geometry relationship");
  }
  (void)IoMinimum;
  (void)IoOptimal;
  (void)AlignmentOffset;
  if (close(FD) != 0) {
    return Fail("close virtual block device");
  }
  puts("BLOCK_IOCTL_READONLY_OK");
  return 7;
}

int main(int Argc, char** Argv) {
  if (Argc != 3) {
    fprintf(stderr, "usage: %s --regular|--block path\n", Argv[0]);
    return 2;
  }
  if (strcmp(Argv[1], "--regular") == 0) {
    return CheckRegularFile(Argv[2]);
  }
  if (strcmp(Argv[1], "--block") == 0) {
    return CheckBlockDevice(Argv[2]);
  }
  fprintf(stderr, "unknown mode: %s\n", Argv[1]);
  return 2;
}
