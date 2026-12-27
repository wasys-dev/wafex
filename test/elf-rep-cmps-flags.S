# SPDX-License-Identifier: MIT
# REPE CMPSB flag-state probe: differing first byte, then equal bytes.
.global _start
.text
.equ WRITE, 1
.equ EXIT, 60
_start:
  # Plant: A[0..15] = 0x66 (uniform), B[0..15] = 0 (zeros), A[3]=0x66...
  lea abuf+0(%rip), %rdi
  movl $0x66, %eax
  movq $16, %rcx
  rep stosb

  # Case 1: cmpsb with the first byte differing (A=0x66 vs B=0x00).
  lea abuf+0(%rip), %rsi
  lea bbuf+0(%rip), %rdi
  movq $10, %rcx
  repe cmpsb
  pushfq
  popq %rax
  movq %rcx, slots+0(%rip)
  movq %rsi, slots+8(%rip)
  movq %rdi, slots+16(%rip)
  movq %rax, slots+24(%rip)
  call pr4                        # prints rcx, rsi, rdi, rflags

  # Case 2: equal bytes for 8 iterations, differ at index 8 (B[8]=0x77).
  lea abuf+0(%rip), %rsi
  lea bbuf+8(%rip), %rdi
  movl $0x77, %eax
  stosb
  lea abuf+0(%rip), %rsi
  lea bbuf+0(%rip), %rdi
  movq $10, %rcx
  repe cmpsb
  pushfq
  popq %rax
  movq %rcx, slots+0(%rip)
  movq %rsi, slots+8(%rip)
  movq %rdi, slots+16(%rip)
  movq %rax, slots+24(%rip)
  call pr4

  # Case 3: fully equal span (rcx exhausts).
  lea abuf+0(%rip), %rsi
  lea bbuf+0(%rip), %rdi
  movq $10, %rcx
  repe cmpsb                      # B[8]=0x77 differs: use a zero region
  nop
  lea abuf+0(%rip), %rsi
  lea abuf+0(%rip), %rdi
  movq $10, %rcx
  repe cmpsb                      # A vs A: equal, rcx exhausts
  pushfq
  popq %rax
  movq %rcx, slots+0(%rip)
  movq %rsi, slots+8(%rip)
  movq %rdi, slots+16(%rip)
  movq %rax, slots+24(%rip)
  call pr4

  # Case 4: two consecutive CMPS loops (equal span, then differing span)
  # reproducing the parity fixture's stage 7a -> 7b sequence.
  lea abuf+0(%rip), %rsi
  lea abuf+0(%rip), %rdi
  movq $10, %rcx
  repe cmpsb                      # equal: rcx exhausts, ZF=1
  lea abuf+0(%rip), %rsi
  lea bbuf+0(%rip), %rdi          # bbuf is zero: differs at index 0
  movq $10, %rcx
  repe cmpsb                      # must exit with ZF=0 after one iteration
  pushfq
  popq %rax
  movq %rcx, slots+0(%rip)
  movq %rsi, slots+8(%rip)
  movq %rdi, slots+16(%rip)
  movq %rax, slots+24(%rip)
  call pr4

  movq $EXIT, %rax
  xorl %edi, %edi
  syscall

# pr4: prints "F=" + 32 hex digits (slots: rcx, rsi, rdi, rflags) + "\n".
pr4:
  lea hex_digits(%rip), %r10
  lea fbuf+2(%rip), %r11
  lea slots(%rip), %r9
  movq $4, %rbx
pl:
  movq (%r9), %rax
  movq $8, %rbp
pd:
    movl %eax, %r8d
    andl $0xF, %r8d
    movzbl (%r10,%r8), %edx
    movb %dl, (%r11)
    incq %r11
    shrq $4, %rax
    decq %rbp
    jnz pd
  addq $8, %r9
  decq %rbx
  jnz pl
  movq $WRITE, %rax
  movq $1, %rdi
  lea fbuf(%rip), %rsi
  movq $35, %rdx
  syscall
  ret

.data
.align 4096
abuf:     .space 4096
bbuf:     .space 4096
slots:    .space 32
hex_digits: .asciz "0123456789abcdef"
fbuf: .ascii "F=00000000000000000000000000000000\n"
