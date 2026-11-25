# SPDX-License-Identifier: MIT
# Exact FXTRACT results and status, including raw f80 inputs that must not
# undergo a reduced-precision conversion while the fixture constructs them.
.section .text
.global _start
.type _start,@function

.macro prepare mantissa, exponent, pushes=1, sticky=0, control=0x037f
  fninit
  .rept \pushes
    fld1
  .endr
  fnsave .Limage(%rip)
  movabsq $\mantissa, %rax
  movq %rax, .Limage+28(%rip)
  movw $\exponent, .Limage+36(%rip)
  orw $\sticky, .Limage+4(%rip)
  movw $\control, .Limage(%rip)
  frstor .Limage(%rip)
.endm

.macro extract status
  fxtract
  fnstsw %ax
  # C0/C2/C3 are undefined. Inspect exception bits, SF/ES/B, C1 and TOP.
  andl $0xbaff, %eax
  cmpl $\status, %eax
  jne .Lfail
  fnsave .Limage(%rip)
.endm

.macro value index, mantissa, exponent
  movabsq $\mantissa, %rax
  cmpq %rax, .Limage+28+(\index*10)(%rip)
  jne .Lfail
  cmpw $\exponent, .Limage+36+(\index*10)(%rip)
  jne .Lfail
.endm

.macro occupancy expected
  # Compare only empty/nonempty physical FTW slots, not full tag classes.
  movzwl .Limage+8(%rip), %eax
  xorl %ecx, %ecx
  xorl %edx, %edx
.Ltags\@:
  movl %eax, %ebx
  andl $3, %ebx
  cmpl $3, %ebx
  setne %bl
  movzbl %bl, %ebx
  shll %cl, %ebx
  orl %ebx, %edx
  shrl $2, %eax
  incl %ecx
  cmpl $8, %ecx
  jne .Ltags\@
  cmpl $\expected, %edx
  jne .Lfail
.endm

_start:
  # 12 = 1.5 * 2^3. Keep existing IE/DE/ZE/SF sticky, clear prior C1.
  prepare 0xc000000000000000, 0x4002, 1, 0x0247
  extract 0x3047
  value 0, 0xc000000000000000, 0x3fff
  value 1, 0xc000000000000000, 0x4000
  occupancy 0xc0

  # Minimum raw f80 subnormal = 1 * 2^-16445; DE is raised, no inexact.
  prepare 1, 0
  extract 0x3002
  value 0, 0x8000000000000000, 0x3fff
  value 1, 0x807a000000000000, 0xc00d
  occupancy 0xc0

  prepare 0, 0
  extract 0x3004
  value 0, 0, 0
  value 1, 0x8000000000000000, 0xffff
  occupancy 0xc0

  prepare 0, 0x8000
  extract 0x3004
  value 0, 0, 0x8000
  value 1, 0x8000000000000000, 0xffff
  occupancy 0xc0

  # Signaling NaN is quieted in both outputs without losing its payload.
  prepare 0x8000000000000123, 0x7fff
  extract 0x3001
  value 0, 0xc000000000000123, 0x7fff
  value 1, 0xc000000000000123, 0x7fff
  occupancy 0xc0

  prepare 0xc000000000000123, 0x7fff
  extract 0x3000
  value 0, 0xc000000000000123, 0x7fff
  value 1, 0xc000000000000123, 0x7fff
  occupancy 0xc0

  prepare 0x8000000000000000, 0x7fff
  extract 0x3000
  value 0, 0x8000000000000000, 0x7fff
  value 1, 0x8000000000000000, 0x7fff
  occupancy 0xc0

  # Masked stack underflow creates two indefinite values and advances TOP.
  prepare 0, 0, 0
  extract 0x3841
  value 0, 0xc000000000000000, 0xffff
  value 1, 0xc000000000000000, 0xffff
  occupancy 0x81

  # Masked stack overflow retains a full stack and reports C1 as well as SF.
  prepare 0x8000000000000000, 0x3fff, 8
  extract 0x3a41
  value 0, 0xc000000000000000, 0xffff
  value 1, 0xc000000000000000, 0xffff
  occupancy 0xff
  .irp index,2,3,4,5,6,7
    value \index, 0x8000000000000000, 0x3fff
  .endr

  # Unmasked zero: no push or source mutation; only pending ZE/ES/B appear.
  # Clear the pending fault before any subsequent waiting instruction. FWAIT
  # signal delivery is deliberately outside this fixture's scope.
  prepare 0, 0x8000, 1, 0, 0x037b
  fxtract
  fnstsw %ax
  fnclex
  andl $0xbaff, %eax
  cmpl $0xb884, %eax
  jne .Lfail
  fnstsw %ax
  andl $0xbaff, %eax
  cmpl $0x3800, %eax
  jne .Lfail
  fnsave .Limage(%rip)
  value 0, 0, 0x8000
  occupancy 0x80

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
