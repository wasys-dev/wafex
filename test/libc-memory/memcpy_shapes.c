/* SPDX-License-Identifier: MIT */
/* Reproducible memcpy size/alignment workload for the Linux glibc IFUNC path. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define CAPACITY (65536u + 8192u)
#define TARGET_BYTES (1u << 20)
#define WARM_ROUNDS 16
#define TIMED_ROUNDS 9
#define GUARD_BYTE 0xa5u

static uint8_t src_buf[CAPACITY] __attribute__((aligned(4096)));
static uint8_t dst_buf[CAPACITY] __attribute__((aligned(4096)));
static volatile uint64_t g_sink;

typedef void *(*memcpy_fn)(void *, const void *, size_t);
/* Filled from dlsym so the timed indirect call is the resolved IFUNC body. */
static memcpy_fn volatile fn_memcpy;

struct copy_case {
    const char *tag;
    size_t size;
    size_t src_off;
    size_t dst_off;
    unsigned reps;
    uint64_t digest;
};

static struct copy_case cases[] = {
    {"ALIGN64K",   65536,    0,    0, 0, UINT64_C(0xa70d1f1675432325)},
    {"MISALIGN64K",65536,    3,    7, 0, UINT64_C(0x888dc83a7e80e325)},
    {"ALIGN4K",     4096,   32,   64, 0, UINT64_C(0xa733960725c8c325)},
    {"SMALL256",     256,   19,   27, 0, UINT64_C(0x02c6dc4536234985)},
    {"PAGESPLIT4K", 4096, 4065, 4083, 0, UINT64_C(0x44931e36a2426725)},
};

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(2);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static uint8_t source_byte(size_t i) {
    uint32_t x = (uint32_t)i;
    return (uint8_t)(x * 131u + (x >> 3) * 17u + 0x5du);
}

static uint64_t digest_bytes(const uint8_t *p, size_t n) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void fill_source(void) {
    for (size_t i = 0; i < CAPACITY; ++i) src_buf[i] = source_byte(i);
}

static void verify_case(const struct copy_case *c) {
    const uint8_t *src = src_buf + c->src_off;
    const uint8_t *dst = dst_buf + c->dst_off;
    if (digest_bytes(dst, c->size) != c->digest ||
        memcmp(dst, src, c->size) != 0) {
        fprintf(stderr, "COPY_VERIFY_FAIL case=%s reason=bytes\n", c->tag);
        exit(20);
    }
    for (size_t i = 0; i < CAPACITY; ++i) {
        if (i >= c->dst_off && i < c->dst_off + c->size) continue;
        if (dst_buf[i] != GUARD_BYTE) {
            fprintf(stderr, "COPY_VERIFY_FAIL case=%s reason=guard offset=%zu\n",
                    c->tag, i);
            exit(21);
        }
    }
}

static void copy_round(const struct copy_case *c) {
    uint8_t *dst = dst_buf + c->dst_off;
    const uint8_t *src = src_buf + c->src_off;
    for (unsigned i = 0; i < c->reps; ++i) fn_memcpy(dst, src, c->size);
}

static void resolve_ifunc(void) {
    void *target = dlsym(RTLD_DEFAULT, "memcpy");
    Dl_info info;
    if (target == NULL) {
        fputs("IFUNC_RESOLVE_FAIL reason=dlsym\n", stderr);
        exit(23);
    }
    fn_memcpy = (memcpy_fn)target;
    void *called_target = (void *)fn_memcpy;
    if (called_target != target || dladdr(called_target, &info) == 0 ||
        info.dli_fbase == NULL || info.dli_fname == NULL ||
        strstr(info.dli_fname, "libc.so.6") == NULL) {
        fputs("IFUNC_RESOLVE_FAIL reason=PLT-or-dladdr-mismatch\n", stderr);
        exit(24);
    }
    uintptr_t addr = (uintptr_t)called_target;
    uintptr_t base = (uintptr_t)info.dli_fbase;
    const uint8_t *code = (const uint8_t *)called_target;
    printf("IFUNC memcpy ptr=%lx target=%lx libc_base=%lx libc_off=%lx bytes=",
           (unsigned long)(uintptr_t)called_target, (unsigned long)addr,
           (unsigned long)base, (unsigned long)(addr - base));
    for (size_t i = 0; i < 24; ++i) printf("%02x", code[i]);
    putchar('\n');
}


static const size_t boundary_lengths[] = {
    0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 47, 48, 49,
    63, 64, 65, 127, 128, 129, 255, 256, 257, 1023, 1024, 1025,
    4095, 4096
};

struct align_pair {
    size_t src_off;
    size_t dst_off;
};

static const struct align_pair boundary_aligns[] = {
    {0, 0}, {1, 3}, {7, 15}, {15, 1}
};

static void check_boundary_copy(const char *tag, uint8_t *dst_page,
                                const uint8_t *src_page, size_t page,
                                size_t dst_off, size_t src_off, size_t n,
                                unsigned *checks) {
    memset(dst_page, GUARD_BYTE, page);
    uint8_t *dst = dst_page + dst_off;
    const uint8_t *src = src_page + src_off;
    void *ret = fn_memcpy(dst, src, n);
    if (ret != dst) {
        fprintf(stderr,
                "COPY_VERIFY_FAIL case=%s reason=ret n=%zu src_off=%zu dst_off=%zu\n",
                tag, n, src_off, dst_off);
        exit(30);
    }
    if (n > 0 && memcmp(dst, src, n) != 0) {
        fprintf(stderr,
                "COPY_VERIFY_FAIL case=%s reason=bytes n=%zu src_off=%zu dst_off=%zu\n",
                tag, n, src_off, dst_off);
        exit(31);
    }
    for (size_t i = 0; i < page; ++i) {
        if (i >= dst_off && i < dst_off + n) continue;
        if (dst_page[i] != GUARD_BYTE) {
            fprintf(stderr,
                    "COPY_VERIFY_FAIL case=%s reason=guard n=%zu src_off=%zu dst_off=%zu off=%zu\n",
                    tag, n, src_off, dst_off, i);
            exit(32);
        }
    }
    ++(*checks);
}

static unsigned verify_boundary_guards(void) {
    long page_val = sysconf(_SC_PAGESIZE);
    if (page_val < 4096 || page_val > INT32_MAX || (page_val % 16) != 0) {
        fputs("COPY_VERIFY_FAIL case=page-setup reason=pagesize\n", stderr);
        exit(33);
    }
    size_t page = (size_t)page_val;
    uint8_t *src_map = mmap(NULL, page * 3u, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *dst_map = mmap(NULL, page * 3u, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (src_map == MAP_FAILED || dst_map == MAP_FAILED) {
        if (src_map != MAP_FAILED) munmap(src_map, page * 3u);
        if (dst_map != MAP_FAILED) munmap(dst_map, page * 3u);
        perror("mmap guard pages");
        exit(34);
    }
    if (mprotect(src_map + page, page, PROT_READ | PROT_WRITE) != 0 ||
        mprotect(dst_map + page, page, PROT_READ | PROT_WRITE) != 0) {
        perror("mprotect guard window");
        munmap(src_map, page * 3u);
        munmap(dst_map, page * 3u);
        exit(35);
    }

    uint8_t *src_page = src_map + page;
    uint8_t *dst_page = dst_map + page;
    for (size_t i = 0; i < page; ++i) src_page[i] = source_byte(i);

    unsigned checks = 0;
    for (size_t li = 0; li < sizeof(boundary_lengths) / sizeof(boundary_lengths[0]); ++li) {
        size_t n = boundary_lengths[li];
        if (n > page) continue;
        /* Both ranges flush against trailing PROT_NONE (incl. n == 0 right at guard). */
        check_boundary_copy("guard-end", dst_page, src_page, page,
                            page - n, page - n, n, &checks);
        /* Both ranges flush after leading PROT_NONE. */
        check_boundary_copy("guard-start", dst_page, src_page, page,
                            0, 0, n, &checks);
        /* Asymmetric trailing PROT_NONE guards catch over-read vs over-write separately. */
        check_boundary_copy("guard-src-end", dst_page, src_page, page,
                            0, page - n, n, &checks);
        check_boundary_copy("guard-dst-end", dst_page, src_page, page,
                            page - n, 0, n, &checks);
        /* Misaligned small/medium tail transitions (scalar, 16B v128, 64B loop, 256B cutoff). */
        for (size_t ai = 0; ai < sizeof(boundary_aligns) / sizeof(boundary_aligns[0]); ++ai) {
            size_t so = boundary_aligns[ai].src_off;
            size_t doff = boundary_aligns[ai].dst_off;
            if (n + so <= page && n + doff <= page) {
                check_boundary_copy("misalign-tail", dst_page, src_page, page,
                                    doff, so, n, &checks);
            }
        }
    }

    if (munmap(src_map, page * 3u) != 0 || munmap(dst_map, page * 3u) != 0) {
        perror("munmap guard pages");
        exit(36);
    }
    return checks;
}

static void run_case(struct copy_case *c) {
    memset(dst_buf, GUARD_BYTE, sizeof(dst_buf));
    if (digest_bytes(src_buf + c->src_off, c->size) != c->digest) {
        fprintf(stderr, "COPY_VERIFY_FAIL case=%s reason=source-digest\n", c->tag);
        exit(22);
    }

    for (unsigned r = 0; r < WARM_ROUNDS; ++r) {
        copy_round(c);
        verify_case(c);
        g_sink ^= c->digest;
        memset(dst_buf, GUARD_BYTE, sizeof(dst_buf));
    }
    printf("COPY_WARMUP case=%s rounds=%u reps=%u bytes=%zu digest=%016llx\n",
           c->tag, WARM_ROUNDS, c->reps, c->size,
           (unsigned long long)c->digest);

    for (unsigned r = 1; r <= TIMED_ROUNDS; ++r) {
        printf("SM_%s_R%u_BEGIN\n", c->tag, r);
        uint64_t t0 = now_ns();
        copy_round(c);
        uint64_t t1 = now_ns();
        printf("SM_%s_R%u_END ns=%llu calls=%u bytes=%u digest=%016llx\n",
               c->tag, r, (unsigned long long)(t1 - t0), c->reps,
               (unsigned)(c->size * c->reps), (unsigned long long)c->digest);
        verify_case(c);
        g_sink ^= c->digest;
        memset(dst_buf, GUARD_BYTE, sizeof(dst_buf));
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    fill_source();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        cases[i].reps = (unsigned)(TARGET_BYTES / cases[i].size);
    }

    printf("MEMCPY_SHAPES cases=%zu warm=%u timed=%u target_bytes=%u\n",
           sizeof(cases) / sizeof(cases[0]), WARM_ROUNDS, TIMED_ROUNDS,
           TARGET_BYTES);
    resolve_ifunc();
    unsigned boundary_checks = verify_boundary_guards();
    printf("COPY_WARMUP boundary_lengths=%zu align_pairs=%zu boundary_checks=%u guard=PROT_NONE\n",
           sizeof(boundary_lengths) / sizeof(boundary_lengths[0]),
           sizeof(boundary_aligns) / sizeof(boundary_aligns[0]),
           boundary_checks);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) run_case(&cases[i]);
    printf("MEMCPY_SHAPES_PASS boundary_checks=%u sink=%016llx\n",
           boundary_checks, (unsigned long long)g_sink);
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
