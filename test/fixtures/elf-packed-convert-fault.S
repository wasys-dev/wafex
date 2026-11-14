# SPDX-License-Identifier: MIT
# Verify unmasked packed conversion exceptions are delivered before the
# destination is committed. Build with PACKED_CONVERT_FAULT_CASE=0..6:
#   0 CVTTPS2DQ invalid, 1 CVTPS2DQ precision, 2 CVTPD2DQ invalid,
#   3 CVTTPD2DQ invalid, 4 old sticky PE must not fault, 5 old sticky IE must
#   not fault, 6 IE+PE priority (the fault MXCSR should contain IE only).
#   Fault cases should use run-elf's --expect-fault option; case 6 also checks
#   XMM0 with --expect-fault-xmm0=0x40800000404000007fc123453fc00000.
# Example native build:
# clang --target=x86_64-unknown-linux-gnu -msse2 -DPACKED_CONVERT_FAULT_CASE=0 \
#   -nostdlib -static -Wl,--build-id=none test/fixtures/elf-packed-convert-fault.S \
#   -o /tmp/elf-packed-convert-fault

#ifndef PACKED_CONVERT_FAULT_CASE
#define PACKED_CONVERT_FAULT_CASE 0
#endif

.section .rodata
.balign 16
f32_invalid_source:
  .long 0x3fc00000, 0x7fc12345, 0x40400000, 0x40800000 # 1.5, qNaN, 3, 4
f32_fractional_source:
  .long 0x3fc00000, 0xc0100000, 0x40400000, 0x40800000 # 1.5, -2.25, 3, 4
f32_exact_source:
  .long 0x3f800000, 0xc0000000, 0x40400000, 0x40800000 # 1, -2, 3, 4
f32_exact_result:
  .long 1, -2, 3, 4

f64_invalid_source:
  .double 2147483648.5
  .quad 0x7ff8000000000001
f64_exact_source:
  .double 1.0, -2.0
f64_exact_result:
  .long 1, -2, 0, 0

mxcsr_invalid_unmasked:
  .long 0x00001f00 # IM=0, all other exceptions masked.
mxcsr_precision_unmasked:
  .long 0x00000f80 # PM=0, all other exceptions masked.
mxcsr_sticky_pe_precision_unmasked:
  .long 0x00000fa0 # Old PE is sticky and PM=0; exact current work must pass.
mxcsr_sticky_ie_invalid_unmasked:
  .long 0x00001f01 # Old IE is sticky and IM=0; exact current work must pass.

.section .text
.global _start
.type _start,@function
_start:
#if PACKED_CONVERT_FAULT_CASE == 0
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu f32_invalid_source(%rip), %xmm0
.global packed_convert_fault_site
packed_convert_fault_site:
  cvttps2dq %xmm0, %xmm0
  jmp .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 1
  ldmxcsr mxcsr_precision_unmasked(%rip)
  movdqu f32_fractional_source(%rip), %xmm0
.global packed_convert_fault_site
packed_convert_fault_site:
  cvtps2dq %xmm0, %xmm0
  jmp .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 2
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu f64_invalid_source(%rip), %xmm0
.global packed_convert_fault_site
packed_convert_fault_site:
  cvtpd2dq %xmm0, %xmm0
  jmp .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 3
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu f64_invalid_source(%rip), %xmm0
.global packed_convert_fault_site
packed_convert_fault_site:
  cvttpd2dq %xmm0, %xmm0
  jmp .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 4
  ldmxcsr mxcsr_sticky_pe_precision_unmasked(%rip)
  movdqu f32_exact_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm0
  movdqu f32_exact_result(%rip), %xmm1
  pcmpeqd %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 5
  ldmxcsr mxcsr_sticky_ie_invalid_unmasked(%rip)
  movdqu f32_exact_source(%rip), %xmm0
  cvttps2dq %xmm0, %xmm0
  movdqu f32_exact_result(%rip), %xmm1
  pcmpeqd %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lunexpected_success
#elif PACKED_CONVERT_FAULT_CASE == 6
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu f32_invalid_source(%rip), %xmm0
.global packed_convert_fault_site
packed_convert_fault_site:
  cvtps2dq %xmm0, %xmm0
  jmp .Lunexpected_success
#else
#error PACKED_CONVERT_FAULT_CASE must be in 0..6
#endif

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lunexpected_success:
  mov $1, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
