// SPDX-License-Identifier: MIT
/* Build with:
 * cc -std=c11 -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 -static-pie \
 *   -Wl,--build-id=none test/fixtures/elf-proc-maps-guest.c -o /tmp/elf-proc-maps-guest
 */
// Verify self maps reports guest virtual permissions and keeps read-only
// printf formats recognizable to the C library's %n hardening check.
#define _GNU_SOURCE
#ifndef _FORTIFY_SOURCE
#define _FORTIFY_SOURCE 2
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char ReadOnlyFormat[] = "fortify%n";
static volatile unsigned char WritableData[] = {0x31, 0x32, 0x33, 0x34};
static volatile unsigned char WritableBSS[32];

static int fail(const char* stage) {
  fprintf(stderr, "PROC_MAPS_GUEST_FAIL:%s errno=%d\n", stage, errno);
  return 1;
}

static int address_has_permissions(const char* path, const char* probe, uintptr_t address, int require_read, int require_write) {
  FILE* maps = fopen(path, "r");
  if (maps == NULL) {
    const int open_errno = errno;
    fprintf(stderr, "PROC_MAPS_PROBE path=%s probe=%s address=%" PRIxPTR " fopen_errno=%d covered=0 result=open-error\n", path,
            probe, address, open_errno);
    return -1;
  }

  char line[512];
  int found = 0;
  unsigned long long found_begin = 0;
  unsigned long long found_end = 0;
  char found_permissions[5] = "----";
  while (fgets(line, sizeof(line), maps) != NULL) {
    unsigned long long begin = 0;
    unsigned long long end = 0;
    char permissions[5] = {0};
    if (sscanf(line, "%llx-%llx %4s", &begin, &end, permissions) != 3) continue;
    if ((unsigned long long)address < begin || (unsigned long long)address >= end) continue;
    found_begin = begin;
    found_end = end;
    memcpy(found_permissions, permissions, sizeof(found_permissions));
    found = permissions[0] == (require_read ? 'r' : '-') && permissions[1] == (require_write ? 'w' : '-');
    break;
  }
  const int close_error = fclose(maps);
  fprintf(stderr,
          "PROC_MAPS_PROBE path=%s probe=%s address=%" PRIxPTR " fopen_errno=0 covered=%d range=%llx-%llx perms=%s expected=%c%c close_error=%d result=%s\n",
          path, probe, address, found_begin != 0 || found_end != 0, found_begin, found_end, found_permissions,
          require_read ? 'r' : '-', require_write ? 'w' : '-', close_error, found ? "ok" : "mismatch");
  if (!found || close_error != 0) return close_error != 0 ? -1 : 0;
  return 1;
}

static int verify_path(const char* path, const void* heap) {
  const int readonly = address_has_permissions(path, "readonly-format", (uintptr_t)ReadOnlyFormat, 1, 0);
  const int data = address_has_permissions(path, "writable-data", (uintptr_t)&WritableData[0], 1, 1);
  const int bss = address_has_permissions(path, "writable-bss", (uintptr_t)&WritableBSS[0], 1, 1);
  const int heap_result = address_has_permissions(path, "heap", (uintptr_t)heap, 1, 1);
  return readonly == 1 && data == 1 && bss == 1 && heap_result == 1;
}

int main(void) {
  unsigned char* heap = malloc(4096);
  if (heap == NULL) return fail("allocate heap probe");
  heap[0] = 0x7a;
  WritableData[0] = 0x41;
  WritableBSS[0] = 0x42;

  // Inspect both maps aliases before exercising FORTIFY. Diagnostics identify
  // a failed snapshot/open or an incorrect mapping independently of %n.
  if (!verify_path("/proc/self/maps", heap)) {
    free(heap);
    errno = EIO;
    return fail("self maps permissions");
  }
  if (!verify_path("/proc/thread-self/maps", heap)) {
    free(heap);
    errno = EIO;
    return fail("thread-self maps permissions");
  }

  char formatted[32];
  int written_by_n = -1;
  const int format_size = snprintf(formatted, sizeof(formatted), ReadOnlyFormat, &written_by_n);
  if (format_size != 7 || written_by_n != 7 || strcmp(formatted, "fortify") != 0) {
    free(heap);
    errno = EIO;
    return fail("fortified read-only %n format");
  }

  free(heap);
#ifdef EXPECT_FEX
  puts("PROC_MAPS_GUEST_OK");
#else
  puts("NATIVE_PROC_MAPS_GUEST_OK");
#endif
  return 7;
}
