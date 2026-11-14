# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-integer-float.S -o /tmp/elf-scalar-integer-float && /tmp/elf-scalar-integer-float
.text
.global _start

.macro CHECK_CVTSI2SS32 mode, value, expected, precision
  ldmxcsr \mode(%rip)
  movdqu dest_ss(%rip), %xmm0
  movl $\value, %eax
  cvtsi2ss %eax, %xmm0
  movd %xmm0, %r11d
  cmpl $\expected, %r11d
  jne .Lfail
  movdqu dest_ss(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %edx
  andl $0xfff0, %edx
  cmpl $0xfff0, %edx
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  .if \precision
    testl $0x20, mxcsr_result(%rip)
    jz .Lfail
  .else
    testl $0x20, mxcsr_result(%rip)
    jnz .Lfail
  .endif
.endm

.macro CHECK_CVTSI2SS64 mode, value, expected, precision
  ldmxcsr \mode(%rip)
  movdqu dest_ss(%rip), %xmm0
  movabsq $\value, %rax
  cvtsi2ss %rax, %xmm0
  movd %xmm0, %r11d
  cmpl $\expected, %r11d
  jne .Lfail
  movdqu dest_ss(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %edx
  andl $0xfff0, %edx
  cmpl $0xfff0, %edx
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  .if \precision
    testl $0x20, mxcsr_result(%rip)
    jz .Lfail
  .else
    testl $0x20, mxcsr_result(%rip)
    jnz .Lfail
  .endif
.endm

.macro CHECK_CVTSI2SD32 mode, value, expected, precision
  ldmxcsr \mode(%rip)
  movdqu dest_sd(%rip), %xmm0
  movl $\value, %eax
  cvtsi2sd %eax, %xmm0
  movq %xmm0, %r11
  movabsq $\expected, %r10
  cmpq %r10, %r11
  jne .Lfail
  movdqu dest_sd(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %edx
  andl $0xff00, %edx
  cmpl $0xff00, %edx
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  .if \precision
    testl $0x20, mxcsr_result(%rip)
    jz .Lfail
  .else
    testl $0x20, mxcsr_result(%rip)
    jnz .Lfail
  .endif
.endm

.macro CHECK_CVTSI2SD64 mode, value, expected, precision
  ldmxcsr \mode(%rip)
  movdqu dest_sd(%rip), %xmm0
  movabsq $\value, %rax
  cvtsi2sd %rax, %xmm0
  movq %xmm0, %r11
  movabsq $\expected, %r10
  cmpq %r10, %r11
  jne .Lfail
  movdqu dest_sd(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %edx
  andl $0xff00, %edx
  cmpl $0xff00, %edx
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  .if \precision
    testl $0x20, mxcsr_result(%rip)
    jz .Lfail
  .else
    testl $0x20, mxcsr_result(%rip)
    jnz .Lfail
  .endif
.endm

_start:
  # CVTSI2SS from signed i32: all RC modes for both signs of 2^24+1.
  CHECK_CVTSI2SS32 mxcsr_nearest, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS32 mxcsr_down, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS32 mxcsr_up, 16777217, 0x4b800001, 1
  CHECK_CVTSI2SS32 mxcsr_zero, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS32 mxcsr_nearest, -16777217, 0xcb800000, 1
  CHECK_CVTSI2SS32 mxcsr_down, -16777217, 0xcb800001, 1
  CHECK_CVTSI2SS32 mxcsr_up, -16777217, 0xcb800000, 1
  CHECK_CVTSI2SS32 mxcsr_zero, -16777217, 0xcb800000, 1

  # CVTSI2SS REX.W exercises the i64->f32 algorithm, including INT64 endpoints.
  CHECK_CVTSI2SS64 mxcsr_nearest, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS64 mxcsr_down, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS64 mxcsr_up, 16777217, 0x4b800001, 1
  CHECK_CVTSI2SS64 mxcsr_zero, 16777217, 0x4b800000, 1
  CHECK_CVTSI2SS64 mxcsr_nearest, -16777217, 0xcb800000, 1
  CHECK_CVTSI2SS64 mxcsr_down, -16777217, 0xcb800001, 1
  CHECK_CVTSI2SS64 mxcsr_up, -16777217, 0xcb800000, 1
  CHECK_CVTSI2SS64 mxcsr_zero, -16777217, 0xcb800000, 1
  CHECK_CVTSI2SS64 mxcsr_nearest, 0x7fffffffffffffff, 0x5f000000, 1
  CHECK_CVTSI2SS64 mxcsr_down, 0x7fffffffffffffff, 0x5effffff, 1
  CHECK_CVTSI2SS64 mxcsr_up, 0x7fffffffffffffff, 0x5f000000, 1
  CHECK_CVTSI2SS64 mxcsr_zero, 0x7fffffffffffffff, 0x5effffff, 1
  CHECK_CVTSI2SS64 mxcsr_nearest, (-9223372036854775807-1), 0xdf000000, 0

  # CVTSI2SD from signed i32 is exact, including both endpoints.
  CHECK_CVTSI2SD32 mxcsr_nearest, 0x7fffffff, 0x41dfffffffc00000, 0
  CHECK_CVTSI2SD32 mxcsr_nearest, (-2147483647-1), 0xc1e0000000000000, 0

  # CVTSI2SD REX.W uses guest rounding for +/- (2^53+1).
  CHECK_CVTSI2SD64 mxcsr_nearest, 9007199254740993, 0x4340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_down, 9007199254740993, 0x4340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_up, 9007199254740993, 0x4340000000000001, 1
  CHECK_CVTSI2SD64 mxcsr_zero, 9007199254740993, 0x4340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_nearest, -9007199254740993, 0xc340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_down, -9007199254740993, 0xc340000000000001, 1
  CHECK_CVTSI2SD64 mxcsr_up, -9007199254740993, 0xc340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_zero, -9007199254740993, 0xc340000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_nearest, 0x7fffffffffffffff, 0x43e0000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_down, 0x7fffffffffffffff, 0x43dfffffffffffff, 1
  CHECK_CVTSI2SD64 mxcsr_up, 0x7fffffffffffffff, 0x43e0000000000000, 1
  CHECK_CVTSI2SD64 mxcsr_zero, 0x7fffffffffffffff, 0x43dfffffffffffff, 1
  CHECK_CVTSI2SD64 mxcsr_nearest, (-9223372036854775807-1), 0xc3e0000000000000, 0

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
dest_ss:
  .long 0x3eaaaaab, 0x11223344, 0x55667788, 0x99aabbcc
.balign 16
dest_sd:
  .quad 0x3ff0123456789abc, 0xdeadbeefcafef00d

.balign 4
mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
