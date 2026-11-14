// SPDX-License-Identifier: MIT
/* Native reference build:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *     test/fixtures/elf-madvise-free.c -o /tmp/elf-madvise-free
 *   /tmp/elf-madvise-free
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_FREE
#define MADV_FREE 8
#endif

enum {
  PAGE_SIZE = 4096,
};

static int fail(int status) {
  return status;
}

int main(void) {
  const uint64_t Initial = UINT64_C(0x1122334455667788);
  const uint64_t Rewritten = UINT64_C(0x8877665544332211);
  int Status = 0;
  uint64_t* Private = MAP_FAILED;
  uint64_t* Shared = MAP_FAILED;
  uint64_t* FileMap = MAP_FAILED;
  int File = -1;

  Private = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Private == MAP_FAILED) {
    Status = 11;
    goto cleanup;
  }
  *Private = Initial;
  if (madvise(Private, PAGE_SIZE, MADV_FREE) != 0) {
    Status = 12;
    goto cleanup;
  }
#ifdef EXPECT_FEX
  if (*Private != 0) {
    Status = 13;
    goto cleanup;
  }
#else
  // Native MADV_FREE may retain the page until memory pressure reclaims it.
  if (*Private != 0 && *Private != Initial) {
    Status = 13;
    goto cleanup;
  }
#endif
  *Private = Rewritten;
  if (*Private != Rewritten) {
    Status = 14;
    goto cleanup;
  }

  Shared = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (Shared == MAP_FAILED) {
    Status = 15;
    goto cleanup;
  }
  errno = 0;
  if (madvise(Shared, PAGE_SIZE, MADV_FREE) != -1 || errno != EINVAL) {
    Status = 16;
    goto cleanup;
  }

  File = memfd_create("madvise-free-private-file", 0);
  if (File < 0 || ftruncate(File, PAGE_SIZE) != 0) {
    Status = 17;
    goto cleanup;
  }
  FileMap = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, File, 0);
  if (FileMap == MAP_FAILED) {
    Status = 18;
    goto cleanup;
  }
  errno = 0;
  if (madvise(FileMap, PAGE_SIZE, MADV_FREE) != -1 || errno != EINVAL) {
    Status = 19;
    goto cleanup;
  }

cleanup:
  if (FileMap != MAP_FAILED) (void)munmap(FileMap, PAGE_SIZE);
  if (Shared != MAP_FAILED) (void)munmap(Shared, PAGE_SIZE);
  if (Private != MAP_FAILED) (void)munmap(Private, PAGE_SIZE);
  if (File >= 0) (void)close(File);
  if (Status != 0) {
    return fail(Status);
  }

  static const char Success[] = "MADVISE_FREE_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) {
    return 20;
  }
  return 7;
}
