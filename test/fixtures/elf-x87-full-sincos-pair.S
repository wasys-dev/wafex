# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  fldcw control(%rip)

  # Cosine is pushed above sine. Negative zero preserves the sine sign.
  fldt negative_zero(%rip)
  fsincos
  fstpt cosine(%rip)
  fstpt sine(%rip)
  mov $1, %edi
  movabs $0x8000000000000000, %rax
  cmp %rax, cosine(%rip)
  jne exit
  cmpw $0x3fff, cosine+8(%rip)
  jne exit
  cmpq $0, sine(%rip)
  jne exit
  cmpw $0x8000, sine+8(%rip)
  jne exit

  # Keep another value live beneath a nonzero input, then consume both
  # rounded results and verify the lower stack entry is still there.
  fldt sentinel(%rip)
  fldt negative_half(%rip)
  fsincos
  fstpl cosine_double(%rip)
  fstpl sine_double(%rip)
  fstpt saved(%rip)
  mov $2, %edi
  mov cosine_double(%rip), %rax
  mov sine_double(%rip), %rdx
  # Compare the binary64 results within four ULPs, including directed rounding.
  movabs $0x3fec1528065b7d50, %rcx
  sub %rcx, %rax
  add $4, %rax
  cmp $8, %rax
  ja exit
  movabs $0xbfdeaee8744b05f0, %rcx
  sub %rcx, %rdx
  add $4, %rdx
  cmp $8, %rdx
  ja exit
  movabs $0xc000000000000000, %rax
  cmp %rax, saved(%rip)
  jne exit
  cmpw $0x4000, saved+8(%rip)
  jne exit

  mov $3, %edi
  fnstcw saved_control(%rip)
  cmpw $0x0f7f, saved_control(%rip)
  jne exit
  xor %edi, %edi
exit:
  mov $60, %eax
  syscall

.section .rodata
control:
  .word 0x0f7f
negative_zero:
  .quad 0x0000000000000000
  .word 0x8000
negative_half:
  .quad 0x8000000000000000
  .word 0xbffe
sentinel:
  .quad 0xc000000000000000
  .word 0x4000

.bss
.balign 16
cosine:
  .zero 10
sine:
  .zero 10
saved:
  .zero 10
cosine_double:
  .zero 8
sine_double:
  .zero 8
saved_control:
  .zero 2

.section .note.GNU-stack,"",@progbits
