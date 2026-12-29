# SPDX-License-Identifier: MIT
# Native x86-64 oracle for scalar SSE result and MXCSR behavior.
# Build: clang -nostdlib -static -Wl,--build-id=none -s \
#          elf-native-scalar-fp-check.S -o /tmp/elf-native-scalar-fp-check

.macro RESET_MXCSR value
  ldmxcsr \value(%rip)
.endm

.macro CHECK_MXCSR value
  stmxcsr mxcsr_seen(%rip)
  cmpl $\value, mxcsr_seen(%rip)
  je 1f
  mov mxcsr_seen(%rip), %edi
  and $255, %edi
  jmp .Lfail
1:
.endm

.macro CHECK_XMM expected
  movaps \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  je 1f
  mov $127, %edi
  jmp .Lfail
1:
.endm

.global _start
.text
_start:
  # PE starts clear. A tie-to-even ADDSS sets it; all upper lanes stay from A.
  RESET_MXCSR rn_clear
  movaps f32_add_a(%rip), %xmm0
  movaps f32_add_b(%rip), %xmm1
  addss %xmm1, %xmm0
  CHECK_MXCSR 0x1fa0
  CHECK_XMM f32_add_expected

  # ADDSD has the same PE behavior and preserves the upper 64 bits.
  RESET_MXCSR rn_clear
  movapd f64_add_a(%rip), %xmm0
  movapd f64_add_b(%rip), %xmm1
  addsd %xmm1, %xmm0
  CHECK_MXCSR 0x1fa0
  CHECK_XMM f64_add_expected

  # Exact zero add does not set any status bit.
  RESET_MXCSR rn_clear
  movaps f32_zero_a(%rip), %xmm0
  movaps f32_zero_b(%rip), %xmm1
  addss %xmm1, %xmm0
  CHECK_MXCSR 0x1f80

  # Exact subnormal input sets DE; no inexact/underflow result is introduced.
  RESET_MXCSR rn_clear
  movaps f32_denormal_a(%rip), %xmm0
  movaps f32_denormal_b(%rip), %xmm1
  addss %xmm1, %xmm0
  CHECK_MXCSR 0x1f82
  CHECK_XMM f32_denormal_expected

  # Overflow sets OE|PE.
  RESET_MXCSR rn_clear
  movaps f32_overflow_a(%rip), %xmm0
  movaps f32_overflow_b(%rip), %xmm1
  mulss %xmm1, %xmm0
  CHECK_MXCSR 0x1fa8

  # Underflow to a nonzero subnormal sets UE|PE.
  RESET_MXCSR rn_clear
  movapd f64_underflow_a(%rip), %xmm0
  movapd f64_underflow_b(%rip), %xmm1
  mulsd %xmm1, %xmm0
  CHECK_MXCSR 0x1fb0

  # A normal-input product rounded to zero still sets UE|PE.
  RESET_MXCSR rn_clear
  movapd f64_round_zero_a(%rip), %xmm0
  movapd f64_round_zero_b(%rip), %xmm1
  mulsd %xmm1, %xmm0
  CHECK_MXCSR 0x1fb0
  CHECK_XMM f64_zero_expected

  # INF-INF sets IE; division by zero sets ZE.
  RESET_MXCSR rn_clear
  movaps f32_invalid_a(%rip), %xmm0
  movaps f32_invalid_b(%rip), %xmm1
  subss %xmm1, %xmm0
  CHECK_MXCSR 0x1f81

  RESET_MXCSR rn_clear
  movaps f32_divzero_a(%rip), %xmm0
  movaps f32_divzero_b(%rip), %xmm1
  divss %xmm1, %xmm0
  CHECK_MXCSR 0x1f84

  # Round-up changes the result and still commits PE when it started clear.
  RESET_MXCSR up_clear
  movapd f64_round_up_a(%rip), %xmm0
  movapd f64_round_up_b(%rip), %xmm1
  addsd %xmm1, %xmm0
  CHECK_MXCSR 0x5fa0
  CHECK_XMM f64_round_up_expected

  # The result is discarded, but the architectural MXCSR flag remains visible.
  RESET_MXCSR rn_clear
  movaps f32_add_a(%rip), %xmm0
  movaps f32_add_b(%rip), %xmm1
  addss %xmm1, %xmm0
  pxor %xmm0, %xmm0
  CHECK_MXCSR 0x1fa0

  mov $1, %eax
  mov $1, %edi
  lea .Lpass(%rip), %rsi
  mov $(.Lpass_end-.Lpass), %edx
  syscall
  cmp $(.Lpass_end-.Lpass), %rax
  je 1f
  mov $126, %edi
  jmp .Lfail
1:
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $60, %eax
  syscall

.section .rodata
.balign 16
rn_clear: .long 0x1f80
up_clear: .long 0x5f80
.balign 16
f32_add_a: .long 0x3f800000, 0x40a00000, 0xc0400000, 0x40400000
f32_add_b: .long 0x33000000, 0, 0, 0
f32_add_expected: .long 0x3f800000, 0x40a00000, 0xc0400000, 0x40400000
f64_add_a: .quad 0x3ff0000000000000, 0x401a000000000000
f64_add_b: .quad 0x3c90000000000000, 0
f64_add_expected: .quad 0x3ff0000000000000, 0x401a000000000000
f32_zero_a: .long 0, 0x40a00000, 0xc0400000, 0x40400000
f32_zero_b: .long 0x3f800000, 0, 0, 0
f32_denormal_a: .long 1, 0x40a00000, 0xc0400000, 0x40400000
f32_denormal_b: .long 0, 0, 0, 0
f32_denormal_expected: .long 1, 0x40a00000, 0xc0400000, 0x40400000
f32_overflow_a: .long 0x7f7fffff, 0x40a00000, 0xc0400000, 0x40400000
f32_overflow_b: .long 0x40000000, 0, 0, 0
f64_underflow_a: .quad 0x0010000000000000, 0x401a000000000000
f64_underflow_b: .quad 0x3fd999999999999a, 0
f64_round_zero_a: .quad 0x0010000000000000, 0x401a000000000000
f64_round_zero_b: .quad 0x3ca0000000000000, 0
f64_zero_expected: .quad 0, 0x401a000000000000
f32_invalid_a: .long 0x7f800000, 0x40a00000, 0xc0400000, 0x40400000
f32_invalid_b: .long 0x7f800000, 0, 0, 0
f32_divzero_a: .long 0x3f800000, 0x40a00000, 0xc0400000, 0x40400000
f32_divzero_b: .long 0, 0, 0, 0
f64_round_up_a: .quad 0x3ff0000000000000, 0x401a000000000000
f64_round_up_b: .quad 0x3c90000000000000, 0
f64_round_up_expected: .quad 0x3ff0000000000001, 0x401a000000000000
.Lpass: .ascii "SCALAR_FP_CHECK_OK\n"
.Lpass_end:

.bss
.balign 4
mxcsr_seen: .zero 4
.section .note.GNU-stack,"",@progbits
