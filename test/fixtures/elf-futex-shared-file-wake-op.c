// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-futex-shared-file-wake-op.c -o /tmp/elf-futex-shared-file-wake-op
//   /tmp/elf-futex-shared-file-wake-op
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { GuestPageSize = 4096 };

static int Fail(const char* Stage) {
  fprintf(stderr, "shared-file futex wake-op failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long WakeOp(uint32_t* WakeAddress, uint32_t* AtomicAddress, uint32_t EncodedOperation) {
  return syscall(SYS_futex, (uintptr_t)WakeAddress, FUTEX_WAKE_OP, 0, 0,
                 (uintptr_t)AtomicAddress, EncodedOperation);
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;
  const int FD = memfd_create("fex-futex-shared-file-wake-op", MFD_CLOEXEC);
  if (FD < 0) {
    return Fail("memfd_create");
  }
  if (ftruncate(FD, GuestPageSize) != 0) {
    close(FD);
    return Fail("ftruncate");
  }

  const uint32_t InitialWords[2] = {0, 41};
  if (pwrite(FD, InitialWords, sizeof(InitialWords), 0) != (ssize_t)sizeof(InitialWords)) {
    close(FD);
    return Fail("initialize file contents");
  }
  uint32_t* Words = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Words == MAP_FAILED) {
    close(FD);
    return Fail("MAP_SHARED");
  }
  if (msync(Words, GuestPageSize, MS_SYNC) != 0) {
    munmap(Words, GuestPageSize);
    close(FD);
    return Fail("initial msync");
  }

  const uint32_t AddOneIfWakeWordIsZero = (FUTEX_OP_ADD << 28) | (FUTEX_OP_CMP_EQ << 24) | (1U << 12);
  errno = 0;
  const long WakeResult = WakeOp(&Words[0], &Words[1], AddOneIfWakeWordIsZero);
  if (WakeResult != 0 || errno != 0 || Words[1] != 42) {
    munmap(Words, GuestPageSize);
    close(FD);
    return Fail("FUTEX_WAKE_OP shared-file RMW");
  }
  if (msync(Words, GuestPageSize, MS_SYNC) != 0) {
    munmap(Words, GuestPageSize);
    close(FD);
    return Fail("post-wake-op msync");
  }

  uint32_t PersistedValue = 0;
  if (pread(FD, &PersistedValue, sizeof(PersistedValue), sizeof(uint32_t)) != (ssize_t)sizeof(PersistedValue) ||
      PersistedValue != 42) {
    munmap(Words, GuestPageSize);
    close(FD);
    return Fail("file-backed RMW visible after msync");
  }
  if (munmap(Words, GuestPageSize) != 0 || close(FD) != 0) {
    return Fail("cleanup");
  }

  puts(ExpectFEX ? "FEX_SHARED_FILE_FUTEX_WAKE_OP_OK" : "NATIVE_SHARED_FILE_FUTEX_WAKE_OP_OK");
  return 7;
}
