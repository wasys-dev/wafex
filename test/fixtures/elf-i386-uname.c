// SPDX-License-Identifier: MIT
// Minimal native i386 reference for the two legacy uname syscall layouts.
#include <stdint.h>
#include <stddef.h>

struct oldold_utsname32 {
  char sysname[9];
  char nodename[9];
  char release[9];
  char version[9];
  char machine[9];
};

struct old_utsname32 {
  char sysname[65];
  char nodename[65];
  char release[65];
  char version[65];
  char machine[65];
};

_Static_assert(sizeof(struct oldold_utsname32) == 45, "oldolduname wire size");
_Static_assert(sizeof(struct old_utsname32) == 325, "olduname wire size");

static inline int syscall1(int number, void* argument) {
  int result;
  __asm__ volatile("int $0x80" : "=a"(result) : "0"(number), "b"(argument) : "memory", "cc");
  return result;
}

static inline int syscall3(int number, int first, const void* second, int third) {
  int result;
  __asm__ volatile("int $0x80"
                   : "=a"(result)
                   : "0"(number), "b"(first), "c"(second), "d"(third)
                   : "memory", "cc");
  return result;
}

static const char success_token[] = "I386_LEGACY_UNAME_OK\n";

static int terminated(const char* field, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    if (field[i] == '\0') {
      return 1;
    }
  }
  return 0;
}

static int equals(const char* field, size_t size, const char* expected) {
  size_t index = 0;
  while (index < size && expected[index] != '\0') {
    if (field[index] != expected[index]) {
      return 0;
    }
    ++index;
  }
  return index < size && field[index] == '\0' && expected[index] == '\0';
}

struct guarded_oldold {
  struct oldold_utsname32 value;
  uint8_t tail[4];
} __attribute__((packed));

struct guarded_old {
  struct old_utsname32 value;
  uint8_t tail[4];
} __attribute__((packed));

_Static_assert(offsetof(struct guarded_oldold, tail) == 45, "oldolduname guard offset");
_Static_assert(offsetof(struct guarded_old, tail) == 325, "olduname guard offset");

static struct guarded_oldold oldold_output;
static struct guarded_old old_output;

void _start(void) {
  for (size_t i = 0; i < sizeof(oldold_output.tail); ++i) {
    oldold_output.tail[i] = 0xde;
    old_output.tail[i] = 0xe1;
  }
  for (size_t i = 0; i < sizeof(oldold_output.value); ++i) {
    ((uint8_t*)&oldold_output.value)[i] = 0xa5;
  }
  for (size_t i = 0; i < sizeof(old_output.value); ++i) {
    ((uint8_t*)&old_output.value)[i] = 0xa5;
  }

  if (syscall1(59, &oldold_output.value) != 0) {
    __asm__ volatile("mov $1, %%eax; mov $1, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }
  if (!terminated(oldold_output.value.sysname, sizeof(oldold_output.value.sysname)) ||
      !terminated(oldold_output.value.nodename, sizeof(oldold_output.value.nodename)) ||
      !terminated(oldold_output.value.release, sizeof(oldold_output.value.release)) ||
      !terminated(oldold_output.value.version, sizeof(oldold_output.value.version)) ||
      !terminated(oldold_output.value.machine, sizeof(oldold_output.value.machine)) ||
      !equals(oldold_output.value.sysname, sizeof(oldold_output.value.sysname), "Linux") ||
      !equals(oldold_output.value.machine, sizeof(oldold_output.value.machine), "x86_64") || oldold_output.tail[0] != 0xde ||
      oldold_output.tail[1] != 0xde || oldold_output.tail[2] != 0xde || oldold_output.tail[3] != 0xde) {
    __asm__ volatile("mov $1, %%eax; mov $2, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }

  if (syscall1(109, &old_output.value) != 0) {
    __asm__ volatile("mov $1, %%eax; mov $3, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }
  if (!terminated(old_output.value.sysname, sizeof(old_output.value.sysname)) ||
      !terminated(old_output.value.nodename, sizeof(old_output.value.nodename)) ||
      !terminated(old_output.value.release, sizeof(old_output.value.release)) ||
      !terminated(old_output.value.version, sizeof(old_output.value.version)) ||
      !terminated(old_output.value.machine, sizeof(old_output.value.machine)) ||
      !equals(old_output.value.sysname, sizeof(old_output.value.sysname), "Linux") ||
      !equals(old_output.value.machine, sizeof(old_output.value.machine), "x86_64") || old_output.tail[0] != 0xe1 ||
      old_output.tail[1] != 0xe1 || old_output.tail[2] != 0xe1 || old_output.tail[3] != 0xe1) {
    __asm__ volatile("mov $1, %%eax; mov $4, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }

  if (syscall1(59, (void*)1) != -14 || syscall1(109, (void*)1) != -14) {
    __asm__ volatile("mov $1, %%eax; mov $5, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }

  if (syscall3(4, 1, success_token, sizeof(success_token) - 1) != (int)(sizeof(success_token) - 1)) {
    __asm__ volatile("mov $1, %%eax; mov $6, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
    __builtin_unreachable();
  }

  __asm__ volatile("mov $1, %%eax; mov $7, %%ebx; int $0x80" ::: "eax", "ebx", "memory");
  __builtin_unreachable();
}
