# SPDX-License-Identifier: MIT
# Baseline x86-64 + SSE2 reference probe for MOVNTDQ run coalescing and
# 32-bit address-computing OP_ADD / OP_COPY intermediates.
# Uses strictly write(1) and exit(60) syscalls for compatibility with the
# minimal V8 probe adapter. Auto-discovered via elf-native-*.S naming.
# Emits 208 deterministic bytes on stdout before inline self-checks.
.text
.global _start
.type _start,@function

_start:
  # Seed out_buf with sentinel values so untouched gaps remain detectable.
  movdqa sentinel(%rip), %xmm5
  leaq out_buf(%rip), %rbx
  movl $13, %ecx
.Lseed_loop:
  movdqa %xmm5, (%rbx)
  addq $16, %rbx
  decl %ecx
  jnz .Lseed_loop

  movdqa pat0(%rip), %xmm0
  movdqa pat1(%rip), %xmm1
  movdqa pat2(%rip), %xmm2
  movdqa pat3(%rip), %xmm3

  # Case 1 (+0..+63): contiguous 4-store 64-bit MOVNTDQ run.
  leaq out_buf+0(%rip), %rdi
  movntdq %xmm0, 0x00(%rdi)
  movntdq %xmm1, 0x10(%rdi)
  movntdq %xmm2, 0x20(%rdi)
  movntdq %xmm3, 0x30(%rdi)

  # Case 2 (+64..+95): MOVNTDQ followed by 32-bit LEA (OP_ADD i32Bit).
  leaq out_buf+64(%rip), %rdi
  movntdq %xmm0, (%rdi)
  lea 16(%rdi), %esi
  movntdq %xmm1, (%rsi)

  # Case 3 (+96..+127): MOVNTDQ followed by 32-bit MOV + ADD (OP_COPY + OP_ADD i32Bit).
  leaq out_buf+96(%rip), %rdi
  movntdq %xmm2, (%rdi)
  mov %edi, %esi
  add $16, %esi
  movntdq %xmm3, (%rsi)

  # Case 4 (+128..+159): negative displacement followed by zero displacement.
  leaq out_buf+144(%rip), %rdi
  movntdq %xmm3, -16(%rdi)
  movntdq %xmm0, 0(%rdi)

  # Case 5 (+160..+207): non-contiguous stride (+0 and +32; +16 remains sentinel).
  leaq out_buf+160(%rip), %rdi
  movntdq %xmm1, 0(%rdi)
  movntdq %xmm2, 32(%rdi)
  sfence

  # Emit all 208 deterministic bytes on stdout.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $208, %edx
  syscall
  cmpq $208, %rax
  jne .Lfail

  # Inline self-check against expected_buf (26 qwords = 208 bytes).
  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $26, %ecx
.Lcheck_loop:
  movq (%rsi), %rax
  cmpq (%rdi), %rax
  jne .Lfail
  addq $8, %rsi
  addq $8, %rdi
  decl %ecx
  jnz .Lcheck_loop

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.balign 16
expected_buf:
  # Case 1 (+0..+63): pat0, pat1, pat2, pat3
  .quad 0x0011223344556677, 0x8899aabbccddeeff
  .quad 0xa1a2a3a4a5a6a7a8, 0xb1b2b3b4b5b6b7b8
  .quad 0xc1c2c3c4c5c6c7c8, 0xd1d2d3d4d5d6d7d8
  .quad 0xe1e2e3e4e5e6e7e8, 0xf1f2f3f4f5f6f7f8
  # Case 2 (+64..+95): pat0, pat1
  .quad 0x0011223344556677, 0x8899aabbccddeeff
  .quad 0xa1a2a3a4a5a6a7a8, 0xb1b2b3b4b5b6b7b8
  # Case 3 (+96..+127): pat2, pat3
  .quad 0xc1c2c3c4c5c6c7c8, 0xd1d2d3d4d5d6d7d8
  .quad 0xe1e2e3e4e5e6e7e8, 0xf1f2f3f4f5f6f7f8
  # Case 4 (+128..+159): pat3, pat0
  .quad 0xe1e2e3e4e5e6e7e8, 0xf1f2f3f4f5f6f7f8
  .quad 0x0011223344556677, 0x8899aabbccddeeff
  # Case 5 (+160..+207): pat1, sentinel, pat2
  .quad 0xa1a2a3a4a5a6a7a8, 0xb1b2b3b4b5b6b7b8
  .quad 0xdeadbeefcafebabe, 0x0123456789abcdef
  .quad 0xc1c2c3c4c5c6c7c8, 0xd1d2d3d4d5d6d7d8

.data
.balign 16
sentinel:
  .quad 0xdeadbeefcafebabe, 0x0123456789abcdef
.balign 16
pat0:
  .quad 0x0011223344556677, 0x8899aabbccddeeff
.balign 16
pat1:
  .quad 0xa1a2a3a4a5a6a7a8, 0xb1b2b3b4b5b6b7b8
.balign 16
pat2:
  .quad 0xc1c2c3c4c5c6c7c8, 0xd1d2d3d4d5d6d7d8
.balign 16
pat3:
  .quad 0xe1e2e3e4e5e6e7e8, 0xf1f2f3f4f5f6f7f8
.balign 16
out_buf:
  .zero 208

.section .note.GNU-stack,"",@progbits
