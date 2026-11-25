// SPDX-License-Identifier: MIT
// cc -O2 -static-pie -Wl,-z,norelro,--build-id=none elf-clone-supplied-stack.c -o elf-clone-supplied-stack
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile unsigned private_data = 11;
static void *expected_argument;

extern long clone3_on_stack(const struct clone_args *args, size_t size, int (*entry)(void *), void *argument);

// The child returns on its new stack. Keep the callback and argument in
// syscall-preserved registers until that return, then call with SysV alignment.
__asm__(
  ".text\n"
  ".globl clone3_on_stack\n"
  ".type clone3_on_stack,@function\n"
  "clone3_on_stack:\n"
  "mov %rdx, %r8\n"
  "mov %rcx, %r9\n"
  "mov $435, %eax\n"
  "syscall\n"
  "test %rax, %rax\n"
  "jne 1f\n"
  "mov %r9, %rdi\n"
  "call *%r8\n"
  "mov %eax, %edi\n"
  "mov $60, %eax\n"
  "syscall\n"
  "ud2\n"
  "1: ret\n"
  ".size clone3_on_stack, .-clone3_on_stack\n");

struct launch {
  uintptr_t bottom;
  uintptr_t top;
  pid_t parent;
  volatile unsigned data;
};

static int worker(void *argument) {
  struct launch *launch = argument;
  volatile unsigned on_child_stack = 1;
  const uintptr_t local = (uintptr_t)&on_child_stack;
  if (argument != expected_argument || local < launch->bottom || local >= launch->top ||
      getppid() != launch->parent || gettid() != getpid() || private_data != 11 || launch->data != 23)
    return 2;
  private_data = 37;
  launch->data = 49;
  return 73;
}

int main(void) {
  const size_t size = 64 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED)
    return 1;
  struct launch launch = {(uintptr_t)stack, (uintptr_t)stack + size, getpid(), 23};
  expected_argument = &launch;

  uintptr_t before, after;
  __asm__ volatile("mov %%rsp, %0" : "=r"(before));
  const pid_t child = clone(worker, (void *)launch.top, SIGCHLD, &launch);
  __asm__ volatile("mov %%rsp, %0" : "=r"(after));
  if (child < 0) {
    perror("clone");
    return 3;
  }
  int status = 0;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 73) {
    fprintf(stderr, "clone child status: %d\n", status);
    return 4;
  }
  if (before != after || private_data != 11 || launch.data != 23)
    return 5;

  struct clone_args args = {.exit_signal = SIGCHLD, .stack = launch.bottom};
  if (clone3_on_stack(&args, sizeof(args), worker, &launch) != -EINVAL)
    return 7;
  args.stack_size = size;
  const long second = clone3_on_stack(&args, sizeof(args), worker, &launch);
  __asm__ volatile("mov %%rsp, %0" : "=r"(after));
  if (second <= 0 || waitpid((pid_t)second, &status, 0) != second ||
      !WIFEXITED(status) || WEXITSTATUS(status) != 73)
    return 8;
  if (before != after || private_data != 11 || launch.data != 23)
    return 9;

  if (munmap(stack, size) != 0)
    return 6;
  puts("X86_CLONE_SUPPLIED_STACK_CALLBACK_PRIVATE_OK");
  return 0;
}
