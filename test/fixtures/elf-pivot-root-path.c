// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Run only in a fresh disposable Linux-on-Wasm machine. The containing
 * machine must be discarded after this test, including on an early failure.
 * Local development validation must compile this file without executing it.
 */
static const char old_marker[] = "old private tmpfs root\n";
static const char new_marker[] = "new pivoted tmpfs root\n";

__attribute__((noreturn)) static void fail(const char* stage) {
  const int error = errno;
  const char* category = "syscall";
  int result = 3;
  if (error == EPERM || error == EACCES) {
    category = "permission";
    result = 77;
  } else if (error == ENOSYS || error == EOPNOTSUPP) {
    category = "unsupported";
    result = 77;
  } else if (error == EINVAL || error == EBUSY || error == EXDEV ||
             error == ENOENT || error == ENOTDIR) {
    category = "mount-layout";
    result = 2;
  } else if (error == EPROTO) {
    category = "verification";
    result = 1;
  }
  fprintf(stderr, "PIVOT_ROOT_PATH_FAIL category=%s stage=%s errno=%d (%s)\n",
          category, stage, error, strerror(error));
  exit(result);
}

static void write_marker(const char* name, const char* text) {
  int fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) fail("create marker");
  const size_t length = strlen(text);
  for (size_t at = 0; at < length;) {
    const ssize_t count = write(fd, text + at, length - at);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      if (count == 0) errno = EIO;
      fail("write marker");
    }
    at += (size_t)count;
  }
  if (close(fd) != 0) fail("close written marker");
}

static void read_marker(const char* name, const char* expected) {
  unsigned char observed[128];
  size_t at = 0;
  int fd = open(name, O_RDONLY | O_CLOEXEC);
  if (fd < 0) fail("open marker");
  for (;;) {
    if (at == sizeof(observed)) { errno = EPROTO; fail("oversized marker"); }
    const ssize_t count = read(fd, observed + at, sizeof(observed) - at);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) fail("read marker");
    if (count == 0) break;
    at += (size_t)count;
  }
  if (close(fd) != 0) fail("close read marker");
  if (at != strlen(expected) || memcmp(observed, expected, at) != 0) {
    errno = EPROTO;
    fail("marker contents differ");
  }
}

/* First entered after pivot_root, so this successful path also executes code
 * that was not visited while the process still used its old proc-free root.
 */
__attribute__((noinline)) static void read_after_pivot(void) {
  read_marker("/new-marker", new_marker);
  read_marker("/oldroot/old-marker", old_marker);
  puts("PIVOT_ROOT_PATH_READ_AFTER_PIVOT_OK");
}

int main(int argc, char** argv) {
  if (argc != 2 || strcmp(argv[1], "--disposable-machine") != 0) {
    fputs("usage: elf-pivot-root-path --disposable-machine (never run on the host)\n", stderr);
    return 64;
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  char work[] = "/tmp/pivot-root-path.XXXXXX";
  if (!mkdtemp(work)) fail("create mount workspace");
  // Make propagation private before changing mounts. The new old-root mount
  // is a real tmpfs child mount, avoiding rootfs's pivot_root restriction.
  if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) fail("make mounts private");
  if (mount("tmpfs", work, "tmpfs", MS_NOSUID | MS_NODEV, "size=1048576,mode=0755") != 0)
    fail("mount private old root");
  if (chdir(work) != 0) fail("enter private old root");
  write_marker("old-marker", old_marker);
  if (mkdir("newroot", 0755) != 0) fail("create new root mountpoint");
  if (mount("tmpfs", "newroot", "tmpfs", MS_NOSUID | MS_NODEV, "size=1048576,mode=0755") != 0)
    fail("mount new root");
  if (mkdir("newroot/oldroot", 0755) != 0) fail("create put_old directory");
  write_marker("newroot/new-marker", new_marker);
  struct stat expected_root;
  if (stat("newroot", &expected_root) != 0) fail("stat new root before pivot");
  puts("PIVOT_ROOT_PATH_MOUNTS_READY_OK");

  // Enter the independent old mount so pivot_root is exercised even when the
  // disposable machine itself originally booted directly from initramfs.
  if (chroot(".") != 0 || chdir("/") != 0) fail("enter proc-free old root");
  read_marker("/old-marker", old_marker);
  struct stat absent;
  errno = 0;
  if (lstat("/proc", &absent) != -1 || errno != ENOENT) {
    errno = EPROTO;
    fail("old root unexpectedly contains proc");
  }
  puts("PIVOT_ROOT_PATH_OLD_ROOT_PROC_FREE_OK");
  if (syscall(SYS_pivot_root, "/newroot", "/newroot/oldroot") != 0) fail("pivot_root");
  if (chdir("/") != 0) fail("enter pivoted root");
  struct stat actual_root;
  if (stat("/", &actual_root) != 0) fail("stat pivoted root");
  if (actual_root.st_dev != expected_root.st_dev || actual_root.st_ino != expected_root.st_ino) {
    errno = EPROTO;
    fail("pivot did not select the new mount root");
  }
  puts("PIVOT_ROOT_PATH_PIVOT_OK");
  read_after_pivot();

  if (umount2("/oldroot", MNT_DETACH) != 0) fail("detach old root mount");
  if (rmdir("/oldroot") != 0) fail("remove put_old directory");
  errno = 0;
  if (lstat("/oldroot", &absent) != -1 || errno != ENOENT) {
    errno = EPROTO;
    fail("old root remains reachable");
  }
  read_marker("/new-marker", new_marker);
  if (unlink("/new-marker") != 0) fail("remove new root marker");
  puts("PIVOT_ROOT_PATH_OLD_ROOT_CLEANUP_OK");
  puts("PIVOT_ROOT_PATH_OK");
  return 0;
}
