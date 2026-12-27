# SPDX-License-Identifier: MIT
# Native BMI2 versus the direct contiguous-mask formula emitted by Wasm.
# Run unconditionally in Wasm and on hosts advertising BMI2.

.macro TEST64 dep, ext, mask
  movabsq $\dep, %r13
  movabsq $\ext, %r15
  movabsq $\mask, %r14
  movabsq $0xdeadbeefcafebabe, %r11
  movabsq $0x0123456789abcdef, %r12
  pdepq %r14, %r13, %r11
  pextq %r14, %r15, %r12
  testq %r14, %r14
  jnz .Lnonzero64\@
  testq %r11, %r11
  jne .Lfail
  testq %r12, %r12
  jne .Lfail
  jmp .Ldone64\@
.Lnonzero64\@:
  bsfq %r14, %rcx
  movq %r14, %r8
  shrq %cl, %r8
  leaq 1(%r8), %r9
  andq %r8, %r9
  jnz .Lfail
  movq %r13, %r10
  andq %r8, %r10
  shlq %cl, %r10
  cmpq %r10, %r11
  jne .Lfail
  movq %r15, %r10
  shrq %cl, %r10
  andq %r8, %r10
  cmpq %r10, %r12
  jne .Lfail
.Ldone64\@:
.endm

.macro TEST32 dep, ext, mask
  movabsq $\dep, %r13
  movabsq $\ext, %r15
  movabsq $\mask, %r14
  movabsq $0xdeadbeefcafebabe, %r11
  movabsq $0x0123456789abcdef, %r12
  pdepl %r14d, %r13d, %r11d
  pextl %r14d, %r15d, %r12d
  testl %r14d, %r14d
  jnz .Lnonzero32\@
  testq %r11, %r11
  jne .Lfail
  testq %r12, %r12
  jne .Lfail
  jmp .Ldone32\@
.Lnonzero32\@:
  bsfl %r14d, %ecx
  movl %r14d, %r8d
  shrl %cl, %r8d
  leal 1(%r8d), %r9d
  andl %r8d, %r9d
  jnz .Lfail
  movl %r13d, %r10d
  andl %r8d, %r10d
  shll %cl, %r10d
  cmpq %r10, %r11
  jne .Lfail
  movl %r15d, %r10d
  shrl %cl, %r10d
  andl %r8d, %r10d
  cmpq %r10, %r12
  jne .Lfail
.Ldone32\@:
.endm

.global _start
.text
_start:

  # Zero, full, single highest bit, interior run, and top-ending run.
  TEST64 0xffffffffffffffff, 0x123456789abcdef0, 0
  TEST64 0x9123456789abcdef, 0xfedcba9876543210, 0xffffffffffffffff
  TEST64 1, 0x8000000000000000, 0x8000000000000000
  TEST64 0x2d, 0x2d00, 0x3f00
  TEST64 0xd, 0xd000000000000000, 0xf000000000000000
  TEST64 0x2, 0x80, 0x80

  # The same cases at 32 bits also prove that high input/mask halves are
  # ignored and that the result is zero-extended from the 32-bit operation.
  TEST32 0xffffffffffffffff, 0x123456789abcdef0, 0xdeadbeef00000000
  TEST32 0xffffffff91234567, 0xfedcba9876543210, 0xffffffffffffffff
  TEST32 1, 0x0000000080000000, 0x0000000080000000
  TEST32 0xdeadbeef0000002d, 0x1122334400002d00, 0x1234567800003f00
  TEST32 0xdeadbeef0000000d, 0x11223344d0000000, 0xaabbccddf0000000

  # Sparse masks stay on the general BMI2 path and retain their exact values.
  movabsq $13, %rax
  movabsq $0x8000000000000212, %rbx
  pdepq %rbx, %rax, %rcx
  movabsq $0x8000000000000202, %r10
  cmpq %r10, %rcx
  jne .Lfail
  movabsq $0x8000000000000202, %rax
  pextq %rbx, %rax, %rcx
  cmpq $13, %rcx
  jne .Lfail
  movl $5, %eax
  movl $0x80000012, %ebx
  pdepl %ebx, %eax, %ecx
  movl $0x80000002, %r10d
  cmpq %r10, %rcx
  jne .Lfail
  movl $0x80000012, %eax
  pextl %ebx, %eax, %ecx
  cmpl $7, %ecx
  jne .Lfail

  # Destination may alias either operand without changing either result.
  movq $0x2d, %rax
  movq $0x3f00, %rbx
  pdepq %rbx, %rax, %rax
  cmpq $0x2d00, %rax
  jne .Lfail
  movq $0x2d, %rax
  movq $0x3f00, %rbx
  pdepq %rbx, %rax, %rbx
  cmpq $0x2d00, %rbx
  jne .Lfail
  movq $0x2d00, %rax
  movq $0x3f00, %rbx
  pextq %rbx, %rax, %rax
  cmpq $0x2d, %rax
  jne .Lfail
  movq $0x2d00, %rax
  movq $0x3f00, %rbx
  pextq %rbx, %rax, %rbx
  cmpq $0x2d, %rbx
  jne .Lfail

  mov $1, %eax
  mov $1, %edi
  lea .Lpass(%rip), %rsi
  mov $(.Lpass_end-.Lpass), %edx
  syscall
  cmp $(.Lpass_end-.Lpass), %rax
  jne .Lfail
  xor %edi, %edi
  jmp .Lexit
.Lfail:
  mov $1, %edi
.Lexit:
  mov $60, %eax
  syscall

.section .rodata
.Lpass: .ascii "BMI2_PARALLEL_OK\n"
.Lpass_end:
.section .note.GNU-stack,"",@progbits
