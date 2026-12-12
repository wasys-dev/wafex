// SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 4
msg1_src1:
  .long 0x243f6a88, 0x85a308d3, 0x13198a2e, 0x03707344
msg1_src2:
  .long 0xa4093822, 0x299f31d0, 0x082efa98, 0xec4e6c89
msg2_src1:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
msg2_src2:
  .long 0x99999999, 0xaaaaaaaa, 0x55555555, 0x66666666
round_cdgh:
  .long 0x10203040, 0x50607080, 0x90a0b0c0, 0xd0e0f000
round_abef:
  .long 0x11111111, 0x22222222, 0x33333333, 0x44444444
round_key:
  .long 0x55555555, 0x66666666, 0x77777777, 0x88888888
result_msg1: .zero 16
result_msg2: .zero 16
result_round: .zero 16

.section .text
_start:
  movdqa msg1_src1(%rip), %xmm1
  movdqa msg1_src2(%rip), %xmm2
  sha256msg1 %xmm2, %xmm1
  movdqa %xmm1, result_msg1(%rip)

  movdqa msg2_src1(%rip), %xmm1
  movdqa msg2_src2(%rip), %xmm2
  sha256msg2 %xmm2, %xmm1
  movdqa %xmm1, result_msg2(%rip)

  movdqa round_cdgh(%rip), %xmm1
  movdqa round_abef(%rip), %xmm2
  movdqa round_key(%rip), %xmm0
  sha256rnds2 %xmm2, %xmm1
  movdqa %xmm1, result_round(%rip)

  cmpl $0x99cb30eb, result_msg1+0(%rip)
  jne fail
  cmpl $0xc2718f6a, result_msg1+4(%rip)
  jne fail
  cmpl $0xa7d37880, result_msg1+8(%rip)
  jne fail
  cmpl $0x23320fba, result_msg1+12(%rip)
  jne fail

  cmpl $0x11266666, result_msg2+0(%rip)
  jne fail
  cmpl $0x22088888, result_msg2+4(%rip)
  jne fail
  cmpl $0x332eb661, result_msg2+8(%rip)
  jne fail
  cmpl $0x99a1dbab, result_msg2+12(%rip)
  jne fail

  cmpl $0x243464b2, result_round+0(%rip)
  jne fail
  cmpl $0xfdaf0615, result_round+4(%rip)
  jne fail
  cmpl $0x06164614, result_round+8(%rip)
  jne fail
  cmpl $0x9b224d58, result_round+12(%rip)
  jne fail

  // The destination can also supply both round keys through implicit XMM0.
  // Both keys must be consumed before the result overwrites the register.
  movdqa round_key(%rip), %xmm0
  movdqa %xmm0, %xmm1
  sha256rnds2 round_abef(%rip), %xmm1
  sha256rnds2 %xmm2, %xmm0
  pcmpeqd %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
