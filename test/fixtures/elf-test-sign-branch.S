# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function
_start:
  # The low byte is positive despite upper 1 bits, including bit 31.
  movq .Lupper_garbage(%rip), %rax
  testb %al, %al
  jns .Lbyte_ok
  xorl %edi, %edi
  jmp .Lfail
.Lbyte_ok:
  xorl %edi, %edi
  # Distinct inputs intersect at bit 15; their high 32 bits also differ.
  movq .Lword_left(%rip), %rax
  movq .Lword_right(%rip), %rcx
  testw %cx, %ax
  js .Lword_ok
  xorl %edi, %edi
  jmp .Lfail
.Lword_ok:
  xorl %edi, %edi
  # Bit 63 is set, but the 32-bit sign bit is clear.
  movq .Ldword_positive(%rip), %rax
  movq .Lwide_mask(%rip), %rcx
  testl %ecx, %eax
  jns .Ldword_ok
  xorl %edi, %edi
  jmp .Lfail
.Ldword_ok:
  xorl %edi, %edi
  movq .Ldword_positive(%rip), %rax
  movq .Lwide_mask(%rip), %rcx
  testq %rcx, %rax
  js .Lqword_ok
  xorl %edi, %edi
  jmp .Lfail
.Lqword_ok:
  xorl %edi, %edi
  # Only the low byte participates. The high bits must not hide a zero.
  movq .Lword_right(%rip), %rax
  testb %al, %al
  jz .Lzero_byte
  xorl %edi, %edi
  jmp .Lfail
.Lzero_byte:
  xorl %edi, %edi
  movq .Lword_left(%rip), %rax
  movq .Lword_right(%rip), %rcx
  testw %cx, %ax
  jnz .Lnonzero_word
  xorl %edi, %edi
  jmp .Lfail
.Lnonzero_word:
  xorl %edi, %edi
  # The taken edge reads live flags. TEST must have cleared carry and
  # set both parity and zero, even though the branch only consumes ZF.
  stc
  movq .Lword_right(%rip), %rax
  testb %al, %al
  jz .Lobserve_zero
  jmp .Lfail
.Lobserve_zero:
  lahf
  andl $0xc500, %eax
  cmpl $0x4400, %eax
  jne .Lfail

  # LAHF observes SF/PF and the cleared CF before the branch.
  stc
  movq .Llive_flags(%rip), %rax
  testb %al, %al
  lahf
  js .Lobserved_ok
  xorl %edi, %edi
  jmp .Lfail
.Lobserved_ok:
  movzbl %ah, %ecx
  andl $0xc5, %ecx
  cmpl $0x84, %ecx
  jne .Lfail

  # On the taken edge, LAHF reads the original TEST flags again.
  stc
  movq .Llive_flags(%rip), %rax
  testb %al, %al
  js .Lsuccessor_flags
  xorl %edi, %edi
  jmp .Lfail
.Lsuccessor_flags:
  lahf
  movzbl %ah, %ecx
  andl $0xc5, %ecx
  cmpl $0x84, %ecx
  jne .Lfail

  movl $1, %eax
  movl $1, %edi
  leaq .Lok_message(%rip), %rsi
  movl $.Lok_length, %edx
  syscall
  cmpl $.Lok_length, %eax
  jne .Lfail
  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  xorl %edi, %edi
  incl %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
.balign 8
.Lupper_garbage: .quad 0xffffffff1234807f
.Lword_left: .quad 0x1234000000008001
.Lword_right: .quad 0x5678000000008000
.Ldword_positive: .quad 0x8000000000000001
.Lwide_mask: .quad 0x8000000080000001
.Llive_flags: .quad 0x81
.Lok_message: .ascii "TEST_SIGN_BRANCH_OK\n"
.set .Lok_length, .-.Lok_message
