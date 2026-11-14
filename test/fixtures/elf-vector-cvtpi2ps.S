# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.macro RUN_CVT input, mxcsr, output_offset
  ldmxcsr \mxcsr(%rip)
  movdqa destination_seed(%rip), %xmm0
  movq \input(%rip), %mm0
  cvtpi2ps %mm0, %xmm0
  movdqu %xmm0, result+\output_offset(%rip)
  stmxcsr result+\output_offset+16(%rip)
.endm

.section .text
_start:
  # Inexact values on both sides of the 24-bit f32 precision boundary.
  RUN_CVT input_boundary, mxcsr_nearest, 0
  RUN_CVT input_boundary, mxcsr_down, 20
  RUN_CVT input_boundary, mxcsr_up, 40
  RUN_CVT input_boundary, mxcsr_zero, 60

  # Signed 32-bit limits: INT32_MAX rounds, INT32_MIN is exactly representable.
  RUN_CVT input_limits, mxcsr_nearest, 80
  RUN_CVT input_limits, mxcsr_down, 100
  RUN_CVT input_limits, mxcsr_up, 120
  RUN_CVT input_limits, mxcsr_zero, 140

  # Exact conversions must leave PE clear, and must preserve an existing PE.
  RUN_CVT input_exact, mxcsr_nearest, 160
  RUN_CVT input_exact, mxcsr_nearest_pe, 180

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $200, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start

.section .rodata
.p2align 4
destination_seed:
  .long 0x3f123456, 0xc0123456, 0x7fc12345, 0xdeadbeef
input_boundary:
  .long 16777217, -16777217
input_limits:
  .long 2147483647, -2147483648
input_exact:
  .long 123, -1
mxcsr_nearest:    .long 0x00001f80
mxcsr_down:       .long 0x00003f80
mxcsr_up:         .long 0x00005f80
mxcsr_zero:       .long 0x00007f80
mxcsr_nearest_pe: .long 0x00001fa0

.section .data
.p2align 4
result: .zero 200

.section .note.GNU-stack,"",@progbits
