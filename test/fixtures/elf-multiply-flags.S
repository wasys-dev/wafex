# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  # Unsigned MUL without overflow: CF=OF=0.
  mov $6, %eax
  mov $7, %ecx
  mul %ecx
  setc %r8b
  seto %r9b
  cmpb $0, %r8b
  jne fail
  cmpb $0, %r9b
  jne fail

  # Unsigned MUL with a nonzero high half: CF=OF=1.
  mov $-1, %eax
  mov $2, %ecx
  mul %ecx
  setc %r8b
  seto %r9b
  cmpb $1, %r8b
  jne fail
  cmpb $1, %r9b
  jne fail

  # Signed IMUL with a representable result: CF=OF=0.
  mov $3, %eax
  mov $7, %ecx
  imul %ecx
  setc %r8b
  seto %r9b
  cmpb $0, %r8b
  jne fail
  cmpb $0, %r9b
  jne fail

  # Signed IMUL whose truncated result does not fit: CF=OF=1.
  mov $0x7fffffff, %eax
  mov $2, %ecx
  imul %ecx
  setc %r8b
  seto %r9b
  cmpb $1, %r8b
  jne fail
  cmpb $1, %r9b
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
