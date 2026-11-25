// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static void require(int ok, const char *step)
{
	if (!ok) {
		fprintf(stderr, "mprotect partial prefix: %s (errno=%d)\n", step, errno);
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

static void check_hole(size_t page)
{
	char *base = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(base != MAP_FAILED, "map writable pages");
	require(munmap(base + page, page) == 0, "unmap middle page");
	require(mprotect(base, 3 * page, PROT_READ) == -1 && errno == ENOMEM,
		"protection across a hole returns ENOMEM");
	require(protection(base) == PROT_READ, "prefix became read-only");
	require(protection(base + page) == -1, "hole remains unmapped");
	require(protection(base + 2 * page) == (PROT_READ | PROT_WRITE), "suffix stays writable");
	require(munmap(base, 3 * page) == 0, "unmap hole fixture");
}

static void check_denial(size_t page)
{
	char path[] = "/tmp/mprotect-partial-XXXXXX";
	int backing = mkstemp(path);
	require(backing >= 0, "create file backing");
	require(ftruncate(backing, (off_t)page) == 0, "size file backing");
	int readonly = open(path, O_RDONLY | O_CLOEXEC);
	require(readonly >= 0, "open read-only file backing");
	require(unlink(path) == 0 && close(backing) == 0, "release writable file backing");

	char *base = mmap(NULL, 4 * page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(base != MAP_FAILED, "map read-only pages");
	require(mmap(base + page, page, PROT_READ, MAP_FIXED | MAP_SHARED, readonly, 0) == base + page,
		"place shared read-only file in second page");
	require(close(readonly) == 0, "close read-only file backing");
	require(munmap(base + 2 * page, page) == 0, "unmap third page");
	require(mprotect(base, 4 * page, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
		"protection denied before a later hole returns EACCES");
	require(protection(base) == (PROT_READ | PROT_WRITE), "prefix became writable");
	require(protection(base + page) == PROT_READ, "read-only shared page keeps original protection");
	require(protection(base + 2 * page) == -1, "later hole remains unmapped");
	require(protection(base + 3 * page) == PROT_READ, "suffix stays read-only");
	require(munmap(base, 4 * page) == 0, "unmap denial fixture");
}

int main(void)
{
	long page = sysconf(_SC_PAGESIZE);
	require(page > 0, "get page size");
	check_hole((size_t)page);
	check_denial((size_t)page);
	puts("MPROTECT_PARTIAL_PREFIX_OK");
	return 0;
}
