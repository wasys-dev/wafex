// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void require(int ok, const char *step)
{
	if (!ok) {
		fprintf(stderr, "mremap split-vma restore: %s (errno=%d %s)\n",
			step, errno, strerror(errno));
		exit(1);
	}
}

static void fill_pattern(uint8_t *buf, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; ++i) {
		buf[i] = (uint8_t)((i * 31U + seed) & 0xffU);
	}
}

static void check_pattern(const uint8_t *buf, size_t len, uint8_t seed, const char *step)
{
	for (size_t i = 0; i < len; ++i) {
		if (buf[i] != (uint8_t)((i * 31U + seed) & 0xffU)) {
			errno = 0;
			require(0, step);
		}
	}
}

static void test_anon_split_restore(size_t page)
{
	const size_t init_sz = 4 * page;
	const size_t grow_sz = 8 * page;

	/* (a1) mmap(4pg RW) -> mprotect(+1pg RO) -> mprotect(+1pg RW) -> mremap grow */
	uint8_t *p = mmap(NULL, init_sz, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(p != MAP_FAILED, "anon mmap grow");
	fill_pattern(p, init_sz, 7);
	require(mprotect(p + page, page, PROT_READ) == 0, "anon mprotect RO");
	require(mprotect(p + page, page, PROT_READ | PROT_WRITE) == 0, "anon mprotect RW");

	uint8_t *q = mremap(p, init_sz, grow_sz, MREMAP_MAYMOVE);
	require(q != MAP_FAILED, "anon mremap grow after RO->RW");
	check_pattern(q, init_sz, 7, "anon grow preserves content");
	q[grow_sz - 1] = 0x5a;
	require(munmap(q, grow_sz) == 0, "anon munmap grow");

	/* (a2) MREMAP_FIXED | MREMAP_MAYMOVE after RO->RW split */
	uint8_t *src = mmap(NULL, init_sz, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(src != MAP_FAILED, "anon mmap fixed src");
	fill_pattern(src, init_sz, 19);
	require(mprotect(src + page, page, PROT_READ) == 0, "anon fixed mprotect RO");
	require(mprotect(src + page, page, PROT_READ | PROT_WRITE) == 0, "anon fixed mprotect RW");

	uint8_t *dst_hint = mmap(NULL, grow_sz, PROT_NONE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(dst_hint != MAP_FAILED, "anon reserve fixed target");
	uint8_t *dst = mremap(src, init_sz, grow_sz, MREMAP_MAYMOVE | MREMAP_FIXED, dst_hint);
	require(dst == dst_hint, "anon mremap MREMAP_FIXED after RO->RW");
	check_pattern(dst, init_sz, 19, "anon fixed preserves content");
	dst[grow_sz - 1] = 0x3c;
	require(munmap(dst, grow_sz) == 0, "anon munmap fixed");

	/* (a3) MREMAP_DONTUNMAP after RO->RW split */
	uint8_t *du_src = mmap(NULL, init_sz, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(du_src != MAP_FAILED, "anon mmap dontunmap src");
	fill_pattern(du_src, init_sz, 41);
	require(mprotect(du_src + page, page, PROT_READ) == 0, "anon dontunmap mprotect RO");
	require(mprotect(du_src + page, page, PROT_READ | PROT_WRITE) == 0, "anon dontunmap mprotect RW");

	uint8_t *du_dst = mremap(du_src, init_sz, init_sz, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
	require(du_dst != MAP_FAILED, "anon mremap MREMAP_DONTUNMAP after RO->RW");
	check_pattern(du_dst, init_sz, 41, "anon dontunmap target preserves content");
	for (size_t i = 0; i < init_sz; ++i) {
		require(du_src[i] == 0, "anon dontunmap zeroes source");
	}
	require(munmap(du_src, init_sz) == 0, "anon munmap dontunmap src");
	require(munmap(du_dst, init_sz) == 0, "anon munmap dontunmap dst");
}

static void test_shared_file_split_restore(size_t page)
{
	const size_t init_sz = 4 * page;
	const size_t grow_sz = 8 * page;
	char path[] = "/tmp/mremap-split-vma-XXXXXX";
	int fd = mkstemp(path);
	require(fd >= 0, "create shared backing file");
	require(unlink(path) == 0, "unlink shared backing file");
	require(ftruncate(fd, (off_t)grow_sz) == 0, "truncate shared backing file");

	uint8_t *p = mmap(NULL, init_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	require(p != MAP_FAILED, "shared file mmap");
	fill_pattern(p, init_sz, 73);
	require(mprotect(p + page, page, PROT_READ) == 0, "shared file mprotect RO");
	require(mprotect(p + page, page, PROT_READ | PROT_WRITE) == 0, "shared file mprotect RW");

	uint8_t *q = mremap(p, init_sz, grow_sz, MREMAP_MAYMOVE);
	require(q != MAP_FAILED, "shared file mremap grow after RO->RW");
	check_pattern(q, init_sz, 73, "shared file grow preserves content");
	q[grow_sz - 1] = 0xa5;

	/* Zero-length alias (OldSize == 0) across restored split VMA */
	uint8_t *alias = mremap(q, 0, grow_sz, MREMAP_MAYMOVE);
	require(alias != MAP_FAILED, "shared file zero-length alias after RO->RW");
	check_pattern(alias, init_sz, 73, "shared file alias sees prefix");
	require(alias[grow_sz - 1] == 0xa5, "shared file alias sees tail");

	require(munmap(alias, grow_sz) == 0, "shared file munmap alias");
	require(munmap(q, grow_sz) == 0, "shared file munmap main");
	require(close(fd) == 0, "close shared backing file");
}

static void test_negative_efault(size_t page)
{
	const size_t init_sz = 4 * page;
	const size_t grow_sz = 8 * page;

	/* (c1) Differing protections (RW | RO | RW) must fail with EFAULT */
	uint8_t *p = mmap(NULL, init_sz, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(p != MAP_FAILED, "neg differing prot mmap");
	require(mprotect(p + page, page, PROT_READ) == 0, "neg differing prot mprotect RO");
	errno = 0;
	require(mremap(p, init_sz, grow_sz, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT,
		"neg differing prot mremap returns EFAULT");
	require(munmap(p, init_sz) == 0, "neg differing prot munmap");

	/* (c2) Hole in the middle must fail with EFAULT */
	uint8_t *h = mmap(NULL, init_sz, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	require(h != MAP_FAILED, "neg hole mmap");
	require(munmap(h + page, page) == 0, "neg hole munmap middle");
	errno = 0;
	require(mremap(h, init_sz, grow_sz, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT,
		"neg hole mremap returns EFAULT");
	require(munmap(h, page) == 0, "neg hole munmap prefix");
	require(munmap(h + 2 * page, 2 * page) == 0, "neg hole munmap suffix");
}

int main(void)
{
	long page = sysconf(_SC_PAGESIZE);
	require(page > 0, "get page size");
	test_anon_split_restore((size_t)page);
	test_shared_file_split_restore((size_t)page);
	test_negative_efault((size_t)page);
	puts("MREMAP_SPLIT_VMA_RESTORE_OK");
	return 0;
}
