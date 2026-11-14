# SPDX-License-Identifier: MIT
# Check 8-lane F32-to-F16 packing, explicit/MXCSR rounding, NaN payloads, and
# aggregate MXCSR status with a genuine AVX/F16C instruction.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -mf16c -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-half-narrow.S \
#   -o /tmp/elf-vector-half-narrow

.section .rodata
.balign 32
source_f32:
  .long 0x3f801000, 0xbf801000, 0x7f800001, 0x7fc12345
  .long 0x33000000, 0x33800000, 0x477ff000, 0xff7ff000
expected_nearest:
  .word 0x3c00, 0xbc00, 0x7e00, 0x7e09
  .word 0x0000, 0x0001, 0x7c00, 0xfc00
expected_mxcsr_up:
  .word 0x3c01, 0xbc00, 0x7e00, 0x7e09
  .word 0x0001, 0x0001, 0x7c00, 0xfbff
mxcsr_nearest:
  .long 0x00001f80
mxcsr_up:
  .long 0x00005f80

.section .text
.global _start
.type _start,@function
_start:
  ldmxcsr mxcsr_nearest(%rip)
  vmovups source_f32(%rip), %ymm0
  vcvtps2ph $0, %ymm0, %xmm1
  movdqu expected_nearest(%rip), %xmm2
  pcmpeqb %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $0x39, %eax # IE | OE | UE | PE
  jne .Lfail

  # RoundMode=4 selects MXCSR.RC. The same eight lanes exercise both source
  # vectors and the upper four half results in the packed 128-bit destination.
  ldmxcsr mxcsr_up(%rip)
  vmovups source_f32(%rip), %ymm0
  vcvtps2ph $4, %ymm0, %xmm1
  movdqu expected_mxcsr_up(%rip), %xmm2
  pcmpeqb %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0xffc0, %eax
  cmp $0x5f80, %eax
  jne .Lfail
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $0x39, %eax
  jne .Lfail

  xor %edi, %edi
  jmp .Lexit
.Lfail:
  mov $1, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.bss
.balign 4
observed_mxcsr:
  .zero 4

.section .note.GNU-stack,"",@progbits
