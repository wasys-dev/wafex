// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "FEXWasm/BorrowedForkTLS.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>
#undef syscall
// Use the exact fixed SDK musl source headers, including its arch/wasm32 and
// arch/generic include roots. No local mirror of struct pthread is permitted.
#include "pthread_impl.h"

#if !defined(__wasm64__)
#error "BorrowedForkTLS requires the fixed wasm64 SDK and matching musl internals"
#endif
hidden void __wasm_init_tls(void *);

int FEXWasmReleaseBorrowedForkTLS(FEXWasmBorrowedForkTLS *State)
{
  const int saved = errno;
  if (!State) return EINVAL;
  int error = 0;
  if (State->CompilerMappingSize) {
    if (munmap(State->CompilerMapping, State->CompilerMappingSize) == 0) {
      State->CompilerMapping = NULL;
      State->CompilerMappingSize = 0;
      State->CompilerTLS = NULL;
    } else error = errno;
  }
  if (State->NativeMappingSize) {
    if (munmap(State->NativeMapping, State->NativeMappingSize) == 0) {
      State->NativeMapping = NULL;
      State->NativeMappingSize = 0;
      State->ThreadPointer = NULL;
    } else if (!error) error = errno;
  }
  if (!State->CompilerMappingSize && !State->NativeMappingSize) {
    State->Installed = 0;
    State->ChildTID = 0;
  }
  errno = saved;
  return error;
}

int FEXWasmPrepareBorrowedForkTLS(FEXWasmBorrowedForkTLS *State)
{
  const int saved = errno;
  if (!State) return EINVAL;
  if (State->NativeMapping || State->NativeMappingSize || State->CompilerMapping ||
      State->CompilerMappingSize || State->ThreadPointer || State->CompilerTLS ||
      State->ChildTID || State->Installed) return EBUSY;
  const size_t tls_size = libc.tls_size;
  const size_t tsd_size = __pthread_tsd_size;
  const size_t pointer_align = _Alignof(void *);
  size_t compiler_size = __builtin_wasm_tls_size();
  size_t compiler_align = __builtin_wasm_tls_align();
  if (!compiler_align) compiler_align = 1;
  if (!tls_size || (compiler_align & (compiler_align - 1)) ||
      tls_size > SIZE_MAX - (pointer_align - 1) ||
      compiler_size > SIZE_MAX - (compiler_align - 1)) return EOVERFLOW;
  const size_t tsd_offset = (tls_size + pointer_align - 1) & -(size_t)pointer_align;
  if (tsd_size > SIZE_MAX - tsd_offset) return EOVERFLOW;
  const size_t native_size = tsd_offset + tsd_size;
  size_t allocation_size = compiler_size + compiler_align - 1;
  if (!allocation_size) allocation_size = 1;
  int error = 0;
  void *native = mmap(NULL, native_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (native == MAP_FAILED) { error = errno; goto failed; }
  State->NativeMapping = native;
  State->NativeMappingSize = native_size;
  if (!native) {
    // NULL is the ownership sentinel. Do not publish an allocation that could
    // subsequently be mistaken for an absent mapping.
    error = EFAULT;
    goto failed;
  }
  void *compiler = mmap(NULL, allocation_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (compiler == MAP_FAILED) { error = errno; goto failed; }
  State->CompilerMapping = compiler;
  State->CompilerMappingSize = allocation_size;
  if (!compiler) {
    error = EFAULT;
    goto failed;
  }
  pthread_t td = __copy_tls(native);
  pthread_t parent = __pthread_self();
  td->self = td;
  td->next = td->prev = td;
  td->detach_state = DT_JOINABLE;
  td->locale = &libc.global_locale;
  td->canary = parent->canary;
  td->sysinfo = parent->sysinfo;
  td->robust_list.head = &td->robust_list.head;
  td->tsd = tsd_size ? (void **)((unsigned char *)native + tsd_offset) : NULL;
  State->ThreadPointer = td;
  State->CompilerTLS = (void *)(((uintptr_t)compiler + compiler_align - 1) & -(uintptr_t)compiler_align);
  errno = saved;
  return 0;
failed:
  (void)FEXWasmReleaseBorrowedForkTLS(State);
  errno = saved;
  return error;
}

__attribute__((no_sanitize("coverage")))
int FEXWasmInstallBorrowedForkTLS(FEXWasmBorrowedForkTLS *State)
{
  // Even reading errno before this transition would access the borrowed TCB.
  if (!State || !State->NativeMapping || !State->CompilerMapping || !State->ThreadPointer ||
      !State->CompilerTLS || State->Installed || State->ChildTID) return EINVAL;
  unsigned long long blocked = 0;
  long result = __syscall(SYS_rt_sigprocmask, SIG_SETMASK, 0, &blocked, _NSIG / 8);
  if (result < 0) return (int)-result;
  const unsigned long long required = UINT64_MAX &
    ~(1ULL << (SIGKILL - 1)) & ~(1ULL << (SIGSTOP - 1)) &
    ~(1ULL << (SIGTIMER - 1)) & ~(1ULL << (SIGCANCEL - 1)) & ~(1ULL << (SIGSYNCCALL - 1));
  if ((blocked & required) != required) return EPERM;
  pthread_t td = State->ThreadPointer;
  result = __syscall(SYS_set_thread_area, TP_ADJ(td));
  if (result < 0) return (int)-result;
  State->Installed = 1;
  __wasm_init_tls(State->CompilerTLS);
  result = __syscall(SYS_gettid);
  if (result <= 0 || result > INT_MAX) return result < 0 ? (int)-result : EIO;
  td->tid = (int)result;
  State->ChildTID = (int)result;
  return 0;
}
