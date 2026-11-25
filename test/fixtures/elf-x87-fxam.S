# SPDX-License-Identifier: MIT
# FXAM inspects raw f80 bits and physical emptiness without changing exception
# flags, TOP or the source. Construct inputs after FNSAVE so reduced-precision
# value conversion cannot preclassify or quiet them before the instruction.
.section .text
.global _start
.type _start,@function

.macro examine mantissa, exponent, expected, empty=0
  fninit
  fld1
  fnsave .Limage(%rip)
  movabsq $\mantissa, %rax
  movq %rax, .Limage+28(%rip)
  movw $\exponent, .Limage+36(%rip)
  # Seed all old condition bits/C1 plus ZE/UE/SF. FXAM must replace only the
  # conditions, retaining TOP7 and sticky status, without inventing IE/DE/PE.
  orw $0x4754, .Limage+4(%rip)
  .if \empty
    movw $0xffff, .Limage+8(%rip)
  .endif
  frstor .Limage(%rip)
  fxam
  fnstsw %ax
  cmpw $\expected, %ax
  jne .Lfail
.endm

_start:
  # Exact native FSW values: TOP7=0x3800, sticky ZE/UE/SF=0x54.
  # C3:C2:C0 normal=010; positive sign clears seeded C1.
  examine 0xc000000000000000, 0x4002, 0x3c54
  # Zero=100, with sign reflected in C1.
  examine 0, 0, 0x7854
  examine 0, 0x8000, 0x7a54
  # Infinity=011, positive and negative.
  examine 0x8000000000000000, 0x7fff, 0x3d54
  examine 0x8000000000000000, 0xffff, 0x3f54
  # Both quiet and signaling NaNs classify as 001 without raising invalid.
  examine 0xc000000000000123, 0x7fff, 0x3954
  examine 0x8000000000000123, 0x7fff, 0x3954
  # Real and pseudo-denormal encodings classify as 110, without setting DE.
  examine 1, 0, 0x7c54
  examine 0x8000000000000001, 0, 0x7c54
  # Nonzero exponent with the explicit integer bit clear: unsupported=000.
  examine 0x4000000000000000, 0x3fff, 0x3854
  # Empty=101. C1 still comes from the physical register's negative sign,
  # independently of the tag that marks it empty.
  examine 0x8000000000000000, 0xbfff, 0x7b54, 1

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
