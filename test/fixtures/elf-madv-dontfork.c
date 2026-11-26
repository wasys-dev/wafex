// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { Page = 4096 };

static int missing(void *address) {
  unsigned char resident;
  return mincore(address, Page, &resident) == -1 && errno == ENOMEM;
}

static int wait_success(pid_t child) {
  int status;
  pid_t result;
  if (child < 0) return 0;
  do {
    result = waitpid(child, &status, 0);
  } while (result < 0 && errno == EINTR);
  if (result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0) return 1;
  if (result == child) fprintf(stderr, "DONTFORK child status: %d\n", status);
  return 0;
}

static int check_fork_policy(void) {
  unsigned char *anon = mmap(NULL, 3 * Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  unsigned char *moved = mmap(NULL, 2 * Page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  unsigned char *source = mmap(NULL, Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const int file = memfd_create("fork-policy", MFD_CLOEXEC);
  if (anon == MAP_FAILED || source == MAP_FAILED || moved == MAP_FAILED || file < 0 ||
      ftruncate(file, 3 * Page) != 0 || pwrite(file, "A", 1, 0) != 1 ||
      pwrite(file, "B", 1, Page) != 1 || pwrite(file, "C", 1, 2 * Page) != 1)
    return 1;
  unsigned char *shared = mmap(NULL, 3 * Page, PROT_READ, MAP_SHARED, file, 0);
  unsigned char *private = mmap(NULL, 3 * Page, PROT_READ, MAP_PRIVATE, file, 0);
  if (shared == MAP_FAILED || private == MAP_FAILED || close(file) != 0)
    return 2;

  anon[0] = 11;
  anon[Page] = 22;
  anon[2 * Page] = 33;
  source[0] = 44;
  if (madvise(anon + Page, Page, MADV_DONTFORK) != 0 ||
      mprotect(anon + Page, Page, PROT_READ) != 0 ||
      madvise(shared + Page, Page, MADV_DONTFORK) != 0 ||
      madvise(private + Page, Page, MADV_DONTFORK) != 0 ||
      madvise(private + Page, Page, MADV_DONTNEED) != 0 ||
      madvise(source, Page, MADV_DONTFORK) != 0 ||
      mremap(source, Page, 2 * Page, MREMAP_MAYMOVE | MREMAP_FIXED, moved) != moved)
    return 3;

  const pid_t excluded = fork();
  if (excluded == 0) {
    if (!missing(anon + Page) || !missing(shared + Page) || !missing(private + Page) ||
        !missing(moved) || !missing(moved + Page))
      _exit(11);
    if (anon[0] != 11 || anon[2 * Page] != 33 || shared[0] != 'A' || shared[2 * Page] != 'C' ||
        private[0] != 'A' || private[2 * Page] != 'C')
      _exit(12);
    if (mmap(anon + Page, Page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != anon + Page)
      _exit(13);
    _exit(0);
  }
  if (!wait_success(excluded))
    return 4;
  if (anon[Page] != 22 || shared[Page] != 'B' || private[Page] != 'B' || moved[0] != 44)
    return 5;

  if (madvise(anon + Page, Page, MADV_WIPEONFORK) != 0 ||
      madvise(anon + Page, Page, MADV_DOFORK) != 0 ||
      madvise(shared + Page, Page, MADV_DOFORK) != 0 ||
      madvise(private + Page, Page, MADV_DOFORK) != 0 ||
      madvise(moved, 2 * Page, MADV_DOFORK) != 0)
    return 6;
  const pid_t inherited = fork();
  if (inherited == 0)
    _exit(anon[Page] == 0 && shared[Page] == 'B' && private[Page] == 'B' && moved[0] == 44 ? 0 : 14);
  if (!wait_success(inherited) || anon[Page] != 22)
    return 7;

  return munmap(anon, 3 * Page) || munmap(shared, 3 * Page) ||
    munmap(private, 3 * Page) || munmap(moved, 2 * Page) ? 8 : 0;
}

static int check_excluded_code(void) {
  static const unsigned char code[] = {0xb8, 42, 0, 0, 0, 0xc3};
  void *address = mmap(NULL, Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (address == MAP_FAILED)
    return 20;
  memcpy(address, code, sizeof(code));
  int (*call)(void) = address;
  if (mprotect(address, Page, PROT_READ | PROT_EXEC) != 0 || call() != 42 ||
      madvise(address, Page, MADV_DONTFORK) != 0)
    return 21;
  const pid_t child = fork();
  if (child == 0) {
    (void)call();
    _exit(22);
  }
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child ||
      !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV)
    return 23;
  return call() == 42 && munmap(address, Page) == 0 ? 0 : 24;
}

int main(void) {
  int result = check_fork_policy();
  if (result == 0)
    result = check_excluded_code();
  if (result != 0) {
    fprintf(stderr, "DONTFORK stage %d failed: errno=%d\n", result, errno);
    return result;
  }
  puts("X86_MADV_DONTFORK_OK");
  return 0;
}
