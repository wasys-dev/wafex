# SPDX-License-Identifier: MIT
# A signaling packed CMPPS must deliver #XM before the destination is written.
# Native execution is expected to terminate with SIGFPE.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-compare-fault.S \
#   -o /tmp/elf-vector-float-compare-fault

.section .rodata
.balign 16
packed_compare_qnan:
  .long 0x7fc12345, 0x3f800000, 0x40000000, 0x40400000
packed_compare_zero:
  .long 0x00000000, 0x00000000, 0x00000000, 0x00000000
mxcsr_ie_unmasked:
  .long 0x00001f00

.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_ie_unmasked(%rip)
  movdqu packed_compare_qnan(%rip), %xmm0
  movdqu packed_compare_zero(%rip), %xmm1
.global packed_compare_invalid_fault
packed_compare_invalid_fault:
  cmpps $1, %xmm1, %xmm0

  # Reaching this point means the unmasked invalid exception was missed.
  movl $1, %edi
  movl $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
