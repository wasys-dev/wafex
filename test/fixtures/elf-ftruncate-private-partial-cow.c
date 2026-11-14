// SPDX-License-Identifier: MIT
// Native reference for private file mappings after a same-value store and
// page-partial truncate. Build with:
//   cc -O2 test/fixtures/elf-ftruncate-private-partial-cow.c -o /tmp/elf-ftruncate-private-partial-cow
//   /tmp/elf-ftruncate-private-partial-cow
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

enum { GuestPageSize = 4096, TruncatedSize = 32, CowOffset = 64 };
static const uint64_t CowValue = UINT64_C(0x1029384756abcdef);

static int Fail(const char* Stage) {
  fprintf(stderr, "partial private-map ftruncate failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

int main(void) {
  int FD = memfd_create("private-map-partial-cow", MFD_CLOEXEC);
  if (FD < 0) {
    return Fail("memfd_create");
  }
  if (ftruncate(FD, GuestPageSize) != 0) {
    close(FD);
    return Fail("initialize file size");
  }
  if (pwrite(FD, &CowValue, sizeof(CowValue), CowOffset) != sizeof(CowValue)) {
    close(FD);
    return Fail("write file marker");
  }

  void* CowMapping = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (CowMapping == MAP_FAILED) {
    close(FD);
    return Fail("map COW alias");
  }
  void* CleanMapping = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (CleanMapping == MAP_FAILED) {
    const int Error = errno;
    munmap(CowMapping, GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("map clean alias");
  }

  volatile uint64_t* CowSlot = (volatile uint64_t*)((char*)CowMapping + CowOffset);
  volatile uint64_t* CleanSlot = (volatile uint64_t*)((char*)CleanMapping + CowOffset);
  if (*CowSlot != CowValue || *CleanSlot != CowValue) {
    munmap(CowMapping, GuestPageSize);
    munmap(CleanMapping, GuestPageSize);
    close(FD);
    return Fail("read initial marker");
  }

  // Force a real store of the current value. MAP_PRIVATE must establish a COW
  // page even though the bytes do not change.
  *CowSlot = *CowSlot;
  if (ftruncate(FD, TruncatedSize) != 0) {
    const int Error = errno;
    munmap(CowMapping, GuestPageSize);
    munmap(CleanMapping, GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("shrink within page");
  }
  if (*CowSlot != CowValue || *CleanSlot != 0) {
    munmap(CowMapping, GuestPageSize);
    munmap(CleanMapping, GuestPageSize);
    close(FD);
    return Fail("truncate COW and clean aliases");
  }

  if (ftruncate(FD, GuestPageSize) != 0) {
    const int Error = errno;
    munmap(CowMapping, GuestPageSize);
    munmap(CleanMapping, GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("regrow within page");
  }
  if (*CowSlot != CowValue || *CleanSlot != 0) {
    munmap(CowMapping, GuestPageSize);
    munmap(CleanMapping, GuestPageSize);
    close(FD);
    return Fail("regrow exposes COW or clean tail incorrectly");
  }

  if (munmap(CowMapping, GuestPageSize) != 0 || munmap(CleanMapping, GuestPageSize) != 0) {
    close(FD);
    return Fail("unmap aliases");
  }
  if (close(FD) != 0) {
    return Fail("close file");
  }

  puts("NATIVE_PRIVATE_MAP_PARTIAL_COW_OK");
  return 0;
}
