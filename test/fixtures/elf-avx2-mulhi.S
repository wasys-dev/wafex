# SPDX-License-Identifier: MIT
# Standalone x86-64 YMM VPMULHW/VPMULHUW guest fixture. It checks AVX2 and
# OS-enabled YMM state before executing any AVX instructions; exits 77 if absent.
# Build with: cc -mavx2 -nostdlib -static -no-pie -Wl,--build-id=none \
#   test/fixtures/elf-avx2-mulhi.S -o /tmp/elf-avx2-mulhi

.global _start
.text
_start:
#ifndef WAFEX_DIRECT_LOWERING_PROBE
  # Require CPUID leaf 7, XSAVE, OSXSAVE, AVX, XCR0 XMM+YMM state, and AVX2.
  xorl %eax, %eax
  cpuid
  cmpl $7, %eax
  jb unsupported
  movl $1, %eax
  cpuid
  movl %ecx, %eax
  andl $0x1c000000, %eax
  cmpl $0x1c000000, %eax
  jne unsupported
  xorl %ecx, %ecx
  xgetbv
  andl $6, %eax
  cmpl $6, %eax
  jne unsupported
  movl $7, %eax
  xorl %ecx, %ecx
  cpuid
  btl $5, %ebx
  jnc unsupported
#endif

  # Signed high-half multiply, with distinct lane patterns in both YMM halves.
  vmovdqu .Lleft(%rip), %ymm0
  vmovdqu .Lright(%rip), %ymm1
  vpmulhw %ymm1, %ymm0, %ymm2
  vmovdqu .Lexpect_signed(%rip), %ymm3
  vpcmpeqw %ymm3, %ymm2, %ymm2
  vpmovmskb %ymm2, %eax
  cmpl $-1, %eax
  jne fail

  # Unsigned high-half multiply over the same bit patterns.
  vmovdqu .Lleft(%rip), %ymm0
  vmovdqu .Lright(%rip), %ymm1
  vpmulhuw %ymm1, %ymm0, %ymm2
  vmovdqu .Lexpect_unsigned(%rip), %ymm3
  vpcmpeqw %ymm3, %ymm2, %ymm2
  vpmovmskb %ymm2, %eax
  cmpl $-1, %eax
  jne fail

  # Destination aliases the signed first source.
  vmovdqu .Lleft(%rip), %ymm0
  vmovdqu .Lright(%rip), %ymm1
  vpmulhw %ymm1, %ymm0, %ymm0
  vmovdqu .Lexpect_signed(%rip), %ymm3
  vpcmpeqw %ymm3, %ymm0, %ymm0
  vpmovmskb %ymm0, %eax
  cmpl $-1, %eax
  jne fail

  # Destination aliases the unsigned second source.
  vmovdqu .Lleft(%rip), %ymm0
  vmovdqu .Lright(%rip), %ymm1
  vpmulhuw %ymm1, %ymm0, %ymm1
  vmovdqu .Lexpect_unsigned(%rip), %ymm3
  vpcmpeqw %ymm3, %ymm1, %ymm1
  vpmovmskb %ymm1, %eax
  cmpl $-1, %eax
  jne fail

  xorl %edi, %edi
  jmp exit

#ifndef WAFEX_DIRECT_LOWERING_PROBE
unsupported:
  movl $77, %edi
#endif
  jmp exit
fail:
  movl $1, %edi
exit:
  movl $60, %eax
  syscall

.section .rodata
.p2align 5
.Lleft:
  .short 0x8000, 0x7fff, 0xffff, 0x0001, 0x1234, 0xdead, 0x4000, 0xc000
  .short 0x8001, 0x7ffe, 0x0100, 0xff00, 0x3333, 0xaaaa, 0x5555, 0x0000
.Lright:
  .short 0x7fff, 0x7fff, 0xffff, 0x8000, 0x5678, 0x3210, 0x4000, 0x8000
  .short 0x8000, 0x8001, 0xff00, 0x0100, 0xcccc, 0x5555, 0xaaaa, 0xffff
.Lexpect_signed:
  .short 0xc000, 0x3fff, 0x0000, 0xffff, 0x0626, 0xf97b, 0x1000, 0x2000
  .short 0x3fff, 0xc001, 0xffff, 0xffff, 0xf5c2, 0xe38e, 0xe38e, 0x0000
.Lexpect_unsigned:
  .short 0x3fff, 0x3fff, 0xfffe, 0x0000, 0x0626, 0x2b8b, 0x1000, 0x6000
  .short 0x4000, 0x3fff, 0x00ff, 0x00ff, 0x28f5, 0x38e3, 0x38e3, 0x0000

.section .note.GNU-stack,"",@progbits
