// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-sysv-message.S -o /tmp/elf-sysv-message
.global _start
.type _start,@function

.section .data
.balign 8
message_id:
  .long -1
message_limit:
  .long 0
msginfo:
  .zero 32
send_message:
  .quad 7
  .ascii "hello"
  .zero 3
receive_message:
  .zero 32
bad_receive:
  .zero 16

.section .rodata
pass_token:
  .ascii "SYSV_MESSAGE_IO_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // IPC_INFO returns the live namespace msgmax in msginfo.msgmax at offset 8.
  xor %edi, %edi
  mov $3, %esi                  // IPC_INFO
  lea msginfo(%rip), %rdx
  mov $71, %eax                 // __NR_msgctl
  syscall
  test %rax, %rax
  js .Lfail_msginfo
  mov msginfo+8(%rip), %eax
  test %eax, %eax
  jle .Lfail_msginfo
  mov %eax, message_limit(%rip)

  xor %edi, %edi                // IPC_PRIVATE
  mov $0x180, %esi              // IPC_CREAT | 0600
  mov $68, %eax                 // __NR_msgget
  syscall
  test %rax, %rax
  js .Lfail_msgget
  mov %eax, message_id(%rip)

  // A valid queue accepts one message with a positive 64-bit mtype.
  mov message_id(%rip), %edi
  lea send_message(%rip), %rsi
  mov $5, %edx
  mov $0x800, %r10d             // IPC_NOWAIT
  mov $69, %eax                 // __NR_msgsnd
  syscall
  test %rax, %rax
  jne .Lfail_send

  // Too-small receive without MSG_NOERROR returns E2BIG and leaves it queued.
  mov message_id(%rip), %edi
  lea receive_message(%rip), %rsi
  mov $1, %edx
  mov $7, %r10d
  mov $0x800, %r8d
  mov $70, %eax                 // __NR_msgrcv
  syscall
  cmp $-7, %rax                 // -E2BIG
  jne .Lfail_e2big

  // A subsequent adequate receive gets the same message and exact payload.
  mov message_id(%rip), %edi
  lea receive_message(%rip), %rsi
  mov $5, %edx
  mov $7, %r10d
  mov $0x800, %r8d
  mov $70, %eax
  syscall
  cmp $5, %rax
  jne .Lfail_receive
  cmpq $7, receive_message(%rip)
  jne .Lfail_type
  cmpl $0x6c6c6568, receive_message+8(%rip) // "hell"
  jne .Lfail_payload
  cmpb $'o', receive_message+12(%rip)
  jne .Lfail_payload

  // A copyout EFAULT occurs after the kernel has consumed the message.
  mov message_id(%rip), %edi
  lea send_message(%rip), %rsi
  movq $8, (%rsi)
  mov $5, %edx
  mov $0x800, %r10d
  mov $69, %eax
  syscall
  test %rax, %rax
  jne .Lfail_resend

  mov message_id(%rip), %edi
  movabs $-1, %rsi
  mov $5, %edx
  mov $8, %r10d
  mov $0x800, %r8d
  mov $70, %eax
  syscall
  cmp $-14, %rax                // -EFAULT
  jne .Lfail_bad_copyout

  mov message_id(%rip), %edi
  lea receive_message(%rip), %rsi
  mov $5, %edx
  mov $8, %r10d
  mov $0x800, %r8d
  mov $70, %eax
  syscall
  cmp $-42, %rax                // -ENOMSG: the failed copyout did not restore it
  jne .Lfail_consumption

  // Dynamic msgmax is checked before mtype validity and before payload access.
  mov message_id(%rip), %edi
  lea send_message(%rip), %rsi
  movq $0, (%rsi)
  mov message_limit(%rip), %edx
  inc %edx
  mov $0x800, %r10d
  mov $69, %eax
  syscall
  cmp $-22, %rax                // -EINVAL
  jne .Lfail_dynamic_limit

  // msgsnd reads mtype before checking the negative queue id.
  mov $-1, %edi
  movabs $-1, %rsi
  xor %edx, %edx
  mov $0x800, %r10d
  mov $69, %eax
  syscall
  cmp $-14, %rax                // -EFAULT
  jne .Lfail_mtype_order

  mov message_id(%rip), %edi
  xor %esi, %esi                // IPC_RMID
  xor %edx, %edx
  mov $71, %eax
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, message_id(%rip)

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

.Lfail_msginfo:
  mov $1, %edi
  jmp .Lfail
.Lfail_msgget:
  mov $2, %edi
  jmp .Lfail
.Lfail_send:
  mov $3, %edi
  jmp .Lfail
.Lfail_e2big:
  mov $4, %edi
  jmp .Lfail
.Lfail_receive:
  mov $5, %edi
  jmp .Lfail
.Lfail_type:
  mov $6, %edi
  jmp .Lfail
.Lfail_payload:
  mov $7, %edi
  jmp .Lfail
.Lfail_resend:
  mov $8, %edi
  jmp .Lfail
.Lfail_bad_copyout:
  mov $9, %edi
  jmp .Lfail
.Lfail_consumption:
  mov $10, %edi
  jmp .Lfail
.Lfail_dynamic_limit:
  mov $11, %edi
  jmp .Lfail
.Lfail_mtype_order:
  mov $12, %edi
  jmp .Lfail
.Lfail_remove:
  mov $13, %edi
  jmp .Lfail
.Lfail_write:
  mov $14, %edi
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
