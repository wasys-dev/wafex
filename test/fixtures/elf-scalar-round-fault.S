# SPDX-License-Identifier: MIT
# Exercise unmasked ROUNDSS exceptions before the VEX destination is committed.
# By default this tests PE; build with -DTEST_INVALID=1 for an sNaN IE case.
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-round-fault.S \
#   -o /tmp/elf-scalar-round-precision-fault
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -mavx -DTEST_INVALID=1 \
#   -nostdlib -static -Wl,--build-id=none \
#   test/fixtures/elf-scalar-round-fault.S -o /tmp/elf-scalar-round-invalid-fault

.section .rodata
.balign 16
vector1:
  .long 0xdeadbeef, 0x11223344, 0x55667788, 0x99aabbcc
halfway:
  .long 0x3fc00000, 0xaabbccdd, 0x10203040, 0x50607080
signaling_nan:
  .long 0x7f812345, 0xaabbccdd, 0x10203040, 0x50607080

mxcsr_precision_unmasked:
  .long 0x00000f80 # All exceptions masked except precision.
mxcsr_invalid_unmasked:
  .long 0x00001f00 # All exceptions masked except invalid.

.section .text
.global _start
.type _start,@function
_start:
#if defined(TEST_INVALID) && TEST_INVALID
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu vector1(%rip), %xmm1
  movdqu signaling_nan(%rip), %xmm2
.global scalar_round_invalid_fault
scalar_round_invalid_fault:
  # Suppress PE but retain the independently unmasked sNaN invalid fault.
  vroundss $8, %xmm2, %xmm1, %xmm0
#else
  ldmxcsr mxcsr_precision_unmasked(%rip)
  movdqu vector1(%rip), %xmm1
  movdqu halfway(%rip), %xmm2
.global scalar_round_precision_fault
scalar_round_precision_fault:
  vroundss $0, %xmm2, %xmm1, %xmm0
#endif

  # Reaching this point means the unmasked exception was missed.
  movl $1, %edi
  movl $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
