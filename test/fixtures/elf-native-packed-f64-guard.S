# SPDX-License-Identifier: MIT
# Native packed-f64 binary oracle. Each 32-byte record contains 16 result
# bytes, MXCSR-after at +16, then 12 padding bytes. Cases cover safe signed
# normals, zero/subnormal inputs, a tiny result, missing sticky PE, and RC=up.
.global _start
.text
_start:
  lea out(%rip), %rsi

  ldmxcsr rn(%rip)
  movapd add_a(%rip), %xmm0
  addpd add_b(%rip), %xmm0
  movups %xmm0, 0(%rsi)
  stmxcsr 16(%rsi)

  ldmxcsr rn(%rip)
  movapd sub_a(%rip), %xmm0
  subpd sub_b(%rip), %xmm0
  movups %xmm0, 32(%rsi)
  stmxcsr 48(%rsi)

  ldmxcsr rn(%rip)
  movapd mul_a(%rip), %xmm0
  mulpd mul_b(%rip), %xmm0
  movups %xmm0, 64(%rsi)
  stmxcsr 80(%rsi)

  ldmxcsr rn(%rip)
  movapd zero_a(%rip), %xmm0
  addpd zero_b(%rip), %xmm0
  movups %xmm0, 96(%rsi)
  stmxcsr 112(%rsi)

  ldmxcsr rn(%rip)
  movapd denormal_a(%rip), %xmm0
  addpd denormal_b(%rip), %xmm0
  movups %xmm0, 128(%rsi)
  stmxcsr 144(%rsi)

  ldmxcsr rn(%rip)
  movapd underflow_a(%rip), %xmm0
  mulpd underflow_b(%rip), %xmm0
  movups %xmm0, 160(%rsi)
  stmxcsr 176(%rsi)

  ldmxcsr rn_no_pe(%rip)
  movapd round_a(%rip), %xmm0
  addpd round_b(%rip), %xmm0
  movups %xmm0, 192(%rsi)
  stmxcsr 208(%rsi)

  ldmxcsr up(%rip)
  movapd round_a(%rip), %xmm0
  addpd round_b(%rip), %xmm0
  movups %xmm0, 224(%rsi)
  stmxcsr 240(%rsi)

  mov $1, %eax
  mov $1, %edi
  lea out(%rip), %rsi
  mov $256, %edx
  syscall
  cmp $256, %rax
  jne .Lfail
  xor %edi, %edi
  mov $60, %eax
  syscall
.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
.balign 16
add_a:      .quad 0xc000000000000000, 0x4010000000000000
add_b:      .quad 0x3ff0000000000000, 0xc000000000000000
sub_a:      .quad 0x4014000000000000, 0xc020000000000000
sub_b:      .quad 0x4000000000000000, 0xc008000000000000
mul_a:      .quad 0xbff8000000000000, 0x4008000000000000
mul_b:      .quad 0x4000000000000000, 0xc010000000000000
zero_a:     .quad 0, 0x4000000000000000
zero_b:     .quad 0x3ff0000000000000, 0x4008000000000000
denormal_a: .quad 1, 0x3ff0000000000000
denormal_b: .quad 1, 0x3ff0000000000000
underflow_a:.quad 0x0010000000000000, 0x3ff0000000000000
underflow_b:.quad 0x3fd3333333333333, 0x4000000000000000
round_a:    .quad 0x3ff0000000000000, 0x4000000000000000
round_b:    .quad 0x3ca0000000000000, 0x3cb0000000000000
rn:         .long 0x1fa0
rn_no_pe:   .long 0x1f80
up:         .long 0x5fa0

.bss
.balign 16
out: .zero 256
.section .note.GNU-stack,"",@progbits
