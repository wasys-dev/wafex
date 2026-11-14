# SPDX-License-Identifier: MIT
# Exercise packed VROUNDPS invalid-over-precision priority with unmasked IE.
# Build natively (expected SIGFPE); -DTEST_OLD_PE=1 preloads sticky PE.
# clang --target=x86_64-unknown-linux-gnu -mavx -msse4.1 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-round-fault.S \
#   -o /tmp/elf-vector-float-round-fault

.section .rodata
.balign 16
packed_snan_and_fraction:
  .long 0x7f812345, 0x3fc00000, 0x7fc54321, 0x40000000

# IE is unmasked and PE is masked. The source also has a fractional lane,
# which must not supersede an unmasked invalid exception.
#define MXCSR_INVALID_UNMASKED 0x00001f00
#define MXCSR_INVALID_UNMASKED_OLD_PE 0x00001f20

.section .text
.global _start
.type _start,@function
_start:
#if defined(TEST_OLD_PE) && TEST_OLD_PE
  movl $MXCSR_INVALID_UNMASKED_OLD_PE, mxcsr_value(%rip)
#else
  movl $MXCSR_INVALID_UNMASKED, mxcsr_value(%rip)
#endif
  ldmxcsr mxcsr_value(%rip)
  vmovdqu packed_snan_and_fraction(%rip), %xmm2
.global packed_round_invalid_fault
packed_round_invalid_fault:
  vroundps $4, %xmm2, %xmm0

  # Reaching this point means the invalid exception was missed.
  movl $1, %edi
  movl $60, %eax
  syscall
.size _start, .-_start

.section .data
.balign 4
mxcsr_value:
  .long 0

.section .note.GNU-stack,"",@progbits
