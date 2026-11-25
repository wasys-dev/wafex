// SPDX-License-Identifier: MIT
.global _start
.set copy_count, 2051
.set fill_count, 2053
.text

.macro TAG register
  orq %r13, \register
.endm

.macro RESET_FLAGS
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

.macro CHECK_VALUE register, expected
  cmpq $\expected, \register
  jne fail
.endm

_start:
  movabsq $0x123400000000, %r13
  movl $1, %r14d
  movq %r13, %rcx
  movq %r13, %rsi
  movq %r13, %rdi
  cld
  RESET_FLAGS
  addr32 rep movsb
  CHECK_FLAGS 0x45
  CHECK_VALUE %rcx, 0
  CHECK_VALUE %rsi, 0
  CHECK_VALUE %rdi, 0

  movl $2, %r14d
  movq %r13, %rcx
  movq %r13, %rsi
  movq %r13, %rdi
  std
  RESET_FLAGS
  addr32 rep stosb
  CHECK_FLAGS 0x445
  CHECK_VALUE %rcx, 0
  CHECK_VALUE %rdi, 0
  cmpq %r13, %rsi
  jne fail

  // A backward FS source at offset zero wraps the offset to UINT32_MAX.
  movl $3, %r14d
  leaq source(%rip), %rax
  wrfsbase %rax
  movq %r13, %rsi
  leaq copy_buffer(%rip), %rdi
  TAG %rdi
  leaq 1(%r13), %rcx
  RESET_FLAGS
  .byte 0x64, 0x67, 0xf3, 0xa4  // addr32 rep movsb with FS source override
  CHECK_FLAGS 0x445
  CHECK_VALUE %rcx, 0
  movl $-1, %r10d
  cmpq %r10, %rsi
  jne fail
  leaq copy_buffer-1(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  cmpb $0xa9, copy_buffer(%rip)
  jne fail

  // A source prefix is ignored by STOS even with a nonzero FS base.
  movl $4, %r14d
  leaq copy_buffer(%rip), %rdi
  TAG %rdi
  leaq 1(%r13), %rcx
  movb $0x7b, %al
  cld
  RESET_FLAGS
  .byte 0x64, 0x67, 0xf3, 0xaa  // addr32 rep stosb with ignored FS override
  CHECK_FLAGS 0x45
  CHECK_VALUE %rcx, 0
  cmpb $0x7b, copy_buffer(%rip)
  jne fail
  leaq copy_buffer+1(%rip), %r10
  cmpq %r10, %rdi
  jne fail

  movl $5, %r14d
  leaq source(%rip), %rsi
  leaq copy_buffer(%rip), %rdi
  leaq copy_count(%r13), %rcx
  TAG %rsi
  TAG %rdi
  RESET_FLAGS
  addr32 rep movsb
  CHECK_FLAGS 0x45
  CHECK_VALUE %rcx, 0
  leaq source+copy_count(%rip), %r10
  cmpq %r10, %rsi
  jne fail
  leaq copy_buffer+copy_count(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  leaq source(%rip), %rsi
  leaq copy_buffer(%rip), %rdi
  movl $copy_count, %ecx
  repe cmpsb
  jne fail
  cmpb $0, copy_buffer+copy_count(%rip)
  jne fail

  movl $6, %r14d
  leaq fill_buffer+2*(fill_count-1)(%rip), %rdi
  leaq fill_count(%r13), %rcx
  TAG %rdi
  movw $0xbcde, %ax
  std
  RESET_FLAGS
  addr32 rep stosw
  CHECK_FLAGS 0x445
  CHECK_VALUE %rcx, 0
  leaq fill_buffer-2(%rip), %r10
  cmpq %r10, %rdi
  jne fail
  leaq fill_buffer(%rip), %rdi
  movl $fill_count, %ecx
  cld
  repe scasw
  jne fail
  cmpw $0, fill_buffer-2(%rip)
  jne fail
  cmpw $0, fill_buffer+2*fill_count(%rip)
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
  .byte 0xa9
  .fill copy_count-2, 1, 0x5b
  .byte 0xcd
.bss
copy_buffer:
  .skip copy_count+1
.p2align 1
  .skip 2
fill_buffer:
  .skip 2*(fill_count+1)
.section .note.GNU-stack,"",@progbits
