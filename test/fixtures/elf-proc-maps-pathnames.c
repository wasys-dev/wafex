// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -static-pie \
 *   -Wl,--build-id=none test/fixtures/elf-proc-maps-pathnames.c -o /tmp/elf-proc-maps-pathnames
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

static int find_mapping(FILE* maps, uintptr_t address, char* pathname, size_t pathname_size) {
  rewind(maps);
  char line[512];
  while (fgets(line, sizeof(line), maps) != NULL) {
    unsigned long long begin = 0;
    unsigned long long end = 0;
    unsigned long long offset = 0;
    unsigned long long inode = 0;
    unsigned major_num = 0;
    unsigned minor_num = 0;
    char permissions[5] = {0};
    int fields_end = 0;
    if (sscanf(line, "%llx-%llx %4s %llx %x:%x %llu%n", &begin, &end, permissions, &offset, &major_num, &minor_num, &inode,
               &fields_end) != 7) {
      continue;
    }
    if ((unsigned long long)address < begin || (unsigned long long)address >= end) continue;

    const char* tail = line + fields_end;
    while (*tail == ' ') ++tail;
    const size_t length = strcspn(tail, "\n");
    if (length >= pathname_size) return -1;
    memcpy(pathname, tail, length);
    pathname[length] = '\0';
    return 1;
  }
  return 0;
}

int main(void) {
  int result = 1;
  int fd = -1;
  int path_created = 0;
  void* file_mapping = MAP_FAILED;
  void* anonymous_mapping = MAP_FAILED;
  FILE* maps = NULL;
  char path[] = "/tmp/proc-maps-path-\nfixture-XXXXXX";
  char expected_path[PATH_MAX];
  char actual_path[PATH_MAX];

  fd = mkstemp(path);
  if (fd < 0) goto fail_create;
  path_created = 1;
  if (ftruncate(fd, 4096) != 0) goto fail_size;
  file_mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if (file_mapping == MAP_FAILED) goto fail_file_map;
  ((volatile unsigned char*)file_mapping)[0] = 0x5a;
  if (close(fd) != 0) {
    fd = -1;
    goto fail_close;
  }
  fd = -1;
  if (unlink(path) != 0) goto fail_unlink;
  path_created = 0;

  anonymous_mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (anonymous_mapping == MAP_FAILED) goto fail_anon_map;
  ((volatile unsigned char*)anonymous_mapping)[0] = 0x6b;

  const size_t path_length = strlen(path);
  size_t escaped_length = 0;
  for (size_t index = 0; index < path_length; ++index) {
    const char character = path[index];
    if (character == '\n') {
      if (escaped_length + 4 >= sizeof(expected_path)) goto fail_expected_path;
      memcpy(expected_path + escaped_length, "\\012", 4);
      escaped_length += 4;
    } else {
      if (escaped_length + 1 >= sizeof(expected_path)) goto fail_expected_path;
      expected_path[escaped_length++] = character;
    }
  }
  static const char Deleted[] = " (deleted)";
  if (escaped_length + sizeof(Deleted) > sizeof(expected_path)) goto fail_expected_path;
  memcpy(expected_path + escaped_length, Deleted, sizeof(Deleted));

  maps = fopen("/proc/self/maps", "r");
  if (maps == NULL) goto fail_maps_open;
  const int file_result = find_mapping(maps, (uintptr_t)file_mapping, actual_path, sizeof(actual_path));
  if (file_result != 1 || strcmp(actual_path, expected_path) != 0) goto fail_file_path;
  const int anon_result = find_mapping(maps, (uintptr_t)anonymous_mapping, actual_path, sizeof(actual_path));
  if (anon_result != 1 || actual_path[0] != '\0') goto fail_anonymous_path;
  if (fclose(maps) != 0) {
    maps = NULL;
    goto fail_maps_close;
  }
  maps = NULL;

  puts("PROC_MAPS_PATHNAME_OK");
  result = 7;
  goto cleanup;

fail_create:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:create errno=%d\n", errno);
  goto cleanup;
fail_size:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:ftruncate errno=%d\n", errno);
  goto cleanup;
fail_file_map:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:file-mmap errno=%d\n", errno);
  goto cleanup;
fail_close:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:close-source errno=%d\n", errno);
  goto cleanup;
fail_unlink:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:unlink errno=%d\n", errno);
  goto cleanup;
fail_anon_map:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:anonymous-mmap errno=%d\n", errno);
  goto cleanup;
fail_expected_path:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:expected-path-overflow\n");
  goto cleanup;
fail_maps_open:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:open-maps errno=%d\n", errno);
  goto cleanup;
fail_file_path:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:file-path result=%d actual=%s expected=%s\n", file_result, actual_path, expected_path);
  goto cleanup;
fail_anonymous_path:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:anonymous-path result=%d actual=%s\n", anon_result, actual_path);
  goto cleanup;
fail_maps_close:
  fprintf(stderr, "PROC_MAPS_PATHNAME_FAIL:close-maps errno=%d\n", errno);

cleanup:
  if (maps != NULL) fclose(maps);
  if (fd >= 0) close(fd);
  if (file_mapping != MAP_FAILED) munmap(file_mapping, 4096);
  if (anonymous_mapping != MAP_FAILED) munmap(anonymous_mapping, 4096);
  if (path_created) unlink(path);
  return result;
}
