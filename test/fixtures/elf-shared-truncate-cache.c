// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -static-pie -Wl,--build-id=none test/fixtures/elf-shared-truncate-cache.c -o /tmp/elf-shared-truncate-cache
//   /tmp/elf-shared-truncate-cache
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <unistd.h>

#define GUEST_PAGE_SIZE 4096U
#define FILE_INITIAL_SIZE (3U * GUEST_PAGE_SIZE)
#define MAPPING_SIZE (4U * GUEST_PAGE_SIZE)
#define SHRUNK_SIZE 5000U
#define GROWN_SIZE (MAPPING_SIZE - 3U)

static int WriteAt(int FD, const void* Buffer, size_t Size, off_t Offset) {
  const uint8_t* Bytes = Buffer;
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t Result = pwrite(FD, Bytes + Written, Size - Written, Offset + (off_t)Written);
    if (Result < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (Result == 0) {
      errno = EIO;
      return -1;
    }
    Written += (size_t)Result;
  }
  return 0;
}

static int ReadAt(int FD, void* Buffer, size_t Size, off_t Offset) {
  uint8_t* Bytes = Buffer;
  size_t Read = 0;
  while (Read < Size) {
    const ssize_t Result = pread(FD, Bytes + Read, Size - Read, Offset + (off_t)Read);
    if (Result < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (Result == 0) {
      errno = 0;
      return (int)Read;
    }
    Read += (size_t)Result;
  }
  return (int)Read;
}

static int CreateTemporaryFile(void) {
  char Path[] = "/tmp/fex-shared-truncate-cache-XXXXXX";
  const int FD = mkstemp(Path);
  if (FD < 0) return -1;
  if (unlink(Path) != 0) {
    const int SavedErrno = errno;
    close(FD);
    errno = SavedErrno;
    return -1;
  }
  return FD;
}

static int RunCase(int FD, const char* FileKind) {
  char* AliasA = MAP_FAILED;
  char* AliasB = MAP_FAILED;
  const char* Stage = "setup";
  uint8_t InitialBytes[FILE_INITIAL_SIZE];
  uint8_t Readback[8];
  int ReturnCode = 1;
  uint8_t ExpectedGrowTail = 0;

  struct statfs FilesystemStatus;
  if (fstatfs(FD, &FilesystemStatus) != 0) {
    Stage = "fstatfs backing";
    goto cleanup;
  }
  // shmem/tmpfs preserves dirty bytes in a partial EOF page when growing the
  // file. Generic filesystems clear newly exposed bytes. Derive the oracle
  // from the actual backing filesystem rather than assuming memfd's type.
  if ((unsigned long)FilesystemStatus.f_type == TMPFS_MAGIC) ExpectedGrowTail = 0xE7;
  if (ftruncate(FD, FILE_INITIAL_SIZE) != 0) {
    Stage = "initial ftruncate";
    goto cleanup;
  }
  for (size_t I = 0; I < sizeof(InitialBytes); ++I) {
    InitialBytes[I] = (uint8_t)(0x51U + ((I * 29U) % 0xA7U));
  }
  if (WriteAt(FD, InitialBytes, sizeof(InitialBytes), 0) != 0) {
    Stage = "initialize mapped file";
    goto cleanup;
  }

  AliasA = mmap(NULL, MAPPING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasA == MAP_FAILED) {
    Stage = "map alias A";
    goto cleanup;
  }
  AliasB = mmap(NULL, MAPPING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasB == MAP_FAILED) {
    Stage = "map alias B";
    goto cleanup;
  }
  if (memcmp(AliasA, InitialBytes, FILE_INITIAL_SIZE) != 0 || memcmp(AliasB, InitialBytes, FILE_INITIAL_SIZE) != 0) {
    Stage = "read initial aliases";
    goto cleanup;
  }

  // Write the last initially file-backed page, then unmap it from both aliases.
  // Page zero and page one still hold the same host-page chunk on a 64 KiB
  // host, while the fourth guest page remains a BusError region.
  AliasA[2U * GUEST_PAGE_SIZE + 73U] = 0xA7;
  if ((uint8_t)AliasB[2U * GUEST_PAGE_SIZE + 73U] != 0xA7) {
    Stage = "shared alias before unmap";
    goto cleanup;
  }
  if (munmap(AliasA + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE) != 0 ||
      munmap(AliasB + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE) != 0) {
    Stage = "unmap shared cache page";
    goto cleanup;
  }

  if (ftruncate(FD, SHRUNK_SIZE) != 0) {
    Stage = "shrink shared file";
    goto cleanup;
  }
  for (size_t Offset = SHRUNK_SIZE; Offset < 2U * GUEST_PAGE_SIZE; ++Offset) {
    if ((uint8_t)AliasA[Offset] != 0 || (uint8_t)AliasB[Offset] != 0) {
      Stage = "zero partial EOF page in both aliases";
      goto cleanup;
    }
  }

  AliasA[6000] = 0xE7;
  if ((uint8_t)AliasB[6000] != 0xE7) {
    Stage = "share post-EOF partial-page write";
    goto cleanup;
  }
  if (ftruncate(FD, GROWN_SIZE) != 0) {
    Stage = "grow shared file";
    goto cleanup;
  }
  if ((uint8_t)AliasA[6000] != ExpectedGrowTail || (uint8_t)AliasB[6000] != ExpectedGrowTail) {
    Stage = "filesystem-specific newly exposed old EOF bytes";
    goto cleanup;
  }

  // The former fourth page was entirely beyond the old EOF. It must become
  // accessible after growth, and writes through either alias must be visible.
  if ((uint8_t)AliasA[3U * GUEST_PAGE_SIZE] != 0 || (uint8_t)AliasB[3U * GUEST_PAGE_SIZE] != 0) {
    Stage = "restore fourth page after growth";
    goto cleanup;
  }
  AliasA[3U * GUEST_PAGE_SIZE + 5U] = 0x5A;
  if ((uint8_t)AliasB[3U * GUEST_PAGE_SIZE + 5U] != 0x5A) {
    Stage = "shared write to restored fourth page";
    goto cleanup;
  }

  // Re-map the third page that was deliberately unmapped before truncation.
  // It must not resurrect its stale 0xA7 byte from the old cached chunk.
  void* RestoredPageA = mmap(AliasA + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_FIXED, FD, 2U * GUEST_PAGE_SIZE);
  if (RestoredPageA != AliasA + 2U * GUEST_PAGE_SIZE) {
    Stage = "remap formerly hidden cache page A";
    goto cleanup;
  }
  void* RestoredPageB = mmap(AliasB + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_FIXED, FD, 2U * GUEST_PAGE_SIZE);
  if (RestoredPageB != AliasB + 2U * GUEST_PAGE_SIZE) {
    Stage = "remap formerly hidden cache page B";
    goto cleanup;
  }
  if ((uint8_t)AliasA[2U * GUEST_PAGE_SIZE + 73U] != 0) {
    Stage = "hidden page must not restore stale data";
    goto cleanup;
  }
  AliasB[2U * GUEST_PAGE_SIZE + 91U] = 0xC3;
  if ((uint8_t)AliasA[2U * GUEST_PAGE_SIZE + 91U] != 0xC3) {
    Stage = "share write to remapped page";
    goto cleanup;
  }

  if (msync(AliasA, 2U * GUEST_PAGE_SIZE, MS_SYNC) != 0 ||
      msync(AliasA + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, MS_SYNC) != 0 ||
      msync(AliasA + 3U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, MS_SYNC) != 0 ||
      msync(AliasB, 2U * GUEST_PAGE_SIZE, MS_SYNC) != 0 ||
      msync(AliasB + 2U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, MS_SYNC) != 0 ||
      msync(AliasB + 3U * GUEST_PAGE_SIZE, GUEST_PAGE_SIZE, MS_SYNC) != 0) {
    Stage = "msync shared aliases";
    goto cleanup;
  }
  struct stat Status;
  if (fstat(FD, &Status) != 0 || Status.st_size != (off_t)GROWN_SIZE) {
    Stage = "verify grown file size";
    goto cleanup;
  }
  if (ReadAt(FD, Readback, 1, 6000) != 1 || Readback[0] != ExpectedGrowTail ||
      ReadAt(FD, Readback, 1, 2U * GUEST_PAGE_SIZE + 91U) != 1 || Readback[0] != 0xC3 ||
      ReadAt(FD, Readback, 1, 3U * GUEST_PAGE_SIZE + 5U) != 1 || Readback[0] != 0x5A ||
      ReadAt(FD, Readback, 1, GROWN_SIZE - 1U) != 1 || Readback[0] != 0 ||
      ReadAt(FD, Readback, 1, GROWN_SIZE) != 0) {
    Stage = "verify msync writeback and EOF";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (AliasA != MAP_FAILED) (void)munmap(AliasA, MAPPING_SIZE);
    if (AliasB != MAP_FAILED) (void)munmap(AliasB, MAPPING_SIZE);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared truncate cache failure (%s): %s (errno=%d)\n", FileKind, Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }
  return 0;
}

int main(void) {
  int FD = CreateTemporaryFile();
  if (FD < 0) {
    perror("mkstemp");
    return 1;
  }
  if (RunCase(FD, "mkstemp") != 0) return 1;

  FD = memfd_create("shared-truncate-cache", MFD_CLOEXEC);
  if (FD < 0) {
    perror("memfd_create");
    return 1;
  }
  if (RunCase(FD, "memfd") != 0) return 1;
#ifdef EXPECT_FEX
  puts("FEX_SHARED_TRUNCATE_CACHE_OK");
#else
  puts("NATIVE_SHARED_TRUNCATE_CACHE_OK");
#endif
  return 7;
}
