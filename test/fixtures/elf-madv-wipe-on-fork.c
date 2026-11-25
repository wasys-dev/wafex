// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { page = 4096 };

static int exited(pid_t child, int expected) {
  int status = 0;
  return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == expected;
}

static int check_advice_kinds(void) {
  char path[] = "/tmp/fex-madv-wipe.XXXXXX";
  const int fd = mkstemp(path);
  if (fd < 0)
    return 0;
  unlink(path);
  if (ftruncate(fd, page) != 0) {
    close(fd);
    return 0;
  }
  void *file = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  close(fd);
  void *shared = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  return file != MAP_FAILED && shared != MAP_FAILED &&
         madvise(file, page, MADV_WIPEONFORK) == -1 && errno == EINVAL &&
         madvise(shared, page, MADV_WIPEONFORK) == -1 && errno == EINVAL &&
         madvise(file, page, MADV_KEEPONFORK) == 0 && madvise(shared, page, MADV_KEEPONFORK) == 0 &&
         munmap(file, page) == 0 && munmap(shared, page) == 0;
}

static int check_contents(void) {
  volatile unsigned char *area = mmap(NULL, 5 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (area == MAP_FAILED)
    return 2;
  area[0] = 0x11;
  area[page] = 0x22;
  area[2 * page] = 0x33;
  area[4 * page] = 0x55;
  if (madvise((void *)area, 4 * page, MADV_WIPEONFORK) != 0 ||
      mprotect((void *)(area + page), page, PROT_NONE) != 0 ||
      madvise((void *)(area + 2 * page), page, MADV_KEEPONFORK) != 0 || munmap((void *)(area + 3 * page), page) != 0)
    return 3;

  void *source = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void *destination = mmap(NULL, 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (source == MAP_FAILED || destination == MAP_FAILED || madvise(source, page, MADV_WIPEONFORK) != 0 ||
      mremap(source, page, 2 * page, MREMAP_MAYMOVE | MREMAP_FIXED, destination) != destination)
    return 4;
  volatile unsigned char *moved = destination;
  moved[0] = 0x66;
  moved[page] = 0x77;

  const pid_t child = fork();
  if (child == 0) {
    if (mprotect((void *)(area + page), page, PROT_READ | PROT_WRITE) != 0 || area[0] != 0 || area[page] != 0 ||
        area[2 * page] != 0x33 || area[4 * page] != 0x55 || moved[0] != 0 || moved[page] != 0)
      _exit(11);
    area[0] = 0x81;
    area[page] = 0x82;
    const pid_t nested = fork();
    if (nested == 0)
      _exit(area[0] == 0 && area[page] == 0 && area[2 * page] == 0x33 ? 0 : 12);
    _exit(exited(nested, 0) && area[0] == 0x81 && area[page] == 0x82 ? 0 : 13);
  }
  if (!exited(child, 0))
    return 5;
  if (mprotect((void *)(area + page), page, PROT_READ) != 0 || area[0] != 0x11 || area[page] != 0x22 ||
      area[2 * page] != 0x33 || area[4 * page] != 0x55 || moved[0] != 0x66 || moved[page] != 0x77)
    return 6;
  if (munmap((void *)area, 5 * page) != 0 || munmap(destination, 2 * page) != 0)
    return 7;
  return 0;
}

extern int call_test_code(const void *code);
__asm__(".text\n"
        ".globl call_test_code\n"
        ".type call_test_code,@function\n"
        "call_test_code:\n"
        "xor %eax,%eax\n"
        "jmp *%rdi\n"
        ".size call_test_code,.-call_test_code\n");

static int check_executable(void) {
  static const unsigned char return_42[] = {0xb8, 42, 0, 0, 0, 0xc3};
  void *code = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (code == MAP_FAILED || madvise(code, page, MADV_WIPEONFORK) != 0)
    return 20;
  memcpy(code, return_42, sizeof(return_42));
  if (call_test_code(code) != 42)
    return 21;

  const pid_t child = fork();
  if (child == 0) {
    // Zeroed bytes begin with `add %al,(%rax)` with RAX=0. A stale JIT
    // translation would instead return the parent's value successfully.
    (void)call_test_code(code);
    _exit(22);
  }
  int status = 0;
  if (child <= 0 || waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV)
    return 23;
  if (call_test_code(code) != 42 || munmap(code, page) != 0)
    return 24;
  return 0;
}

int main(int argc, char **argv) {
  const int executable = argc == 2 && strcmp(argv[1], "--executable") == 0;
  const int status = executable ? check_executable() : check_advice_kinds() ? check_contents() : 1;
  if (status) {
    fprintf(stderr, "wipe-on-fork stage failed: %d\n", status);
    return status;
  }
  puts(executable ? "X86_MADV_WIPE_ON_FORK_EXECUTABLE_OK" : "X86_MADV_WIPE_ON_FORK_OK");
  return 0;
}
