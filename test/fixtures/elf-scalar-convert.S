# SPDX-License-Identifier: MIT
# CVTSS2SD / CVTSD2SS scalar insert coverage. Nonzero upper lanes verify
# that the destination's untouched bytes are preserved by legacy SSE semantics.
.section .rodata
.balign 16
source_f32:
  .long 0x3fc00000, 0xdeadbeef, 0x01234567, 0x89abcdef
source_f64:
  .quad 0x4002000000000000, 0x76543210fedcba98
base_ss2sd:
  .quad 0xfeedfacecafebeef, 0x1122334455667788
base_sd2ss:
  .long 0xa1b2c3d4, 0x12345678, 0x9abcdef0, 0x0badc0de
.section .data
.balign 16
result_ss2sd:
  .zero 16
result_sd2ss:
  .zero 16
.section .text
.global _start
.type _start,@function
_start:
  movups base_ss2sd(%rip), %xmm0
  movups source_f32(%rip), %xmm1
  cvtss2sd %xmm1, %xmm0
  movups %xmm0, result_ss2sd(%rip)
  movabs $0x3ff8000000000000, %rax
  cmp %rax, result_ss2sd(%rip)
  jne fail
  movabs $0x1122334455667788, %rax
  cmp %rax, result_ss2sd+8(%rip)
  jne fail

  movups base_sd2ss(%rip), %xmm2
  movups source_f64(%rip), %xmm3
  cvtsd2ss %xmm3, %xmm2
  movups %xmm2, result_sd2ss(%rip)
  cmpl $0x40100000, result_sd2ss(%rip)
  jne fail
  cmpl $0x12345678, result_sd2ss+4(%rip)
  jne fail
  cmpl $0x9abcdef0, result_sd2ss+8(%rip)
  jne fail
  cmpl $0x0badc0de, result_sd2ss+12(%rip)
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
