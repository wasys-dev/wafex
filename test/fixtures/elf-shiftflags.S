# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movabs $0x8000000000000001, %rax
  mov $1, %ecx
  shl %cl, %rax
  jnc fail
  jno fail
  cmp $2, %rax
  jne fail
  mov $0x7f, %eax
  add $1, %al
  mov $0, %ecx
  shl %cl, %al
  jc fail
  jno fail
  cmp $0x80, %al
  jne fail
  mov $0x81, %eax
  mov $1, %ecx
  rol %cl, %al
  jnc fail
  jno fail
  cmp $3, %al
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
