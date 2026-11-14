# SPDX-License-Identifier: MIT
# Minimal static-PIE startup applies its own relative relocations on Linux.
.global _start
.text
_start:
  lea __ehdr_start(%rip), %r9
  lea _DYNAMIC(%rip), %r8
  xor %r10d, %r10d
  xor %r11d, %r11d
dynamic_entry:
  mov (%r8), %rax
  test %rax, %rax
  je dynamic_done
  cmp $7, %rax
  je rela_address
  cmp $8, %rax
  je rela_size
next_dynamic:
  add $16, %r8
  jmp dynamic_entry
rela_address:
  mov 8(%r8), %r10
  jmp next_dynamic
rela_size:
  mov 8(%r8), %r11
  jmp next_dynamic
dynamic_done:
  add %r9, %r10
next_relocation:
  test %r11, %r11
  je program
  mov 8(%r10), %rsi
  cmp $8, %rsi
  jne fail
  mov (%r10), %rdi
  mov 16(%r10), %rdx
  add %r9, %rdi
  add %r9, %rdx
  mov %rdx, (%rdi)
  add $24, %r10
  sub $24, %r11
  jmp next_relocation
program:
  mov pointer(%rip), %rax
  cmpq $42, (%rax)
  jne fail
  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.data
target:
  .quad 42
pointer:
  .quad target
.section .note.GNU-stack,"",@progbits
