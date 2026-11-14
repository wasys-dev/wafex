# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -mavx2 -mavx512f -mavx512vl -nostdlib -no-pie -Wl,--build-id=none \
#     test/fixtures/elf-vector-minmax-256.S -o /tmp/elf-vector-minmax-256
#   /tmp/elf-vector-minmax-256
#
# The AVX2 cases cover real YMM integer min/max operations for 8/16/32-bit
# lanes. The qword cases use AVX512VL and execute only when CPUID and XCR0
# report that the host can run them. Scalar GPR comparisons provide the result
# oracle, independent of vector min/max.

.global _start
.type _start,@function

.macro CHECK_MINMAX operation, lhs, rhs, expected
  vmovdqu \lhs(%rip), %ymm0
  vmovdqu \rhs(%rip), %ymm1
  \operation %ymm1, %ymm0, %ymm0
  vmovdqu %ymm0, result(%rip)
  mov result+0(%rip), %rax
  cmp \expected+0(%rip), %rax
  jne fail
  mov result+8(%rip), %rax
  cmp \expected+8(%rip), %rax
  jne fail
  mov result+16(%rip), %rax
  cmp \expected+16(%rip), %rax
  jne fail
  mov result+24(%rip), %rax
  cmp \expected+24(%rip), %rax
  jne fail
.endm

.section .data
.p2align 5
lhs8: .byte 1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1
rhs8: .byte 2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1

.p2align 5
lhs16: .word 1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1
rhs16: .word 2,1,2,1,2,1,2,1,2,1,2,1,2,1,2,1

.p2align 5
lhs32: .long 1,-1,1,-1,1,-1,1,-1
rhs32: .long 2,1,2,1,2,1,2,1

.p2align 5
lhs64: .quad 1,-1,1,-1
rhs64: .quad 2,1,2,1

.p2align 3
umin8:  .quad 0x0101010101010101,0x0101010101010101,0x0101010101010101,0x0101010101010101
umax8:  .quad 0xff02ff02ff02ff02,0xff02ff02ff02ff02,0xff02ff02ff02ff02,0xff02ff02ff02ff02
smin8:  .quad 0xff01ff01ff01ff01,0xff01ff01ff01ff01,0xff01ff01ff01ff01,0xff01ff01ff01ff01
smax8:  .quad 0x0102010201020102,0x0102010201020102,0x0102010201020102,0x0102010201020102

umin16: .quad 0x0001000100010001,0x0001000100010001,0x0001000100010001,0x0001000100010001
umax16: .quad 0xffff0002ffff0002,0xffff0002ffff0002,0xffff0002ffff0002,0xffff0002ffff0002
smin16: .quad 0xffff0001ffff0001,0xffff0001ffff0001,0xffff0001ffff0001,0xffff0001ffff0001
smax16: .quad 0x0001000200010002,0x0001000200010002,0x0001000200010002,0x0001000200010002

umin32: .quad 0x0000000100000001,0x0000000100000001,0x0000000100000001,0x0000000100000001
umax32: .quad 0xffffffff00000002,0xffffffff00000002,0xffffffff00000002,0xffffffff00000002
smin32: .quad 0xffffffff00000001,0xffffffff00000001,0xffffffff00000001,0xffffffff00000001
smax32: .quad 0x0000000100000002,0x0000000100000002,0x0000000100000002,0x0000000100000002

umin64: .quad 1,1,1,1
umax64: .quad 2,-1,2,-1
smin64: .quad 1,-1,1,-1
smax64: .quad 2,1,2,1
result: .zero 32

.section .text
_start:
  CHECK_MINMAX vpminub, lhs8, rhs8, umin8
  CHECK_MINMAX vpmaxub, lhs8, rhs8, umax8
  CHECK_MINMAX vpminsb, lhs8, rhs8, smin8
  CHECK_MINMAX vpmaxsb, lhs8, rhs8, smax8
  CHECK_MINMAX vpminuw, lhs16, rhs16, umin16
  CHECK_MINMAX vpmaxuw, lhs16, rhs16, umax16
  CHECK_MINMAX vpminsw, lhs16, rhs16, smin16
  CHECK_MINMAX vpmaxsw, lhs16, rhs16, smax16
  CHECK_MINMAX vpminud, lhs32, rhs32, umin32
  CHECK_MINMAX vpmaxud, lhs32, rhs32, umax32
  CHECK_MINMAX vpminsd, lhs32, rhs32, smin32
  CHECK_MINMAX vpmaxsd, lhs32, rhs32, smax32

  # Keep the qword producer path conditional so this fixture also runs on AVX2
  # hosts without AVX512. The check follows the architectural OS state gate.
  xor %eax, %eax
  cpuid
  cmp $7, %eax
  jb done_qword
  mov $1, %eax
  cpuid
  bt $27, %ecx
  jnc done_qword
  bt $28, %ecx
  jnc done_qword
  mov $7, %eax
  xor %ecx, %ecx
  cpuid
  bt $16, %ebx
  jnc done_qword
  bt $31, %ebx
  jnc done_qword
  xor %ecx, %ecx
  xgetbv
  and $0xe6, %eax
  cmp $0xe6, %eax
  jne done_qword

  CHECK_MINMAX vpminuq, lhs64, rhs64, umin64
  CHECK_MINMAX vpmaxuq, lhs64, rhs64, umax64
  CHECK_MINMAX vpminsq, lhs64, rhs64, smin64
  CHECK_MINMAX vpmaxsq, lhs64, rhs64, smax64

done_qword:
  # A dead i256 min/max is pure and must not write either half of another value.
  vmovdqu lhs8(%rip), %ymm2
  vmovdqu rhs8(%rip), %ymm3
  vpminub %ymm3, %ymm2, %ymm4

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
