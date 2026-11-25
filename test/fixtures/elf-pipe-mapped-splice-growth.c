// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
  PAGE_SIZE = 4096,
  MAP_SIZE = 4 * PAGE_SIZE,
  WRITE_OFFSET = 2 * PAGE_SIZE + 37,
  FIRST_FAULT_PAGE = 3 * PAGE_SIZE,
};

static sigjmp_buf fault_jump;
static volatile sig_atomic_t fault_signal;

static void capture_fault(int sig) {
  fault_signal = sig;
  siglongjmp(fault_jump, 1);
}

static int faults_with_sigbus(const volatile char *address) {
  fault_signal = 0;
  if (sigsetjmp(fault_jump, 1) == 0) {
    (void)*address;
  }
  return fault_signal == SIGBUS;
}

int main(void) {
  const char payload[] = "splice extends mapped file";
  const int fd = memfd_create("splice-growth", MFD_CLOEXEC);
  int pipe_fds[2];
  if (fd < 0 || ftruncate(fd, PAGE_SIZE) != 0 || pipe(pipe_fds) != 0) {
    perror("setup");
    return 1;
  }
  char *shared = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  const char *clean = mmap(NULL, MAP_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  char *cow = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if (shared == MAP_FAILED || clean == MAP_FAILED || cow == MAP_FAILED ||
      write(pipe_fds[1], payload, sizeof(payload)) != sizeof(payload) || close(pipe_fds[1]) != 0) {
    perror("mmap or pipe");
    return 2;
  }
  const struct sigaction action = {.sa_handler = capture_fault};
  if (sigaction(SIGBUS, &action, NULL) != 0 || !faults_with_sigbus(shared + PAGE_SIZE) ||
      !faults_with_sigbus(clean + PAGE_SIZE)) {
    fputs("page beyond original EOF was accessible\n", stderr);
    return 3;
  }
  shared[17] = 33;
  cow[17] = 44;
  off64_t offset = WRITE_OFFSET;
  struct stat status;
  if (splice(pipe_fds[0], NULL, fd, &offset, 2 * PAGE_SIZE, 0) != sizeof(payload) ||
      offset != (off64_t)(WRITE_OFFSET + sizeof(payload)) ||
      fstat(fd, &status) != 0 || status.st_size != offset) {
    perror("short splice or resulting EOF");
    return 4;
  }
  if (shared[17] != 33 || cow[17] != 44 ||
      shared[PAGE_SIZE] != 0 || clean[PAGE_SIZE] != 0 || cow[PAGE_SIZE] != 0 ||
      shared[WRITE_OFFSET - 1] != 0 || clean[WRITE_OFFSET - 1] != 0 ||
      memcmp(shared + WRITE_OFFSET, payload, sizeof(payload)) != 0 ||
      memcmp(clean + WRITE_OFFSET, payload, sizeof(payload)) != 0 ||
      memcmp(cow + WRITE_OFFSET, payload, sizeof(payload)) != 0 ||
      shared[offset] != 0 || clean[offset] != 0 ||
      !faults_with_sigbus(shared + FIRST_FAULT_PAGE) || !faults_with_sigbus(clean + FIRST_FAULT_PAGE)) {
    fputs("splice growth produced incorrect data or fault boundary\n", stderr);
    return 5;
  }
  puts("PIPE_SPLICE_GROWTH_OK");
  return 0;
}
