# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.equ block_count, 18000
.equ block_stride, 32
.equ first_sum, block_count * (block_count + 1) / 2
.equ replay_count, 4
.equ replay_sum, replay_count * (replay_count + 1) / 2

.section .rodata
success: .ascii "FEX_CODE_ARENA_EVICTION_OK\n"
.set success_len, .-success

.section .text
_start:
  xor %r10d, %r10d
  mov $block_count, %ecx
  lea .Lfirst_done(%rip), %r9
  lea .Lblocks(%rip), %r8
  jmp *%r8

.Lfirst_done:
  mov $1, %edi
  cmp $first_sum, %r10
  jne .Lexit

  # Revisit the oldest code after publishing more than one arena can hold.
  mov $replay_count, %ecx
  lea .Lreplay_done(%rip), %r9
  lea .Lblocks(%rip), %r8
  jmp *%r8

.Lreplay_done:
  mov $2, %edi
  cmp $(first_sum + replay_sum), %r10
  jne .Lexit

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_len, %edx
  syscall
  mov $3, %edi
  cmp $success_len, %rax
  jne .Lexit
  xor %edi, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.p2align 5
.Lblocks:
.set contribution, 1
.rept block_count
1:
  add $contribution, %r10
  lea block_stride(%r8), %r8
  dec %ecx
  cmovz %r9, %r8
  jmp *%r8
  .org 1b + block_stride, 0x90
  .set contribution, contribution + 1
.endr

.section .note.GNU-stack,"",@progbits
