// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int fail(const char* Message) {
  perror(Message);
  return 1;
}

int main(void) {
  char Path[] = "/tmp/fex-splice-shared-dirty-XXXXXX";
  const int FileFD = mkstemp(Path);
  if (FileFD < 0) {
    return fail("mkstemp");
  }
  if (ftruncate(FileFD, 4096) != 0) {
    close(FileFD);
    unlink(Path);
    return fail("ftruncate");
  }

  unsigned char* Mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, FileFD, 0);
  if (Mapping == MAP_FAILED) {
    close(FileFD);
    unlink(Path);
    return fail("mmap MAP_SHARED file");
  }

  static const unsigned char Payload[] = {0x73, 0x70, 0x6c, 0x69, 0x63, 0x65, 0x21, 0xa5};
  memcpy(Mapping + 128, Payload, sizeof(Payload));
  if (lseek(FileFD, 128, SEEK_SET) != 128) {
    munmap(Mapping, 4096);
    close(FileFD);
    unlink(Path);
    return fail("lseek input position");
  }

  int PipeFDs[2];
  if (pipe2(PipeFDs, O_CLOEXEC) != 0) {
    munmap(Mapping, 4096);
    close(FileFD);
    unlink(Path);
    return fail("pipe2");
  }

  const ssize_t SpliceResult = splice(FileFD, NULL, PipeFDs[1], NULL, sizeof(Payload), SPLICE_F_MOVE);
  if (SpliceResult != (ssize_t)sizeof(Payload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, 4096);
    close(FileFD);
    unlink(Path);
    if (SpliceResult < 0) {
      return fail("splice dirty MAP_SHARED data");
    }
    fprintf(stderr, "unexpected splice length: %zd\n", SpliceResult);
    return 1;
  }

  unsigned char Readback[sizeof(Payload)] = {0};
  const ssize_t ReadResult = read(PipeFDs[0], Readback, sizeof(Readback));
  if (ReadResult != (ssize_t)sizeof(Readback) || memcmp(Readback, Payload, sizeof(Payload)) != 0) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, 4096);
    close(FileFD);
    unlink(Path);
    if (ReadResult < 0) {
      return fail("read splice pipe");
    }
    fputs("splice pipe returned stale or short file data\n", stderr);
    return 1;
  }

  if (lseek(FileFD, 0, SEEK_CUR) != 128 + (off_t)sizeof(Payload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, 4096);
    close(FileFD);
    unlink(Path);
    fputs("splice did not advance the shared file position\n", stderr);
    return 1;
  }

  close(PipeFDs[0]);
  close(PipeFDs[1]);
  munmap(Mapping, 4096);
  close(FileFD);
  unlink(Path);
  puts("SPLICE_SHARED_DIRTY_OK");
  return 0;
}
