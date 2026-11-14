# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE4.1:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-round.S -o /tmp/elf-vector-float-round && /tmp/elf-vector-float-round
.text
.global _start

.macro CHECK_ROUNDPS mode, expected
  movdqu f32_source(%rip), %xmm0
  roundps $\mode, %xmm0, %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

.macro CHECK_ROUNDPD mode, expected
  movdqu f64_source(%rip), %xmm0
  roundpd $\mode, %xmm0, %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

_start:
  # Round-to-nearest-even, including ties on both sides of zero.
  CHECK_ROUNDPS 0x8, f32_nearest
  CHECK_ROUNDPD 0x8, f64_nearest

  # Explicit downward, upward, and toward-zero modes.
  CHECK_ROUNDPS 0x9, f32_down
  CHECK_ROUNDPS 0xa, f32_up
  CHECK_ROUNDPS 0xb, f32_zero
  CHECK_ROUNDPD 0x9, f64_down
  CHECK_ROUNDPD 0xa, f64_up
  CHECK_ROUNDPD 0xb, f64_zero

  # RoundMode::Host follows MXCSR.RC rather than the immediate low bits.
  ldmxcsr mxcsr_down(%rip)
  CHECK_ROUNDPS 0xc, f32_down
  ldmxcsr mxcsr_up(%rip)
  CHECK_ROUNDPD 0xc, f64_up

  # Signed zero and infinities remain unchanged by nearest rounding.
  movdqu f32_special(%rip), %xmm0
  roundps $0x8, %xmm0, %xmm0
  movdqu f32_special(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
f32_source:
  .long 0x3fc00000, 0x40200000, 0xbfc00000, 0xc0200000
f32_nearest:
  .long 0x40000000, 0x40000000, 0xc0000000, 0xc0000000
f32_down:
  .long 0x3f800000, 0x40000000, 0xc0000000, 0xc0400000
f32_up:
  .long 0x40000000, 0x40400000, 0xbf800000, 0xc0000000
f32_zero:
  .long 0x3f800000, 0x40000000, 0xbf800000, 0xc0000000
f32_special:
  .long 0x00000000, 0x80000000, 0x7f800000, 0xff800000

f64_source:
  .quad 0x3ff8000000000000, 0xc004000000000000
f64_nearest:
  .quad 0x4000000000000000, 0xc000000000000000
f64_down:
  .quad 0x3ff0000000000000, 0xc008000000000000
f64_up:
  .quad 0x4000000000000000, 0xc000000000000000
f64_zero:
  .quad 0x3ff0000000000000, 0xc000000000000000

.balign 4
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80

.section .note.GNU-stack,"",@progbits
