# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -mavx2 -mavxvnniint16 -nostdlib -no-pie -Wl,--build-id=none \
#     test/fixtures/elf-vector-dot-word.S -o /tmp/elf-vector-dot-word
#
# VPDPWUUDS is the real x86 producer for the 128-bit VUAdALP i32-to-i64 path.
# It exercises both low/high i32 pair sums, 64-bit accumulation, saturation
# back to dwords, and accumulator/source aliasing.

.global _start
.type _start,@function

.section .data
.p2align 4
accumulator:
  .long 5, 0xfffffff0, 7, 0
source_a:
  .word 1, 2, 0xffff, 0xffff, 100, 3, 0xffff, 0xffff
source_b:
  .word 3, 4, 0xffff, 0xffff, 200, 4, 0xffff, 0xffff
expected:
  .long 16, 0xffffffff, 20019, 0xffffffff

alias_a:
  .word 1, 2, 3, 4, 5, 6, 7, 8
alias_b:
  .word 2, 3, 4, 5, 6, 7, 8, 9
alias_expected:
  .long 0x00020009, 0x00040023, 0x0006004d, 0x00080087

.section .text
_start:
  vmovdqa accumulator(%rip), %xmm0
  vmovdqa source_a(%rip), %xmm1
  vmovdqa source_b(%rip), %xmm2
  {vex} vpdpwuuds %xmm2, %xmm1, %xmm0
  pcmpeqd expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # The accumulator register also supplies source_a; all old lanes must be
  # read before the destination is written.
  vmovdqa alias_a(%rip), %xmm0
  vmovdqa alias_b(%rip), %xmm1
  {vex} vpdpwuuds %xmm1, %xmm0, %xmm0
  pcmpeqd alias_expected(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
