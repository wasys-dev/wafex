// SPDX-License-Identifier: MIT
// Compare every lane and the entire MXCSR with native x86-64. Start with PE
// already set to exercise both sides of the packed arithmetic guard.
.global _start
.text
_start:
  lea out(%rip), %rsi
  ldmxcsr rn(%rip)
  movaps a(%rip), %xmm0
  addps b(%rip), %xmm0
  mulps %xmm0, %xmm0
  subps a(%rip), %xmm0
  movups %xmm0, (%rsi)
  stmxcsr 16(%rsi)

  // One overflowing lane and one tiny product require new exception flags.
  movaps extreme(%rip), %xmm1
  mulps scale(%rip), %xmm1
  movups %xmm1, 20(%rsi)
  stmxcsr 36(%rsi)

  // Mixed denormal, signaling NaN, zero and infinity.
  ldmxcsr rn(%rip)
  movaps special(%rip), %xmm2
  addps a(%rip), %xmm2
  movups %xmm2, 40(%rsi)
  stmxcsr 56(%rsi)

  ldmxcsr up(%rip)
  movaps a(%rip), %xmm3
  addps delta(%rip), %xmm3
  movups %xmm3, 60(%rsi)
  stmxcsr 76(%rsi)

  mov $1, %edi
  mov $1, %eax
  mov $80, %edx
  syscall
  xor %edi, %edi
  mov $60, %eax
  syscall
.section .rodata
.balign 16
a: .float 1.0,2.0,3.0,4.0
b: .float 0.25,-0.5,1.5,0.125
extreme: .long 0x7f7fffff,0x00800001,0x40000000,0x40800000
scale: .float 2.0,0.5,3.0,4.0
special: .long 1,0x7f800001,0,0x7f800000
delta: .long 0x33800000,0x33800000,0x33800000,0x33800000
rn: .long 0x1fa0
up: .long 0x5fa0
.bss
.balign 16
out: .zero 80
.section .note.GNU-stack,"",@progbits
