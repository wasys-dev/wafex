# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -mavx2 -nostdlib -no-pie -Wl,--build-id=none \
#     test/fixtures/elf-vector-compare-256.S -o /tmp/elf-vector-compare-256
#   /tmp/elf-vector-compare-256
#
# These real AVX2 YMM instructions exercise the x86 frontend's i256 integer
# compare producers. Every result aliases the left source; expected masks are
# checked with scalar GPR loads so the oracle does not use another vector
# compare instruction.

.global _start
.type _start,@function

.macro CHECK_COMPARE operation, lhs, rhs, expected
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
eq8_lhs: .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
eq8_rhs: .byte 0,255,2,255,4,255,6,255,8,255,10,255,12,255,14,255,16,255,18,255,20,255,22,255,24,255,26,255,28,255,30,255
gt8_lhs: .byte 1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1
gt8_rhs: .byte 0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1

.p2align 5
eq16_lhs: .word 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
eq16_rhs: .word 0,2,2,4,4,6,6,8,8,10,10,12,12,14,14,16
gt16_lhs: .word 1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1,1,-1
gt16_rhs: .word 0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1

.p2align 5
eq32_lhs: .long 0,1,2,3,4,5,6,7
eq32_rhs: .long 0,2,2,4,4,6,6,8
gt32_lhs: .long 1,-1,1,-1,1,-1,1,-1
gt32_rhs: .long 0,1,0,1,0,1,0,1

.p2align 5
eq64_lhs: .quad 0,1,2,3
eq64_rhs: .quad 0,2,2,4
gt64_lhs: .quad 1,-1,1,-1
gt64_rhs: .quad 0,1,0,1

.p2align 3
expected8: .quad 0x00ff00ff00ff00ff,0x00ff00ff00ff00ff,0x00ff00ff00ff00ff,0x00ff00ff00ff00ff
expected16: .quad 0x0000ffff0000ffff,0x0000ffff0000ffff,0x0000ffff0000ffff,0x0000ffff0000ffff
expected32: .quad 0x00000000ffffffff,0x00000000ffffffff,0x00000000ffffffff,0x00000000ffffffff
expected64: .quad 0xffffffffffffffff,0,0xffffffffffffffff,0
result: .zero 32

.section .text
_start:
  CHECK_COMPARE vpcmpeqb, eq8_lhs, eq8_rhs, expected8
  CHECK_COMPARE vpcmpgtb, gt8_lhs, gt8_rhs, expected8
  CHECK_COMPARE vpcmpeqw, eq16_lhs, eq16_rhs, expected16
  CHECK_COMPARE vpcmpgtw, gt16_lhs, gt16_rhs, expected16
  CHECK_COMPARE vpcmpeqd, eq32_lhs, eq32_rhs, expected32
  CHECK_COMPARE vpcmpgtd, gt32_lhs, gt32_rhs, expected32
  CHECK_COMPARE vpcmpeqq, eq64_lhs, eq64_rhs, expected64
  CHECK_COMPARE vpcmpgtq, gt64_lhs, gt64_rhs, expected64

  # A dead i256 comparison result is architecturally invisible. It must not
  # overwrite either half of another live vector result.
  vmovdqu gt8_lhs(%rip), %ymm2
  vmovdqu gt8_rhs(%rip), %ymm3
  vpcmpeqb %ymm3, %ymm2, %ymm4

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
