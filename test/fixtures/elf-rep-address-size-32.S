// SPDX-License-Identifier: MIT
.global _start
.text

.macro PREPARE failure, count
  movl $\failure, %r14d
  leaq source(%rip), %rsi
  leaq target(%rip), %rdi
  movabsq $0x1000000000, %r10
  orq %r10, %rsi
  movabsq $0x100000000000, %r10
  orq %r10, %rdi
  movq %rsi, %r8
  movq %rdi, %r9
  movabsq $0x100000000+\count, %rcx
  movabsq $0xdecafbad12345699, %rax
  cmpq %rax, %rax
  stc
.endm

.macro CHECK_FLAGS expected
  pushfq
  popq %r10
  andl $0x8d5, %r10d
  cmpl $\expected, %r10d
  jne fail
.endm

_start:
  // Zero-count SCAS and CMPS clear upper RCX without changing indices or flags.
  PREPARE 1, 0
  addr32 repe scasb
  CHECK_FLAGS 0x45
  testq %rcx, %rcx
  jne fail
  cmpq %r8, %rsi
  jne fail
  cmpq %r9, %rdi
  jne fail

  PREPARE 2, 0
  addr32 repe cmpsb
  CHECK_FLAGS 0x45
  testq %rcx, %rcx
  jne fail
  cmpq %r8, %rsi
  jne fail
  cmpq %r9, %rdi
  jne fail

  // Zero-count LODS preserves the entire count, source index and accumulator.
  PREPARE 3, 0
  addr32 rep lodsb
  CHECK_FLAGS 0x45
  movabsq $0x100000000, %r10
  cmpq %r10, %rcx
  jne fail
  cmpq %r8, %rsi
  jne fail
  cmpq %r9, %rdi
  jne fail
  movabsq $0xdecafbad12345699, %r10
  cmpq %r10, %rax
  jne fail

  // Successful iterations consume only ECX and zero-extend the written indices.
  PREPARE 4, 1
  movb $0x31, %al
  addr32 repe scasb
  CHECK_FLAGS 0x44
  testq %rcx, %rcx
  jne fail
  cmpq %r8, %rsi
  jne fail
  leaq target+1(%rip), %r10
  cmpq %r10, %rdi
  jne fail

  PREPARE 5, 1
  addr32 repe cmpsb
  CHECK_FLAGS 0x44
  testq %rcx, %rcx
  jne fail
  leaq source+1(%rip), %r10
  cmpq %r10, %rsi
  jne fail
  leaq target+1(%rip), %r10
  cmpq %r10, %rdi
  jne fail

  PREPARE 6, 1
  addr32 rep lodsb
  CHECK_FLAGS 0x45
  testq %rcx, %rcx
  jne fail
  leaq source+1(%rip), %r10
  cmpq %r10, %rsi
  jne fail
  cmpq %r9, %rdi
  jne fail
  movabsq $0xdecafbad12345631, %r10
  cmpq %r10, %rax
  jne fail

  xorl %edi, %edi
  jmp done
fail:
  movl %r14d, %edi
done:
  movl $60, %eax
  syscall

.section .rodata
source:
  .byte 0x31, 0x33
target:
  .byte 0x31, 0x35
.section .note.GNU-stack,"",@progbits
