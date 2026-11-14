// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-message-control.S -o /tmp/elf-message-control
.global _start
.type _start,@function

.section .data
.balign 8
message_id:
  .long -1
failure_code:
  .long 0
message_stats:
  .zero 120
set_stats:
  .zero 120
message_info:
  .zero 32

.section .rodata
pass_token:
  .ascii "MSGCTL_LAYOUT_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  xor %edi, %edi                // IPC_PRIVATE
  mov $0x180, %esi              // IPC_CREAT | 0600
  mov $68, %eax                 // __NR_msgget
  syscall
  test %rax, %rax
  js .Lfail_msgget
  mov %eax, message_id(%rip)

  // A negative id is rejected before an invalid output pointer is accessed.
  mov $-1, %edi
  mov $2, %esi                  // IPC_STAT
  movabs $-1, %rdx
  mov $71, %eax                 // __NR_msgctl
  syscall
  cmp $-22, %rax                // -EINVAL
  jne .Lfail_negative_id

  mov message_id(%rip), %edi
  mov $2, %esi                  // IPC_STAT
  lea message_stats(%rip), %rdx
  mov $71, %eax
  syscall
  test %rax, %rax
  jne .Lfail_stat
  cmpq $0, message_stats+88(%rip) // msg_qbytes
  je .Lfail_stat

  // IPC_SET copies all 120 bytes but only applies uid/gid/mode/qbytes.
  lea message_stats(%rip), %rsi
  lea set_stats(%rip), %rdi
  mov $15, %ecx
  rep movsq
  mov message_id(%rip), %edi
  mov $1, %esi                  // IPC_SET
  lea set_stats(%rip), %rdx
  mov $71, %eax
  syscall
  test %rax, %rax
  jne .Lfail_set

  // Invalid input pointer is observed before queue lookup for IPC_SET.
  mov message_id(%rip), %edi
  mov $1, %esi
  movabs $-1, %rdx
  mov $71, %eax
  syscall
  cmp $-14, %rax                // -EFAULT
  jne .Lfail_bad_set

  // An invalid output pointer is reported only after a successful IPC_STAT.
  mov message_id(%rip), %edi
  mov $2, %esi
  movabs $-1, %rdx
  mov $71, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_stat

  // IPC_INFO and MSG_INFO both use the 32-byte msginfo wire structure.
  mov message_id(%rip), %edi
  mov $3, %esi                  // IPC_INFO
  lea message_info(%rip), %rdx
  mov $71, %eax
  syscall
  test %rax, %rax
  js .Lfail_info
  cmpl $0, message_info+8(%rip) // msgmax
  jle .Lfail_info

  mov message_id(%rip), %edi
  mov $12, %esi                 // MSG_INFO
  lea message_info(%rip), %rdx
  mov $71, %eax
  syscall
  test %rax, %rax
  js .Lfail_msg_info

  // IPC_RMID ignores buf; the sentinel must never be dereferenced.
  mov message_id(%rip), %edi
  xor %esi, %esi                // IPC_RMID
  movabs $-1, %rdx
  mov $71, %eax
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, message_id(%rip)

  // Unknown positive commands are passed to the kernel for its EINVAL.
  mov $0, %edi
  mov $0x7fffffff, %esi
  movabs $-1, %rdx
  mov $71, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_unknown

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

.Lfail_msgget:
  mov $1, %edi
  jmp .Lfail
.Lfail_negative_id:
  mov $2, %edi
  jmp .Lfail
.Lfail_stat:
  mov $3, %edi
  jmp .Lfail
.Lfail_set:
  mov $4, %edi
  jmp .Lfail
.Lfail_bad_set:
  mov $5, %edi
  jmp .Lfail
.Lfail_bad_stat:
  mov $6, %edi
  jmp .Lfail
.Lfail_info:
  mov $7, %edi
  jmp .Lfail
.Lfail_msg_info:
  mov $8, %edi
  jmp .Lfail
.Lfail_remove:
  mov $9, %edi
  jmp .Lfail
.Lfail_unknown:
  mov $10, %edi
  jmp .Lfail
.Lfail_write:
  mov $11, %edi
.Lfail:
  mov %edi, %ebx
  mov message_id(%rip), %edi
  cmp $0, %edi
  jl .Lexit_failure
  xor %esi, %esi
  xor %edx, %edx
  mov $71, %eax                 // Best-effort IPC_RMID on failure.
  syscall
.Lexit_failure:
  mov %ebx, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
