// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -mavx -mf16c -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-vector-widen-high.S -o /tmp/elf-vector-widen-high
.global _start
.type _start,@function

.section .rodata
.balign 16
f32_source:
  .long 0x3f800000, 0xc0000000, 0x40600000, 0xc0900000
f16_source:
  .short 0x3c00, 0xc000, 0x4200, 0xc400, 0x4500, 0xc600, 0x4780, 0xc800
pass_token:
  .ascii "VECTOR_WIDEN_HIGH_OK\n"
.set pass_token_len, .-pass_token

.section .bss
.balign 32
f64_result:
  .zero 32
f32_result:
  .zero 32

.section .text
_start:
  // CVTPS2PD ymm,xmm exercises widening of the input's high two f32 lanes.
  vmovups f32_source(%rip), %xmm0
  vcvtps2pd %xmm0, %ymm1
  vmovupd %ymm1, f64_result(%rip)
  cmpl $0x00000000, f64_result+0(%rip)
  jne .Lfail_f32
  cmpl $0x3ff00000, f64_result+4(%rip)
  jne .Lfail_f32
  cmpl $0x00000000, f64_result+8(%rip)
  jne .Lfail_f32
  cmpl $0xc0000000, f64_result+12(%rip)
  jne .Lfail_f32
  cmpl $0x00000000, f64_result+16(%rip)
  jne .Lfail_f32
  cmpl $0x400c0000, f64_result+20(%rip)
  jne .Lfail_f32
  cmpl $0x00000000, f64_result+24(%rip)
  jne .Lfail_f32
  cmpl $0xc0120000, f64_result+28(%rip)
  jne .Lfail_f32

  // VCVTPH2PS ymm,xmm exercises widening of the input's high four f16 lanes.
  vmovdqu f16_source(%rip), %xmm0
  vcvtph2ps %xmm0, %ymm1
  vmovups %ymm1, f32_result(%rip)
  cmpl $0x3f800000, f32_result+0(%rip)
  jne .Lfail_f16
  cmpl $0xc0000000, f32_result+4(%rip)
  jne .Lfail_f16
  cmpl $0x40400000, f32_result+8(%rip)
  jne .Lfail_f16
  cmpl $0xc0800000, f32_result+12(%rip)
  jne .Lfail_f16
  cmpl $0x40a00000, f32_result+16(%rip)
  jne .Lfail_f16
  cmpl $0xc0c00000, f32_result+20(%rip)
  jne .Lfail_f16
  cmpl $0x40f00000, f32_result+24(%rip)
  jne .Lfail_f16
  cmpl $0xc1000000, f32_result+28(%rip)
  jne .Lfail_f16

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %eax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_f32:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_f16:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $3, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
