# SPDX-License-Identifier: MIT
# Build and run on an x86-64 host:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-x87-reduced-transcendental.S \
#   -o /tmp/elf-x87-reduced-transcendental && /tmp/elf-x87-reduced-transcendental
.text
.global _start

.macro CHECK64 offset, value
  movabs $\value, %rax
  cmpq %rax, result+\offset(%rip)
  jne .Lfail
.endm

_start:
  # The reduced x87 paths must leave the guest's SSE control/status word alone.
  ldmxcsr mxcsr_seed(%rip)
  stmxcsr mxcsr_before(%rip)

  fldz
  fsin
  fstpl result+0(%rip)

  fldz
  fcos
  fstpl result+8(%rip)

  # FPTAN pushes 1.0 above the tangent result.
  fldz
  fptan
  fstp %st(0)
  fstpl result+16(%rip)

  fldz
  f2xm1
  fstpl result+24(%rip)
  fld1
  f2xm1
  fstpl result+32(%rip)

  # FPATAN computes atan2(ST(1), ST(0)); use atan2(0, 1) == 0.
  fldz
  fld1
  fpatan
  fstpl result+40(%rip)

  # FPREM uses truncating quotient: 7 % 2 == 1.
  fldl two(%rip)
  fldl seven(%rip)
  fprem
  fstpl result+48(%rip)
  fstp %st(0)

  # FPREM1 uses nearest quotient: 7 remainder 2 == -1.
  fldl two(%rip)
  fldl seven(%rip)
  fprem1
  fstpl result+56(%rip)
  fstp %st(0)

  # 1.5 * 2^3 = 12.
  fldl three(%rip)
  fldl onehalf(%rip)
  fscale
  fstpl result+64(%rip)
  fstp %st(0)

  # 3*log2(2) and 3*log2(1+1) are both exactly 3.
  fldl three(%rip)
  fldl two(%rip)
  fyl2x
  fstpl result+72(%rip)

  fldl three(%rip)
  fld1
  fyl2xp1
  fstpl result+80(%rip)

  # FSINCOS returns cosine in ST(0), sine in ST(1).
  fldz
  fsincos
  fstpl result+96(%rip)
  fstpl result+88(%rip)

  stmxcsr mxcsr_after(%rip)

  CHECK64 0, 0x0000000000000000
  CHECK64 8, 0x3ff0000000000000
  CHECK64 16, 0x0000000000000000
  CHECK64 24, 0x0000000000000000
  CHECK64 32, 0x3ff0000000000000
  CHECK64 40, 0x0000000000000000
  CHECK64 48, 0x3ff0000000000000
  CHECK64 56, 0xbff0000000000000
  CHECK64 64, 0x4028000000000000
  CHECK64 72, 0x4008000000000000
  CHECK64 80, 0x4008000000000000
  CHECK64 88, 0x0000000000000000
  CHECK64 96, 0x3ff0000000000000

  cmpl $0x1f80, mxcsr_before(%rip)
  jne .Lfail
  cmpl $0x1f80, mxcsr_after(%rip)
  jne .Lfail

  mov $60, %eax
  xor %edi, %edi
  syscall

.Lfail:
  mov $60, %eax
  mov $1, %edi
  syscall

.data
.balign 8
mxcsr_seed:
  .long 0x1f80
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0
.balign 8
two:
  .double 2.0
three:
  .double 3.0
seven:
  .double 7.0
onehalf:
  .double 1.5
result:
  .zero 104

.section .note.GNU-stack,"",@progbits
