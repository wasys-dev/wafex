// SPDX-License-Identifier: MIT
#ifndef THUNKLIBS_LIBVULKAN_VULKAN_GUEST_MAP_ALLOC_H
#define THUNKLIBS_LIBVULKAN_VULKAN_GUEST_MAP_ALLOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>

#ifndef MAP_32BIT
#define MAP_32BIT 0x40
#endif

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static inline size_t AlignGuestVkMapLen(size_t alloc_bytes) {
  size_t raw = alloc_bytes > 0 ? alloc_bytes : 1u;
  if (raw > SIZE_MAX - 4095u) {
    return 0;
  }
  size_t map_len = (raw + 4095u) & ~(size_t)4095u;
  return map_len >= 4096u ? map_len : 4096u;
}

static inline void* AllocGuestVkMapBuffer(size_t alloc_bytes, size_t* out_mmap_len, bool* out_used_mmap) {
  size_t map_len = AlignGuestVkMapLen(alloc_bytes);
  if (map_len == 0) {
    if (out_used_mmap) *out_used_mmap = false;
    if (out_mmap_len) *out_mmap_len = 0;
    return NULL;
  }
  if (out_mmap_len) *out_mmap_len = map_len;
  if (out_used_mmap) *out_used_mmap = true;

  void* p = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
  if (p != MAP_FAILED) {
    uintptr_t u = (uintptr_t)p;
    if (u <= 0x100000000ULL && (0x100000000ULL - u) >= (uintptr_t)map_len) {
      return p;
    }
    munmap(p, map_len);
  }

  /* Fallback: scan [0x80000000, 0xf0000000) top-down with MAP_FIXED_NOREPLACE. */
  if (map_len <= (size_t)(0xf0000000ULL - 0x80000000ULL)) {
    uint64_t addr = (0xf0000000ULL - (uint64_t)map_len) & ~0xffffULL;
    size_t stride = map_len;
    if (stride < 65536u) stride = 65536u;
    if (stride > 4u * 1024u * 1024u) stride = 4u * 1024u * 1024u;
    while (addr >= 0x80000000ULL) {
      p = mmap((void*)(uintptr_t)addr, map_len, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      if (p != MAP_FAILED) {
        if ((uintptr_t)p == (uintptr_t)addr &&
            (uintptr_t)p + (uintptr_t)map_len <= 0x100000000ULL) {
          return p;
        }
        munmap(p, map_len);
      }
      if (addr < 0x80000000ULL + (uint64_t)stride) {
        break;
      }
      addr -= (uint64_t)stride;
    }
  }

  /* Final 64-bit fallback. */
  p = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) {
    return p;
  }
  if (out_used_mmap) *out_used_mmap = false;
  if (out_mmap_len) *out_mmap_len = 0;
  return NULL;
}

static inline void FreeGuestVkMapBuffer(void* ptr, size_t mmap_len, bool used_mmap) {
  if (!ptr) return;
  if (used_mmap) {
    munmap(ptr, mmap_len >= 4096u ? mmap_len : 4096u);
  } else {
    free(ptr);
  }
}

#endif
