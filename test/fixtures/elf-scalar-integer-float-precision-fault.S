# SPDX-License-Identifier: MIT
# Verify an unmasked CVTSI2SS precision exception reports #XM at the
# conversion instruction before the VEX destination is committed.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-integer-float-precision-fault.S \
#   -o /tmp/elf-scalar-integer-float-precision-fault

.section .rodata
.balign 4
mxcsr_precision_unmasked:
  .long 0x00000f80 # All SSE exceptions masked except precision (PM=0).

.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_precision_unmasked(%rip)
  movl $16777217, %eax # 2^24 + 1 is not exactly representable as f32.
  pxor %xmm2, %xmm2

.global scalar_precision_fault
scalar_precision_fault:
  vcvtsi2ss %eax, %xmm2, %xmm0

  # Reaching this point means the unmasked precision exception was missed.
  movl $1, %edi
  movl $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
