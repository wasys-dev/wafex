# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-float-widen-state.S -o /tmp/elf-packed-float-widen-state && /tmp/elf-packed-float-widen-state
.text
.global _start
.type _start,@function

.macro CHECK_CVTPS2PD input, mxcsr, expected, flags
  ldmxcsr \mxcsr(%rip)
  movups \input(%rip), %xmm0
  # Destination aliases source; CVTPS2PD consumes only the low two dwords.
  cvtps2pd %xmm0, %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $\flags, %eax
  jne .Lfail
.endm

_start:
  # Quiet NaNs preserve sign and payload and do not set IE.
  CHECK_CVTPS2PD qnan_input, mxcsr_clean, qnan_output, 0x00
  # Signalling NaNs are quieted and set IE.
  CHECK_CVTPS2PD snan_input, mxcsr_clean, snan_output, 0x01
  CHECK_CVTPS2PD negative_snan_input, mxcsr_clean, negative_snan_output, 0x01

  # With DAZ disabled, subnormals widen exactly and set DE. With DAZ enabled,
  # they become signed zero and do not set DE.
  CHECK_CVTPS2PD subnormal_input, mxcsr_clean, subnormal_output, 0x02
  CHECK_CVTPS2PD subnormal_input, mxcsr_daz, subnormal_daz_output, 0x00

  # Flags accumulate independently across lanes in one instruction.
  CHECK_CVTPS2PD snan_denormal_input, mxcsr_clean, snan_denormal_output, 0x03
  CHECK_CVTPS2PD qnan_denormal_input, mxcsr_clean, qnan_denormal_output, 0x02
  CHECK_CVTPS2PD snan_denormal_input, mxcsr_daz, snan_daz_output, 0x01
  CHECK_CVTPS2PD qnan_denormal_input, mxcsr_daz, qnan_daz_output, 0x00

  # Ordinary finite values promote exactly without setting status.
  CHECK_CVTPS2PD exact_input, mxcsr_clean, exact_output, 0x00

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.p2align 4
qnan_input:
  .long 0x7fc12345, 0xffc54321, 0, 0
qnan_output:
  .quad 0x7ff82468a0000000, 0xfff8a86420000000
snan_input:
  .long 0x7f812345, 0x3f800000, 0, 0
snan_output:
  .quad 0x7ff82468a0000000, 0x3ff0000000000000
negative_snan_input:
  .long 0xff812345, 0x3f800000, 0, 0
negative_snan_output:
  .quad 0xfff82468a0000000, 0x3ff0000000000000
subnormal_input:
  .long 0x00000001, 0x80000001, 0, 0
subnormal_output:
  .quad 0x36a0000000000000, 0xb6a0000000000000
subnormal_daz_output:
  .quad 0x0000000000000000, 0x8000000000000000
snan_denormal_input:
  .long 0x7f812345, 0x00000001, 0, 0
snan_denormal_output:
  .quad 0x7ff82468a0000000, 0x36a0000000000000
qnan_denormal_input:
  .long 0x7fc12345, 0x00000001, 0, 0
qnan_denormal_output:
  .quad 0x7ff82468a0000000, 0x36a0000000000000
snan_daz_output:
  .quad 0x7ff82468a0000000, 0x0000000000000000
qnan_daz_output:
  .quad 0x7ff82468a0000000, 0x0000000000000000
exact_input:
  .long 0x3f800000, 0xc0000000, 0, 0
exact_output:
  .quad 0x3ff0000000000000, 0xc000000000000000

.balign 4
mxcsr_clean:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0

.section .note.GNU-stack,"",@progbits

.data
.balign 4
observed_mxcsr:
  .long 0
