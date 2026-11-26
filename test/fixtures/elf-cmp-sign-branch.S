# SPDX-License-Identifier: MIT
# CMP followed by JS/JNS tests the subtraction sign bit. Signed ordering
# also observes overflow. Both successors of each dead case overwrite flags.
.section .text
.global _start
.type _start,@function

.macro dead_sign width, left, right, branch, taken
  movabsq $\left, %rax
  movabsq $\right, %rbx
  .if \width == 32
    cmpl %ebx, %eax
  .else
    cmpq %rbx, %rax
  .endif
  \branch .Ltaken\@
  xorl %ecx, %ecx
  movl $1, %ecx
  jmp .Ljoined\@
.Ltaken\@:
  xorl %ecx, %ecx
  movl $2, %ecx
.Ljoined\@:
  cmpl $(1 + \taken), %ecx
  jne .Lfail
.endm

# Preserve the original CF/OF/SF through the conditional branch and observe
# them before any flag-writing instruction in either successor.
.macro live_sign width, left, right, expected, taken
  movabsq $\left, %rax
  movabsq $\right, %rbx
  .if \width == 32
    cmpl %ebx, %eax
  .else
    cmpq %rbx, %rax
  .endif
  js .Llive_taken\@
  pushfq
  popq %rdx
  movl $1, %ecx
  jmp .Llive_joined\@
.Llive_taken\@:
  pushfq
  popq %rdx
  movl $2, %ecx
.Llive_joined\@:
  andl $0x881, %edx
  cmpl $\expected, %edx
  jne .Lfail
  cmpl $(1 + \taken), %ecx
  jne .Lfail
.endm

_start:
  # MIN - 1 wraps positive: SF=0, OF=1, signed-less=true.
  dead_sign 32, 0x80000000, 1, js, 0
  dead_sign 32, 0x80000000, 1, jns, 1
  dead_sign 64, 0x8000000000000000, 1, js, 0
  dead_sign 64, 0x8000000000000000, 1, jns, 1
  # MAX - (-1) wraps negative: SF=1, OF=1, signed-less=false.
  dead_sign 32, 0x7fffffff, 0xffffffff, js, 1
  dead_sign 32, 0x7fffffff, 0xffffffff, jns, 0
  dead_sign 64, 0x7fffffffffffffff, 0xffffffffffffffff, js, 1
  dead_sign 64, 0x7fffffffffffffff, 0xffffffffffffffff, jns, 0
  # Nonoverflow controls: negative, positive and zero results.
  dead_sign 32, 0, 1, js, 1
  dead_sign 32, 1, 0, jns, 1
  dead_sign 32, 7, 7, js, 0
  dead_sign 64, 0, 1, js, 1
  dead_sign 64, 1, 0, jns, 1
  dead_sign 64, 7, 7, jns, 1

  # Signed ordering at the same wraparound boundaries must account for OF.
  dead_sign 32, 0x80000000, 1, jl, 1
  dead_sign 32, 0x80000000, 1, jge, 0
  dead_sign 32, 0x7fffffff, 0xffffffff, jg, 1
  dead_sign 32, 0x7fffffff, 0xffffffff, jle, 0
  dead_sign 64, 0x8000000000000000, 1, jl, 1
  dead_sign 64, 0x8000000000000000, 1, jge, 0
  dead_sign 64, 0x7fffffffffffffff, 0xffffffffffffffff, jg, 1
  dead_sign 64, 0x7fffffffffffffff, 0xffffffffffffffff, jle, 0
  dead_sign 32, 7, 7, jge, 1
  dead_sign 64, 7, 7, jle, 1

  live_sign 32, 0x80000000, 1, 0x800, 0
  live_sign 64, 0x8000000000000000, 1, 0x800, 0
  live_sign 32, 0x7fffffff, 0xffffffff, 0x881, 1
  live_sign 64, 0x7fffffffffffffff, 0xffffffffffffffff, 0x881, 1
  live_sign 32, 0, 1, 0x81, 1
  live_sign 64, 0xffffffffffffffff, 0, 0x80, 1

  movl $1, %eax
  movl $1, %edi
  leaq .Lmarker(%rip), %rsi
  movl $.Lmarker_end-.Lmarker, %edx
  syscall
  cmpq $.Lmarker_end-.Lmarker, %rax
  jne .Lfail
  movl $7, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2

.section .rodata
.Lmarker: .ascii "CMP_SIGN_BRANCH_OK\n"
.Lmarker_end:
.section .note.GNU-stack,"",@progbits
