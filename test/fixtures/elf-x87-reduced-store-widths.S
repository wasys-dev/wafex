# SPDX-License-Identifier: MIT
.text
.global _start

.macro CHECK_FIST64 Source, Result
  fldl \Source(%rip)
  fistpq result64(%rip)
  movabs $\Result, %rax
  cmpq result64(%rip), %rax
  jne .Lfail
.endm

.macro CHECK_FIST16 Source, Result
  fldl \Source(%rip)
  fistps result16(%rip)
  cmpw $\Result, result16(%rip)
  jne .Lfail
.endm

_start:
  fninit
  fldcw x87_nearest(%rip)
  ldmxcsr sse_control(%rip)
  stmxcsr mxcsr_before(%rip)

  # The reduced x87 path must retain the integer width selected by FISTP.
  CHECK_FIST64 positive_fractional, 0x000000000000002b
  CHECK_FIST64 negative_fractional, 0xffffffffffffffd5
  CHECK_FIST64 positive_i64_limit, 0x7ffffffffffffc00
  CHECK_FIST64 negative_i64_limit, 0x8000000000000000

  CHECK_FIST16 positive_fractional, 0x002b
  CHECK_FIST16 negative_fractional, 0xffd5

  # -32768 is representable, while +32768 produces the same low bits as the
  # x87 indefinite result. The status word distinguishes the invalid case.
  fnclex
  fldl negative_i16_limit(%rip)
  fistps result16(%rip)
  cmpw $0x8000, result16(%rip)
  jne .Lfail
  fnstsw x87_status(%rip)
  testw $1, x87_status(%rip)
  jnz .Lfail

  fnclex
  fldl positive_i16_overflow(%rip)
  fistps result16(%rip)
  cmpw $0x8000, result16(%rip)
  jne .Lfail
  fnstsw x87_status(%rip)
  testw $1, x87_status(%rip)
  jz .Lfail

  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 8
x87_nearest: .short 0x037f
sse_control: .long 0x5f80
.balign 8
positive_fractional: .quad 0x4045600000000000 # 42.75
negative_fractional: .quad 0xc045600000000000 # -42.75
positive_i64_limit: .quad 0x43dfffffffffffff # 2^63 - 1024
negative_i64_limit: .quad 0xc3e0000000000000 # -2^63
negative_i16_limit: .quad 0xc0e0000000000000 # -32768
positive_i16_overflow: .quad 0x40e0000000000000 # +32768
result64: .quad 0
result16: .short 0
x87_status: .short 0
mxcsr_before: .long 0
mxcsr_after: .long 0

.section .note.GNU-stack,"",@progbits
