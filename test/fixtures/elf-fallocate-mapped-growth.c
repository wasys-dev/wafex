/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int check(int fd, size_t page)
{
	if (ftruncate(fd, (off_t)page) || pwrite(fd, "A", 1, 0) != 1) return 1;
	volatile unsigned char *shared = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	volatile unsigned char *alias = mmap(NULL, 3 * page, PROT_READ, MAP_SHARED, fd, 0);
	volatile unsigned char *private = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (shared == MAP_FAILED || alias == MAP_FAILED || private == MAP_FAILED) return 2;
	shared[1] = 'B';
	private[0] = 'P';

	struct stat st;
	if (fallocate(fd, 0, 0, (off_t)(2 * page + 17))) return 3;
	if (fstat(fd, &st) || st.st_size != (off_t)(2 * page + 17)) return 11;
	if (shared[0] != 'A' || alias[1] != 'B' || private[0] != 'P') return 4;
	if (shared[page] || alias[2 * page + 16] || private[2 * page + 16]) return 5;
	shared[2 * page + 16] = 'Z';
	if (alias[2 * page + 16] != 'Z' || msync((void *)(shared + 2 * page), page, MS_SYNC)) return 6;
	unsigned char saved;
	if (pread(fd, &saved, 1, (off_t)(2 * page + 16)) != 1 || saved != 'Z') return 7;
	if (munmap((void *)shared, 3 * page) || munmap((void *)alias, 3 * page) ||
	    munmap((void *)private, 3 * page)) return 8;
	return 0;
}

int main(int argc, char **argv)
{
	const long page = sysconf(_SC_PAGESIZE);
	const int fd = argc == 2 ? mkstemp(argv[1]) : memfd_create("fallocate-mapped-growth", MFD_CLOEXEC);
	if (page <= 0 || fd < 0) return 9;
	if (argc == 2 && unlink(argv[1])) return 12;
	const int result = check(fd, (size_t)page);
	const int error = errno;
	if (close(fd)) return 10;
	if (result) {
		fprintf(stderr, "fallocate mapped growth failed at stage %d, errno %d\n", result, error);
		return result;
	}
	puts("FALLOCATE_MAPPED_GROWTH_OK");
	return 0;
}
