// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <linux/aio_abi.h>
#include <time.h>
#include <unistd.h>

#if defined(__i386__)
typedef uint32_t compat_aio_ctx_t;
#else
typedef unsigned long compat_aio_ctx_t;
#endif

struct compat_aio_sigset {
	const uint64_t *sigmask;
	size_t sigsetsize;
};

static void require(int ok, const char *step)
{
	if (!ok) {
		fprintf(stderr, "aio-compat-bounce: %s (errno=%d %s)\n",
			step, errno, strerror(errno));
		exit(1);
	}
}

static int sys_io_setup(unsigned nr, compat_aio_ctx_t *ctx)
{
	return (int)syscall(SYS_io_setup, nr, ctx);
}

static int sys_io_destroy(compat_aio_ctx_t ctx)
{
	return (int)syscall(SYS_io_destroy, ctx);
}

static int sys_io_submit(compat_aio_ctx_t ctx, long nr, struct iocb **iocbpp)
{
	return (int)syscall(SYS_io_submit, ctx, nr, iocbpp);
}

static int sys_io_cancel(compat_aio_ctx_t ctx, struct iocb *iocb, struct io_event *result)
{
	return (int)syscall(SYS_io_cancel, ctx, iocb, result);
}

static int sys_io_getevents(compat_aio_ctx_t ctx, long min_nr, long nr,
			    struct io_event *events, struct timespec *to)
{
	return (int)syscall(SYS_io_getevents, ctx, min_nr, nr, events, to);
}

static int sys_io_pgetevents(compat_aio_ctx_t ctx, long min_nr, long nr,
			     struct io_event *events, void *to,
			     const struct compat_aio_sigset *usig)
{
#if defined(__i386__) && defined(__NR_io_pgetevents_time64)
	return (int)syscall(__NR_io_pgetevents_time64, ctx, min_nr, nr, events, to, usig);
#elif defined(__i386__)
	return (int)syscall(416, ctx, min_nr, nr, events, to, usig);
#else
	return (int)syscall(SYS_io_pgetevents, ctx, min_nr, nr, events, to, usig);
#endif
}

int main(void)
{
	compat_aio_ctx_t bad_ctx = 123;
	require(sys_io_setup(4, &bad_ctx) == -1 && errno == EINVAL, "io_setup nonzero ctx");

	compat_aio_ctx_t zero_ctx = 0;
	require(sys_io_setup(0, &zero_ctx) == -1 && errno == EINVAL, "io_setup zero events");

	compat_aio_ctx_t ctx = 0;
	require(sys_io_setup(8, &ctx) == 0 && ctx != 0, "io_setup valid");

	char path[] = "/tmp/aio-compat-bounce-XXXXXX";
	int fd = mkstemp(path);
	require(fd >= 0, "mkstemp");
	require(unlink(path) == 0, "unlink");

	int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	require(efd >= 0, "eventfd");

	const char msg1[] = "Hello-AIO-PWRITE!";
	char rbuf1[sizeof(msg1)];
	memset(rbuf1, 0, sizeof(rbuf1));

	struct iocb cb_wr;
	memset(&cb_wr, 0, sizeof(cb_wr));
	cb_wr.aio_data = 0x1122334455667788ULL;
	cb_wr.aio_lio_opcode = IOCB_CMD_PWRITE;
	cb_wr.aio_fildes = (uint32_t)fd;
	cb_wr.aio_buf = (uint64_t)(uintptr_t)msg1;
	cb_wr.aio_nbytes = sizeof(msg1);
	cb_wr.aio_offset = 0;
	cb_wr.aio_flags = IOCB_FLAG_RESFD;
	cb_wr.aio_resfd = (uint32_t)efd;

	struct iocb *wr_list[1] = { &cb_wr };
	require(sys_io_submit(ctx, 1, wr_list) == 1, "io_submit pwrite");

	struct io_event ev;
	memset(&ev, 0, sizeof(ev));
	struct timespec to = { 5, 0 };
	require(sys_io_getevents(ctx, 1, 1, &ev, &to) == 1, "io_getevents pwrite");
	require(ev.data == 0x1122334455667788ULL, "pwrite ev.data");
	require(ev.obj == (uint64_t)(uintptr_t)&cb_wr, "pwrite ev.obj");
	require(ev.res == (int64_t)sizeof(msg1), "pwrite ev.res");

	uint64_t efd_val = 0;
	require(read(efd, &efd_val, sizeof(efd_val)) == sizeof(efd_val) && efd_val == 1,
		"eventfd signaled");

	struct iocb cb_rd;
	memset(&cb_rd, 0, sizeof(cb_rd));
	cb_rd.aio_data = 0xAABBCCDDEEFF0011ULL;
	cb_rd.aio_lio_opcode = IOCB_CMD_PREAD;
	cb_rd.aio_fildes = (uint32_t)fd;
	cb_rd.aio_buf = (uint64_t)(uintptr_t)rbuf1;
	cb_rd.aio_nbytes = sizeof(rbuf1);
	cb_rd.aio_offset = 0;

	struct iocb *rd_list[1] = { &cb_rd };
	require(sys_io_submit(ctx, 1, rd_list) == 1, "io_submit pread");

	uint64_t sigmask = 0;
	struct compat_aio_sigset usig = { &sigmask, sizeof(sigmask) };
#if defined(__i386__)
	struct { int64_t tv_sec; int64_t tv_nsec; } to64 = { 5, 0 };
	require(sys_io_pgetevents(ctx, 1, 1, &ev, &to64, &usig) == 1, "io_pgetevents_time64 pread");
#else
	require(sys_io_pgetevents(ctx, 1, 1, &ev, &to, &usig) == 1, "io_pgetevents pread");
#endif
	require(ev.obj == (uint64_t)(uintptr_t)&cb_rd, "pread ev.obj");
	require(ev.res == (int64_t)sizeof(rbuf1), "pread ev.res");
	require(memcmp(rbuf1, msg1, sizeof(msg1)) == 0, "pread payload match");

	const char v1[] = "VecPart1-";
	const char v2[] = "VecPart2!";
	struct iovec wiov[2] = {
		{ (void *)v1, sizeof(v1) - 1 },
		{ (void *)v2, sizeof(v2) },
	};
	struct iocb cb_wv;
	memset(&cb_wv, 0, sizeof(cb_wv));
	cb_wv.aio_data = 0x4242ULL;
	cb_wv.aio_lio_opcode = IOCB_CMD_PWRITEV;
	cb_wv.aio_fildes = (uint32_t)fd;
	cb_wv.aio_buf = (uint64_t)(uintptr_t)wiov;
	cb_wv.aio_nbytes = 2;
	cb_wv.aio_offset = 64;

	struct iocb *wv_list[1] = { &cb_wv };
	require(sys_io_submit(ctx, 1, wv_list) == 1, "io_submit pwritev");
	require(sys_io_getevents(ctx, 1, 1, &ev, &to) == 1, "io_getevents pwritev");
	require(ev.res == (int64_t)(sizeof(v1) - 1 + sizeof(v2)), "pwritev ev.res");

	char rv1[sizeof(v1) - 1];
	char rv2[sizeof(v2)];
	memset(rv1, 0, sizeof(rv1));
	memset(rv2, 0, sizeof(rv2));
	struct iovec riov[2] = {
		{ rv1, sizeof(rv1) },
		{ rv2, sizeof(rv2) },
	};
	struct iocb cb_rv;
	memset(&cb_rv, 0, sizeof(cb_rv));
	cb_rv.aio_data = 0x4343ULL;
	cb_rv.aio_lio_opcode = IOCB_CMD_PREADV;
	cb_rv.aio_fildes = (uint32_t)fd;
	cb_rv.aio_buf = (uint64_t)(uintptr_t)riov;
	cb_rv.aio_nbytes = 2;
	cb_rv.aio_offset = 64;

	struct iocb *rv_list[1] = { &cb_rv };
	require(sys_io_submit(ctx, 1, rv_list) == 1, "io_submit preadv");
	require(sys_io_getevents(ctx, 1, 1, &ev, &to) == 1, "io_getevents preadv");
	require(ev.obj == (uint64_t)(uintptr_t)&cb_rv, "preadv ev.obj");
	require(ev.res == (int64_t)(sizeof(rv1) + sizeof(rv2)), "preadv ev.res");
	require(memcmp(rv1, v1, sizeof(rv1)) == 0 && memcmp(rv2, v2, sizeof(rv2)) == 0,
		"preadv payload match");

	struct iocb cb_bad;
	memset(&cb_bad, 0, sizeof(cb_bad));
	cb_bad.aio_lio_opcode = IOCB_CMD_PREAD;
	cb_bad.aio_fildes = (uint32_t)fd;
	cb_bad.aio_buf = (uint64_t)(uintptr_t)rbuf1;
	cb_bad.aio_nbytes = 4;
	cb_bad.aio_reserved2 = 1;
	struct iocb *bad_list[1] = { &cb_bad };
	require(sys_io_submit(ctx, 1, bad_list) == -1 && errno == EINVAL, "aio_reserved2 EINVAL");

	require(sys_io_getevents(ctx, -1, 1, &ev, &to) == -1 && errno == EINVAL,
		"io_getevents min_nr < 0 EINVAL");

	int pfd[2];
	require(pipe(pfd) == 0, "pipe for poll cancel");
	struct iocb cb_poll;
	memset(&cb_poll, 0, sizeof(cb_poll));
	cb_poll.aio_data = 0x5151ULL;
	cb_poll.aio_lio_opcode = IOCB_CMD_POLL;
	cb_poll.aio_fildes = (uint32_t)pfd[0];
	cb_poll.aio_buf = POLLIN;
	struct iocb *poll_list[1] = { &cb_poll };
	require(sys_io_submit(ctx, 1, poll_list) == 1, "io_submit poll");

	struct io_event ev_cancel;
	memset(&ev_cancel, 0, sizeof(ev_cancel));
	int cancel_rc = sys_io_cancel(ctx, &cb_poll, &ev_cancel);
	if (cancel_rc == 0) {
		require(ev_cancel.obj == (uint64_t)(uintptr_t)&cb_poll, "io_cancel ev.obj");
		require(ev_cancel.data == 0x5151ULL, "io_cancel ev.data");
	} else {
		require(cancel_rc == -1 && errno == EINPROGRESS, "io_cancel EINPROGRESS");
		require(sys_io_getevents(ctx, 1, 1, &ev_cancel, &to) == 1, "io_getevents canceled poll");
		require(ev_cancel.obj == (uint64_t)(uintptr_t)&cb_poll, "canceled poll ev.obj");
		require(ev_cancel.data == 0x5151ULL, "canceled poll ev.data");
	}
	close(pfd[0]);
	close(pfd[1]);

	pid_t pid = fork();
	require(pid >= 0, "fork");
	if (pid == 0) {
		if (sys_io_destroy(ctx) != -1 || errno != EINVAL) {
			_exit(2);
		}
		compat_aio_ctx_t cctx = 0;
		if (sys_io_setup(2, &cctx) != 0 || sys_io_destroy(cctx) != 0) {
			_exit(3);
		}
		_exit(0);
	}
	int status = 0;
	require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"fork child isolation");

	require(sys_io_destroy(ctx) == 0, "io_destroy");
	require(sys_io_destroy(ctx) == -1 && errno == EINVAL, "io_destroy double EINVAL");

	close(efd);
	close(fd);
	printf("[%s] aio_compat_bounce: PASS\n",
#if defined(__i386__)
	       "i386"
#else
	       "x86_64"
#endif
	);
	return 0;
}
