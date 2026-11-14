# SPDX-License-Identifier: MIT
# Build and run with SSE4.1 and AVX support:
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-blend-imm.S \
#   -o /tmp/elf-vector-blend-imm && /tmp/elf-vector-blend-imm
.text
.global _start

.macro CHECK_XMM expected
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

_start:
  # Legacy BLENDPS: choose RHS in lanes 1 and 3.
  movdqu f32_lhs(%rip), %xmm0
  movdqu f32_rhs(%rip), %xmm1
  blendps $0b1010, %xmm1, %xmm0
  CHECK_XMM f32_blend_legacy

  # VEX BLENDPS uses the same lane selector and preserves the inactive lanes.
  vmovdqu f32_lhs(%rip), %xmm0
  vmovdqu f32_rhs(%rip), %xmm1
  vblendps $0b0101, %xmm1, %xmm0, %xmm0
  CHECK_XMM f32_blend_vex

  # BLENDPD selects one qword; exercise a destination tied to its second source.
  movdqu f64_lhs(%rip), %xmm0
  movdqu f64_rhs(%rip), %xmm1
  blendpd $0b10, %xmm1, %xmm0
  CHECK_XMM f64_blend_legacy

  # VEX form with destination tied to src2.
  vmovdqu f64_lhs(%rip), %xmm0
  vmovdqu f64_rhs(%rip), %xmm1
  vblendpd $0b10, %xmm0, %xmm1, %xmm0
  CHECK_XMM f64_blend_vex

  # PBLENDW and VPBLENDW exercise all eight 16-bit selector lanes.
  movdqu i16_lhs(%rip), %xmm0
  movdqu i16_rhs(%rip), %xmm1
  pblendw $0xa5, %xmm1, %xmm0
  CHECK_XMM i16_blend_legacy

  vmovdqu i16_lhs(%rip), %xmm0
  vmovdqu i16_rhs(%rip), %xmm1
  vpblendw $0x5a, %xmm1, %xmm0, %xmm0
  CHECK_XMM i16_blend_vex

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
f32_lhs:
  .long 0x01010101, 0x02020202, 0x03030303, 0x04040404
f32_rhs:
  .long 0x11111111, 0x12121212, 0x13131313, 0x14141414
f32_blend_legacy:
  .long 0x01010101, 0x12121212, 0x03030303, 0x14141414
f32_blend_vex:
  .long 0x11111111, 0x02020202, 0x13131313, 0x04040404

f64_lhs:
  .quad 0x0101010101010101, 0x0202020202020202
f64_rhs:
  .quad 0x1111111111111111, 0x1212121212121212
f64_blend_legacy:
  .quad 0x0101010101010101, 0x1212121212121212
f64_blend_vex:
  .quad 0x1111111111111111, 0x0202020202020202

i16_lhs:
  .word 0x0101, 0x0202, 0x0303, 0x0404, 0x0505, 0x0606, 0x0707, 0x0808
i16_rhs:
  .word 0x1111, 0x1212, 0x1313, 0x1414, 0x1515, 0x1616, 0x1717, 0x1818
i16_blend_legacy:
  .word 0x1111, 0x0202, 0x1313, 0x0404, 0x0505, 0x1616, 0x0707, 0x1818
i16_blend_vex:
  .word 0x0101, 0x1212, 0x0303, 0x1414, 0x1515, 0x0606, 0x1717, 0x0808

.section .note.GNU-stack,"",@progbits
