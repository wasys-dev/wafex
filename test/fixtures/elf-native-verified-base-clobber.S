# SPDX-License-Identifier: MIT
# Native x86-64 probe for VerifiedSpan / CachedPageBase invalidation when a
# base GPR is overwritten by OP_STOREREGISTER (mov reg, base), OP_POP (pop base),
# or OP_POPTWO (pop reg; pop base) across distinct 4 KiB pages within one block.
.global _start
.text

.balign 16
_start:
  # Case 1: OP_STOREREGISTER (`mov %rdx, %rbx`) switches base from page_a to page_b
  # after two base+disp loads establish CachedPageBase + VerifiedSpan on %rbx.
  lea page_a(%rip), %rbx
  lea page_b(%rip), %rdx
  mov (%rbx), %rax
  mov 8(%rbx), %r8
  mov %rdx, %rbx
  mov (%rbx), %rcx
  mov 8(%rbx), %r9
  movabs $0x1111222233334444, %r10
  cmp %r10, %rax
  jne .Lfail
  movabs $0x9999aaaabbbbcccc, %r10
  cmp %r10, %r8
  jne .Lfail
  movabs $0x5555666677778888, %r10
  cmp %r10, %rcx
  jne .Lfail
  movabs $0xddddeeeeffff0001, %r10
  cmp %r10, %r9
  jne .Lfail

  # Case 2: OP_POP (`pop %rbx`) switches base from page_a to page_b.
  lea page_a(%rip), %rbx
  lea page_b(%rip), %rdx
  push %rdx
  mov (%rbx), %rax
  mov 8(%rbx), %r8
  pop %rbx
  mov (%rbx), %rcx
  mov 8(%rbx), %r9
  movabs $0x5555666677778888, %r10
  cmp %r10, %rcx
  jne .Lfail
  movabs $0xddddeeeeffff0001, %r10
  cmp %r10, %r9
  jne .Lfail

  # Case 3: OP_POPTWO (`pop %rsi; pop %rbx`) switches base from page_a to page_b.
  lea page_a(%rip), %rbx
  lea page_b(%rip), %rdx
  lea page_c(%rip), %rdi
  push %rdx
  push %rdi
  mov (%rbx), %rax
  mov 8(%rbx), %r8
  pop %rsi
  pop %rbx
  mov (%rsi), %r11
  mov (%rbx), %rcx
  mov 8(%rbx), %r9
  movabs $0x123456789abcdef0, %r10
  cmp %r10, %r11
  jne .Lfail
  movabs $0x5555666677778888, %r10
  cmp %r10, %rcx
  jne .Lfail
  movabs $0xddddeeeeffff0001, %r10
  cmp %r10, %r9
  jne .Lfail

  # Case 4: Two-base alternating loop pattern (slot 1 + slot 2), then clobber slot 2 via pop.
  lea page_a(%rip), %rbx
  lea page_b(%rip), %rbp
  lea page_c(%rip), %rdx
  push %rdx
  mov (%rbx), %rax
  mov (%rbp), %r8
  pop %rbp
  mov (%rbx), %rcx
  mov (%rbp), %r9
  movabs $0x1111222233334444, %r10
  cmp %r10, %rcx
  jne .Lfail
  movabs $0x123456789abcdef0, %r10
  cmp %r10, %r9
  jne .Lfail

  # write(1, msg, msg_len)
  mov $1, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $24, %edx
  syscall
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
.balign 16
msg:
  .ascii "VERIFIED_BASE_CLOBBER_OK"

.data
.balign 4096
page_a:
  .quad 0x1111222233334444
  .quad 0x9999aaaabbbbcccc
.balign 4096
page_b:
  .quad 0x5555666677778888
  .quad 0xddddeeeeffff0001
.balign 4096
page_c:
  .quad 0x123456789abcdef0
  .quad 0x0fedcba987654321
