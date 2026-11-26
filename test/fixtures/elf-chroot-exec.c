// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <unistd.h>

/* Build as static PIE. Execute only in a fresh disposable Linux-on-Wasm
 * machine, passing the existing executable's pathname for self-copy. Never
 * execute the parent path during native development validation.
 */
static const char leaf_name[] = "chroot-exec-leaf";
static const char argument[] = "retained argument with spaces";
static const char token[] = "pathname-exec-environment";

__attribute__((noreturn)) static void fail(const char* stage) {
  const int error = errno;
  fprintf(stderr, "CHROOT_EXEC_FAIL stage=%s errno=%d (%s)\n", stage, error, strerror(error));
  exit(error == EPERM || error == EACCES || error == ENOSYS ? 77 : 1);
}

static void require_no_proc(void) {
  struct stat metadata;
  errno = 0;
  if (lstat("/proc", &metadata) != -1 || errno != ENOENT) {
    errno = EPROTO;
    fail("new root must have no proc mount or directory");
  }
}

static int leaf(int argc, char** argv) {
  const char* environment = getenv("CHROOT_EXEC_TOKEN");
  const char* execfn = (const char*)getauxval(AT_EXECFN);
  if (argc != 3 || strcmp(argv[0], leaf_name) != 0 || strcmp(argv[1], "--leaf") != 0 ||
      strcmp(argv[2], argument) != 0 || !environment || strcmp(environment, token) != 0 ||
      !execfn || strcmp(execfn, "/leaf") != 0) {
    errno = EPROTO;
    fail("leaf argv, environment or AT_EXECFN mismatch");
  }
  require_no_proc();
  static const char success[] = "CHROOT_PATH_EXEC_OK\n";
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != sizeof(success) - 1)
    fail("write leaf success marker");
  return 0;
}

static void copy_executable(const char* source, const char* destination) {
  unsigned char buffer[16384];
  int input = open(source, O_RDONLY | O_CLOEXEC);
  if (input < 0) fail("open source ELF");
  struct stat metadata;
  if (fstat(input, &metadata) != 0) fail("stat source ELF");
  if (!S_ISREG(metadata.st_mode) || metadata.st_size <= 0) {
    errno = EINVAL;
    fail("source ELF must be a nonempty regular file");
  }
  int output = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (output < 0) fail("create leaf executable");
  off_t total = 0;
  for (;;) {
    const ssize_t count = read(input, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) fail("read source ELF");
    if (count == 0) break;
    for (ssize_t at = 0; at < count;) {
      const ssize_t written = write(output, buffer + at, (size_t)(count - at));
      if (written < 0 && errno == EINTR) continue;
      if (written <= 0) {
        if (written == 0) errno = EIO;
        fail("copy source ELF bytes");
      }
      at += written;
    }
    total += count;
  }
  if (total != metadata.st_size) { errno = EPROTO; fail("copied source ELF size mismatch"); }
  if (fchmod(output, 0700) != 0) fail("make leaf executable");
  if (close(input) != 0 || close(output) != 0) fail("close copied executable");
}

int main(int argc, char** argv) {
  if (argc > 1 && strcmp(argv[1], "--leaf") == 0) return leaf(argc, argv);
  if (argc != 3 || strcmp(argv[1], "--disposable-machine") != 0) {
    fputs("usage: elf-chroot-exec --disposable-machine SOURCE_STATIC_PIE_ELF (never run on host)\n", stderr);
    return 64;
  }
  char root[] = "/tmp/chroot-exec.XXXXXX";
  if (!mkdtemp(root)) fail("create temporary root");
  char destination[PATH_MAX];
  const int length = snprintf(destination, sizeof(destination), "%s/leaf", root);
  if (length < 0 || (size_t)length >= sizeof(destination)) {
    errno = ENAMETOOLONG;
    fail("leaf destination path");
  }
  copy_executable(argv[2], destination);
  if (chroot(root) != 0 || chdir("/") != 0) fail("enter temporary root");
  require_no_proc();
  char* arguments[] = { (char*)leaf_name, "--leaf", (char*)argument, NULL };
  char environment[] = "CHROOT_EXEC_TOKEN=pathname-exec-environment";
  char* environment_list[] = { environment, NULL };
  execve("/leaf", arguments, environment_list);
  fail("execve absolute pathname in proc-free new root");
}
