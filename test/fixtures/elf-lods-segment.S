// SPDX-License-Identifier: MIT
.global _start
.text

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

.macro CHECK_VALUE register, expected
  movabsq $\expected, %r10
  cmpq %r10, \register
  jne fail
.endm

_start:
  movabsq $0x123400000000, %r13

  // The default address width adds all 64 bits of RSI to the FS base.
  movl $1, %r14d
  leaq source+1(%rip), %r10
  wrfsbase %r10
  movq $-1, %rsi
  movq %r13, %rcx
  movabsq $0xfedcba9876543200, %rax
  cld
  SEED_FLAGS
  fs lodsb
  CHECK_FLAGS 0x45
  CHECK_VALUE %rsi, 0
  CHECK_VALUE %rcx, 0x123400000000
  CHECK_VALUE %rax, 0xfedcba9876543244

  // Only the low 32 bits of RSI form the GS offset. The update wraps ESI.
  movl $2, %r14d
  leaq source(%rip), %r10
  wrgsbase %r10
  movq %r13, %rsi
  movabsq $0xfedcba9876540000, %rax
  std
  SEED_FLAGS
  gs addr32 lodsw
  CHECK_FLAGS 0x445
  CHECK_VALUE %rsi, 0xfffffffe
  CHECK_VALUE %rcx, 0x123400000000
  CHECK_VALUE %rax, 0xfedcba9876543344

  // Each iteration adds the full FS base to a zero-extended 32-bit offset.
  movl $3, %r14d
  leaq source(%rip), %r10
  wrfsbase %r10
  movq %r13, %rsi
  leaq 3(%r13), %rcx
  movq $-1, %rax
  cld
  SEED_FLAGS
  fs addr32 rep lodsl
  CHECK_FLAGS 0x45
  CHECK_VALUE %rsi, 12
  CHECK_VALUE %rcx, 0
  CHECK_VALUE %rax, 0x99aabbcc

  // Backward REP uses the full-width negative offsets on every iteration.
  movl $4, %r14d
  leaq source_end(%rip), %r10
  wrgsbase %r10
  movq $-8, %rsi
  movl $2, %ecx
  std
  SEED_FLAGS
  gs rep lodsq
  CHECK_FLAGS 0x445
  CHECK_VALUE %rsi, -24
  CHECK_VALUE %rcx, 0
  CHECK_VALUE %rax, 0x5566778811223344

  // A zero ECX skips the load and leaves all three registers intact.
  movl $5, %r14d
  movq %r13, %rsi
  movq %r13, %rcx
  movabsq $0xfedcba9876543210, %rax
  SEED_FLAGS
  fs addr32 rep lodsb
  CHECK_FLAGS 0x445
  CHECK_VALUE %rsi, 0x123400000000
  CHECK_VALUE %rcx, 0x123400000000
  CHECK_VALUE %rax, 0xfedcba9876543210

  xorl %r14d, %r14d
fail:
  cld
  xorl %eax, %eax
  wrfsbase %rax
  wrgsbase %rax
  movl %r14d, %edi
  movl $60, %eax
  syscall

.section .rodata
.p2align 3
source:
  .long 0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00
source_end:
.section .note.GNU-stack,"",@progbits
