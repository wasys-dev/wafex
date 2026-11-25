// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef BLKGETDISKSEQ
#define BLKGETDISKSEQ 0x80081280UL
#endif
#ifndef BLKROTATIONAL
#define BLKROTATIONAL 0x127eUL
#endif

_Static_assert(BLKGETDISKSEQ == 0x80081280UL, "BLKGETDISKSEQ has a fixed-width result");
_Static_assert(BLKROTATIONAL == 0x127eUL, "BLKROTATIONAL has the same number on both x86 ABIs");

static int fail(const char *stage) {
  fprintf(stderr, "block disk attributes: %s (errno=%d)\n", stage, errno);
  return 1;
}

int main(int argc, char **argv) {
  int other = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (other < 0) return fail("open a non-block descriptor");
  void *inaccessible = (void *)UINTPTR_MAX;
  if (ioctl(-1, BLKGETDISKSEQ, inaccessible) != -1 || errno != EBADF ||
      ioctl(-1, BLKROTATIONAL, inaccessible) != -1 || errno != EBADF ||
      ioctl(other, BLKGETDISKSEQ, inaccessible) != -1 || errno != ENOTTY ||
      ioctl(other, BLKROTATIONAL, inaccessible) != -1 || errno != ENOTTY)
    return fail("report descriptor errors before copying results");
  if (close(other) != 0) return fail("close non-block descriptor");
  if (argc == 2 && strcmp(argv[1], "--errors-only") == 0) {
    puts("BLOCK_DISK_ATTRIBUTES_ERRORS_OK");
    return 0;
  }

  const char *path = argc == 2 ? argv[1] : "/dev/vda";
  int disk = open(path, O_RDONLY | O_CLOEXEC);
  if (disk < 0) return fail("open a block device read-only");
  uint64_t sequence[] = {0, UINT64_C(0xbeef5a5aa5a5dcba)};
  uint64_t repeated = 0;
  if (ioctl(disk, BLKGETDISKSEQ, &sequence[0]) != 0 || sequence[0] == 0 ||
      sequence[1] != UINT64_C(0xbeef5a5aa5a5dcba) ||
      ioctl(disk, BLKGETDISKSEQ, &repeated) != 0 || repeated != sequence[0])
    return fail("read the same 64-bit disk sequence twice");

  uint16_t rotational[] = {UINT16_MAX, 0x1b2c, 0x3d4e, 0x5f6a};
  if (ioctl(disk, BLKROTATIONAL, &rotational[0]) != 0 || rotational[0] > 1 ||
      rotational[1] != 0x1b2c || rotational[2] != 0x3d4e || rotational[3] != 0x5f6a)
    return fail("write a two-byte Boolean rotational value without touching adjacent bytes");
  if (ioctl(disk, BLKGETDISKSEQ, inaccessible) != -1 || errno != EFAULT ||
      ioctl(disk, BLKROTATIONAL, inaccessible) != -1 || errno != EFAULT)
    return fail("report a bad output address on a block device");
  if (close(disk) != 0) return fail("close block device");
  puts("BLOCK_DISK_ATTRIBUTES_OK");
  return 0;
}
