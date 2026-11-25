// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
  const int fd = memfd_create("dirty-eof-write", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, 100) != 0) return 1;
  volatile unsigned char *shared = mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
  const volatile unsigned char *clean = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
  if (shared == MAP_FAILED || clean == MAP_FAILED) return 2;
  shared[91] = 0x71;
  shared[120] = 0xc2;
  const unsigned char byte = 0x42;
  if (lseek(fd, 5, SEEK_SET) != 5 || write(fd, &byte, 1) != 1) return 3;
  struct stat status;
  unsigned char actual;
  if (fstat(fd, &status) != 0 || status.st_size != 100 || lseek(fd, 0, SEEK_CUR) != 6 ||
      pread(fd, &actual, 1, 5) != 1 || actual != byte) return 4;
  if (shared[5] != byte || clean[5] != byte || shared[91] != 0x71 || shared[120] != 0xc2) {
    fprintf(stderr, "aliases shared=%u private=%u unrelated=%u tail=%u\n",
            shared[5], clean[5], shared[91], shared[120]);
    return 5;
  }
  puts("DIRTY_EOF_WRITE_COHERENCE_OK");
  return 0;
}
