# SPDX-License-Identifier: MIT
# Baseline x86-64 reference probe for IRCompiler flag-peephole / fusion paths:
#   1) TEST + CMOVcc (eq/ne/s/ns/l/ge) on 32-bit and 64-bit MSB-set operands,
#      covering OP_TESTZ / OP_TESTNZ vs FusedNZCVSelects condition polarity.
#   2) DeadFlagSkip + FusedNZCVSelects operand-producer retention:
#      - XOR / LSHR / NOT feeding CMP + CMOVcc (OP_SUBNZCV TrySkipFlagArg)
#      - ADD / SUB / AND feeding TEST/CMP + CMOVcc (OP_*WITHFLAGS Uses == 1)
#   3) CMPXCHG8B (OP_CMPPAIRZ) ZF update + preserved CF/SF/OF.
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming.
.text
.global _start
.type _start,@function

.balign 16
_start:
  # Case 1a: 32-bit test with MSB=1 (0x80000000 & 0x80000000 != 0, SF=1, OF=0, ZF=0)
  movl $0x80000000, %edi
  movl $0x80000000, %esi
  movl $0x1111, %edx
  movl $0x2222, %eax
  testl %esi, %edi
  cmovel %edx, %eax
  cmpl $0x2222, %eax
  jne .Lfail_1

  movl $0x2222, %eax
  testl %esi, %edi
  cmovnel %edx, %eax
  cmpl $0x1111, %eax
  jne .Lfail_2

  movl $0x2222, %eax
  testl %esi, %edi
  cmovsl %edx, %eax
  cmpl $0x1111, %eax
  jne .Lfail_3

  movl $0x2222, %eax
  testl %esi, %edi
  cmovnsl %edx, %eax
  cmpl $0x2222, %eax
  jne .Lfail_4

  movl $0x2222, %eax
  testl %esi, %edi
  cmovll %edx, %eax
  cmpl $0x1111, %eax
  jne .Lfail_5

  movl $0x2222, %eax
  testl %esi, %edi
  cmovgel %edx, %eax
  cmpl $0x2222, %eax
  jne .Lfail_6

  # Case 1b: 64-bit test with MSB=1 (0x8000000000000000)
  movabsq $0x8000000000000000, %rdi
  movabsq $0x8000000000000000, %rsi
  movl $0x3333, %edx
  movl $0x4444, %eax
  testq %rsi, %rdi
  cmoveq %rdx, %rax
  cmpl $0x4444, %eax
  jne .Lfail_7

  movl $0x4444, %eax
  testq %rsi, %rdi
  cmovsq %rdx, %rax
  cmpl $0x3333, %eax
  jne .Lfail_8

  movl $0x4444, %eax
  testq %rsi, %rdi
  cmovgeq %rdx, %rax
  cmpl $0x4444, %eax
  jne .Lfail_9

  # Case 1c: 32-bit test yielding zero (0x80000000 & 0x40000000 == 0)
  movl $0x80000000, %edi
  movl $0x40000000, %esi
  movl $0x5555, %edx
  movl $0x6666, %eax
  testl %esi, %edi
  cmovel %edx, %eax
  cmpl $0x5555, %eax
  jne .Lfail_10

  # Case 2a: single-use XOR -> CMP -> CMOVE (OP_SUBNZCV TrySkipFlagArg)
  movl $0xdeadbeef, %edi
  movl $0xdeadbeef, %esi
  movl $0x7777, %edx
  xorl %esi, %edi
  cmpl $0, %edi
  cmovel %edx, %edi
  cmpl $0x7777, %edi
  jne .Lfail_11

  movl $0xdeadbeef, %edi
  movl $0xdeadbeee, %esi
  movl $0x7777, %edx
  xorl %esi, %edi
  cmpl $0, %edi
  cmovel %edx, %edi
  cmpl $1, %edi
  jne .Lfail_12

  # Case 2b: single-use LSHR -> CMP -> CMOVA (OP_SUBNZCV TrySkipFlagArg)
  movl $14, %edi
  movl $0x8888, %edx
  shrl $1, %edi
  cmpl $5, %edi
  cmoval %edx, %edi
  cmpl $0x8888, %edi
  jne .Lfail_13

  movl $8, %edi
  movl $0x8888, %edx
  shrl $1, %edi
  cmpl $5, %edi
  cmoval %edx, %edi
  cmpl $4, %edi
  jne .Lfail_14

  # Case 2c: single-use NOT -> CMP -> CMOVE (OP_SUBNZCV TrySkipFlagArg)
  movl $0xedcba987, %edi
  movl $0x9999, %edx
  notl %edi
  cmpl $0x12345678, %edi
  cmovel %edx, %edi
  cmpl $0x9999, %edi
  jne .Lfail_15

  # Case 2d: single-use ADD -> TEST -> CMOVE (OP_ADDWITHFLAGS Uses == 1 + fused TEST)
  movl $0xfffffff0, %edi
  movl $0x00000010, %esi
  movl $0xaaaa, %edx
  addl %esi, %edi
  testl %edi, %edi
  cmovel %edx, %edi
  cmpl $0xaaaa, %edi
  jne .Lfail_16

  movl $0x100, %edi
  movl $0x20, %esi
  movl $0xaaaa, %edx
  addl %esi, %edi
  testl %edi, %edi
  cmovel %edx, %edi
  cmpl $0x120, %edi
  jne .Lfail_17

  # Case 2e: single-use SUB -> TEST -> CMOVNE (OP_SUBWITHFLAGS Uses == 1 + fused TEST)
  movl $42, %edi
  movl $42, %esi
  movl $0xbbbb, %edx
  subl %esi, %edi
  testl %edi, %edi
  cmovnel %edx, %edi
  cmpl $0, %edi
  jne .Lfail_18

  movl $43, %edi
  movl $42, %esi
  movl $0xbbbb, %edx
  subl %esi, %edi
  testl %edi, %edi
  cmovnel %edx, %edi
  cmpl $0xbbbb, %edi
  jne .Lfail_19

  # Case 2f: single-use AND -> CMP -> CMOVB (OP_ANDWITHFLAGS Uses == 1 + fused SUB)
  movl $0xff0f, %edi
  movl $0x00ff, %esi
  movl $0xcccc, %edx
  andl %esi, %edi
  cmpl $0x10, %edi
  cmovbl %edx, %edi
  cmpl $0xcccc, %edi
  jne .Lfail_20

  movl $0xff2f, %edi
  movl $0x00ff, %esi
  movl $0xcccc, %edx
  andl %esi, %edi
  cmpl $0x10, %edi
  cmovbl %edx, %edi
  cmpl $0x2f, %edi
  jne .Lfail_21

  # Case 3a: CMPXCHG8B (OP_CMPPAIRZ) equal case sets ZF=1 and preserves CF=1
  leaq pair_buf(%rip), %rdi
  movl $0x11223344, %eax
  movl $0x55667788, %edx
  movl $0xaabbccdd, %ebx
  movl $0xeeff0011, %ecx
  movl %eax, 0(%rdi)
  movl %edx, 4(%rdi)
  stc
  cmpxchg8b 0(%rdi)
  setc %r8b
  sete %r9b
  cmpb $1, %r8b
  jne .Lfail_22
  cmpb $1, %r9b
  jne .Lfail_23
  cmpl $0xaabbccdd, 0(%rdi)
  jne .Lfail_24
  cmpl $0xeeff0011, 4(%rdi)
  jne .Lfail_25

  # Case 3b: CMPXCHG8B unequal case clears ZF=0 and preserves CF=0
  movl $0x00000001, %eax
  movl $0x00000002, %edx
  clc
  cmpxchg8b 0(%rdi)
  setc %r8b
  sete %r9b
  cmpb $0, %r8b
  jne .Lfail_26
  cmpb $0, %r9b
  jne .Lfail_27
  cmpl $0xaabbccdd, %eax
  jne .Lfail_28
  cmpl $0xeeff0011, %edx
  jne .Lfail_29

  # All checks passed: write("FLAG_PEEP_OK\n") and exit(0).
  movl $1, %eax
  movl $1, %edi
  leaq ok_msg(%rip), %rsi
  movl $13, %edx
  syscall
  movl $60, %eax
  movl $0, %edi
  syscall

.Lfail_1:  movl $1, %edi;  jmp .Lexit_fail
.Lfail_2:  movl $2, %edi;  jmp .Lexit_fail
.Lfail_3:  movl $3, %edi;  jmp .Lexit_fail
.Lfail_4:  movl $4, %edi;  jmp .Lexit_fail
.Lfail_5:  movl $5, %edi;  jmp .Lexit_fail
.Lfail_6:  movl $6, %edi;  jmp .Lexit_fail
.Lfail_7:  movl $7, %edi;  jmp .Lexit_fail
.Lfail_8:  movl $8, %edi;  jmp .Lexit_fail
.Lfail_9:  movl $9, %edi;  jmp .Lexit_fail
.Lfail_10: movl $10, %edi; jmp .Lexit_fail
.Lfail_11: movl $11, %edi; jmp .Lexit_fail
.Lfail_12: movl $12, %edi; jmp .Lexit_fail
.Lfail_13: movl $13, %edi; jmp .Lexit_fail
.Lfail_14: movl $14, %edi; jmp .Lexit_fail
.Lfail_15: movl $15, %edi; jmp .Lexit_fail
.Lfail_16: movl $16, %edi; jmp .Lexit_fail
.Lfail_17: movl $17, %edi; jmp .Lexit_fail
.Lfail_18: movl $18, %edi; jmp .Lexit_fail
.Lfail_19: movl $19, %edi; jmp .Lexit_fail
.Lfail_20: movl $20, %edi; jmp .Lexit_fail
.Lfail_21: movl $21, %edi; jmp .Lexit_fail
.Lfail_22: movl $22, %edi; jmp .Lexit_fail
.Lfail_23: movl $23, %edi; jmp .Lexit_fail
.Lfail_24: movl $24, %edi; jmp .Lexit_fail
.Lfail_25: movl $25, %edi; jmp .Lexit_fail
.Lfail_26: movl $26, %edi; jmp .Lexit_fail
.Lfail_27: movl $27, %edi; jmp .Lexit_fail
.Lfail_28: movl $28, %edi; jmp .Lexit_fail
.Lfail_29: movl $29, %edi; jmp .Lexit_fail

.Lexit_fail:
  movl $60, %eax
  syscall

.section .rodata
ok_msg:
  .ascii "FLAG_PEEP_OK\n"

.section .bss
.balign 16
pair_buf:
  .space 16
