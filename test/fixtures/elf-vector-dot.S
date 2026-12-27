# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -mavxvnni -mavxvnniint8 -mavx2 -nostdlib -no-pie -Wl,--build-id=none test/fixtures/elf-vector-dot.S \
#     -o /tmp/elf-vector-dot
#
# These are real x86 VPDPBUSD/VPDPBUSDS/VPDPBSSD producers. Explicit VEX encodings
# cover the 128-bit and YMM forms. The Wasm front end lowers them to VUSDot,
# with VSQAdd for the saturating form, without ARM feature overrides. The
# result checks cover wrapping, signed saturation, accumulator/source aliasing,
# and the AVX split 128-bit path.

.global _start
.type _start,@function

.section .data
.p2align 4
accumulator:
  .long 0x7fffffff, -10, 0x7fffffff, 0x80000000
unsigned_bytes:
  .byte 255, 1, 2, 128, 0, 7, 128, 255, 42, 99, 1, 2, 0, 128, 64, 255
signed_bytes:
  .byte -128, 127, -1, 2, 2, -3, 4, -5, 0, 1, -128, 127, -1, -2, -3, -4
expected_wrapping:
  .long 0x7fff81fc, 0xfffffce6, 0x800000e0, 0x7ffffa44
expected_saturating:
  .long 0x7fff81fc, 0xfffffce6, 0x7fffffff, 0x80000000
alias_input:
  .long 0x01010101, 0x01010101, 0x01010101, 0x01010101
expected_alias:
  .long 0x01010105, 0x01010105, 0x01010105, 0x01010105
signed_alias:
  .long 0x80808080, 0x80808080, 0x80808080, 0x80808080
expected_signed_alias:
  .long 0x80818080, 0x80818080, 0x80818080, 0x80818080
.p2align 5
accumulator_256:
  .long 0x7fffffff, -10, 0x7fffffff, 0x80000000, 0, 1, 0x12345678, -1
unsigned_bytes_256:
  .byte 255, 1, 2, 128, 0, 7, 128, 255, 42, 99, 1, 2, 0, 128, 64, 255
  .fill 16, 1, 1
signed_bytes_256:
  .byte -128, 127, -1, 2, 2, -3, 4, -5, 0, 1, -128, 127, -1, -2, -3, -4
  .fill 16, 1, 1
expected_256:
  .long 0x7fff81fc, 0xfffffce6, 0x800000e0, 0x7ffffa44
  .long 4, 5, 0x1234567c, 3
.p2align 5
result_256: .zero 32

.section .text
_start:
  vmovdqa accumulator(%rip), %xmm0
  vmovdqa unsigned_bytes(%rip), %xmm1
  vmovdqa signed_bytes(%rip), %xmm2
  {vex} vpdpbusd %xmm2, %xmm1, %xmm0
  pcmpeqd expected_wrapping(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  vmovdqa accumulator(%rip), %xmm0
  vmovdqa unsigned_bytes(%rip), %xmm1
  vmovdqa signed_bytes(%rip), %xmm2
  {vex} vpdpbusds %xmm2, %xmm1, %xmm0
  pcmpeqd expected_saturating(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # All three operands alias. Each dword's 0x01010101 accumulator gains four
  # products of 1*1, proving the producer observes every old source lane.
  movdqa alias_input(%rip), %xmm0
  {vex} vpdpbusd %xmm0, %xmm0, %xmm0
  pcmpeqd expected_alias(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # Signed * signed dot, with accumulator and both inputs aliased. Each dword
  # gains four products of -128 * -128 (65536), then wraps as an i32 lane.
  movdqa signed_alias(%rip), %xmm0
  {vex} vpdpbssd %xmm0, %xmm0, %xmm0
  pcmpeqd expected_signed_alias(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  # VEX.L=1 uses the frontend's two 128-bit dot operations.
  vmovdqa accumulator_256(%rip), %ymm0
  vmovdqa unsigned_bytes_256(%rip), %ymm1
  vmovdqa signed_bytes_256(%rip), %ymm2
  {vex} vpdpbusd %ymm2, %ymm1, %ymm0
  vmovdqu %ymm0, result_256(%rip)
  movdqu result_256(%rip), %xmm0
  pcmpeqd expected_256(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail
  movdqu result_256+16(%rip), %xmm0
  pcmpeqd expected_256+16(%rip), %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:

  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
