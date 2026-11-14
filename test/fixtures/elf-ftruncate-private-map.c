// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-ftruncate-private-map.c -o /tmp/elf-ftruncate-private-map
//   /tmp/elf-ftruncate-private-map
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

enum { GuestPageSize = 4096 };

static const uint64_t InitialPage0 = UINT64_C(0x1111222233334444);
static const uint64_t InitialPage1 = UINT64_C(0x5555666677778888);
static const uint64_t InitialPage2 = UINT64_C(0x9999aaaabbbbcccc);
static const uint64_t DirtyPrefixA = UINT64_C(0x1234fedc5678ba98);
static const uint64_t DirtyPrefixB = UINT64_C(0x8765abcd4321dcba);
static const uint64_t DirtyPage1A = UINT64_C(0xa1a2a3a4a5a6a7a8);
static const uint64_t DirtyPage1B = UINT64_C(0xb1b2b3b4b5b6b7b8);
static const uint64_t DirtyPage2A = UINT64_C(0xc1c2c3c4c5c6c7c8);
static const uint64_t DirtyPage2B = UINT64_C(0xd1d2d3d4d5d6d7d8);

static int Fail(const char* Stage) {
  fprintf(stderr, "private-map ftruncate failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static int WriteAt(int FD, const void* Data, size_t Size, off_t Offset) {
  const ssize_t Result = pwrite(FD, Data, Size, Offset);
  return Result == (ssize_t)Size ? 0 : -1;
}

int main(void) {
  int FD = memfd_create("private-map-ftruncate", MFD_CLOEXEC);
  if (FD < 0) {
    return Fail("memfd_create");
  }
  if (ftruncate(FD, 3 * GuestPageSize) != 0) {
    close(FD);
    return Fail("initial ftruncate");
  }
  if (WriteAt(FD, &InitialPage0, sizeof(InitialPage0), 0) != 0 || WriteAt(FD, &InitialPage1, sizeof(InitialPage1), GuestPageSize) != 0 ||
      WriteAt(FD, &InitialPage2, sizeof(InitialPage2), 2 * GuestPageSize) != 0) {
    close(FD);
    return Fail("initialize file pages");
  }

  void* AliasA = mmap(NULL, 3 * GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (AliasA == MAP_FAILED) {
    close(FD);
    return Fail("map alias A");
  }
  void* AliasB = mmap(NULL, 3 * GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (AliasB == MAP_FAILED) {
    const int Error = errno;
    munmap(AliasA, 3 * GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("map alias B");
  }

  // Keep a second descriptor for ftruncate, then close the descriptor used
  // to create both mappings. The mapping-held file source must remain usable.
  const int FtruncateFD = dup(FD);
  if (FtruncateFD < 0) {
    const int Error = errno;
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("duplicate ftruncate descriptor");
  }
  if (close(FD) != 0) {
    const int Error = errno;
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    errno = Error;
    return Fail("close mapping descriptor");
  }

  uint64_t* PageA = AliasA;
  uint64_t* PageB = AliasB;
  if (PageA[0] != InitialPage0 || PageB[0] != InitialPage0 || PageA[GuestPageSize / sizeof(uint64_t)] != InitialPage1 ||
      PageB[GuestPageSize / sizeof(uint64_t)] != InitialPage1 || PageA[2 * GuestPageSize / sizeof(uint64_t)] != InitialPage2 ||
      PageB[2 * GuestPageSize / sizeof(uint64_t)] != InitialPage2) {
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    return Fail("read initial private mapping contents");
  }
  PageA[0] = DirtyPrefixA;
  PageB[0] = DirtyPrefixB;
  PageA[GuestPageSize / sizeof(uint64_t)] = DirtyPage1A;
  PageB[GuestPageSize / sizeof(uint64_t)] = DirtyPage1B;
  PageA[2 * GuestPageSize / sizeof(uint64_t)] = DirtyPage2A;
  PageB[2 * GuestPageSize / sizeof(uint64_t)] = DirtyPage2B;

  if (ftruncate(FtruncateFD, GuestPageSize) != 0) {
    const int Error = errno;
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    errno = Error;
    return Fail("shrink mapped file");
  }
  if (PageA[0] != DirtyPrefixA || PageB[0] != DirtyPrefixB) {
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    return Fail("preserve private dirty prefix");
  }

  if (ftruncate(FtruncateFD, 3 * GuestPageSize) != 0) {
    const int Error = errno;
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    errno = Error;
    return Fail("regrow mapped file");
  }
  if (PageA[0] != DirtyPrefixA || PageB[0] != DirtyPrefixB || PageA[GuestPageSize / sizeof(uint64_t)] != 0 ||
      PageB[GuestPageSize / sizeof(uint64_t)] != 0 || PageA[2 * GuestPageSize / sizeof(uint64_t)] != 0 ||
      PageB[2 * GuestPageSize / sizeof(uint64_t)] != 0) {
    munmap(AliasA, 3 * GuestPageSize);
    munmap(AliasB, 3 * GuestPageSize);
    close(FtruncateFD);
    return Fail("regrown pages expose stale private data");
  }

  if (munmap(AliasA, 3 * GuestPageSize) != 0 || munmap(AliasB, 3 * GuestPageSize) != 0) {
    close(FtruncateFD);
    return Fail("unmap aliases");
  }
  if (close(FtruncateFD) != 0) {
    return Fail("close ftruncate descriptor");
  }

#ifdef EXPECT_FEX
  puts("FEX_PRIVATE_MAP_FTRUNCATE_OK");
#else
  puts("NATIVE_PRIVATE_MAP_FTRUNCATE_OK");
#endif
  return 0;
}
