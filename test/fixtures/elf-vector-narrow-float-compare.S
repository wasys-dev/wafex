# SPDX-License-Identifier: MIT
# Exercise scalar CMPSS/CMPSD predicates whose frontend emits narrow VFCMPLT/
# VFCMPLE nodes (NLT/NLE/NGT/NGE/GT/GE), plus the scalar ORD/UNO insertion path.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-narrow-float-compare.S \
#   -o /tmp/elf-vector-narrow-float-compare && /tmp/elf-vector-narrow-float-compare

.section .rodata
.balign 16
f32_two:
  .long 0x40000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_one:
  .long 0x3f800000, 0xa1b2c3d4, 0x5a6b7c8d, 0xdeadbeef
f32_qnan:
  .long 0x7fc12345, 0x01020304, 0x55667788, 0x99aabbcc
f32_subnormal_one:
  .long 0x00000001, 0x11223344, 0x55667788, 0x99aabbcc
f32_subnormal_two:
  .long 0x00000002, 0, 0, 0
f32_expect_true:
  .long 0xffffffff, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_false:
  .long 0x00000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_false_one:
  .long 0x00000000, 0xa1b2c3d4, 0x5a6b7c8d, 0xdeadbeef
f32_expect_ord:
  .long 0x00000000, 0x01020304, 0x55667788, 0x99aabbcc
f32_expect_unord:
  .long 0xffffffff, 0x01020304, 0x55667788, 0x99aabbcc
f32_expect_true_qnan:
  .long 0xffffffff, 0x01020304, 0x55667788, 0x99aabbcc
f32_expect_false_qnan:
  .long 0x00000000, 0x01020304, 0x55667788, 0x99aabbcc
.balign 16
f64_two:
  .quad 0x4000000000000000, 0x1122334455667788
f64_one:
  .quad 0x3ff0000000000000, 0xa1b2c3d4e5f60718
f64_qnan:
  .quad 0x7ff8123456789abc, 0x1122334455667788
f64_expect_true:
  .quad 0xffffffffffffffff, 0x1122334455667788
f64_expect_false:
  .quad 0x0000000000000000, 0x1122334455667788
f64_expect_false_one:
  .quad 0x0000000000000000, 0xa1b2c3d4e5f60718
f64_expect_ord:
  .quad 0x0000000000000000, 0x1122334455667788
f64_expect_unord:
  .quad 0xffffffffffffffff, 0x1122334455667788
mxcsr_clean:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0
success_message:
  .ascii "VECTOR_NARROW_FLOAT_COMPARE_OK\n"

.macro CHECK_FLAGS expected, code
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  je .Lflags_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lflags_ok\@:
.endm

.macro CHECK_VECTOR expected, code
  movdqu \expected(%rip), %xmm3
  pcmpeqb %xmm3, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  je .Lvector_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lvector_ok\@:
.endm

.section .text
.global _start
.type _start,@function
_start:
  # CMPSS NLT_US: 2.0 is not less than 1.0; upper lanes remain from lhs.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_two(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  cmpss $5, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_true, 1
  CHECK_FLAGS 0, 2

  # CMPSS NLE_US is false for an ordered less-than input.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_one(%rip), %xmm0
  movdqu f32_two(%rip), %xmm1
  cmpss $6, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_false_one, 3
  CHECK_FLAGS 0, 4

  # Unordered inputs make NLT/NLE true and signaling predicates set IE.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  cmpss $5, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 5
  CHECK_FLAGS 1, 6

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  cmpss $6, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 7
  CHECK_FLAGS 1, 8

  # VEX predicate NLT_UQ is quiet for qNaN while preserving the upper lanes
  # from its first source.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $21, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 29
  CHECK_FLAGS 0, 30

  # VEX predicate NLE_UQ has the same quiet unordered result.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $22, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 31
  CHECK_FLAGS 0, 32

  # NGT/NGE unordered quiet predicates return true without IE; their
  # signaling forms return the same result and set IE.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $26, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 37
  CHECK_FLAGS 0, 38

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $10, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 39
  CHECK_FLAGS 1, 40

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $25, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 41
  CHECK_FLAGS 0, 42

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $9, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_true_qnan, 43
  CHECK_FLAGS 1, 44

  # GT/GE unordered predicates are false; signaling forms still set IE.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $30, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_false_qnan, 45
  CHECK_FLAGS 0, 46

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $14, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_false_qnan, 47
  CHECK_FLAGS 1, 48

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $29, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_false_qnan, 49
  CHECK_FLAGS 0, 50

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  vcmpss $13, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f32_expect_false_qnan, 51
  CHECK_FLAGS 1, 52

  # DAZ turns the two subnormal inputs into equal zeros; without DAZ the
  # comparison sets DE and the NLT predicate is false.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_subnormal_one(%rip), %xmm0
  movdqu f32_subnormal_two(%rip), %xmm1
  cmpss $5, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_false, 9
  CHECK_FLAGS 2, 10

  ldmxcsr mxcsr_daz(%rip)
  movdqu f32_subnormal_one(%rip), %xmm0
  movdqu f32_subnormal_two(%rip), %xmm1
  cmpss $5, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_true, 11
  CHECK_FLAGS 0, 12

  # Quiet ordered/unordered predicates exercise scalar insertion while
  # preserving the inactive lanes.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  cmpss $7, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_ord, 13
  CHECK_FLAGS 0, 14

  ldmxcsr mxcsr_clean(%rip)
  movdqu f32_qnan(%rip), %xmm0
  movdqu f32_one(%rip), %xmm1
  cmpss $3, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_unord, 15
  CHECK_FLAGS 0, 16

  # Repeat the narrow NLT/NLE path for f64.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_two(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  cmpsd $5, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_true, 17
  CHECK_FLAGS 0, 18

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_one(%rip), %xmm0
  movdqu f64_two(%rip), %xmm1
  cmpsd $6, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_false_one, 19
  CHECK_FLAGS 0, 20

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  cmpsd $5, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_true, 21
  CHECK_FLAGS 1, 22

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  cmpsd $6, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_true, 23
  CHECK_FLAGS 1, 24

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  vcmpsd $21, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f64_expect_true, 33
  CHECK_FLAGS 0, 34

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  vcmpsd $22, %xmm1, %xmm0, %xmm2
  movaps %xmm2, %xmm0
  CHECK_VECTOR f64_expect_true, 35
  CHECK_FLAGS 0, 36

  # Quiet ORD/UNO predicates are also exercised at f64 width.
  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  cmpsd $7, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_ord, 25
  CHECK_FLAGS 0, 26

  ldmxcsr mxcsr_clean(%rip)
  movdqu f64_qnan(%rip), %xmm0
  movdqu f64_one(%rip), %xmm1
  cmpsd $3, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_unord, 27
  CHECK_FLAGS 0, 28

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $31, %edx
  syscall
  xor %edi, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .bss
.balign 4
mxcsr_result:
  .long 0
.section .note.GNU-stack,"",@progbits
