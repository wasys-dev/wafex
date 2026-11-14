# SPDX-License-Identifier: MIT
# Exercise packed CMPPS/CMPPD predicates, DAZ, and IE/DE status.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-compare-state.S \
#   -o /tmp/elf-vector-float-compare-state

.section .rodata
.balign 16
f32_mixed_a:
  .long 0x7fc12345, 0x00000001, 0x7f812345, 0x3f800000
f32_mixed_b:
  .long 0x00000000, 0x00000000, 0x00000000, 0x3f800000
f32_mixed_eq:
  .long 0x00000000, 0x00000000, 0x00000000, 0xffffffff
f32_qnan_a:
  .long 0x7fc12345, 0x3f800000, 0x3f800000, 0x3f800000
f32_qnan_b:
  .long 0x00000000, 0x3f800000, 0x00000000, 0x3f800000
f32_qnan_eq:
  .long 0x00000000, 0xffffffff, 0x00000000, 0xffffffff
f32_qnan_sub_a:
  .long 0x7fc12345, 0x00000000, 0x00000000, 0x00000000
f32_qnan_sub_b:
  .long 0x00000001, 0x00000000, 0x00000000, 0x00000000
f32_daz_a:
  .long 0x00000001, 0x80000001, 0x00000003, 0x80000002
f32_daz_b:
  .long 0x00000000, 0x00000000, 0x00000003, 0x80000002
f32_all_equal:
  .long 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff
.balign 16
f64_mixed_a:
  .quad 0x7ff8123456789abc, 0x0000000000000001
f64_mixed_b:
  .quad 0x0000000000000000, 0x0000000000000000
f64_mixed_eq:
  .quad 0x0000000000000000, 0x0000000000000000
f64_daz_a:
  .quad 0x8000000000000001, 0x0000000000000001
f64_daz_b:
  .quad 0x0000000000000000, 0x0000000000000000
f64_all_equal:
  .quad 0xffffffffffffffff, 0xffffffffffffffff
mxcsr_masked:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0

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
  # Quiet EQ ignores qNaN, but sNaN raises IE and a separate denormal lane
  # raises DE. The per-lane exceptions accumulate as IE|DE.
  ldmxcsr mxcsr_masked(%rip)
  movdqu f32_mixed_a(%rip), %xmm0
  movdqu f32_mixed_b(%rip), %xmm1
  cmpps $0, %xmm1, %xmm0
  CHECK_VECTOR f32_mixed_eq, 1
  CHECK_FLAGS 3, 2

  # qNaN alone is quiet for EQ_OQ and does not set IE.
  ldmxcsr mxcsr_masked(%rip)
  movdqu f32_qnan_a(%rip), %xmm0
  movdqu f32_qnan_b(%rip), %xmm1
  cmpps $0, %xmm1, %xmm0
  CHECK_VECTOR f32_qnan_eq, 3
  CHECK_FLAGS 0, 4

  # A qNaN and denormal in the same compare lane suppress DE; the signaling
  # LT_OS predicate still raises IE for that qNaN.
  ldmxcsr mxcsr_masked(%rip)
  movdqu f32_qnan_sub_a(%rip), %xmm0
  movdqu f32_qnan_sub_b(%rip), %xmm1
  cmpps $0, %xmm1, %xmm0
  CHECK_FLAGS 0, 5
  ldmxcsr mxcsr_masked(%rip)
  movdqu f32_qnan_sub_a(%rip), %xmm0
  movdqu f32_qnan_sub_b(%rip), %xmm1
  cmpps $1, %xmm1, %xmm0
  CHECK_FLAGS 1, 6

  # With DAZ, signed subnormal inputs compare as signed zeros and do not raise
  # DE. Without DAZ the separate denormal lane in f64_mixed_a raises DE.
  ldmxcsr mxcsr_daz(%rip)
  movdqu f32_daz_a(%rip), %xmm0
  movdqu f32_daz_b(%rip), %xmm1
  cmpps $0, %xmm1, %xmm0
  CHECK_VECTOR f32_all_equal, 7
  CHECK_FLAGS 0, 8

  ldmxcsr mxcsr_masked(%rip)
  movdqu f64_mixed_a(%rip), %xmm0
  movdqu f64_mixed_b(%rip), %xmm1
  cmppd $0, %xmm1, %xmm0
  CHECK_VECTOR f64_mixed_eq, 9
  CHECK_FLAGS 2, 10

  ldmxcsr mxcsr_daz(%rip)
  movdqu f64_daz_a(%rip), %xmm0
  movdqu f64_daz_b(%rip), %xmm1
  cmppd $0, %xmm1, %xmm0
  CHECK_VECTOR f64_all_equal, 11
  CHECK_FLAGS 0, 12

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
