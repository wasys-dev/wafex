# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.balign 8
word: .quad 0x1122334455667788

.section .text
_start:
  lea word(%rip), %rdi

  # XCHG word at byte offset 1. Bytes outside the field must remain intact.
  movw $0xa1b2, %ax
  xchgw %ax, 1(%rdi)
  cmpw $0x6677, %ax
  jne fail
  movq (%rdi), %r8
  movabsq $0x1122334455a1b288, %r9
  cmpq %r9, %r8
  jne fail

  # LOCK XADD word at offset 3 returns the old field and updates only 2 bytes.
  movw $0x0011, %ax
  lock xaddw %ax, 3(%rdi)
  cmpw $0x4455, %ax
  jne fail
  movq (%rdi), %r8
  movabsq $0x1122334466a1b288, %r9
  cmpq %r9, %r8
  jne fail

  # Successful 32-bit CMPXCHG at offset 1 spans bytes 1..4 within the word.
  movl $0x4466a1b2, %eax
  movl $0xd4e5c3b2, %ecx
  lock cmpxchgl %ecx, 1(%rdi)
  jne fail
  cmpl $0x4466a1b2, %eax
  jne fail
  movq (%rdi), %r8
  movabsq $0x112233d4e5c3b288, %r9
  cmpq %r9, %r8
  jne fail

  # Failed compare-exchange returns the observed field and performs no write.
  movl $0x99999999, %eax
  movl $0x01020304, %ecx
  lock cmpxchgl %ecx, 1(%rdi)
  je fail
  cmpl $0xd4e5c3b2, %eax
  jne fail
  movq (%rdi), %r8
  movabsq $0x112233d4e5c3b288, %r9
  cmpq %r9, %r8
  jne fail

  # LOCK NEG at offset 3 updates only its four bytes and preserves both neighbors.
  lock negl 3(%rdi)
  movq (%rdi), %r8
  movabsq $0x11ddcc2b1bc3b288, %r9
  cmpq %r9, %r8
  jne fail

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
