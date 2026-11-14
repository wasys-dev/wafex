# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .rodata
.p2align 1
movbe_words:
  .byte 0x12, 0x34
  .byte 0xa1, 0xb2
  .byte 0xff, 0x00
  .byte 0x89, 0x67

.section .text
_start:
  # MOVBE word loads byte-reverse the selected memory element and preserve
  # every destination bit above the low 16-bit result.
  movabs $0x112233445566beef, %rbx
  movbew movbe_words(%rip), %bx
  movabs $0x1122334455661234, %rax
  cmp %rax, %rbx
  jne fail

  # Read the adjacent word into an extended register to cover the high GPRs.
  movabs $0xfedcba9876543210, %r8
  movbew movbe_words+2(%rip), %r8w
  movabs $0xfedcba987654a1b2, %rax
  cmp %rax, %r8
  jne fail

  # Another adjacent element with a zero byte checks that this is a 16-bit
  # byte swap rather than a wider reverse followed by accidental truncation.
  movabs $0x8877665544332211, %r9
  movbew movbe_words+4(%rip), %r9w
  movabs $0x887766554433ff00, %rax
  cmp %rax, %r9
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
