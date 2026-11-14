// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-truncate-private-path-cow.c -o /tmp/elf-truncate-private-path-cow
//   /tmp/elf-truncate-private-path-cow
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

enum { GuestPageSize = 4096, TruncatedSize = 32, TailOffset = 64 };

static const uint64_t InitialPage0 = UINT64_C(0x1111222233334444);
static const uint64_t InitialTail = UINT64_C(0x5555666677778888);
static const uint64_t InitialPage1 = UINT64_C(0x9999aaaabbbbcccc);
static const uint64_t InitialPage2 = UINT64_C(0xddddeeeeffff0001);
static const uint64_t DirtyPrefix = UINT64_C(0x1234fedc5678ba98);

static sigjmp_buf BusJump;
static volatile sig_atomic_t ExpectingBus;

static void BusHandler(int Signal) {
  if (Signal == SIGBUS && ExpectingBus) {
    siglongjmp(BusJump, 1);
  }
  _exit(128 + Signal);
}

static int ExpectBus(const volatile uint64_t* Address) {
  if (sigsetjmp(BusJump, 1) != 0) {
    ExpectingBus = 0;
    return 1;
  }
  ExpectingBus = 1;
  const uint64_t Value = *Address;
  (void)Value;
  ExpectingBus = 0;
  return 0;
}

static int Fail(const char* Stage) {
  fprintf(stderr, "pathname private-map truncate failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static int WriteAt(int FD, const void* Data, size_t Size, off_t Offset) {
  const ssize_t Result = pwrite(FD, Data, Size, Offset);
  return Result == (ssize_t)Size ? 0 : -1;
}

#ifdef EXPECT_FEX
static int TruncatePath(const char* Path, off_t Length) {
  return truncate(Path, Length);
}
#else
// Exercise the same stable-object mechanism used by the Wasm helper while
// keeping the fixture's host reference independent of FEX.
static int TruncatePath(const char* Path, off_t Length) {
  const int PathFD = open(Path, O_PATH | O_CLOEXEC);
  if (PathFD < 0) {
    return -1;
  }
  char StablePath[64];
  const int PathLength = snprintf(StablePath, sizeof(StablePath), "/proc/self/fd/%d", PathFD);
  if (PathLength < 0 || (size_t)PathLength >= sizeof(StablePath)) {
    const int Error = EOVERFLOW;
    close(PathFD);
    errno = Error;
    return -1;
  }
  const int Result = truncate(StablePath, Length);
  const int Error = errno;
  close(PathFD);
  errno = Error;
  return Result;
}
#endif

int main(void) {
  char Path[] = "/tmp/fex-path-truncate-XXXXXX";
  char LinkPath[] = "/tmp/fex-path-truncate-link-XXXXXX";
  int FD = -1;
  int LinkPlaceholderFD = -1;
  int HaveLink = 0;
  uint64_t* AliasA = MAP_FAILED;
  uint64_t* AliasB = MAP_FAILED;
  int Result = 1;
  const char* Stage = "setup";

  FD = mkstemp(Path);
  if (FD < 0) {
    return Fail("mkstemp");
  }
  LinkPlaceholderFD = mkstemp(LinkPath);
  if (LinkPlaceholderFD < 0) {
    Stage = "create symlink path";
    goto cleanup;
  }
  if (close(LinkPlaceholderFD) != 0) {
    LinkPlaceholderFD = -1;
    Stage = "close symlink placeholder";
    goto cleanup;
  }
  LinkPlaceholderFD = -1;
  if (unlink(LinkPath) != 0) {
    Stage = "remove symlink placeholder";
    goto cleanup;
  }
  const char* Basename = strrchr(Path, '/');
  if (Basename == NULL || symlink(Basename + 1, LinkPath) != 0) {
    Stage = "create relative symlink";
    goto cleanup;
  }
  HaveLink = 1;

  if (ftruncate(FD, 3 * GuestPageSize) != 0) {
    Stage = "initialize file size";
    goto cleanup;
  }
  if (WriteAt(FD, &InitialPage0, sizeof(InitialPage0), 0) != 0 || WriteAt(FD, &InitialTail, sizeof(InitialTail), TailOffset) != 0 ||
      WriteAt(FD, &InitialPage1, sizeof(InitialPage1), GuestPageSize) != 0 ||
      WriteAt(FD, &InitialPage2, sizeof(InitialPage2), 2 * GuestPageSize) != 0) {
    Stage = "initialize file data";
    goto cleanup;
  }

  AliasA = mmap(NULL, 3 * GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (AliasA == MAP_FAILED) {
    Stage = "map alias A";
    goto cleanup;
  }
  AliasB = mmap(NULL, 3 * GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (AliasB == MAP_FAILED) {
    Stage = "map alias B";
    goto cleanup;
  }

  if (AliasA[0] != InitialPage0 || AliasB[0] != InitialPage0 || *(volatile uint64_t*)((char*)AliasA + TailOffset) != InitialTail ||
      *(volatile uint64_t*)((char*)AliasB + TailOffset) != InitialTail || AliasA[GuestPageSize / sizeof(uint64_t)] != InitialPage1 ||
      AliasB[GuestPageSize / sizeof(uint64_t)] != InitialPage1 || AliasA[2 * GuestPageSize / sizeof(uint64_t)] != InitialPage2 ||
      AliasB[2 * GuestPageSize / sizeof(uint64_t)] != InitialPage2) {
    Stage = "read initial aliases";
    goto cleanup;
  }

  AliasA[0] = DirtyPrefix;
  // A same-value store still establishes COW for the partial EOF page.
  *(volatile uint64_t*)((char*)AliasA + TailOffset) = InitialTail;
  AliasA[GuestPageSize / sizeof(uint64_t)] = InitialPage1;
  AliasA[2 * GuestPageSize / sizeof(uint64_t)] = InitialPage2;

  struct sigaction BusAction = {};
  BusAction.sa_handler = BusHandler;
  sigemptyset(&BusAction.sa_mask);
  if (sigaction(SIGBUS, &BusAction, NULL) != 0) {
    Stage = "install SIGBUS handler";
    goto cleanup;
  }

  if (TruncatePath(LinkPath, TruncatedSize) != 0) {
    Stage = "pathname shrink through symlink";
    goto cleanup;
  }
  if (AliasA[0] != DirtyPrefix || AliasB[0] != InitialPage0 || *(volatile uint64_t*)((char*)AliasA + TailOffset) != InitialTail ||
      *(volatile uint64_t*)((char*)AliasB + TailOffset) != 0) {
    Stage = "preserve dirty prefix and distinguish clean partial tail";
    goto cleanup;
  }
  if (!ExpectBus((volatile uint64_t*)&AliasA[GuestPageSize / sizeof(uint64_t)]) ||
      !ExpectBus((volatile uint64_t*)&AliasB[GuestPageSize / sizeof(uint64_t)])) {
    Stage = "truncated mapping must raise SIGBUS";
    goto cleanup;
  }

  if (TruncatePath(LinkPath, 3 * GuestPageSize) != 0) {
    Stage = "pathname regrow through symlink";
    goto cleanup;
  }
  if (AliasA[0] != DirtyPrefix || AliasB[0] != InitialPage0 || *(volatile uint64_t*)((char*)AliasA + TailOffset) != InitialTail ||
      *(volatile uint64_t*)((char*)AliasB + TailOffset) != 0 || AliasA[GuestPageSize / sizeof(uint64_t)] != 0 ||
      AliasB[GuestPageSize / sizeof(uint64_t)] != 0 || AliasA[2 * GuestPageSize / sizeof(uint64_t)] != 0 ||
      AliasB[2 * GuestPageSize / sizeof(uint64_t)] != 0) {
    Stage = "regrow must not expose truncated page contents";
    goto cleanup;
  }

  struct stat FileStatus = {};
  if (fstat(FD, &FileStatus) != 0 || FileStatus.st_size != 3 * GuestPageSize) {
    Stage = "verify inode alias size";
    goto cleanup;
  }
  Result = 0;

cleanup:
  if (AliasA != MAP_FAILED) {
    (void)munmap(AliasA, 3 * GuestPageSize);
  }
  if (AliasB != MAP_FAILED) {
    (void)munmap(AliasB, 3 * GuestPageSize);
  }
  if (LinkPlaceholderFD >= 0) {
    (void)close(LinkPlaceholderFD);
  }
  if (HaveLink) {
    (void)unlink(LinkPath);
  }
  if (FD >= 0) {
    (void)close(FD);
  }
  (void)unlink(Path);
  if (Result != 0) {
    return Fail(Stage);
  }

#ifdef EXPECT_FEX
  puts("FEX_PRIVATE_MAP_PATH_TRUNCATE_OK");
#else
  puts("NATIVE_PRIVATE_MAP_PATH_TRUNCATE_OK");
#endif
  return 0;
}
