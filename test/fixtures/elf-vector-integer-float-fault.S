# SPDX-License-Identifier: MIT
# Build and run the masked PE and old-sticky checks on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-integer-float-fault.S \
#   -o /tmp/elf-vector-integer-float-fault && /tmp/elf-vector-integer-float-fault
# Define TEST_UNMASKED_PE to build a native reference expected to terminate
# with SIGFPE on the inexact CVTDQ2PS.

#if defined(TEST_UNMASKED_PE)
#define MXCSR_VALUE 0x00000f80 // All exceptions masked except precision.
#else
#define MXCSR_VALUE 0x00001f80
#endif

.text
.global _start
_start:
  ldmxcsr mxcsr_mode(%rip)
#if defined(TEST_UNMASKED_PE)
  movdqa inexact_i32(%rip), %xmm0
.global cvtdq2ps_precision_unmasked
cvtdq2ps_precision_unmasked:
  cvtdq2ps %xmm0, %xmm0
  # Returning means the unmasked PE was missed.
  mov $1, %edi
  mov $60, %eax
  syscall
#else
  # The final lane is inexact, so the conversion must aggregate PE across
  # lanes before committing its vector result.
  movdqa inexact_i32(%rip), %xmm0
  cvtdq2ps %xmm0, %xmm0
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $0x20, %eax
  jne .Lfail
  movdqu %xmm0, converted(%rip)
  movdqa converted(%rip), %xmm1
  pcmpeqd expected_f32(%rip), %xmm1
  pmovmskb %xmm1, %eax
  cmpl $0xffff, %eax
  jne .Lfail

  # An old sticky PE with PE unmasked must not trigger a fault when this
  # instruction itself converts only exact values.
  ldmxcsr mxcsr_sticky_pe_unmasked(%rip)
  movdqa exact_i32(%rip), %xmm0
  cvtdq2ps %xmm0, %xmm0
  stmxcsr mxcsr_result(%rip)
  testl $0x20, mxcsr_result(%rip)
  jz .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall
#endif

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
.balign 16
mxcsr_mode: .long MXCSR_VALUE
mxcsr_sticky_pe_unmasked: .long 0x00000fa0
.balign 16
inexact_i32: .long 1, 2, 3, 16777217
.balign 16
exact_i32: .long 1, 2, 3, 4
.balign 16
expected_f32: .long 0x3f800000, 0x40000000, 0x40400000, 0x4b800000

.section .data
.balign 16
mxcsr_result: .long 0
.balign 16
converted: .zero 16

.section .note.GNU-stack,"",@progbits
