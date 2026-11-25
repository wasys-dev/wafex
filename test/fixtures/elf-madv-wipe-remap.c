// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { page = 4096 };

static int check(int mixed)
{
    const size_t length = mixed ? 2 * page : page;
    volatile unsigned char *source = mmap(NULL, length, PROT_READ | PROT_WRITE,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    volatile unsigned char *target = mmap(NULL, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (source == MAP_FAILED || target == MAP_FAILED ||
        madvise((void *)source, page, MADV_WIPEONFORK) != 0)
        return 1;
    source[0] = 0x51;
    if (mixed) source[page] = 0x52;
    const int flags = MREMAP_FIXED | MREMAP_MAYMOVE | (mixed ? 0 : MREMAP_DONTUNMAP);
    if (mremap((void *)source, length, length, flags, (void *)target) != (void *)target) {
        perror("mremap");
        return 2;
    }
    if (target[0] != 0x51 || (mixed ? target[page] != 0x52 : source[0] != 0))
        return 3;
    if (!mixed) source[0] = 0x73;
    const pid_t child = fork();
    if (child == 0)
        _exit(target[0] == 0 && (mixed ? target[page] == 0x52 : source[0] == 0) ? 0 : 14);
    int status;
    if (child <= 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 4;
    if (target[0] != 0x51 || (mixed ? target[page] != 0x52 : source[0] != 0x73))
        return 5;
    if (munmap((void *)target, length) != 0 || (!mixed && munmap((void *)source, length) != 0))
        return 6;
    return 0;
}

int main(int argc, char **argv)
{
    const int mixed = argc == 2 && strcmp(argv[1], "--mixed") == 0;
    const int result = check(mixed);
    if (result != 0) {
        fprintf(stderr, "wipe remap: failed stage %d\n", result);
        return result;
    }
    puts(mixed ? "WIPE_REMAP_FIXED_MIXED_OK" : "WIPE_REMAP_DONTUNMAP_OK");
    return 0;
}
