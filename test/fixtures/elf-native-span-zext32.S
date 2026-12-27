# SPDX-License-Identifier: MIT
# Baseline x86-64 + SSE2 reference probe for:
#   1) KnownZeroExt32GPRMask / KnownFixedZeroExt32GPRMask isolation across
#      WholeSpan Slow->Fast emission (32-bit self/cross MOV before a 32-bit
#      load inside a same-base span must always zero bits 63:32).
#   2) 3-way hoisted MXCSR run FlushedF32XmmMask join (DAZ=1, FTZ=0 must
#      treat a subnormal produced inside an addps run as zero in cmpps).
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming. Emits 64 deterministic bytes on stdout.
.text
.global _start
.type _start,@function

_start:
  subq $32, %rsp
  movabsq $0x0123456789abcdef, %rax
  movq %rax, 0(%rsp)
  movq $0x0000000055667788, 8(%rsp)
  movabsq $0xfedcba9876543210, %rax
  movq %rax, 16(%rsp)

  # Case 1: non-stack multi-access span (>= 3 loads on %rdi).
  # %rax enters with non-zero upper 32 bits; movl %eax,%eax and movl %eax,%ebx
  # precede movl 8(%rdi),%eax inside the same span.
  leaq src_buf(%rip), %rdi
  movabsq $0x123456789abcdef0, %rax
  movq 0(%rdi), %r8
  movl %eax, %eax
  movq %rax, %r10
  movl %eax, %ebx
  movl 8(%rdi), %eax
  movq 16(%rdi), %r9
  leaq out_buf(%rip), %rsi
  movq %r10, 0(%rsi)
  movq %rbx, 8(%rsi)

  # Case 2: stack span (>= 2 loads on %rsp).
  movabsq $0xdeadbeef11223344, %rax
  movq 0(%rsp), %r8
  movl %eax, %eax
  movq %rax, %r10
  movl %eax, %ebx
  movl 8(%rsp), %eax
  movq 16(%rsp), %r9
  movq %r10, 16(%rsi)
  movq %rbx, 24(%rsi)

  # Case 3: cross-reg 32-bit mov before 32-bit load on %r11.
  movabsq $0xfeedfacecafebabe, %r11
  movq 0(%rdi), %r8
  movl %r11d, %r12d
  movl 8(%rdi), %r11d
  movq 16(%rdi), %r9
  movq %r12, 32(%rsi)

  # Case 4: legitimate i32 zero-extension propagation after movl 0(%rdi), %eax.
  movabsq $0xffffffff00000000, %rax
  movl 0(%rdi), %eax
  movl %eax, %ebx
  movq 8(%rdi), %r8
  movq 16(%rdi), %r9
  movq %rbx, 40(%rsi)

  # Case 5: 3-way hoisted MXCSR f32x4 run under DAZ=1, FTZ=0 (0x1fc0).
  # mulps(2^-126, 0.5) * 1.0 produces a live subnormal 2^-127 (0x00400000)
  # because FTZ=0; cmpps $0 against +0.0f must return all-ones (DAZ=1).
  subq $16, %rsp
  movl $0x1fc0, 0(%rsp)
  ldmxcsr 0(%rsp)
  movdqa min_norm(%rip), %xmm0
  movdqa half_f32(%rip), %xmm1
  movdqa one_f32(%rip), %xmm3
  pxor %xmm2, %xmm2
  mulps %xmm3, %xmm0
  mulps %xmm1, %xmm0
  cmpps $0, %xmm2, %xmm0
  movdqu %xmm0, 48(%rsi)
  movl $0x1f80, 0(%rsp)
  ldmxcsr 0(%rsp)
  addq $48, %rsp

  # Emit 64 deterministic bytes on stdout.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $64, %edx
  syscall
  cmpq $64, %rax
  jne .Lfail

  # Inline self-check against expected_buf (8 qwords = 64 bytes).
  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $8, %ecx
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
src_buf:
  .quad 0xaabbccdd13579bdf
  .quad 0x000000002468ace0
  .quad 0x1122334455667788
.balign 16
min_norm:
  .long 0x00800000, 0x00800000, 0x00800000, 0x00800000
half_f32:
  .long 0x3f000000, 0x3f000000, 0x3f000000, 0x3f000000
one_f32:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
expected_buf:
  .quad 0x000000009abcdef0
  .quad 0x000000009abcdef0
  .quad 0x0000000011223344
  .quad 0x0000000011223344
  .quad 0x00000000cafebabe
  .quad 0x0000000013579bdf
  .quad 0xffffffffffffffff
  .quad 0xffffffffffffffff

.data
.balign 16
out_buf:
  .zero 64

.section .note.GNU-stack,"",@progbits
