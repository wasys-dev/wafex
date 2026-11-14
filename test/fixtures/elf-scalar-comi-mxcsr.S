# SPDX-License-Identifier: MIT
# Build and run the masked status/DAZ checks on x86-64 with AVX:
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-comi-mxcsr.S \
#   -o /tmp/elf-scalar-comi-mxcsr && /tmp/elf-scalar-comi-mxcsr
# Define TEST_UNMASKED_COMISS, TEST_UNMASKED_UCOMISS, or TEST_UNMASKED_DE to
# build a native reference expected to terminate with SIGFPE.

.text
.global _start

.macro CHECK_STATUS32 op, lhs, rhs, expected
  ldmxcsr mxcsr_clean(%rip)
  movl \lhs(%rip), %eax
  movd %eax, %xmm0
  movl \rhs(%rip), %ecx
  movd %ecx, %xmm1
  \op %xmm1, %xmm0
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_STATUS64 op, lhs, rhs, expected
  ldmxcsr mxcsr_clean(%rip)
  movq \lhs(%rip), %rax
  movq %rax, %xmm0
  movq \rhs(%rip), %rcx
  movq %rcx, %xmm1
  \op %xmm1, %xmm0
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_UNORDERED op, lhs, rhs
  ldmxcsr mxcsr_clean(%rip)
  movl \lhs(%rip), %eax
  movd %eax, %xmm0
  movl \rhs(%rip), %ecx
  movd %ecx, %xmm1
  \op %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x45, %rax
  jne .Lfail
.endm

_start:
#if defined(TEST_UNMASKED_COMISS)
  ldmxcsr mxcsr_ie_unmasked(%rip)
  movd f32_one(%rip), %xmm0
  movd f32_qnan(%rip), %xmm1
.global comiss_invalid_unmasked
comiss_invalid_unmasked:
  comiss %xmm1, %xmm0
#elif defined(TEST_UNMASKED_UCOMISS)
  ldmxcsr mxcsr_ie_unmasked(%rip)
  movd f32_one(%rip), %xmm0
  movd f32_snan(%rip), %xmm1
.global ucomiss_invalid_unmasked
ucomiss_invalid_unmasked:
  ucomiss %xmm1, %xmm0
#elif defined(TEST_UNMASKED_DE)
  ldmxcsr mxcsr_de_unmasked(%rip)
  movd f32_tiny(%rip), %xmm0
  pxor %xmm1, %xmm1
.global ucomiss_denormal_unmasked
ucomiss_denormal_unmasked:
  ucomiss %xmm1, %xmm0
#else
  # COMI signals on qNaN; UCOMI signals only on sNaN. This distinction is
  # preserved by the VEX entry path as well as the legacy decoder.
  CHECK_STATUS32 ucomiss, f32_qnan, f32_one, 0
  CHECK_STATUS32 comiss, f32_qnan, f32_one, 1
  CHECK_STATUS32 ucomiss, f32_snan, f32_one, 1
  CHECK_STATUS32 comiss, f32_snan, f32_one, 1
  CHECK_STATUS32 vucomiss, f32_qnan, f32_one, 0
  CHECK_STATUS32 vcomiss, f32_qnan, f32_one, 1
  CHECK_STATUS32 vucomiss, f32_snan, f32_one, 1
  CHECK_STATUS32 vcomiss, f32_snan, f32_one, 1

  # The same qNaN/sNaN rules apply to the double-precision forms.
  CHECK_STATUS64 ucomisd, f64_qnan, f64_one, 0
  CHECK_STATUS64 comisd, f64_qnan, f64_one, 1
  CHECK_STATUS64 ucomisd, f64_snan, f64_one, 1
  CHECK_STATUS64 comisd, f64_snan, f64_one, 1
  CHECK_STATUS64 vucomisd, f64_qnan, f64_one, 0
  CHECK_STATUS64 vcomisd, f64_qnan, f64_one, 1

  CHECK_UNORDERED ucomiss, f32_qnan, f32_one
  CHECK_UNORDERED comiss, f32_snan, f32_one
  CHECK_UNORDERED vucomiss, f32_qnan, f32_one
  CHECK_UNORDERED vcomiss, f32_qnan, f32_one

  # DAZ off reports DE for a denormal operand. DAZ on compares its signed zero
  # replacement and suppresses DE.
  ldmxcsr mxcsr_clean(%rip)
  movd f32_tiny(%rip), %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  stmxcsr mxcsr_result(%rip)
  testl $0x2, mxcsr_result(%rip)
  jz .Lfail

  ldmxcsr mxcsr_daz(%rip)
  movd f32_tiny(%rip), %xmm0
  pxor %xmm1, %xmm1
  ucomiss %xmm1, %xmm0
  pushfq
  popq %rax
  andq $0x45, %rax
  cmpq $0x40, %rax
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  testl $0x2, mxcsr_result(%rip)
  jnz .Lfail

  # A simultaneous NaN suppresses DE, while the opcode still determines IE.
  CHECK_STATUS32 ucomiss, f32_qnan, f32_tiny, 0
  CHECK_STATUS32 comiss, f32_qnan, f32_tiny, 1

  xor %edi, %edi
  mov $60, %eax
  syscall
#endif

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 4
f32_one: .long 0x3f800000
f32_tiny: .long 0x00000001
f32_qnan: .long 0x7fc12345
f32_snan: .long 0x7f812345
f64_one: .quad 0x3ff0000000000000
f64_qnan: .quad 0x7ff8123456789abc
f64_snan: .quad 0x7ff0123456789abc
mxcsr_clean: .long 0x00001f80
mxcsr_daz: .long 0x00001fc0
mxcsr_ie_unmasked: .long 0x00001f00
mxcsr_de_unmasked: .long 0x00001e80
mxcsr_result: .long 0

.section .note.GNU-stack,"",@progbits
