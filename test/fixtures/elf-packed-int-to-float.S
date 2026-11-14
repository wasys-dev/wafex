# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movdqa source_i32(%rip), %xmm0
  cvtdq2ps %xmm0, %xmm0
  movdqu %xmm0, result(%rip)
  movdqu expected_f32(%rip), %xmm1
  pcmpeqb %xmm0, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne fail
  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
source_i32:
  .long 0x80000000, 0x7fffffff, 16777217, -16777219
expected_f32:
  .long 0xcf000000, 0x4f000000, 0x4b800000, 0xcb800002
result:
  .zero 16
.section .note.GNU-stack,"",@progbits
