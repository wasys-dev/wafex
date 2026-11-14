// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-semaphore.S -o /tmp/elf-semaphore
.global _start
.type _start,@function

.section .data
.balign 8
semid:
  .long -1
failure_code:
  .long 0
zero_timeout:
  .quad 0
  .quad 0
op_down:
  .short 0
  .short -1
  .short 0
op_up:
  .short 0
  .short 1
  .short 0
op_down_nowait:
  .short 0
  .short -1
  .short 0x800               // IPC_NOWAIT

.section .rodata
pass_token:
  .ascii "SYSV_SEMAPHORE_OPS_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // IPC_PRIVATE always creates a new set; use one semaphore with user-only
  // permissions and initialize it using the scalar SETVAL semctl argument.
  xor %edi, %edi
  mov $1, %esi
  mov $0x180, %edx             // IPC_CREAT | 0600
  mov $64, %eax                // __NR_semget
  syscall
  test %rax, %rax
  js .Lfail_semget
  mov %eax, semid(%rip)

  mov semid(%rip), %edi
  xor %esi, %esi
  mov $16, %edx                // SETVAL
  mov $1, %r10d
  mov $66, %eax                // __NR_semctl
  syscall
  test %rax, %rax
  jne .Lfail_setval

  // A normal decrement succeeds and leaves the semaphore at zero.
  mov semid(%rip), %edi
  lea op_down(%rip), %rsi
  mov $1, %edx
  mov $65, %eax                // __NR_semop
  syscall
  test %rax, %rax
  jne .Lfail_down

  // The operations pointer must be copied only after nsops validation.
  mov semid(%rip), %edi
  movabs $-1, %rsi
  mov $1, %edx
  mov $65, %eax
  syscall
  cmp $-14, %rax               // -EFAULT
  jne .Lfail_bad_operations

  mov semid(%rip), %edi
  movabs $-1, %rsi
  xor %edx, %edx
  mov $65, %eax
  syscall
  cmp $-22, %rax               // nsops == 0 -> -EINVAL before pointer copy
  jne .Lfail_zero_count

  // An invalid timeout is copied before the zero operation-count check.
  mov semid(%rip), %edi
  movabs $-1, %rsi
  xor %edx, %edx
  movabs $-1, %r10
  mov $220, %eax               // __NR_semtimedop
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_timeout

  // IPC_NOWAIT and a relative zero timeout both fail immediately with EAGAIN.
  mov semid(%rip), %edi
  lea op_down_nowait(%rip), %rsi
  mov $1, %edx
  mov $65, %eax
  syscall
  cmp $-11, %rax               // -EAGAIN
  jne .Lfail_nowait

  mov semid(%rip), %edi
  lea op_down(%rip), %rsi
  mov $1, %edx
  lea zero_timeout(%rip), %r10
  mov $220, %eax
  syscall
  cmp $-11, %rax
  jne .Lfail_timedwait

  // Restore the semaphore value before removing the set.
  mov semid(%rip), %edi
  lea op_up(%rip), %rsi
  mov $1, %edx
  mov $65, %eax
  syscall
  test %rax, %rax
  jne .Lfail_up

  mov semid(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx               // IPC_RMID
  xor %r10d, %r10d
  mov $66, %eax
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, semid(%rip)

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_semget:
  mov $1, %edi
  jmp .Lfail
.Lfail_setval:
  mov $2, %edi
  jmp .Lfail
.Lfail_down:
  mov $3, %edi
  jmp .Lfail
.Lfail_bad_operations:
  mov $4, %edi
  jmp .Lfail
.Lfail_zero_count:
  mov $5, %edi
  jmp .Lfail
.Lfail_bad_timeout:
  mov $6, %edi
  jmp .Lfail
.Lfail_nowait:
  mov $7, %edi
  jmp .Lfail
.Lfail_timedwait:
  mov $8, %edi
  jmp .Lfail
.Lfail_up:
  mov $9, %edi
  jmp .Lfail
.Lfail_remove:
  mov $10, %edi
  jmp .Lfail
.Lfail_write:
  mov $11, %edi
.Lfail:
  mov %edi, failure_code(%rip)
  mov semid(%rip), %edi
  cmp $0, %edi
  jl .Lexit_failure
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  mov $66, %eax                // Best-effort IPC_RMID cleanup on every failure.
  syscall
.Lexit_failure:
  mov failure_code(%rip), %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
