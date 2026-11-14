# SPDX-License-Identifier: MIT
# Exercise an unmasked scalar MINSS MXCSR exception. By default this tests IE;
# build with -DTEST_DENORMAL=1 to test unmasked DE instead.
# Build natively (the expected result is SIGFPE):
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-minmax-fault.S \
#   -o /tmp/elf-scalar-minmax-invalid-fault
# clang --target=x86_64-unknown-linux-gnu -mavx -DTEST_DENORMAL=1 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-minmax-fault.S \
#   -o /tmp/elf-scalar-minmax-denormal-fault

.section .rodata
.balign 16
source1_nan:
  .long 0x7fc12345, 0x11223344, 0x55667788, 0x99aabbcc
source2_one:
  .long 0x3f800000, 0xaabbccdd, 0x10203040, 0x50607080
source1_denormal:
  .long 0x00000001, 0x11223344, 0x55667788, 0x99aabbcc

mxcsr_invalid_unmasked:
  .long 0x00001f00 # All exceptions masked except invalid.
mxcsr_denormal_unmasked:
  .long 0x00001e80 # All exceptions masked except denormal operand.

.section .text
.global _start
.type _start,@function
_start:
#if defined(TEST_DENORMAL) && TEST_DENORMAL
  ldmxcsr mxcsr_denormal_unmasked(%rip)
  movdqu source1_denormal(%rip), %xmm1
  movdqu source2_one(%rip), %xmm2
.global scalar_minmax_denormal_fault
scalar_minmax_denormal_fault:
  vminss %xmm2, %xmm1, %xmm0
#else
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu source2_one(%rip), %xmm1
  movdqu source1_nan(%rip), %xmm2
.global scalar_minmax_invalid_fault
scalar_minmax_invalid_fault:
  vminss %xmm2, %xmm1, %xmm0
#endif

  # Reaching this point means the unmasked exception was missed.
  movl $1, %edi
  movl $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
