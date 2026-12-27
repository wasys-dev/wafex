# SPDX-License-Identifier: MIT
# Build and run as a native oracle:
#   cc -mavx2 -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-avx2-scalar-shift.S -o /tmp/elf-avx2-scalar-shift
#   /tmp/elf-avx2-scalar-shift

.text
.macro CHECK expected
  vpcmpeqb \expected(%rip), %ymm0, %ymm14
  vpmovmskb %ymm14, %eax
  cmpl $-1, %eax
  jne .Lfail
.endm

.globl _start
.type _start,@function
_start:
  # The VEX scalar count comes from the low qword of an XMM operand. The upper
  # qword is intentionally nonzero, and the first case aliases count and dest.
  vmovdqu .Lwords(%rip), %ymm1
  vmovdqu .Lcount1(%rip), %xmm0
  vpsllw %xmm0, %ymm1, %ymm0
  CHECK .Lwords_left1

  vmovdqu .Lwords(%rip), %ymm1
  vmovdqu .Lcount15(%rip), %xmm2
  vpsrlw %xmm2, %ymm1, %ymm0
  CHECK .Lwords_right15

  vmovdqu .Lwords(%rip), %ymm1
  vmovdqu .Lcount16(%rip), %xmm2
  vpsraw %xmm2, %ymm1, %ymm0
  CHECK .Lwords_arith16

  vmovdqu .Ldwords(%rip), %ymm1
  vmovdqu .Lcount1(%rip), %xmm2
  vpslld %xmm2, %ymm1, %ymm0
  CHECK .Ldwords_left1

  # The count's bit 32 is inside the low qword and must force zero. The data
  # and destination alias here; the high qword of XMM2 is also nonzero.
  vmovdqu .Ldwords(%rip), %ymm0
  vmovdqu .Lcount_large(%rip), %xmm2
  vpsrld %xmm2, %ymm0, %ymm0
  CHECK .Lzero

  vmovdqu .Ldwords(%rip), %ymm1
  vmovdqu .Lcount3(%rip), %xmm2
  vpsrad %xmm2, %ymm1, %ymm0
  CHECK .Ldwords_arith3

  vmovdqu .Lqwords(%rip), %ymm1
  vmovdqu .Lcount63(%rip), %xmm2
  vpsllq %xmm2, %ymm1, %ymm0
  CHECK .Lqwords_left63

  vmovdqu .Lqwords(%rip), %ymm1
  vmovdqu .Lcount64(%rip), %xmm2
  vpsrlq %xmm2, %ymm1, %ymm0
  CHECK .Lzero

  # This second out-of-range qword count detects implementations which only
  # test the low 32 count bits before narrowing to a Wasm SIMD shift amount.
  vmovdqu .Lqwords(%rip), %ymm1
  vmovdqu .Lcount_large(%rip), %xmm2
  vpsrlq %xmm2, %ymm1, %ymm0
  CHECK .Lzero

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.p2align 5
.Lwords:
  .short 0x8001, 0x7fff, 0x1234, 0xffff, 0x0001, 0x4000, 0x3333, 0xaaaa
  .short 0x1357, 0x2468, 0x9876, 0x8000, 0x0f0f, 0xf0f0, 0x00ff, 0xff00
.Lwords_left1:
  .short 0x0002, 0xfffe, 0x2468, 0xfffe, 0x0002, 0x8000, 0x6666, 0x5554
  .short 0x26ae, 0x48d0, 0x30ec, 0x0000, 0x1e1e, 0xe1e0, 0x01fe, 0xfe00
.Lwords_right15:
  .short 0x0001, 0x0000, 0x0000, 0x0001, 0x0000, 0x0000, 0x0000, 0x0001
  .short 0x0000, 0x0000, 0x0001, 0x0001, 0x0000, 0x0001, 0x0000, 0x0001
.Lwords_arith16:
  .short 0xffff, 0x0000, 0x0000, 0xffff, 0x0000, 0x0000, 0x0000, 0xffff
  .short 0x0000, 0x0000, 0xffff, 0xffff, 0x0000, 0xffff, 0x0000, 0xffff

.p2align 5
.Ldwords:
  .long 0x80000001, 0x7fffffff, 0x12345678, 0xffffffff
  .long 0x00000001, 0x40000000, 0xdeadbeef, 0x00ff00ff
.Ldwords_left1:
  .long 0x00000002, 0xfffffffe, 0x2468acf0, 0xfffffffe
  .long 0x00000002, 0x80000000, 0xbd5b7dde, 0x01fe01fe
.Ldwords_arith3:
  .long 0xf0000000, 0x0fffffff, 0x02468acf, 0xffffffff
  .long 0x00000000, 0x08000000, 0xfbd5b7dd, 0x001fe01f

.p2align 5
.Lqwords:
  .quad 0x8000000000000001, 0x7fffffffffffffff
  .quad 0x0123456789abcdef, 0xffff0000ffff0000
.Lqwords_left63:
  .quad 0x8000000000000000, 0x8000000000000000
  .quad 0x8000000000000000, 0x0000000000000000

.p2align 4
.Lcount1:      .quad 1, 0xffffffffffffffff
.Lcount3:      .quad 3, 0x876543210fedcba9
.Lcount15:     .quad 15, 0xfedcba9876543210
.Lcount16:     .quad 16, 0xffffffff00000000
.Lcount63:     .quad 63, 0xaaaaaaaaaaaaaaaa
.Lcount64:     .quad 64, 0x5555555555555555
.Lcount_large: .quad 0x0000000100000000, 0xffffffffffffffff
.Lzero:        .zero 32
