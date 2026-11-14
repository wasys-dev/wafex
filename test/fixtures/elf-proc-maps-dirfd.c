// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -static-pie \
 *   -Wl,--build-id=none test/fixtures/elf-proc-maps-dirfd.c -o /tmp/elf-proc-maps-dirfd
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

static int check_address(FILE* maps, const char* label, uintptr_t address, int writable) {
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
  fprintf(stderr, "PROC_MAPS_DIRFD_MISSING label=%s address=%" PRIxPTR "\n", label, address);
  return 0;
}

static int verify_maps_fd(int fd, const char* label, const void* heap) {
  const int status_flags = fcntl(fd, F_GETFL);
  const int descriptor_flags = fcntl(fd, F_GETFD);
  if (status_flags < 0 || (status_flags & O_ACCMODE) != O_RDONLY || descriptor_flags < 0 || (descriptor_flags & FD_CLOEXEC) == 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_FLAGS_FAIL label=%s errno=%d\n", label, errno);
    close(fd);
    return 0;
  }

  FILE* maps = fdopen(fd, "r");
  if (maps == NULL) {
    const int saved_errno = errno;
    close(fd);
    fprintf(stderr, "PROC_MAPS_DIRFD_FDOPEN_FAIL label=%s errno=%d\n", label, saved_errno);
    return 0;
  }

  const int readonly = check_address(maps, label, (uintptr_t)ReadOnlyData, 0);
  const int data = check_address(maps, label, (uintptr_t)&WritableData[0], 1);
  const int bss = check_address(maps, label, (uintptr_t)&WritableBSS[0], 1);
  const int heap_ok = check_address(maps, label, (uintptr_t)heap, 1);
  const int close_result = fclose(maps);
  if (!readonly || !data || !bss || !heap_ok || close_result != 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_CONTENT_FAIL label=%s\n", label);
    return 0;
  }
  return 1;
}

static int check_openat_alias(const char* directory, const char* label, const void* heap) {
  const int directory_fd = open(directory, O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (directory_fd < 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_DIRECTORY_FAIL label=%s errno=%d\n", label, errno);
    return 0;
  }

  int fd = openat(directory_fd, "maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_OPENAT_FAIL label=%s errno=%d\n", label, errno);
    close(directory_fd);
    return 0;
  }
  char openat_label[64];
  snprintf(openat_label, sizeof(openat_label), "%s-openat", label);
  if (!verify_maps_fd(fd, openat_label, heap)) {
    close(directory_fd);
    return 0;
  }

  struct open_how how = {
    .flags = O_RDONLY | O_CLOEXEC,
    .mode = 0,
    .resolve = 0,
  };
  fd = (int)syscall(SYS_openat2, directory_fd, "maps", &how, sizeof(how));
  if (fd < 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_OPENAT2_FAIL label=%s errno=%d\n", label, errno);
    close(directory_fd);
    return 0;
  }
  char openat2_label[64];
  snprintf(openat2_label, sizeof(openat2_label), "%s-openat2", label);
  if (!verify_maps_fd(fd, openat2_label, heap)) {
    close(directory_fd);
    return 0;
  }

  close(directory_fd);
  return 1;
}

int main(void) {
  void* heap = malloc(128);
  if (heap == NULL) return 1;
  ((volatile unsigned char*)heap)[0] = 0x7a;
  WritableData[0] = 0x41;
  WritableBSS[0] = 0x42;

  char path[64];
  if (!check_openat_alias("/proc/self", "self", heap) ||
      !check_openat_alias("/proc/thread-self", "thread-self", heap)) {
    free(heap);
    return 2;
  }

  const int pid_path_length = snprintf(path, sizeof(path), "/proc/%ld", (long)getpid());
  if (pid_path_length < 0 || (size_t)pid_path_length >= sizeof(path) || !check_openat_alias(path, "current-pid", heap)) {
    free(heap);
    return 3;
  }

  const long tid = syscall(SYS_gettid);
  const int tid_path_length = snprintf(path, sizeof(path), "/proc/%ld", tid);
  if (tid_path_length < 0 || (size_t)tid_path_length >= sizeof(path) || !check_openat_alias(path, "current-tid", heap)) {
    free(heap);
    return 4;
  }

  // NOMMU procfs legitimately exposes /proc/maps. Use a proc subtree that
  // contains only numeric entries for this negative directory-FD check.
  const int proc_fd = open("/proc/self/fd", O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (proc_fd < 0) {
    fprintf(stderr, "PROC_MAPS_DIRFD_FD_DIRECTORY_FAIL errno=%d\n", errno);
    free(heap);
    return 5;
  }
  errno = 0;
  const int wrong_directory_fd = openat(proc_fd, "maps", O_RDONLY | O_CLOEXEC);
  if (wrong_directory_fd >= 0) {
    close(wrong_directory_fd);
    close(proc_fd);
    free(heap);
    fprintf(stderr, "PROC_MAPS_DIRFD_NONMAPS_PATH_REDIRECTED\n");
    return 6;
  }
  if (errno != ENOENT) {
    const int saved_errno = errno;
    close(proc_fd);
    free(heap);
    fprintf(stderr, "PROC_MAPS_DIRFD_NONMAPS_PATH_ERRNO errno=%d\n", saved_errno);
    return 8;
  }
  close(proc_fd);

  free(heap);
  puts("PROC_MAPS_DIRFD_OK");
  return 7;
}
