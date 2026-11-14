# SPDX-License-Identifier: MIT
.global _start
.text

.macro CHECK_FILD FILD, Source, Result, Mantissa, Exponent
  \FILD \Source(%rip)
  fstpt \Result(%rip)
  movabs $\Mantissa, %rax
  cmpq \Result(%rip), %rax
  jne fail
  cmpw $\Exponent, \Result+8(%rip)
  jne fail
.endm

_start:
  fninit

  # FILD m16 zero is stored as positive extended zero.
  CHECK_FILD filds, integer_zero16, result_zero16, 0x0000000000000000, 0x0000

  # Negative m16 and m32 values retain their exact integer significands.
  CHECK_FILD filds, integer_negative16, result_negative16, 0xc0e4000000000000, 0xc00c
  CHECK_FILD fildl, integer_negative32, result_negative32, 0xeb79a2a000000000, 0xc019

  # The signed m64 minimum must not overflow while taking its magnitude.
  CHECK_FILD fildq, integer_min64, result_min64, 0x8000000000000000, 0xc03e

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
integer_zero16:
  .short 0
integer_negative16:
  .short -12345
integer_negative32:
  .long -123456789
.balign 8
integer_min64:
  .quad 0x8000000000000000

.balign 16
result_zero16:
  .zero 10
result_negative16:
  .zero 10
result_negative32:
  .zero 10
result_min64:
  .zero 10

.section .note.GNU-stack,"",@progbits
