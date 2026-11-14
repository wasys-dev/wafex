# SPDX-License-Identifier: MIT
# Build with -DCONVERSION_FAULT_CASE=0..4 and inspect fault_site with nm.
# Case 0 raises invalid through CVTT, case 1 precision through CVTT,
# and case 2 precision through the MXCSR-rounded CVT path.
# Case 3 is exact with an old sticky PE bit and an unmasked precision exception.
# Case 4 raises precision with old unmasked IE, affecting Linux si_code.
#ifndef CONVERSION_FAULT_CASE
#define CONVERSION_FAULT_CASE 0
#endif
.text
.global _start
.global fault_site
_start:
  ldmxcsr control(%rip)
  movsd input(%rip), %xmm0
  movabsq $0x123456789abcdef0, %rax
fault_site:
#if CONVERSION_FAULT_CASE == 2
  cvtsd2si %xmm0, %rax
#else
  cvttsd2si %xmm0, %rax
#endif
#if CONVERSION_FAULT_CASE == 3
  cmp $1, %rax
  jne .Lfail
  xor %edi, %edi
  mov $60, %eax
  syscall
#endif
.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall
.data
.balign 8
input:
#if CONVERSION_FAULT_CASE == 0
  .quad 0x7ff8000000000000
#elif CONVERSION_FAULT_CASE == 3
  .quad 0x3ff0000000000000
#else
  .quad 0x3ffc000000000000
#endif
control:
#if CONVERSION_FAULT_CASE == 0
  .long 0x00001f00
#elif CONVERSION_FAULT_CASE == 3
  .long 0x00000fa0
#elif CONVERSION_FAULT_CASE == 4
  .long 0x00000f01
#else
  .long 0x00000f80
#endif
.section .note.GNU-stack,"",@progbits
