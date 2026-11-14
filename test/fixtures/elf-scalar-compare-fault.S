# SPDX-License-Identifier: MIT
# Build and run on x86-64 with AVX:
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-compare-fault.S -o /tmp/elf-scalar-compare-fault && /tmp/elf-scalar-compare-fault
.text
.global _start

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_SSE predicate, lhs, rhs, flags
  ldmxcsr mxcsr_clean(%rip)
  movl \lhs(%rip), %eax
  movd %eax, %xmm0
  movl \rhs(%rip), %ecx
  movd %ecx, %xmm1
  cmpss $\predicate, %xmm1, %xmm0
  CHECK_FLAGS \flags
.endm

.macro CHECK_AVX predicate, lhs, rhs, flags
  ldmxcsr mxcsr_clean(%rip)
  movl \lhs(%rip), %eax
  movd %eax, %xmm0
  movl \rhs(%rip), %ecx
  movd %ecx, %xmm1
  vcmpss $\predicate, %xmm1, %xmm0, %xmm2
  CHECK_FLAGS \flags
.endm

_start:
  # Legacy CMPSS predicates: quiet forms signal only for sNaN, while the two
  # signaling ordered predicates signal for either qNaN or sNaN.
  CHECK_SSE 0, f32_qnan, f32_one, 0
  CHECK_SSE 0, f32_snan, f32_one, 1
  CHECK_SSE 1, f32_qnan, f32_one, 1
  CHECK_SSE 1, f32_snan, f32_one, 1
  CHECK_SSE 2, f32_qnan, f32_one, 1
  CHECK_SSE 3, f32_qnan, f32_one, 0
  CHECK_SSE 3, f32_snan, f32_one, 1
  CHECK_SSE 4, f32_qnan, f32_one, 0
  CHECK_SSE 4, f32_snan, f32_one, 1
  CHECK_SSE 7, f32_qnan, f32_one, 0
  CHECK_SSE 7, f32_snan, f32_one, 1

  # VEX 5-bit predicate encodings retain the signaling bit lost by the old IR.
  CHECK_AVX 0, f32_qnan, f32_one, 0
  CHECK_AVX 16, f32_qnan, f32_one, 1
  CHECK_AVX 1, f32_qnan, f32_one, 1
  CHECK_AVX 17, f32_qnan, f32_one, 0
  CHECK_AVX 3, f32_qnan, f32_one, 0
  CHECK_AVX 19, f32_qnan, f32_one, 1
  CHECK_AVX 4, f32_qnan, f32_one, 0
  CHECK_AVX 20, f32_qnan, f32_one, 1
  CHECK_AVX 7, f32_qnan, f32_one, 0
  CHECK_AVX 23, f32_qnan, f32_one, 1

  # DAZ controls subnormal comparisons and suppresses DE; without DAZ an
  # ordered comparison with a denormal input sets DE. NaN suppresses DE.
  ldmxcsr mxcsr_clean(%rip)
  movl f32_tiny(%rip), %eax
  movd %eax, %xmm0
  movl f32_zero(%rip), %ecx
  movd %ecx, %xmm1
  cmpss $0, %xmm1, %xmm0
  movd %xmm0, %eax
  testl %eax, %eax
  jne .Lfail
  CHECK_FLAGS 2

  ldmxcsr mxcsr_daz(%rip)
  movl f32_tiny(%rip), %eax
  movd %eax, %xmm0
  movl f32_zero(%rip), %ecx
  movd %ecx, %xmm1
  cmpss $0, %xmm1, %xmm0
  movd %xmm0, %eax
  cmpl $-1, %eax
  jne .Lfail
  CHECK_FLAGS 0

  CHECK_SSE 0, f32_qnan, f32_tiny, 0

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 4
f32_zero:
  .long 0x00000000
f32_one:
  .long 0x3f800000
f32_tiny:
  .long 0x00000001
f32_qnan:
  .long 0x7fc12345
f32_snan:
  .long 0x7f812345

.balign 4
mxcsr_clean:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
