// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static uint64_t raw_mmap(uint64_t addr, uint64_t len, uint64_t prot,
                         uint64_t flags, int64_t fd, uint64_t off, int* out_err) {
  errno = 0;
  long r = syscall(SYS_mmap, addr, len, prot, flags, fd, off);
  if (r == -1) {
    *out_err = errno;
    return (uint64_t)(-(int64_t)errno);
  }
  *out_err = 0;
  return (uint64_t)r;
}

static uint64_t raw_munmap(uint64_t addr, uint64_t len, int* out_err) {
  errno = 0;
  long r = syscall(SYS_munmap, addr, len);
  if (r == -1) {
    *out_err = errno;
    return (uint64_t)(-(int64_t)errno);
  }
  *out_err = 0;
  return 0;
}

static int ranges_overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen) {
  if (alen == 0 || blen == 0) return 0;
  return a < (b + blen) && b < (a + alen);
}

static void log_step(int seq, const char* op, uint64_t a0, uint64_t a1,
                     uint64_t a2, uint64_t a3, uint64_t ret, int err,
                     int overlap) {
  int above47 = (err == 0 && ret > 0x7ffffffff000ULL) ? 1 : 0;
  printf("SEQ=%d op=%s a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx ret=0x%llx err=%d above47=%d overlap=%d\n",
         seq, op, (unsigned long long)a0, (unsigned long long)a1,
         (unsigned long long)a2, (unsigned long long)a3,
         (unsigned long long)ret, err, above47, overlap);
}

int main(void) {
  int err = 0;
  int seq = 0;

  // 0: Default anonymous PROT_NONE 0x410000 allocation (checks 47-bit bound)
  uint64_t p0 = raw_mmap(0, 0x410000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &err);
  log_step(seq++, "mmap_anon_default", 0, 0x410000, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS, p0, err, 0);

  // 1: High-address hint 0x7fff00000000
  uint64_t h1 = 0x7fff00000000ULL;
  uint64_t p1 = raw_mmap(h1, 0x10000, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &err);
  int ov1 = (err == 0) ? ranges_overlap(p1, 0x10000, p0, 0x410000) : 0;
  log_step(seq++, "mmap_hint_47bit", h1, 0x10000, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS, p1, err, ov1);

  // 2: High-address hint 0xffe731ad0000 (above 47-bit)
  uint64_t h2 = 0xffe731ad0000ULL;
  uint64_t p2 = raw_mmap(h2, 0x10000, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &err);
  log_step(seq++, "mmap_hint_high48", h2, 0x10000, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS, p2, err, 0);

  // 3: Non-fixed hint colliding with p0 (kernel must pick non-overlapping address)
  uint64_t p3 = raw_mmap(p0, 0x10000, PROT_READ,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &err);
  int ov3 = (err == 0) ? ranges_overlap(p3, 0x10000, p0, 0x410000) : 0;
  log_step(seq++, "mmap_hint_collide", p0, 0x10000, PROT_READ,
           MAP_PRIVATE | MAP_ANONYMOUS, p3, err, ov3);

  // 4: MAP_FIXED_NOREPLACE colliding with p0 (must fail with EEXIST)
  uint64_t p4 = raw_mmap(p0, 0x10000, PROT_READ,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0, &err);
  log_step(seq++, "mmap_fixed_noreplace_collide", p0, 0x10000, PROT_READ,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, p4, err, 0);

  // 5: munmap p0, then MAP_FIXED_NOREPLACE remap at p0 (must succeed)
  uint64_t u5 = raw_munmap(p0, 0x410000, &err);
  log_step(seq++, "munmap_p0", p0, 0x410000, 0, 0, u5, err, 0);

  uint64_t p6 = raw_mmap(p0, 0x10000, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0, &err);
  log_step(seq++, "mmap_fixed_noreplace_after_munmap", p0, 0x10000, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, p6, err, 0);

  if (err == 0) raw_munmap(p6, 0x10000, &err);
  if (p1 != (uint64_t)-1 && p1 <= 0xffffffffffffULL) raw_munmap(p1, 0x10000, &err);
  if (p2 != (uint64_t)-1 && p2 <= 0xffffffffffffULL) raw_munmap(p2, 0x10000, &err);
  if (p3 != (uint64_t)-1 && p3 <= 0xffffffffffffULL) raw_munmap(p3, 0x10000, &err);
  return 0;
}
