# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .bss
.balign 16
ordinary_memory: .zero 32
atomic_memory: .zero 32
.balign 16
cmpxchg16_memory: .zero 16

.section .rodata
pass_token: .ascii "UNALIGNED_MEMORY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  # Ordinary 8-byte read/write at byte offset one; guard bytes stay untouched.
  lea ordinary_memory(%rip), %rdi
  movb $0x5a, (%rdi)
  movb $0xa5, 9(%rdi)
  movabsq $0x0123456789abcdef, %rax
  movq %rax, 1(%rdi)
  movq 1(%rdi), %r8
  cmpq %rax, %r8
  jne fail_ordinary
  cmpb $0x5a, (%rdi)
  jne fail_ordinary
  cmpb $0xa5, 9(%rdi)
  jne fail_ordinary

  # LOCK XADDQ at offset seven crosses an aligned 8-byte boundary.
  lea atomic_memory(%rip), %rdi
  movabsq $0x0123456789abcdef, %rax
  movq %rax, 7(%rdi)
  movabsq $0x1111111111111111, %rsi
  lock xaddq %rsi, 7(%rdi)
  cmpq %rax, %rsi
  jne fail_xadd
  movq 7(%rdi), %r8
  movabsq $0x123456789abcdf00, %r9
  cmpq %r9, %r8
  jne fail_xadd

  # Aligned LOCK CMPXCHG16B success replaces both 64-bit halves.
  lea cmpxchg16_memory(%rip), %rdi
  movabsq $0x1122334455667788, %rax
  movq %rax, (%rdi)
  movabsq $0x99aabbccddeeff00, %rax
  movq %rax, 8(%rdi)
  movabsq $0x1122334455667788, %rax
  movabsq $0x99aabbccddeeff00, %rdx
  movabsq $0x0123456789abcdef, %rbx
  movabsq $0xfedcba9876543210, %rcx
  lock cmpxchg16b (%rdi)
  jnz fail_cmpxchg16_success
  movabsq $0x1122334455667788, %r10
  cmpq %r10, %rax
  jne fail_cmpxchg16_success
  movabsq $0x99aabbccddeeff00, %r10
  cmpq %r10, %rdx
  jne fail_cmpxchg16_success
  movq (%rdi), %r8
  cmpq %rbx, %r8
  jne fail_cmpxchg16_success
  movq 8(%rdi), %r8
  cmpq %rcx, %r8
  jne fail_cmpxchg16_success

  # Failed compare leaves memory intact and returns the observed pair in RDX:RAX.
  movabsq $0x0, %rax
  movabsq $0x0, %rdx
  movabsq $0xaaaaaaaaaaaaaaaa, %rbx
  movabsq $0xbbbbbbbbbbbbbbbb, %rcx
  lock cmpxchg16b (%rdi)
  jz fail_cmpxchg16_nochange
  movabsq $0x0123456789abcdef, %r10
  cmpq %r10, %rax
  jne fail_cmpxchg16_low_return
  movabsq $0xfedcba9876543210, %r10
  cmpq %r10, %rdx
  jne fail_cmpxchg16_high_return
  movq (%rdi), %r8
  movabsq $0x0123456789abcdef, %r10
  cmpq %r10, %r8
  jne fail_cmpxchg16_low_preserve
  movq 8(%rdi), %r8
  movabsq $0xfedcba9876543210, %r10
  cmpq %r10, %r8
  jne fail_cmpxchg16_high_preserve

  # Emit a stable token and exit with the requested success status.
  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall

fail_ordinary:
  mov $1, %edi
  jmp exit_failure
fail_xadd:
  mov $2, %edi
  jmp exit_failure
fail_cmpxchg16_success:
  mov $3, %edi
  jmp exit_failure
fail_cmpxchg16_nochange:
  mov $4, %edi
  jmp exit_failure
fail_cmpxchg16_low_return:
  mov $5, %edi
  jmp exit_failure
fail_cmpxchg16_high_return:
  mov $6, %edi
  jmp exit_failure
fail_cmpxchg16_low_preserve:
  mov $8, %edi
  jmp exit_failure
fail_cmpxchg16_high_preserve:
  mov $9, %edi
exit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
