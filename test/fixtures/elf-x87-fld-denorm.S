# SPDX-License-Identifier: MIT
# FLD m32/m64 must report source denormals even though widening the value to
# f80 is exact. DM-unmasked FLD still pushes; observe/clear before waiting.
.section .text
.global _start
.type _start,@function
.macro load_case instruction, source, control, status, mantissa, exponent
  fninit
  fnstenv .Lenv(%rip)
  movw $\control, .Lenv(%rip)
  orw $1, .Lenv+4(%rip) # Preserve an already-sticky masked invalid flag.
  fldenv .Lenv(%rip)
  \instruction \source(%rip)
  fnstsw %ax
  fnclex
  cmpw $\status, %ax
  jne .Lfail
  fstpt .Lresult(%rip)
  movabsq $\mantissa, %rax
  cmpq %rax, .Lresult(%rip)
  jne .Lfail
  cmpw $\exponent, .Lresult+8(%rip)
  jne .Lfail
.endm
_start:
  .irp control,0x037f,0x037d
    load_case flds, .Lfzero, \control, 0x3801, 0, 0
    load_case flds, .Lfnegative_zero, \control, 0x3801, 0, 0x8000
    load_case flds, .Lfone, \control, 0x3801, 0x8000000000000000, 0x3fff
    load_case fldl, .Ldzero, \control, 0x3801, 0, 0
    load_case fldl, .Ldnegative_zero, \control, 0x3801, 0, 0x8000
    load_case fldl, .Ldone, \control, 0x3801, 0x8000000000000000, 0x3fff
  .endr
  load_case flds, .Lfdenorm, 0x037f, 0x3803, 0x8000000000000000, 0x3f6a
  load_case flds, .Lfnegative_denorm, 0x037f, 0x3803, 0x8000000000000000, 0xbf6a
  load_case fldl, .Lddenorm, 0x037f, 0x3803, 0x8000000000000000, 0x3bcd
  load_case fldl, .Ldnegative_denorm, 0x037f, 0x3803, 0x8000000000000000, 0xbbcd
  load_case flds, .Lfdenorm, 0x037d, 0xb883, 0x8000000000000000, 0x3f6a
  load_case flds, .Lfnegative_denorm, 0x037d, 0xb883, 0x8000000000000000, 0xbf6a
  load_case fldl, .Lddenorm, 0x037d, 0xb883, 0x8000000000000000, 0x3bcd
  load_case fldl, .Ldnegative_denorm, 0x037d, 0xb883, 0x8000000000000000, 0xbbcd
  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.section .rodata
.balign 8
.Lfzero: .long 0
.Lfnegative_zero: .long 0x80000000
.Lfone: .long 0x3f800000
.Lfdenorm: .long 1
.Lfnegative_denorm: .long 0x80000001
.Ldzero: .quad 0
.Ldnegative_zero: .quad 0x8000000000000000
.Ldone: .quad 0x3ff0000000000000
.Lddenorm: .quad 1
.Ldnegative_denorm: .quad 0x8000000000000001
.section .bss
.balign 16
.Lenv: .skip 28
.Lresult: .skip 10
.section .note.GNU-stack,"",@progbits
