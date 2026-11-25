# SPDX-License-Identifier: MIT
# Masked x87 SoftFloat operations accumulate sticky status independently of
# SSE. Pending unmasked exception delivery is intentionally a separate probe.
.section .text
.global _start
.type _start,@function
_start:
  fninit
  # Keep one live stack value across every operation and FNCLEX.
  fld1

  fldl .Ltwo(%rip)
  fsqrt
  fstp %st(0)
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x20, %eax
  jne .Lfail

  fld1
  fdivl .Lzero(%rip)
  fstp %st(0)
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x24, %eax
  jne .Lfail

  fldt .Lmaximum(%rip)
  fld %st(0)
  fmulp %st, %st(1)
  fstp %st(0)
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x2c, %eax
  jne .Lfail

  fldt .Lminimum(%rip)
  fld %st(0)
  fmulp %st, %st(1)
  fstp %st(0)
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x3c, %eax
  jne .Lfail

  fldl .Lnegative(%rip)
  fsqrt
  fstp %st(0)
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x3d, %eax
  jne .Lfail

  # Restore the exception flags from an x87 environment without changing
  # the live registers. Also verify the explicit denormal status bit.
  subq $32, %rsp
  fnstenv (%rsp)
  fnclex
  orw $2, 4(%rsp)
  fldenv (%rsp)
  addq $32, %rsp
  fnstsw %ax
  andl $0x3f, %eax
  cmpl $0x3f, %eax
  jne .Lfail

  fnclex
  fnstsw %ax
  testl $0x3f, %eax
  jne .Lfail
  andl $0x3800, %eax
  cmpl $0x3800, %eax
  jne .Lfail
  subq $8, %rsp
  fstpl (%rsp)
  movabsq $0x3ff0000000000000, %rax
  cmpq %rax, (%rsp)
  jne .Lfail
  fld1
  fdivl .Lzero(%rip)
  fninit
  fnstsw %ax
  testw %ax, %ax
  jne .Lfail
  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2

.section .rodata
.balign 8
.Ltwo: .double 2.0
.Lzero: .double 0.0
.Lnegative: .double -1.0
# Finite maximum and minimum normal x87 extended-precision values.
.Lmaximum: .quad 0xffffffffffffffff
           .short 0x7ffe
.Lminimum: .quad 0x8000000000000000
           .short 0x0001
.section .note.GNU-stack,"",@progbits
