# SPDX-License-Identifier: MIT
# Native SQRTPS/SQRTPD oracle. Each 32-byte record is 16 result bytes,
# MXCSR-after at +16, and 12 padding bytes. Records: f32/f64 normal, zero,
# negative, denormal, round-up, then f32 with PE clear.
.global _start
.text
_start:
  lea out(%rip), %rsi

  ldmxcsr rn(%rip)
  movaps f32_normal(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movups %xmm0, 0(%rsi)
  stmxcsr 16(%rsi)

  ldmxcsr rn(%rip)
  movapd f64_normal(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movups %xmm0, 32(%rsi)
  stmxcsr 48(%rsi)

  ldmxcsr rn(%rip)
  movaps f32_zero(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movups %xmm0, 64(%rsi)
  stmxcsr 80(%rsi)

  ldmxcsr rn(%rip)
  movapd f64_zero(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movups %xmm0, 96(%rsi)
  stmxcsr 112(%rsi)

  ldmxcsr rn(%rip)
  movaps f32_negative(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movups %xmm0, 128(%rsi)
  stmxcsr 144(%rsi)

  ldmxcsr rn(%rip)
  movapd f64_negative(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movups %xmm0, 160(%rsi)
  stmxcsr 176(%rsi)

  ldmxcsr rn(%rip)
  movaps f32_denormal(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movups %xmm0, 192(%rsi)
  stmxcsr 208(%rsi)

  ldmxcsr rn(%rip)
  movapd f64_denormal(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movups %xmm0, 224(%rsi)
  stmxcsr 240(%rsi)

  ldmxcsr up(%rip)
  movaps f32_normal(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movups %xmm0, 256(%rsi)
  stmxcsr 272(%rsi)

  ldmxcsr up(%rip)
  movapd f64_normal(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movups %xmm0, 288(%rsi)
  stmxcsr 304(%rsi)

  ldmxcsr clear(%rip)
  sqrtps f32_normal(%rip), %xmm0
  movups %xmm0, 320(%rsi)
  stmxcsr 336(%rsi)

  mov $1, %eax
  mov $1, %edi
  lea out(%rip), %rsi
  mov $352, %edx
  syscall
  cmp $352, %rax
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
f32_normal:   .float 2.0, 4.0, 9.0, 16.0
f64_normal:   .double 3.0, 4.0
f32_zero:     .float 0.0, 1.0, 4.0, 16.0
f64_zero:     .double 0.0, 1.0
f32_negative: .float -1.0, 4.0, 9.0, 16.0
f64_negative: .double -1.0, 4.0
f32_denormal: .long 1, 0x3f800000, 0x40800000, 0x41800000
f64_denormal: .quad 1, 0x3ff0000000000000
rn: .long 0x1fa0
clear: .long 0x1f80
up: .long 0x5fa0

.bss
.balign 16
out: .zero 352
.section .note.GNU-stack,"",@progbits
