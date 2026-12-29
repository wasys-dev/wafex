/* SPDX-License-Identifier: MIT */
/* glibc memchr offset, boundary, guard-page, and steady timing probe. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define PAGE_BYTES 4096u
#define NEEDLE 0xe7
#define FILL_BYTE 0x35
#define TARGET_BYTES (8u * 1024u * 1024u)
#define WARM_ROUNDS 16u
#define TIMED_ROUNDS 9u

typedef void *(*memchr_fn)(const void *, int, size_t);
static memchr_fn volatile fn_memchr;
static uint8_t offset_buf[PAGE_BYTES * 3u + 128u] __attribute__((aligned(PAGE_BYTES)));
static uint8_t timed_buf[65536u + 64u] __attribute__((aligned(PAGE_BYTES)));
static volatile uint64_t g_sink;

enum match_shape {
    MATCH_MISS,
    MATCH_FIRST,
    MATCH_MIDDLE,
    MATCH_LAST,
    MATCH_MULTIPLE,
    MATCH_SHAPE_COUNT
};

static const char *const shape_names[MATCH_SHAPE_COUNT] = {
    "MISS", "FIRST", "MIDDLE", "LAST", "MULTI"
};

static const size_t boundary_lengths[] = {
    0, 1, 2, 3, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65,
    127, 128, 129, 255, 256, 257, 1023, 1024, 1025,
    2047, 2048, 2049, 4095, 4096
};

struct timed_case {
    const char *tag;
    size_t size;
    size_t input_off;
    size_t result_off;
    unsigned calls;
};

static struct timed_case timed_cases[] = {
    {"ALIGN64KMISS", 65536, 0, SIZE_MAX, 0},
    {"UNALIGN64KLAST", 65536, 3, 65535, 0},
    {"ALIGN4KMISS", 4096, 0, SIZE_MAX, 0},
    {"FIRST128", 128, 0, 0, 16384},
};

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(2);
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void resolve_ifunc(void) {
    void *target = dlsym(RTLD_DEFAULT, "memchr");
    Dl_info info;
    if (target == NULL) {
        fputs("IFUNC_RESOLVE_FAIL reason=dlsym\n", stderr);
        exit(23);
    }
    fn_memchr = (memchr_fn)target;
    void *called_target = (void *)fn_memchr;
    if (called_target != target || dladdr(called_target, &info) == 0 ||
        info.dli_fbase == NULL || info.dli_fname == NULL ||
        strstr(info.dli_fname, "libc.so.6") == NULL) {
        fputs("IFUNC_RESOLVE_FAIL reason=PLT-or-dladdr-mismatch\n", stderr);
        exit(24);
    }
    uintptr_t addr = (uintptr_t)called_target;
    uintptr_t base = (uintptr_t)info.dli_fbase;
    const uint8_t *code = (const uint8_t *)called_target;
    printf("IFUNC memchr ptr=%lx target=%lx libc_base=%lx libc_off=%lx bytes=",
           (unsigned long)addr, (unsigned long)addr, (unsigned long)base,
           (unsigned long)(addr - base));
    for (size_t i = 0; i < 24; ++i) printf("%02x", code[i]);
    putchar('\n');
}

static size_t expected_offset(enum match_shape shape, size_t n) {
    if (n == 0 || shape == MATCH_MISS) return SIZE_MAX;
    switch (shape) {
    case MATCH_FIRST: return 0;
    case MATCH_MIDDLE: return n / 2;
    case MATCH_LAST: return n - 1;
    case MATCH_MULTIPLE: return 0;
    case MATCH_MISS:
    case MATCH_SHAPE_COUNT:
        break;
    }
    return SIZE_MAX;
}

static void place_matches(uint8_t *p, size_t n, enum match_shape shape) {
    if (n == 0) return;
    switch (shape) {
    case MATCH_MISS:
        return;
    case MATCH_FIRST:
        p[0] = NEEDLE;
        return;
    case MATCH_MIDDLE:
        p[n / 2] = NEEDLE;
        return;
    case MATCH_LAST:
        p[n - 1] = NEEDLE;
        return;
    case MATCH_MULTIPLE:
        p[0] = NEEDLE;
        p[n / 2] = NEEDLE;
        p[n - 1] = NEEDLE;
        return;
    case MATCH_SHAPE_COUNT:
        break;
    }
}

static int check_exact(const char *where, uint8_t *p, size_t n,
                       enum match_shape shape, unsigned *checks) {
    if (n != 0) memset(p, FILL_BYTE, n);
    place_matches(p, n, shape);
    size_t want_off = expected_offset(shape, n);
    void *want = want_off == SIZE_MAX ? NULL : (void *)(p + want_off);
    void *got = fn_memchr(p, NEEDLE, n);
    if (got != want) {
        size_t got_off = got == NULL ? SIZE_MAX : (size_t)((uint8_t *)got - p);
        fprintf(stderr,
                "MEMCHR_VERIFY_FAIL where=%s len=%zu shape=%s want=%zu got=%zu\n",
                where, n, shape_names[shape], want_off, got_off);
        return -1;
    }
    ++*checks;
    return 0;
}

static unsigned verify_offset_matrix(void) {
    unsigned checks = 0;
    for (size_t off = 0; off < 64; ++off) {
        uint8_t *p = offset_buf + PAGE_BYTES + off;
        for (size_t li = 0; li < sizeof(boundary_lengths) / sizeof(boundary_lengths[0]); ++li) {
            size_t n = boundary_lengths[li];
            for (enum match_shape shape = MATCH_MISS; shape < MATCH_SHAPE_COUNT; ++shape) {
                char where[32];
                (void)snprintf(where, sizeof(where), "offset%02zu", off);
                if (check_exact(where, p, n, shape, &checks) != 0) exit(30);
            }
        }
    }
    return checks;
}

static unsigned verify_page_guards(void) {
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (page != PAGE_BYTES) {
        fprintf(stderr, "MEMCHR_VERIFY_FAIL where=page-size got=%zu want=%u\n",
                page, PAGE_BYTES);
        exit(31);
    }
    uint8_t *mapping = mmap(NULL, page * 3u, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        perror("mmap guard pages");
        exit(32);
    }
    if (mprotect(mapping + page, page, PROT_READ | PROT_WRITE) != 0) {
        perror("mprotect input page");
        munmap(mapping, page * 3u);
        exit(33);
    }

    unsigned checks = 0;
    uint8_t *input_page = mapping + page;
    for (size_t li = 0; li < sizeof(boundary_lengths) / sizeof(boundary_lengths[0]); ++li) {
        size_t n = boundary_lengths[li];
        uint8_t *p = input_page + page - n;
        for (enum match_shape shape = MATCH_MISS; shape < MATCH_SHAPE_COUNT; ++shape) {
            if (check_exact("page-end", p, n, shape, &checks) != 0) {
                munmap(mapping, page * 3u);
                exit(34);
            }
        }
    }
    if (munmap(mapping, page * 3u) != 0) {
        perror("munmap guard pages");
        exit(35);
    }
    return checks;
}

static unsigned verify_needle_conversions(void) {
    static const int needles[] = { -25, 0x1e7, 0x00, 0xff, -1 };
    static const size_t lens[] = { 0, 1, 15, 16, 17, 63, 64, 65 };
    unsigned checks = 0;
    for (size_t ni = 0; ni < sizeof(needles) / sizeof(needles[0]); ++ni) {
        int raw_c = needles[ni];
        uint8_t byte = (uint8_t)(unsigned char)raw_c;
        uint8_t fill = (uint8_t)(byte == FILL_BYTE ? 0x5au : FILL_BYTE);
        for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); ++li) {
            size_t n = lens[li];
            uint8_t *buf = offset_buf + PAGE_BYTES + (ni & 15u);
            if (n != 0) memset(buf, fill, n);
            if (fn_memchr(buf, raw_c, n) != NULL) {
                fprintf(stderr, "MEMCHR_VERIFY_FAIL where=needle-miss c=%d len=%zu\n", raw_c, n);
                exit(36);
            }
            ++checks;
            if (n != 0) {
                buf[n - 1u] = byte;
                void *got = fn_memchr(buf, raw_c, n);
                if (got != (void *)(buf + n - 1u)) {
                    fprintf(stderr, "MEMCHR_VERIFY_FAIL where=needle-last c=%d len=%zu\n", raw_c, n);
                    exit(37);
                }
                ++checks;
            }
        }
    }
    return checks;
}

static void verify_timed_result(const struct timed_case *c, const uint8_t *input,
                                void *got, unsigned round) {
    void *want = c->result_off == SIZE_MAX ? NULL : (void *)(input + c->result_off);
    if (got != want) {
        size_t got_off = got == NULL ? SIZE_MAX : (size_t)((const uint8_t *)got - input);
        fprintf(stderr,
                "MEMCHR_TIMED_FAIL case=%s round=%u want=%zu got=%zu\n",
                c->tag, round, c->result_off, got_off);
        exit(40);
    }
}

static void run_timed_case(struct timed_case *c) {
    uint8_t *input = timed_buf + c->input_off;
    memset(input, FILL_BYTE, c->size);
    if (c->result_off != SIZE_MAX) input[c->result_off] = NEEDLE;
    const char *result_tag = c->result_off == SIZE_MAX ? "MISS" : "HIT";
    uint64_t expected = c->result_off == SIZE_MAX ? UINT64_MAX : c->result_off;

    for (unsigned r = 0; r < WARM_ROUNDS; ++r) {
        void *last = NULL;
        for (unsigned i = 0; i < c->calls; ++i) last = fn_memchr(input, NEEDLE, c->size);
        verify_timed_result(c, input, last, r + 1);
        g_sink ^= expected;
    }
    printf("SEARCH_WARMUP case=%s rounds=%u calls=%u bytes=%llu result=%s offset=%llu\n",
           c->tag, WARM_ROUNDS, c->calls,
           (unsigned long long)(c->size * c->calls), result_tag,
           (unsigned long long)expected);

    for (unsigned r = 1; r <= TIMED_ROUNDS; ++r) {
        printf("SM_%s_R%u_BEGIN\n", c->tag, r);
        void *last = NULL;
        uint64_t t0 = now_ns();
        for (unsigned i = 0; i < c->calls; ++i) last = fn_memchr(input, NEEDLE, c->size);
        uint64_t t1 = now_ns();
        printf("SM_%s_R%u_END ns=%llu calls=%u bytes=%llu result=%s offset=%llu\n",
               c->tag, r, (unsigned long long)(t1 - t0), c->calls,
               (unsigned long long)(c->size * c->calls), result_tag,
               (unsigned long long)expected);
        verify_timed_result(c, input, last, r);
        g_sink ^= expected;
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    resolve_ifunc();
    unsigned offset_checks = verify_offset_matrix();
    unsigned guard_checks = verify_page_guards();
    unsigned needle_checks = verify_needle_conversions();
    offset_checks += needle_checks;

    for (size_t i = 0; i < sizeof(timed_cases) / sizeof(timed_cases[0]); ++i) {
        if (timed_cases[i].calls == 0)
            timed_cases[i].calls = (unsigned)(TARGET_BYTES / timed_cases[i].size);
    }
    printf("MEMCHR_SHAPES cases=%zu warm=%u timed=%u target_bytes=%u\n",
           sizeof(timed_cases) / sizeof(timed_cases[0]), WARM_ROUNDS,
           TIMED_ROUNDS, TARGET_BYTES);
    printf("SEARCH_WARMUP exact_offsets=64 boundary_lengths=%zu patterns=%u "
           "offset_checks=%u page_guard_checks=%u guard=PROT_NONE\n",
           sizeof(boundary_lengths) / sizeof(boundary_lengths[0]),
           (unsigned)MATCH_SHAPE_COUNT, offset_checks, guard_checks);
    for (size_t i = 0; i < sizeof(timed_cases) / sizeof(timed_cases[0]); ++i)
        run_timed_case(&timed_cases[i]);

    printf("MEMCHR_SHAPES_PASS cases=%zu offset_checks=%u page_guard_checks=%u sink=%016llx\n",
           sizeof(timed_cases) / sizeof(timed_cases[0]), offset_checks,
           guard_checks, (unsigned long long)g_sink);
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
