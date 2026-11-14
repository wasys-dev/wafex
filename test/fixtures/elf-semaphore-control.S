// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-semaphore-control.S -o /tmp/elf-semaphore-control
.global _start
.type _start,@function

.section .data
.balign 8
semaphore_id:
  .long -1
failure_code:
  .long 0
semaphore_stats:
  .zero 104
set_stats:
  .zero 104
semaphore_info:
  .zero 40

.section .rodata
pass_token:
  .ascii "SYSV_SEMCTL_FIXED_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  cld
  xor %edi, %edi                // IPC_PRIVATE
  mov $1, %esi                  // one semaphore
  mov $0x180, %edx              // IPC_CREAT | 0600
  mov $64, %eax                 // __NR_semget
  syscall
  test %rax, %rax
  js .Lfail_semget
  mov %eax, semaphore_id(%rip)

  // IPC_STAT returns the 104-byte x86-64 semid64_ds wire structure.
  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $2, %edx                  // IPC_STAT
  lea semaphore_stats(%rip), %r10
  mov $66, %eax                 // __NR_semctl
  syscall
  test %rax, %rax
  jne .Lfail_stat
  cmpq $1, semaphore_stats+80(%rip) // sem_nsems
  jne .Lfail_stat

  // Preserve the current permissions and pass a complete struct to IPC_SET.
  lea semaphore_stats(%rip), %rsi
  lea set_stats(%rip), %rdi
  mov $13, %ecx                 // copy the 104-byte structure
  rep movsq
  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $1, %edx                  // IPC_SET
  lea set_stats(%rip), %r10
  mov $66, %eax
  syscall
  test %rax, %rax
  jne .Lfail_set

  // IPC_SET copies input before validating the queue object.
  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $1, %edx
  movabs $-1, %r10
  mov $66, %eax
  syscall
  cmp $-14, %rax                // -EFAULT
  jne .Lfail_bad_set

  // SETVAL is the low signed 32-bit value carried in semun.
  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $16, %edx                 // SETVAL
  mov $7, %r10d
  mov $66, %eax
  syscall
  test %rax, %rax
  jne .Lfail_setval

  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $12, %edx                 // GETVAL
  xor %r10d, %r10d
  mov $66, %eax
  syscall
  cmp $7, %rax
  jne .Lfail_getval

  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $3, %edx                  // IPC_INFO
  lea semaphore_info(%rip), %r10
  mov $66, %eax
  syscall
  test %rax, %rax
  js .Lfail_info
  cmpl $0, semaphore_info+20(%rip) // semopm
  jle .Lfail_info

  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  mov $19, %edx                 // SEM_INFO
  lea semaphore_info(%rip), %r10
  mov $66, %eax
  syscall
  test %rax, %rax
  js .Lfail_sem_info

  // Negative ids are rejected before a bad buffer is read.
  mov $-1, %edi
  xor %esi, %esi
  mov $2, %edx
  movabs $-1, %r10
  mov $66, %eax
  syscall
  cmp $-22, %rax                // -EINVAL
  jne .Lfail_negative_id

  // IPC_RMID ignores the union argument.
  mov semaphore_id(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  movabs $-1, %r10
  mov $66, %eax
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, semaphore_id(%rip)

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
.Lfail_stat:
  mov $2, %edi
  jmp .Lfail
.Lfail_set:
  mov $3, %edi
  jmp .Lfail
.Lfail_bad_set:
  mov $4, %edi
  jmp .Lfail
.Lfail_setval:
  mov $5, %edi
  jmp .Lfail
.Lfail_getval:
  mov $6, %edi
  jmp .Lfail
.Lfail_info:
  mov $7, %edi
  jmp .Lfail
.Lfail_sem_info:
  mov $8, %edi
  jmp .Lfail
.Lfail_negative_id:
  mov $9, %edi
  jmp .Lfail
.Lfail_remove:
  mov $10, %edi
  jmp .Lfail
.Lfail_write:
  mov $11, %edi
.Lfail:
  mov %edi, %ebx
  mov semaphore_id(%rip), %edi
  cmp $0, %edi
  jl .Lexit_failure
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  mov $66, %eax                 // Best-effort IPC_RMID on failure.
  syscall
.Lexit_failure:
  mov %ebx, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
