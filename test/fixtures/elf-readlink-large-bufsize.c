// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -static-pie \
 *   -Wl,--build-id=none test/fixtures/elf-readlink-large-bufsize.c -o /tmp/elf-readlink-large-bufsize
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static ssize_t RawReadlink(const char* Path, char* Buffer, size_t BufferSize) {
  return (ssize_t)syscall(SYS_readlink, Path, Buffer, BufferSize);
}

static ssize_t RawReadlinkat(int DirectoryFD, const char* Path, char* Buffer, size_t BufferSize) {
  return (ssize_t)syscall(SYS_readlinkat, DirectoryFD, Path, Buffer, BufferSize);
}

int main(void) {
  static const char Target[] = "short-target";
  char Directory[] = "/tmp/fex-readlink-large-XXXXXX";
  char LinkPath[PATH_MAX];
  char Buffer[PATH_MAX];
  int DirectoryFD = -1;
  int DirectoryCreated = 0;
  int LinkCreated = 0;
  int Result = 1;

  if (mkdtemp(Directory) == NULL) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:mkdtemp errno=%d\n", errno);
    goto cleanup;
  }
  DirectoryCreated = 1;

  DirectoryFD = open(Directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (DirectoryFD < 0) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:open-dir errno=%d\n", errno);
    goto cleanup;
  }
  if (symlinkat(Target, DirectoryFD, "link") != 0) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:symlinkat errno=%d\n", errno);
    goto cleanup;
  }
  LinkCreated = 1;

  memset(Buffer, 0xa5, sizeof(Buffer));
  // Use the raw syscall interface because glibc's fortified wrapper rejects
  // a count larger than the compile-time buffer even though the target is
  // known to contain only a short link and Linux writes only returned bytes.
  const ssize_t AtLength = RawReadlinkat(DirectoryFD, "link", Buffer, INT_MAX);
  if (AtLength != (ssize_t)(sizeof(Target) - 1) || memcmp(Buffer, Target, sizeof(Target) - 1) != 0 ||
      (unsigned char)Buffer[sizeof(Target) - 1] != 0xa5) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:readlinkat result=%zd errno=%d\n", AtLength, errno);
    goto cleanup;
  }

  const int PathLength = snprintf(LinkPath, sizeof(LinkPath), "%s/link", Directory);
  if (PathLength < 0 || (size_t)PathLength >= sizeof(LinkPath)) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:path-length\n");
    goto cleanup;
  }
  memset(Buffer, 0xa5, sizeof(Buffer));
  const ssize_t PathLengthRead = RawReadlink(LinkPath, Buffer, INT_MAX);
  if (PathLengthRead != (ssize_t)(sizeof(Target) - 1) || memcmp(Buffer, Target, sizeof(Target) - 1) != 0 ||
      (unsigned char)Buffer[sizeof(Target) - 1] != 0xa5) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:readlink result=%zd errno=%d\n", PathLengthRead, errno);
    goto cleanup;
  }

  memset(Buffer, 0xa5, sizeof(Buffer));
  const ssize_t TruncatedLength = RawReadlinkat(DirectoryFD, "link", Buffer, 3);
  if (TruncatedLength != 3 || memcmp(Buffer, Target, 3) != 0 || (unsigned char)Buffer[3] != 0xa5) {
    fprintf(stderr, "READLINK_LARGE_BUFSIZE_FAIL:truncated result=%zd errno=%d\n", TruncatedLength, errno);
    goto cleanup;
  }

  puts("READLINK_LARGE_BUFSIZE_OK");
  Result = 7;

cleanup:
  if (LinkCreated) unlinkat(DirectoryFD, "link", 0);
  if (DirectoryFD >= 0) close(DirectoryFD);
  if (DirectoryCreated) rmdir(Directory);
  return Result;
}
