// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -static-pie \
 *   -Wl,--build-id=none test/fixtures/elf-proc-maps-openat2.c -o /tmp/elf-proc-maps-openat2
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static const unsigned char ReadOnlyData[] = {0x51, 0x52, 0x53};
static volatile unsigned char WritableData[] = {0x61, 0x62, 0x63};
static volatile unsigned char WritableBSS[32];

static int openat2_path(const char* path, uint64_t resolve) {
  struct open_how how = {
    .flags = O_RDONLY | O_CLOEXEC,
    .mode = 0,
    .resolve = resolve,
  };
  return (int)syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how));
}

static int check_address(FILE* maps, const char* path, uintptr_t address, int writable) {
  rewind(maps);
  char line[512];
  while (fgets(line, sizeof(line), maps) != NULL) {
    unsigned long long begin = 0;
    unsigned long long end = 0;
    char permissions[5] = {0};
    if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) != 3) continue;
    if ((unsigned long long)address < begin || (unsigned long long)address >= end) continue;
    return permissions[0] == 'r' && permissions[1] == (writable ? 'w' : '-') ? 1 : 0;
  }
  fprintf(stderr, "PROC_MAPS_OPENAT2_MISSING path=%s address=%" PRIxPTR "\n", path, address);
  return 0;
}

static int verify_alias(const char* path, const void* heap) {
  const int fd = openat2_path(path, 0);
  if (fd < 0) {
    fprintf(stderr, "PROC_MAPS_OPENAT2_OPEN_FAIL path=%s errno=%d\n", path, errno);
    return 0;
  }
  FILE* maps = fdopen(fd, "r");
  if (maps == NULL) {
    const int saved_errno = errno;
    (void)close(fd);
    fprintf(stderr, "PROC_MAPS_OPENAT2_FDOPEN_FAIL path=%s errno=%d\n", path, saved_errno);
    return 0;
  }

  const int readonly = check_address(maps, path, (uintptr_t)ReadOnlyData, 0);
  const int data = check_address(maps, path, (uintptr_t)&WritableData[0], 1);
  const int bss = check_address(maps, path, (uintptr_t)&WritableBSS[0], 1);
  const int heap_ok = check_address(maps, path, (uintptr_t)heap, 1);
  const int close_result = fclose(maps);
  if (!readonly || !data || !bss || !heap_ok || close_result != 0) {
    fprintf(stderr, "PROC_MAPS_OPENAT2_PERMISSIONS_FAIL path=%s\n", path);
    return 0;
  }
  return 1;
}

int main(void) {
  void* heap = malloc(128);
  if (heap == NULL) return 1;
  ((volatile unsigned char*)heap)[0] = 0x7a;
  WritableData[0] = 0x41;
  WritableBSS[0] = 0x42;

  char path[64];
  if (!verify_alias("/proc/self/maps", heap) || !verify_alias("/proc/thread-self/maps", heap)) {
    free(heap);
    return 1;
  }

  const int path_length = snprintf(path, sizeof(path), "/proc/%ld/maps", (long)getpid());
  if (path_length < 0 || (size_t)path_length >= sizeof(path) || !verify_alias(path, heap)) {
    free(heap);
    return 2;
  }

  const long tid = syscall(SYS_gettid);
  const int tid_path_length = snprintf(path, sizeof(path), "/proc/%ld/maps", tid);
  if (tid_path_length < 0 || (size_t)tid_path_length >= sizeof(path) || !verify_alias(path, heap)) {
    free(heap);
    return 3;
  }

  // A different PID must continue through ordinary procfs resolution rather
  // than being redirected to this guest's address-space snapshot.
  errno = 0;
  const int other_pid_fd = openat2_path("/proc/4294967295/maps", 0);
  if (other_pid_fd >= 0) {
    (void)close(other_pid_fd);
    fprintf(stderr, "PROC_MAPS_OPENAT2_OTHER_PID_UNEXPECTEDLY_OPENED\n");
    free(heap);
    return 4;
  }
  if (errno != ENOENT) {
    fprintf(stderr, "PROC_MAPS_OPENAT2_OTHER_PID_WRONG_ERRNO errno=%d\n", errno);
    free(heap);
    return 5;
  }

  // Resolution constraints must remain on the ordinary openat2 path.
  errno = 0;
  if (openat2_path("/proc/self/maps", RESOLVE_NO_SYMLINKS) >= 0 || errno != ELOOP) {
    fprintf(stderr, "PROC_MAPS_OPENAT2_NO_SYMLINKS_WRONG_ERRNO errno=%d\n", errno);
    free(heap);
    return 6;
  }
  errno = 0;
  if (openat2_path("/proc/self/maps", RESOLVE_BENEATH) >= 0 || errno != EXDEV) {
    fprintf(stderr, "PROC_MAPS_OPENAT2_BENEATH_WRONG_ERRNO errno=%d\n", errno);
    free(heap);
    return 8;
  }

  free(heap);
  puts("PROC_MAPS_OPENAT2_OK");
  return 7;
}
