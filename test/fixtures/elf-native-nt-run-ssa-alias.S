# SPDX-License-Identifier: MIT
# Baseline x86-64+SSE2 regression fixture for VectorNonTemporalOps SSA-root
# identity: redefining a base GPR (e.g. andq/subq) after deriving a sibling
# pointer with lea 16(%rdi), %rsi must not coalesce movntdq (%rdi) and
# movntdq (%rsi) into a single contiguous run.
.section .rodata
.balign 16
pat0: .quad 0x1111222233334444, 0x5555666677778888
pat1: .quad 0x9999aaaabbbbcccc, 0xddddeeeeffff0001
pat2: .quad 0x0123456789abcdef, 0xfedcba9876543210
pat3: .quad 0xa5a5a5a55a5a5a5a, 0xdeadbeefcafebabe

.section .bss
.balign 64
out_bufs:
  .zero 192

.section .text
.global _start
.type _start,@function
_start:
  movdqa pat0(%rip), %xmm0
  movdqa pat1(%rip), %xmm1
  movdqa pat2(%rip), %xmm2
  movdqa pat3(%rip), %xmm3

  # Case 1: andq $-64 redefines %rdi after %rsi = %rdi_old + 16.
  # out_bufs[0..15] = pat0, [16..47] = 0, [48..63] = pat1.
  lea out_bufs+32(%rip), %rdi
  lea 16(%rdi), %rsi
  andq $-64, %rdi
  movntdq %xmm0, (%rdi)
  movntdq %xmm1, (%rsi)

  # Case 2: subq $32 redefines %rdi after %rsi = %rdi_old + 16.
  # out_bufs[64..79] = pat2, [80..111] = 0, [112..127] = pat3.
  lea out_bufs+96(%rip), %rdi
  lea 16(%rdi), %rsi
  subq $32, %rdi
  movntdq %xmm2, (%rdi)
  movntdq %xmm3, (%rsi)

  # Case 3: legitimate contiguous 4x16B run on the same SSA base.
  lea out_bufs+128(%rip), %rdi
  movntdq %xmm0, (%rdi)
  movntdq %xmm1, 16(%rdi)
  movntdq %xmm2, 32(%rdi)
  movntdq %xmm3, 48(%rdi)
  sfence

  # Emit all 192 bytes to stdout for native vs Wasm64 byte-exact comparison.
  movl $1, %edi
  lea out_bufs(%rip), %rsi
  movl $192, %edx
  movl $1, %eax
  syscall

  xorl %edi, %edi
  movl $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
