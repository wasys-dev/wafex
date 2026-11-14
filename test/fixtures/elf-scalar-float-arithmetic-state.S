# SPDX-License-Identifier: MIT
# Check scalar SSE add/sub/mul/div rounding, sticky precision status, and
# preservation of Vector1 upper lanes for a VEX destination distinct from it.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-float-arithmetic-state.S \
#   -o /tmp/elf-scalar-float-arithmetic-state

.section .rodata
.balign 16
f32_one:
  .long 0x3f800000, 0x11223344, 0x55667788, 0x99aabbcc
f32_half_ulp:
  .long 0x33800000, 0xaabbccdd, 0x10203040, 0x50607080 # 2^-24
f32_sub_half_ulp:
  .long 0x33000000, 0xdeadbeef, 0xcafebabe, 0x13579bdf # 2^-25
f32_mul_value:
  .long 0x3f800001, 0x01020304, 0x11121314, 0x21222324 # 1 + 2^-23
f32_three:
  .long 0x40400000, 0x22334455, 0x66778899, 0xaabbccdd
f32_zero:
  .long 0x00000000, 0x33445566, 0x778899aa, 0xbbccddee
f32_inf:
  .long 0x7f800000, 0x44556677, 0x8899aabb, 0xccddeeff

f32_expect_add_up:
  .long 0x3f800001, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_sub_down:
  .long 0x3f7fffff, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_mul_up:
  .long 0x3f800003, 0x01020304, 0x11121314, 0x21222324
f32_expect_div_nearest:
  .long 0x3eaaaaab, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_divzero:
  .long 0x7f800000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_exact:
  .long 0x40000000, 0x11223344, 0x55667788, 0x99aabbcc

.balign 16
f64_one:
  .quad 0x3ff0000000000000, 0x1122334455667788
f64_half_ulp:
  .quad 0x3ca0000000000000, 0xaabbccddeeff0011 # 2^-53
f64_sub_half_ulp:
  .quad 0x3c90000000000000, 0x1020304050607080 # 2^-54
f64_mul_value:
  .quad 0x3ff0000000000001, 0x2233445566778899 # 1 + 2^-52
f64_three:
  .quad 0x4008000000000000, 0x33445566778899aa
f64_zero:
  .quad 0x0000000000000000, 0x445566778899aabb

f64_expect_add_up:
  .quad 0x3ff0000000000001, 0x1122334455667788
f64_expect_sub_down:
  .quad 0x3fefffffffffffff, 0x1122334455667788
f64_expect_mul_up:
  .quad 0x3ff0000000000003, 0x2233445566778899
f64_expect_div_nearest:
  .quad 0x3fd5555555555555, 0x1122334455667788
f64_expect_exact:
  .quad 0x4000000000000000, 0x1122334455667788

mxcsr_nearest:
  .long 0x00001f80
mxcsr_up:
  .long 0x00005f80
mxcsr_down:
  .long 0x00003f80
mxcsr_existing_de:
  .long 0x00001f82

.macro CHECK_STATUS expected, code
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  je .Lstatus_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lstatus_ok\@:
.endm

.macro CHECK_VECTOR expected, flags, code
  movdqu \expected(%rip), %xmm3
  pcmpeqb %xmm3, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  je .Lvector_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lvector_ok\@:
  CHECK_STATUS \flags, \code
.endm

.section .text
.global _start
.type _start,@function
_start:
  # VEX source1 is xmm2 while the destination is xmm0; RC=up selects next f32.
  ldmxcsr mxcsr_up(%rip)
  movdqu f32_one(%rip), %xmm2
  movdqu f32_half_ulp(%rip), %xmm1
  vaddss %xmm1, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_add_up, 0x20, 1

  ldmxcsr mxcsr_up(%rip)
  movdqu f64_one(%rip), %xmm0
  movdqu f64_half_ulp(%rip), %xmm1
  addsd %xmm1, %xmm0
  CHECK_VECTOR f64_expect_add_up, 0x20, 2

  # RC=down rounds exact halfway subtraction toward the predecessor.
  ldmxcsr mxcsr_down(%rip)
  movdqu f32_one(%rip), %xmm0
  movdqu f32_sub_half_ulp(%rip), %xmm1
  subss %xmm1, %xmm0
  CHECK_VECTOR f32_expect_sub_down, 0x20, 3

  ldmxcsr mxcsr_down(%rip)
  movdqu f64_one(%rip), %xmm0
  movdqu f64_sub_half_ulp(%rip), %xmm1
  subsd %xmm1, %xmm0
  CHECK_VECTOR f64_expect_sub_down, 0x20, 4

  # RC=up exposes an inexact multiplication in both scalar widths.
  ldmxcsr mxcsr_up(%rip)
  movdqu f32_mul_value(%rip), %xmm0
  mulss %xmm0, %xmm0
  CHECK_VECTOR f32_expect_mul_up, 0x20, 5

  ldmxcsr mxcsr_up(%rip)
  movdqu f64_mul_value(%rip), %xmm0
  mulsd %xmm0, %xmm0
  CHECK_VECTOR f64_expect_mul_up, 0x20, 6

  # Division by three sets PE; division by zero sets ZE.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_one(%rip), %xmm0
  divss f32_three(%rip), %xmm0
  CHECK_VECTOR f32_expect_div_nearest, 0x20, 7

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_one(%rip), %xmm0
  divsd f64_three(%rip), %xmm0
  CHECK_VECTOR f64_expect_div_nearest, 0x20, 8

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_one(%rip), %xmm0
  divss f32_zero(%rip), %xmm0
  CHECK_VECTOR f32_expect_divzero, 0x04, 9

  # Exact arithmetic leaves an older sticky DE untouched.
  ldmxcsr mxcsr_existing_de(%rip)
  movdqu f32_one(%rip), %xmm0
  addss %xmm0, %xmm0
  CHECK_VECTOR f32_expect_exact, 0x02, 10

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .data
.balign 4
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
