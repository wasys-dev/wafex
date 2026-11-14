# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.macro check_ucomiss lhs, rhs, offset
  movss \lhs(%rip), %xmm0
  ucomiss \rhs(%rip), %xmm0
  setb %al
  sete %dl
  setp %cl
  movb %al, result+\offset+0(%rip)
  movb %dl, result+\offset+1(%rip)
  movb %cl, result+\offset+2(%rip)
.endm

.macro check_ucomisd lhs, rhs, offset
  movsd \lhs(%rip), %xmm0
  ucomisd \rhs(%rip), %xmm0
  setb %al
  sete %dl
  setp %cl
  movb %al, result+\offset+0(%rip)
  movb %dl, result+\offset+1(%rip)
  movb %cl, result+\offset+2(%rip)
.endm

.section .text
_start:
  check_ucomiss f32_one, f32_two, 0
  check_ucomiss f32_one, f32_one, 3
  check_ucomiss f32_two, f32_one, 6
  check_ucomiss f32_nan, f32_one, 9

  check_ucomisd f64_one, f64_two, 12
  check_ucomisd f64_one, f64_one, 15
  check_ucomisd f64_two, f64_one, 18
  check_ucomisd f64_nan, f64_one, 21

  movq result+0(%rip), %rax
  cmpq expected+0(%rip), %rax
  jne fail
  movq result+8(%rip), %rax
  cmpq expected+8(%rip), %rax
  jne fail
  movq result+16(%rip), %rax
  cmpq expected+16(%rip), %rax
  jne fail

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $24, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall

fail:
  mov $60, %eax
  mov $1, %edi
  syscall
.size _start, .-_start

.section .rodata
.p2align 3
f32_one: .long 0x3f800000
f32_two: .long 0x40000000
f32_nan: .long 0x7fc00001
f64_one: .quad 0x3ff0000000000000
f64_two: .quad 0x4000000000000000
f64_nan: .quad 0x7ff8000000000001
expected:
  .byte 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1
  .byte 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1

.section .data
result:
  .zero 24

.section .note.GNU-stack,"",@progbits
