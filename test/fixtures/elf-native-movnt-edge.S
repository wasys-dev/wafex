# SPDX-License-Identifier: MIT
# Baseline x86-64 + SSE2 reference probe for MOVNTDQ run coalescing across
# 32-bit address-computing OP_ADD / OP_COPY intermediates (high >4 GiB base).
# Auto-discovered by scripts/check-elf-reference.sh via elf-native-*.S naming.
.text
.global _start

.macro CHECK_VEC_EQ ptr_reg, offset, exp_label, fail_code
  movdqa \offset(\ptr_reg), %xmm7
  movdqa \exp_label(%rip), %xmm6
  pcmpeqb %xmm6, %xmm7
  pmovmskb %xmm7, %eax
  cmp $0xffff, %eax
  jne .Lfail_\fail_code
.endm

_start:
  # Map low 4 KiB page at 0x00600000.
  mov $9, %eax                # SYS_mmap
  mov $0x00600000, %edi
  mov $4096, %esi
  mov $3, %edx                # PROT_READ | PROT_WRITE
  mov $0x100022, %r10         # MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  mov $0x00600000, %rcx
  cmp %rcx, %rax
  jne .Lfail_1

  # Map high 4 KiB page at 0x100600000 (4 GiB + 6 MiB).
  mov $9, %eax                # SYS_mmap
  movabs $0x100600000, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  movabs $0x100600000, %rcx
  cmp %rcx, %rax
  jne .Lfail_2

  # Seed both pages with sentinel values.
  movdqa sentinel(%rip), %xmm5
  movdqa %xmm5, 0x00(%rcx)
  movdqa %xmm5, 0x10(%rcx)
  movdqa %xmm5, 0x20(%rcx)
  movdqa %xmm5, 0x30(%rcx)

  mov $0x00600000, %rbx
  movdqa low_init(%rip), %xmm4
  movdqa %xmm4, 0x00(%rbx)
  movdqa %xmm4, 0x10(%rbx)
  movdqa %xmm4, 0x20(%rbx)
  movdqa %xmm4, 0x30(%rbx)

  # Case 1: 32-bit LEA (OP_ADD i32Bit) drops upper 32 bits of %rdi.
  movabs $0x100600000, %rdi
  movdqa pat0(%rip), %xmm0
  movdqa pat1(%rip), %xmm1
  movntdq %xmm0, (%rdi)
  lea 16(%rdi), %esi
  movntdq %xmm1, (%rsi)
  sfence

  CHECK_VEC_EQ %rcx, 0x00, pat0, 3
  CHECK_VEC_EQ %rcx, 0x10, sentinel, 4
  CHECK_VEC_EQ %rbx, 0x10, pat1, 5

  # Case 2: 32-bit MOV + ADD (OP_COPY i32Bit + OP_ADD i32Bit) drops upper 32 bits.
  movdqa sentinel(%rip), %xmm5
  movdqa %xmm5, 0x00(%rcx)
  movdqa %xmm5, 0x20(%rcx)
  movabs $0x100600000, %rdi
  movdqa pat2(%rip), %xmm2
  movdqa pat3(%rip), %xmm3
  movntdq %xmm2, (%rdi)
  mov %edi, %esi
  add $32, %esi
  movntdq %xmm3, (%rsi)
  sfence

  CHECK_VEC_EQ %rcx, 0x00, pat2, 6
  CHECK_VEC_EQ %rcx, 0x20, sentinel, 7
  CHECK_VEC_EQ %rbx, 0x20, pat3, 8

  # Case 3: Genuine contiguous 4-store 64-bit MOVNTDQ run (+0, +16, +32, +48).
  lea local_buf(%rip), %rdi
  movdqa pat0(%rip), %xmm0
  movdqa pat1(%rip), %xmm1
  movdqa pat2(%rip), %xmm2
  movdqa pat3(%rip), %xmm3
  movntdq %xmm0, 0x00(%rdi)
  movntdq %xmm1, 0x10(%rdi)
  movntdq %xmm2, 0x20(%rdi)
  movntdq %xmm3, 0x30(%rdi)
  sfence

  CHECK_VEC_EQ %rdi, 0x00, pat0, 9
  CHECK_VEC_EQ %rdi, 0x10, pat1, 10
  CHECK_VEC_EQ %rdi, 0x20, pat2, 11
  CHECK_VEC_EQ %rdi, 0x30, pat3, 12

  # Unmap scratch pages and exit 0.
  mov $11, %eax               # SYS_munmap
  mov $0x00600000, %edi
  mov $4096, %esi
  syscall
  mov $11, %eax
  movabs $0x100600000, %rdi
  mov $4096, %esi
  syscall

  xor %edi, %edi
  mov $60, %eax               # SYS_exit
  syscall

.Lfail_1:
  mov $1, %edi
  jmp .Lexit
.Lfail_2:
  mov $2, %edi
  jmp .Lexit
.Lfail_3:
  mov $3, %edi
  jmp .Lexit
.Lfail_4:
  mov $4, %edi
  jmp .Lexit
.Lfail_5:
  mov $5, %edi
  jmp .Lexit
.Lfail_6:
  mov $6, %edi
  jmp .Lexit
.Lfail_7:
  mov $7, %edi
  jmp .Lexit
.Lfail_8:
  mov $8, %edi
  jmp .Lexit
.Lfail_9:
  mov $9, %edi
  jmp .Lexit
.Lfail_10:
  mov $10, %edi
  jmp .Lexit
.Lfail_11:
  mov $11, %edi
  jmp .Lexit
.Lfail_12:
  mov $12, %edi
.Lexit:
  mov $60, %eax
  syscall

.data
.balign 16
sentinel:
  .quad 0xdeadbeefcafebabe, 0x0123456789abcdef
.balign 16
low_init:
  .quad 0x1111111111111111, 0x2222222222222222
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
local_buf:
  .space 64, 0

.section .note.GNU-stack,"",@progbits
