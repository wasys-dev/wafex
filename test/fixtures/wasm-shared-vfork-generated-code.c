// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#if !defined(__wasm64__) || !defined(WAFEX_MAX_MEMORY_PAGES)
#error "Build with the fixed Wasm64 SDK and its WAFEX_MAX_MEMORY_PAGES"
#endif

__attribute__((import_module("wasm_code_arena"), import_name("create")))
uint32_t arena_create(void);
__attribute__((import_module("wasm_code_arena"), import_name("destroy")))
uint32_t arena_destroy(uint32_t id);
__attribute__((import_module("wasm_code_arena"), import_name("publish")))
uint64_t arena_publish(uint32_t id, uint32_t generation, const uint8_t *module, size_t length, uint32_t count);
__attribute__((import_module("wasm_code_arena"), import_name("release")))
uint32_t arena_release(uint32_t id, uint32_t generation);
__attribute__((import_module("wasm_code_arena"), import_name("invoke")))
uint64_t arena_invoke(uint32_t id, uint32_t generation, uint32_t ordinal, uint64_t value);

__attribute__((export_name("WafexProbeHelper")))
uint64_t probe_helper(uint64_t value) {
  return value;
}

static uint8_t *name(uint8_t *output, const char *text) {
  const size_t size = strlen(text);
  *output++ = (uint8_t)size;
  memcpy(output, text, size);
  return output + size;
}

static size_t make_module(uint8_t *bytes, uint8_t increment) {
  static const uint8_t header[] = {
      0, 'a', 's', 'm', 1, 0, 0, 0,
      1, 6, 1, 0x60, 1, 0x7e, 1, 0x7e, // one (i64) -> i64 type
  };
  memcpy(bytes, header, sizeof(header));
  uint8_t *out = bytes + sizeof(header);
  *out++ = 2; // imports
  uint8_t *import_size = out++;
  *out++ = 3;
  out = name(name(out, "env"), "memory");
  *out++ = 2;
  *out++ = 7; // shared memory64 with a maximum
  *out++ = 0;
  uint32_t pages = WAFEX_MAX_MEMORY_PAGES;
  do {
    const uint8_t low = pages & 0x7f;
    pages >>= 7;
    *out++ = low | (pages ? 0x80 : 0);
  } while (pages);
  out = name(name(out, "env"), "__indirect_function_table");
  *out++ = 1;
  *out++ = 0x70; // funcref
  *out++ = 4; // table64
  *out++ = 0;
  out = name(name(out, "env"), "WafexProbeHelper");
  *out++ = 0; // function import of type zero
  *out++ = 0;
  *import_size = (uint8_t)(out - import_size - 1);

  const uint8_t body[] = {
      3, 2, 1, 0, // one function of type zero
      7, 6, 1, 2, 'b', '0', 0, 1, // export function index one
      10, 11, 1, 9, 0, // one body, no locals
      0x20, 0, 0x10, 0, 0x42, increment, 0x7c, 0x0b, // helper(arg) + increment
  };
  memcpy(out, body, sizeof(body));
  return (size_t)(out + sizeof(body) - bytes);
}

enum { generation = 7, child_exit = 73 };
static _Thread_local volatile unsigned tls_sentinel;

static void parent_usr1(int signal) {
  (void)signal;
}

struct launch {
  uintptr_t bottom;
  uintptr_t top;
  pid_t parent_pid;
  uint32_t parent_id;
  uint64_t input;
  uint64_t child_value;
  int *parent_errno;
  volatile unsigned *parent_sentinel;
  int errno_alias;
  int sentinel_alias;
  int sentinel_write_visible;
  atomic_uint child_completed;
};

static int child(void *argument) {
  struct launch *launch = argument;
  uint8_t module[128];
  const uintptr_t local = (uintptr_t)&module[0];
  if (local < launch->bottom || local + sizeof(module) > launch->top ||
      getpid() == launch->parent_pid || getppid() != launch->parent_pid)
    return 11;

  // IDs, generations, and slots can coincide across the two instances. The
  // parent's code remains registered even after the child destroys its arena.
  const uint32_t id = arena_create();
  if (!id || id != launch->parent_id)
    return 12;
  const size_t length = make_module(module, 2);
  if (arena_publish(id, generation, module, length, 1) != 1)
    return 13;
  const uint64_t value = arena_invoke(id, generation, 0, launch->input);
  if (value != launch->input + 2 || arena_destroy(id) != 1)
    return 14;

  launch->errno_alias = &errno == launch->parent_errno;
  launch->sentinel_alias = &tls_sentinel == launch->parent_sentinel;
  const unsigned saved = tls_sentinel;
  const unsigned parent_saved = *launch->parent_sentinel;
  const unsigned changed = parent_saved ^ 0x91b2c3d4U;
  tls_sentinel = changed;
  launch->sentinel_write_visible = *launch->parent_sentinel == changed;
  tls_sentinel = saved;
  if (launch->sentinel_write_visible != launch->sentinel_alias ||
      *launch->parent_sentinel != parent_saved)
    return 15;

  struct sigaction inherited;
  if (sigaction(SIGUSR1, NULL, &inherited) != 0 || inherited.sa_handler != parent_usr1)
    return 16;
  struct sigaction ignored = {.sa_handler = SIG_IGN};
  if (sigemptyset(&ignored.sa_mask) != 0 || sigaction(SIGUSR1, &ignored, NULL) != 0 ||
      sigaction(SIGUSR1, NULL, &inherited) != 0 || inherited.sa_handler != SIG_IGN)
    return 17;

  launch->child_value = value;
  atomic_store_explicit(&launch->child_completed, 1, memory_order_release);
  return child_exit;
}

static void finish(const char *error) {
  if (error)
    printf("::vm-test::fail: %s\n", error);
  else
    puts("::vm-test::pass");
  fflush(stdout);
  for (;;)
    pause();
}

int main(void) {
  uint8_t module[128];
  const size_t length = make_module(module, 1);
  const uint32_t id = arena_create();
  const uint64_t input = UINT64_C(0x1234567887654321);
  if (id != 1 || arena_publish(id, generation, module, length, 1) != 1 ||
      arena_invoke(id, generation, 0, input) != input + 1)
    finish("parent generated code");
  puts("shared vfork generated code: parent published and invoked");

  const size_t stack_size = 128 * 1024;
  void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED)
    finish("allocate child stack");

  struct sigaction handled = {.sa_handler = parent_usr1};
  struct sigaction saved_usr1;
  if (sigemptyset(&handled.sa_mask) != 0 || sigaction(SIGUSR1, &handled, &saved_usr1) != 0)
    finish("install parent SIGUSR1 handler");
  const unsigned sentinel = 0x41857926U;
  tls_sentinel = sentinel;
  struct launch launch = {.bottom = (uintptr_t)stack,
                          .top = (uintptr_t)stack + stack_size,
                          .parent_pid = getpid(),
                          .parent_id = id,
                          .input = input,
                          .child_value = 0,
                          .parent_errno = &errno,
                          .parent_sentinel = &tls_sentinel,
                          .child_completed = 0};
  const pid_t pid = clone(child, (void *)launch.top, CLONE_VM | CLONE_VFORK | SIGCHLD, &launch);
  if (pid < 0) {
    perror("clone(CLONE_VM | CLONE_VFORK | SIGCHLD)");
    finish("shared vfork clone");
  }
  const int completed_at_return = atomic_load_explicit(&launch.child_completed, memory_order_acquire);
  const uint64_t child_value = completed_at_return ? launch.child_value : 0;

  int status = 0;
  if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != child_exit) {
    printf("shared vfork generated code: wait status=%d child-before-wait=%d\n", status, completed_at_return);
    finish("shared vfork child exit");
  }
  if (!completed_at_return || child_value != input + 2)
    finish("missing shared child result when clone returned");
  puts("shared vfork generated code: child published, invoked, destroyed and exited 73");

  if (tls_sentinel != sentinel)
    finish("parent TLS sentinel was not restored");
  printf("shared vfork host TLS: errno alias=%d sentinel alias=%d child write visible=%d restored=1\n",
         launch.errno_alias, launch.sentinel_alias, launch.sentinel_write_visible);
  struct sigaction current_usr1;
  if (sigaction(SIGUSR1, NULL, &current_usr1) != 0 || current_usr1.sa_handler != parent_usr1 ||
      sigaction(SIGUSR1, &saved_usr1, NULL) != 0)
    finish("parent SIGUSR1 handler changed by child");
  puts("shared vfork host signals: child SIGUSR1 ignored, parent handler preserved");

  if (arena_invoke(id, generation, 0, input) != input + 1 || arena_release(id, generation) != 1 ||
      arena_destroy(id) != 1 || munmap(stack, stack_size) != 0)
    finish("parent registry or child stack cleanup");
  puts("shared vfork generated code: parent remained callable and closed");
  finish(NULL);
}
