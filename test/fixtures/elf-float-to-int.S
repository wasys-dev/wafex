# SPDX-License-Identifier: MIT
# CVTTSS2SI / CVTTSD2SI result semantics for i32 and i64 destinations.
# Each output is a zero-extended 64-bit slot so the i32 GPR write semantics are visible.
.section .rodata
.balign 8
f32_normal:       .long 0x42f78000
f32_negative:     .long 0xc2f78000
f32_nan:          .long 0x7fc12345
f32_i32_positive_overflow: .long 0x4f000000
f32_i32_negative_overflow: .long 0xcf000001
f32_i32_near_min: .long 0xceffffff
f32_i32_near_max: .long 0x4effffff
f32_i64_positive_overflow: .long 0x5f000000
f32_i64_negative_overflow: .long 0xdf000001
f32_i64_near_min: .long 0xdeffffff
f32_i64_near_max: .long 0x5effffff

.balign 8
f64_normal:       .quad 0x405ef00000000000
f64_negative:     .quad 0xc05ef00000000000
f64_nan:          .quad 0x7ff8000000001234
f64_i32_positive_overflow: .quad 0x41e0000000000000
f64_i32_negative_overflow: .quad 0xc1e0000000200000
f64_i32_near_min: .quad 0xc1e0000000180000
f64_i32_near_max: .quad 0x41dffffffff00000
f64_i64_positive_overflow: .quad 0x43e0000000000000
f64_i64_negative_overflow: .quad 0xc3e0000000000001
f64_i64_near_min: .quad 0xc3dfffffffffffff
f64_i64_near_max: .quad 0x43dfffffffffffff

.section .data
.balign 8
output:
  .zero 224

.macro CVTT32 operation, source, offset
  movss \source(%rip), %xmm0
  \operation %xmm0, %eax
  mov %rax, output+\offset(%rip)
.endm

.macro CVTT64 operation, source, offset
  movss \source(%rip), %xmm0
  \operation %xmm0, %rax
  mov %rax, output+\offset(%rip)
.endm

.macro CVTTSd32 operation, source, offset
  movsd \source(%rip), %xmm0
  \operation %xmm0, %eax
  mov %rax, output+\offset(%rip)
.endm

.macro CVTTSd64 operation, source, offset
  movsd \source(%rip), %xmm0
  \operation %xmm0, %rax
  mov %rax, output+\offset(%rip)
.endm

.section .text
.global _start
.type _start,@function
_start:
  CVTT32 cvttss2si, f32_normal, 0
  CVTT32 cvttss2si, f32_negative, 8
  CVTT32 cvttss2si, f32_nan, 16
  CVTT32 cvttss2si, f32_i32_positive_overflow, 24
  CVTT32 cvttss2si, f32_i32_negative_overflow, 32
  CVTT32 cvttss2si, f32_i32_near_min, 40
  CVTT32 cvttss2si, f32_i32_near_max, 48

  CVTTSd32 cvttsd2si, f64_normal, 56
  CVTTSd32 cvttsd2si, f64_negative, 64
  CVTTSd32 cvttsd2si, f64_nan, 72
  CVTTSd32 cvttsd2si, f64_i32_positive_overflow, 80
  CVTTSd32 cvttsd2si, f64_i32_negative_overflow, 88
  CVTTSd32 cvttsd2si, f64_i32_near_min, 96
  CVTTSd32 cvttsd2si, f64_i32_near_max, 104

  CVTT64 cvttss2si, f32_normal, 112
  CVTT64 cvttss2si, f32_negative, 120
  CVTT64 cvttss2si, f32_nan, 128
  CVTT64 cvttss2si, f32_i64_positive_overflow, 136
  CVTT64 cvttss2si, f32_i64_negative_overflow, 144
  CVTT64 cvttss2si, f32_i64_near_min, 152
  CVTT64 cvttss2si, f32_i64_near_max, 160

  CVTTSd64 cvttsd2si, f64_normal, 168
  CVTTSd64 cvttsd2si, f64_negative, 176
  CVTTSd64 cvttsd2si, f64_nan, 184
  CVTTSd64 cvttsd2si, f64_i64_positive_overflow, 192
  CVTTSd64 cvttsd2si, f64_i64_negative_overflow, 200
  CVTTSd64 cvttsd2si, f64_i64_near_min, 208
  CVTTSd64 cvttsd2si, f64_i64_near_max, 216

  mov $1, %eax
  mov $1, %edi
  lea output(%rip), %rsi
  mov $224, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
