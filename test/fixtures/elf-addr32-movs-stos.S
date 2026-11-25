// SPDX-License-Identifier: MIT
.global _start
.text

.macro TAG_INDEX index
  movabsq $0x123400000000, %r10
  orq %r10, \index
.endm

.macro SEED_FLAGS
  cmpq %rax, %rax
  stc
.endm

.macro CHECK_FLAGS expected
  pushfq
  popq %r10
  andl $0xcd5, %r10d
  cmpl $\expected, %r10d
  jne fail
.endm

_start:
  movl $1, %r14d
  movabsq $0x123456789abcdef0, %rcx
  movq %rcx, %r8
  leaq source(%rip), %rsi
  leaq target(%rip), %rdi
  TAG_INDEX %rsi
  TAG_INDEX %rdi
  cld
  SEED_FLAGS
  addr32 movsl
  CHECK_FLAGS 0x45
  leaq source+4(%rip), %r10
  cmpq %r10, %rsi
  jne fail
  leaq target+4(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpl $0x67452301, target(%rip)
  jne fail

  movl $2, %r14d
  leaq source+4(%rip), %rsi
  leaq target+4(%rip), %rdi
  TAG_INDEX %rsi
  TAG_INDEX %rdi
  std
  SEED_FLAGS
  addr32 movsw
  CHECK_FLAGS 0x445
  leaq source+2(%rip), %r10
  cmpq %r10, %rsi
  jne fail
  leaq target+2(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpw $0xab89, target+4(%rip)
  jne fail

  // FS applies to the zero-extended source offset only, and ESI wraps to zero.
  movl $3, %r14d
  leaq source(%rip), %rax
  movl $-1, %r11d
  subq %r11, %rax
  wrfsbase %rax
  movq %r11, %rsi
  leaq target+6(%rip), %rdi
  TAG_INDEX %rsi
  TAG_INDEX %rdi
  cld
  SEED_FLAGS
  .byte 0x64, 0x67, 0xa4  // addr32 movsb with FS source override
  CHECK_FLAGS 0x45
  testq %rsi, %rsi
  jne fail
  leaq target+7(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpb $0x01, target+6(%rip)
  jne fail

  // An FS prefix does not change the fixed ES destination of STOS.
  movl $4, %r14d
  leaq target+7(%rip), %rdi
  TAG_INDEX %rdi
  TAG_INDEX %rsi
  movq %rsi, %r9
  movabsq $0xfedcba987654325a, %rax
  SEED_FLAGS
  .byte 0x64, 0x67, 0xaa  // addr32 stosb with ignored FS override
  CHECK_FLAGS 0x45
  leaq target+8(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpb $0x5a, target+7(%rip)
  jne fail

  movl $5, %r14d
  leaq target+8(%rip), %rdi
  TAG_INDEX %rdi
  std
  SEED_FLAGS
  addr32 stosq
  CHECK_FLAGS 0x445
  leaq target(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpq %rax, target+8(%rip)
  jne fail
  cmpq %r9, %rsi
  jne fail
  cmpq %r8, %rcx
  jne fail

  xorl %r14d, %r14d
fail:
  cld
  xorl %eax, %eax
  wrfsbase %rax
  movl %r14d, %edi
  movl $60, %eax
  syscall

.section .rodata
source:
  .quad 0xefcdab8967452301
.data
.p2align 3
target:
  .zero 16
.section .note.GNU-stack,"",@progbits
