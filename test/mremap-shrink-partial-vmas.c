// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static void require(int ok, const char *step)
{
	if (!ok) {
		fprintf(stderr, "mremap in-place shrink: %s (errno=%d)\n", step, errno);
		exit(1);
	}
}

static int protection(const void *address)
{
	FILE *maps = fopen("/proc/self/maps", "r");
	require(maps != NULL, "open /proc/self/maps");
	int found = -1;
	char line[256];
	while (fgets(line, sizeof(line), maps) != NULL) {
		uintptr_t start, end;
		char access[5];
		if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &start, &end, access) == 3 &&
		    (uintptr_t)address >= start && (uintptr_t)address < end) {
			found = (access[0] == 'r' ? PROT_READ : 0) |
				(access[1] == 'w' ? PROT_WRITE : 0) |
				(access[2] == 'x' ? PROT_EXEC : 0);
			break;
		}
	}
	require(!ferror(maps) && fclose(maps) == 0, "read /proc/self/maps");
	return found;
}

static void check_shrink(size_t page, int flags)
{
	const int read_write = PROT_READ | PROT_WRITE;
	char *base = mmap(NULL, 5 * page, read_write, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(base != MAP_FAILED, "map writable pages");
	base[0] = 'a';
	base[page] = 'b';
	base[4 * page] = 'e';
	require(mprotect(base + page, page, PROT_READ) == 0, "make second page read-only");
	require(munmap(base + 2 * page, page) == 0, "unmap third page");
	require(mremap(base, 4 * page, 2 * page, flags) == base, "shrink at original address");
	require(protection(base) == read_write && base[0] == 'a', "keep first page rights and contents");
	require(protection(base + page) == PROT_READ && base[page] == 'b', "keep second page rights and contents");
	require(protection(base + 2 * page) == -1, "leave discarded hole unmapped");
	require(protection(base + 3 * page) == -1, "discard fourth page across hole");
	require(protection(base + 4 * page) == read_write && base[4 * page] == 'e', "preserve page beyond old range");

	require(mremap(base + 3 * page, 2 * page, page, flags) == MAP_FAILED && errno == EFAULT,
		"reject shrink starting at an unmapped address");
	require(protection(base + 4 * page) == read_write, "failed shrink leaves suffix unchanged");
	require(munmap(base, 5 * page) == 0, "unmap shrink fixture");
}

int main(void)
{
	long page = sysconf(_SC_PAGESIZE);
	require(page > 0, "get page size");
	check_shrink((size_t)page, 0);
	check_shrink((size_t)page, MREMAP_MAYMOVE);
	puts("MREMAP_SHRINK_PARTIAL_VMAS_OK");
	return 0;
}
