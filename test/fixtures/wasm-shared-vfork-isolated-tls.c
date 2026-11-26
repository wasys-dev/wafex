// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "FEXWasm/BorrowedForkTLS.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#if !defined(__wasm64__)
#error "This probe requires the fixed wasm64 SDK"
#endif

extern char **environ;
static _Thread_local volatile unsigned sentinel = 0x11223344;
static int parent_value;
static int child_value;
enum child_action { EXIT_CHILD, EXEC_CHILD, FAIL_EXEC };

struct launch {
    FEXWasmBorrowedForkTLS *tls;
    pthread_t parent_thread;
    pthread_key_t key;
    int *parent_errno;
    volatile unsigned *parent_sentinel;
    enum child_action action;
    int exec_error;
    atomic_uint completed;
};

static int child(void *opaque)
{
    struct launch *args = opaque;
    if (FEXWasmInstallBorrowedForkTLS(args->tls) != 0) return 11;
    if (args->tls->ChildTID != gettid() || pthread_equal(pthread_self(), args->parent_thread) ||
        &errno == args->parent_errno || &sentinel == args->parent_sentinel || sentinel != 0x11223344) return 12;
    if (pthread_getspecific(args->key) != NULL || pthread_setspecific(args->key, &child_value) != 0 ||
        pthread_getspecific(args->key) != &child_value) return 13;
    char *copy = strdup("borrowed callback allocation");
    if (!copy || strcmp(copy, "borrowed callback allocation")) return 14;
    free(copy);
    errno = ERANGE;
    sentinel = 0xa1b2c3d4;
    if (*args->parent_errno != EDOM || *args->parent_sentinel != 0x55667788 ||
        errno != ERANGE || sentinel != 0xa1b2c3d4) return 15;

    if (args->action == EXEC_CHILD) {
        char *const arguments[] = {"/init", "--exec-child", NULL};
        atomic_store_explicit(&args->completed, 1, memory_order_release);
        execve(arguments[0], arguments, environ);
        return 16;
    }
    if (args->action == FAIL_EXEC) {
        char *const arguments[] = {"/no-such-borrowed-vfork-image", NULL};
        execve(arguments[0], arguments, environ);
        args->exec_error = errno;
    }
    atomic_store_explicit(&args->completed, 1, memory_order_release);
    return args->action == EXIT_CHILD ? 73 : 75;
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

static void run_child(pthread_key_t key, enum child_action action, int expected_status)
{
    const size_t stack_size = 128 * 1024;
    FEXWasmBorrowedForkTLS tls = {0};
    if (FEXWasmPrepareBorrowedForkTLS(&tls) != 0) finish("prepare independent TLS blocks");
    if (FEXWasmPrepareBorrowedForkTLS(&tls) == 0) finish("reject a second prepare");
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) finish("allocate child stack");
    sigset_t blocked, saved;
    if (sigfillset(&blocked) != 0 || sigprocmask(SIG_SETMASK, &blocked, &saved) != 0)
        finish("block signals during child TLS transition");
    sentinel = 0x55667788;
    errno = EDOM;
    pthread_t parent = pthread_self();
    struct launch args = {
        .tls = &tls,
        .parent_thread = parent,
        .key = key,
        .parent_errno = &errno,
        .parent_sentinel = &sentinel,
        .action = action,
        .completed = 0,
    };
    pid_t pid = clone(child, (char *)stack + stack_size, CLONE_VM | CLONE_VFORK | SIGCHLD, &args);
    if (pid < 0) finish("clone shared vfork callback");
    if (!atomic_load_explicit(&args.completed, memory_order_acquire) ||
        !pthread_equal(pthread_self(), parent) || errno != EDOM || sentinel != 0x55667788 ||
        pthread_getspecific(key) != &parent_value)
        finish("parent state after shared child exit");
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != expected_status)
        finish("wait for isolated TLS child");
    if (action == FAIL_EXEC && args.exec_error != ENOENT) finish("return exec error in shared memory");
    if (FEXWasmReleaseBorrowedForkTLS(&tls) != 0 || errno != EDOM || tls.ThreadPointer ||
        tls.CompilerTLS || tls.NativeMapping || tls.CompilerMapping ||
        FEXWasmReleaseBorrowedForkTLS(&tls) != 0) finish("reclaim both TLS blocks");
    if (sigprocmask(SIG_SETMASK, &saved, NULL) != 0 || munmap(stack, stack_size) != 0)
        finish("restore signals and reclaim child stack");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--exec-child")) {
        return sentinel == 0x11223344 ? 74 : 17;
    }

    pthread_key_t key;
    if (pthread_key_create(&key, NULL) != 0 || pthread_setspecific(key, &parent_value) != 0)
        finish("initialize parent pthread-specific data");
    run_child(key, EXIT_CHILD, 73);
    puts("shared vfork isolated TLS: child exit and parent TLS reuse pass");
    run_child(key, EXEC_CHILD, 74);
    puts("shared vfork isolated TLS: exec replaced the child image and TLS reclaimed");
    run_child(key, FAIL_EXEC, 75);
    puts("shared vfork isolated TLS: ENOENT returned through shared memory and TLS reclaimed");
    if (pthread_key_delete(key) != 0) finish("delete parent pthread key");
    finish(NULL);
}
