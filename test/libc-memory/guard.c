/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <linux/reboot.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum {
    CASE_EXACT_END = 0,
    CASE_SOURCE_GUARD = 1,
    CASE_DEST_GUARD = 2,
};

enum { DEST_CANARY = 0xa5 };

static unsigned char source_byte(size_t offset)
{
    return (unsigned char)((offset * 37u + 11u) ^ (offset >> 5));
}

static size_t page_size;
static volatile sig_atomic_t handler_phase;
static volatile sig_atomic_t handler_page_size;
static volatile sig_atomic_t expected_lo;
static volatile sig_atomic_t expected_hi;
static volatile sig_atomic_t seen_lo;
static volatile sig_atomic_t seen_hi;
static volatile sig_atomic_t seen_code;
static volatile sig_atomic_t seen_count;
static volatile sig_atomic_t prior_checked;
static unsigned char * volatile handler_src;
static unsigned char * volatile handler_dst;

extern void grouped_copy_once(unsigned char *dst_cursor,
                              const unsigned char *src_cursor,
                              size_t stride,
                              unsigned char *dst_end);
extern const char grouped_load3[];
extern const char grouped_store3[];

static void fail(const char *what)
{
    perror(what);
    exit(EXIT_FAILURE);
}

__attribute__((noreturn)) static void fail_in_handler(int code)
{
    _exit(80 + code);
}

static long raw_mprotect(void *address, size_t length, int protection)
{
    long result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "0"((long)SYS_mprotect), "D"(address), "S"(length),
                       "d"((long)protection)
                     : "rcx", "r11", "memory");
    return result;
}

static uint64_t unpack_address(volatile sig_atomic_t high,
                               volatile sig_atomic_t low)
{
    return ((uint64_t)(uint32_t)high << 32) | (uint32_t)low;
}

static void save_address(uintptr_t address,
                         volatile sig_atomic_t *high,
                         volatile sig_atomic_t *low)
{
    uint64_t value = (uint64_t)address;
    *high = (sig_atomic_t)(uint32_t)(value >> 32);
    *low = (sig_atomic_t)(uint32_t)value;
}

static void segv_handler(int signal_number, siginfo_t *info, void *context)
{
    if (signal_number != SIGSEGV || info == NULL || context == NULL ||
        seen_count != 0)
        fail_in_handler(1);
    if (info->si_code != SEGV_ACCERR)
        fail_in_handler(2);

    uintptr_t address = (uintptr_t)info->si_addr;
    if ((uint64_t)address != unpack_address(expected_hi, expected_lo))
        fail_in_handler(3);

    const ucontext_t *machine_context = context;
    uintptr_t rip = (uintptr_t)machine_context->uc_mcontext.gregs[REG_RIP];
    uintptr_t expected_rip = handler_phase == CASE_SOURCE_GUARD
                                 ? (uintptr_t)grouped_load3
                                 : (uintptr_t)grouped_store3;
    if (rip != expected_rip)
        fail_in_handler(9);

    int protection;
    if (handler_phase == CASE_SOURCE_GUARD) {
        /* All three loads precede every store: none may have committed yet. */
        for (unsigned i = 0; i < 48; ++i) {
            if (handler_dst[i] != DEST_CANARY)
                fail_in_handler(4);
        }
        protection = PROT_READ;
    } else if (handler_phase == CASE_DEST_GUARD) {
        /* The first two stores must be visible before the third store faults. */
        for (unsigned i = 0; i < 32; ++i) {
            if (handler_dst[i] != handler_src[i])
                fail_in_handler(5);
        }
        protection = PROT_READ | PROT_WRITE;
    } else {
        fail_in_handler(6);
    }

    long rc = raw_mprotect((void *)address, (size_t)handler_page_size,
                           protection);
    if (rc != 0)
        fail_in_handler(7);

    if (handler_phase == CASE_DEST_GUARD) {
        /* The faulting 16-byte store has not partly changed the new page. */
        for (unsigned i = 32; i < 48; ++i) {
            if (handler_dst[i] != DEST_CANARY)
                fail_in_handler(8);
        }
    }

    save_address(address, &seen_hi, &seen_lo);
    seen_code = info->si_code;
    prior_checked = 1;
    seen_count = 1;
}

static unsigned char *new_window(int source)
{
    size_t mapping_size = 3 * page_size;
    unsigned char *mapping = mmap(NULL, mapping_size, PROT_NONE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED)
        fail("mmap");

    unsigned char *window = mapping + page_size;
    if (mprotect(window, 2 * page_size, PROT_READ | PROT_WRITE) != 0)
        fail("mprotect window");

    for (size_t i = 0; i < 2 * page_size; ++i) {
        if (source) {
            window[i] = source_byte(i);
        } else {
            window[i] = DEST_CANARY;
        }
    }
    return window;
}

static void protect_second_page(unsigned char *window)
{
    if (mprotect(window + page_size, page_size, PROT_NONE) != 0)
        fail("mprotect guard page");
}

static void release_window(unsigned char *window)
{
    if (munmap(window - page_size, 3 * page_size) != 0)
        fail("munmap");
}

static int check_destination(const char *name,
                             unsigned char *destination,
                             const unsigned char *source,
                             size_t copied_start,
                             size_t readable_bytes)
{
    for (size_t i = 0; i < readable_bytes; ++i) {
        int copied = i >= copied_start && i < copied_start + 48;
        unsigned char expected = copied ? source[i] : DEST_CANARY;
        if (destination[i] != expected) {
            fprintf(stderr,
                    "FAIL %s: destination offset %zu got %02x, expected %02x\n",
                    name, i, destination[i], expected);
            return -1;
        }
    }
    return 0;
}

static int check_source(const unsigned char *source, size_t readable_bytes)
{
    for (size_t i = 0; i < readable_bytes; ++i) {
        unsigned char expected = source_byte(i);
        if (source[i] != expected) {
            fprintf(stderr,
                    "FAIL source: offset %zu got %02x, expected %02x\n",
                    i, source[i], expected);
            return -1;
        }
    }
    return 0;
}

static int run_case(int which)
{
    unsigned char *source = new_window(1);
    unsigned char *destination = new_window(0);

    if (which == CASE_EXACT_END) {
        protect_second_page(source);
        protect_second_page(destination);
    } else if (which == CASE_SOURCE_GUARD) {
        protect_second_page(source);
    } else if (which == CASE_DEST_GUARD) {
        protect_second_page(destination);
    }

    size_t cursor_offset = which == CASE_EXACT_END
                               ? page_size - 64
                               : page_size - 48;
    size_t copied_start = cursor_offset + 16;
    unsigned char *src_cursor = source + cursor_offset;
    unsigned char *dst_cursor = destination + cursor_offset;
    unsigned char *src_data = source + copied_start;
    unsigned char *dst_data = destination + copied_start;

    handler_phase = (sig_atomic_t)which;
    handler_page_size = (sig_atomic_t)page_size;
    handler_src = src_data;
    handler_dst = dst_data;
    seen_count = 0;
    seen_code = 0;
    prior_checked = 0;

    uintptr_t expected_fault = 0;
    if (which == CASE_SOURCE_GUARD)
        expected_fault = (uintptr_t)(source + page_size);
    if (which == CASE_DEST_GUARD)
        expected_fault = (uintptr_t)(destination + page_size);
    save_address(expected_fault, &expected_hi, &expected_lo);

    uintptr_t observed = 0;
    grouped_copy_once(dst_cursor, src_cursor, 64, dst_cursor + 64);

    if (which == CASE_EXACT_END) {
        if (seen_count != 0) {
            fprintf(stderr, "FAIL exact-end: unexpected signal\n");
            return -1;
        }
    } else {
        observed = (uintptr_t)unpack_address(seen_hi, seen_lo);
        if (seen_count != 1 || prior_checked != 1 || seen_code != SEGV_ACCERR ||
            observed != expected_fault) {
            fprintf(stderr, "FAIL guarded copy: signal state did not match\n");
            return -1;
        }
    }

    size_t readable_bytes = which == CASE_EXACT_END ? page_size : 2 * page_size;
    if (check_destination("copy and neighbors", destination, source,
                          copied_start, readable_bytes) != 0)
        return -1;
    if (check_source(source, readable_bytes) != 0)
        return -1;

    if (which == CASE_EXACT_END) {
        puts("PASS exact-end: 48 bytes end at the page boundary; no signal");
    } else if (which == CASE_SOURCE_GUARD) {
        printf("PASS source-guard: si_addr=%p; RIP=load3; 0 stores before handler; resumed\n",
               (void *)observed);
    } else {
        printf("PASS dest-guard: si_addr=%p; RIP=store3; prior 32 bytes intact; resumed\n",
               (void *)observed);
    }

    release_window(source);
    release_window(destination);
    return 0;
}

int main(void)
{
    if (sizeof(void *) != 8) {
        fputs("FAIL: this regression requires x86-64\n", stderr);
        return EXIT_FAILURE;
    }

    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || page > INT32_MAX || page % 16 != 0) {
        fputs("FAIL: unsupported page size\n", stderr);
        return EXIT_FAILURE;
    }
    page_size = (size_t)page;

    struct sigaction action = {0};
    action.sa_sigaction = segv_handler;
    action.sa_flags = SA_SIGINFO;
    if (sigemptyset(&action.sa_mask) != 0 ||
        sigaction(SIGSEGV, &action, NULL) != 0)
        fail("sigaction");

    if (run_case(CASE_EXACT_END) != 0 ||
        run_case(CASE_SOURCE_GUARD) != 0 ||
        run_case(CASE_DEST_GUARD) != 0)
        return EXIT_FAILURE;

    puts("PASS all: no neighboring corruption");
    if (getpid() == 1) {
        puts("Powering off regression guest");
        fflush(stdout);
        if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                    LINUX_REBOOT_CMD_POWER_OFF, NULL) != 0)
            fail("reboot");
    }
    return EXIT_SUCCESS;
}
