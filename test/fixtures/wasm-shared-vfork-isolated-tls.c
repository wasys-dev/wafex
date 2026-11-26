// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
/* Compile against the fixed SDK's matching musl src/internal, arch/wasm32
 * and arch/generic headers. This is an isolated private feasibility probe,
 * not an application ABI or a general multithreaded spawn implementation.
 */
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
#undef syscall
#include "pthread_impl.h"

#if !defined(__wasm64__)
#error "This probe requires the fixed wasm64 SDK and matching musl internals"
#endif

hidden void __wasm_init_tls(void *);
static _Thread_local volatile unsigned sentinel = 0x11223344;

struct launch {
    pthread_t child_td;
    void *compiler_tls;
    int *parent_errno;
    volatile unsigned *parent_sentinel;
    atomic_uint completed;
};

__attribute__((no_sanitize("coverage")))
static int child(void *opaque)
{
    struct launch *args = opaque;
    // No errno, pthread_self, compiler TLS or instrumented libc call before
    // both task TP and this Worker's compiler TLS have been installed.
    if (__syscall(SYS_set_thread_area, TP_ADJ(args->child_td)) < 0) return 11;
    __wasm_init_tls(args->compiler_tls);
    args->child_td->tid = (int)__syscall(SYS_gettid);
    if (args->child_td->tid <= 0 || __pthread_self() != args->child_td || &errno == args->parent_errno ||
        &sentinel == args->parent_sentinel || sentinel != 0x11223344) return 12;
    errno = ERANGE;
    sentinel = 0xa1b2c3d4;
    if (*args->parent_errno != EDOM || *args->parent_sentinel != 0x55667788 ||
        errno != ERANGE || sentinel != 0xa1b2c3d4) return 13;
    atomic_store_explicit(&args->completed, 1, memory_order_release);
    return 73;
}

static void finish(const char *error)
{
    if (error) printf("::vm-test::fail: shared vfork isolated TLS: %s errno=%d\n", error, errno);
    else {
        puts("shared vfork isolated TLS: independent musl errno and initialized compiler TLS pass");
        puts("::vm-test::pass");
    }
    fflush(stdout);
    for (;;) pause();
}

int main(void)
{
    const size_t stack_size = 128 * 1024;
    const size_t native_size = libc.tls_size;
    size_t compiler_size = __builtin_wasm_tls_size();
    size_t alignment = __builtin_wasm_tls_align();
    if (!alignment) alignment = 1;
    if (!native_size || !compiler_size || (alignment & (alignment - 1)) ||
        compiler_size > SIZE_MAX - (alignment - 1)) finish("invalid matching TLS sizes");
    const size_t allocation_size = compiler_size + alignment - 1;
    void *native = mmap(NULL, native_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *compiler = mmap(NULL, allocation_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (native == MAP_FAILED || compiler == MAP_FAILED || stack == MAP_FAILED) finish("allocate child storage");
    pthread_t td = __copy_tls(native);
    pthread_t parent = __pthread_self();
    td->self = td;
    td->next = td->prev = td;
    td->detach_state = DT_JOINABLE;
    td->locale = &libc.global_locale;
    td->canary = parent->canary;
    td->sysinfo = parent->sysinfo;
    td->robust_list.head = &td->robust_list.head;
    // Deliberately avoid __init_tp and its shared set_tid_address side effect.
    sigset_t blocked, saved;
    if (sigfillset(&blocked) != 0 || sigprocmask(SIG_SETMASK, &blocked, &saved) != 0)
        finish("block signals during child TLS transition");
    sentinel = 0x55667788;
    errno = EDOM;
    struct launch args = {
        .child_td = td,
        .compiler_tls = (void *)(((uintptr_t)compiler + alignment - 1) & -(uintptr_t)alignment),
        .parent_errno = &errno,
        .parent_sentinel = &sentinel,
        .completed = 0,
    };
    pid_t pid = clone(child, (char *)stack + stack_size, CLONE_VM | CLONE_VFORK | SIGCHLD, &args);
    if (pid < 0) finish("clone shared vfork callback");
    if (!atomic_load_explicit(&args.completed, memory_order_acquire) ||
        __pthread_self() != parent || errno != EDOM || sentinel != 0x55667788)
        finish("parent state after shared child exit");
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 73)
        finish("wait for isolated TLS child");
    if (errno != EDOM || sentinel != 0x55667788) finish("parent state after wait");
    if (sigprocmask(SIG_SETMASK, &saved, NULL) != 0 ||
        munmap(stack, stack_size) != 0 || munmap(compiler, allocation_size) != 0 ||
        munmap(native, native_size) != 0) finish("restore signals and reclaim child storage");
    finish(NULL);
}
