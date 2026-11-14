# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movups source_ps(%rip), %xmm0
  cvtps2pd %xmm0, %xmm1
  movups %xmm1, result_ps2pd(%rip)
  movabs $0x3ff8000000000000, %rax
  cmp %rax, result_ps2pd(%rip)
  jne fail
  movabs $0xc004000000000000, %rax
  cmp %rax, result_ps2pd+8(%rip)
  jne fail

  movupd source_pd(%rip), %xmm2
  cvtpd2ps %xmm2, %xmm3
  movups %xmm3, result_pd2ps(%rip)
  cmpl $0x3f800000, result_pd2ps(%rip)
  jne fail
  cmpl $0xc0200000, result_pd2ps+4(%rip)
  jne fail
  cmpq $0, result_pd2ps+8(%rip)
  jne fail

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.data
.balign 16
source_ps:
  .long 0x3fc00000, 0xc0200000, 0x7f800000, 0x7fc00001
source_pd:
  .quad 0x3ff0000010000000, 0xc004000000000000
result_ps2pd:
  .zero 16
result_pd2ps:
  .zero 16
.section .note.GNU-stack,"",@progbits
