# SPDX-License-Identifier: MIT
# FRSTOR must restore the saved status without adding exceptions caused by
# an implementation's internal conversion of its 80-bit register image.
.section .text
.global _start
.type _start,@function
_start:
  fninit
  fld1
  fld1
  fnstsw %ax
  movzwl %ax, %r8d
  andl $0x3800, %r8d
  cmpl $0x3000, %r8d
  jne .Lfail

  # Default 32-bit operand-size FNSAVE writes the 28-byte environment and
  # eight 10-byte registers, then initializes the live x87 state.
  fnsave .Limage(%rip)
  # Inject the exact f80 register records only after saving. Even an emulated
  # reduced-precision FLD/FNSAVE path therefore cannot round these inputs
  # before FRSTOR encounters them. Register image order starts at logical ST0.
  movabsq $0x8000000000000001, %rax
  movq %rax, .Limage+28(%rip)
  movw $0x3fff, .Limage+36(%rip)
  movabsq $0x8000000000000000, %rax
  movq %rax, .Limage+38(%rip)
  movw $0x43ff, .Limage+46(%rip)
  andw $0xffc0, .Limage+4(%rip)
  orw $0x10, .Limage+4(%rip) # Saved UE only: neither PE nor OE is present.
  movzwl .Limage+4(%rip), %edx
  andl $0x383f, %edx

  frstor .Limage(%rip)
  # No x87 arithmetic or f64 conversion between restore and observation.
  fnstsw %ax
  movzwl %ax, %eax
  andl $0x383f, %eax
  cmpl %edx, %eax
  jne .Lfail
  andl $0x3800, %eax
  cmpl %r8d, %eax
  jne .Lfail
  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2

.section .bss
.balign 16
.Limage: .skip 108
.section .note.GNU-stack,"",@progbits
