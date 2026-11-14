# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -nostdlib -no-pie -Wl,--build-id=none test/elf-vector-nontemporal.S -o /tmp/elf-vector-nontemporal
#   /tmp/elf-vector-nontemporal

.global _start
.type _start,@function

.section .data
.p2align 5
source128_a:
  .quad 0x0123456789abcdef, 0xfedcba9876543210
source128_b:
  .quad 0x8877665544332211, 0x1020304050607080
.p2align 5
source256:
  .quad 0x1111222233334444, 0x5555666677778888
  .quad 0x9999aaaabbbbcccc, 0xddddeeeeffff0000
.p2align 5
result:
  .zero 96

.section .text
_start:
  # The XMM forms write 16 bytes each at their respective aligned offsets.
  movdqa source128_a(%rip), %xmm0
  movntps %xmm0, result(%rip)

  movdqa source128_b(%rip), %xmm1
  movntpd %xmm1, result+16(%rip)

  movdqa source128_a(%rip), %xmm2
  movntdq %xmm2, result+32(%rip)

  # The AVX YMM form is represented in IR as a low/high i128 store pair.
  vmovdqa source256(%rip), %ymm3
  vmovntdq %ymm3, result+64(%rip)

  # Ensure non-temporal stores are visible before the kernel copies the bytes.
  sfence
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $48, %edx
  syscall
  mov $1, %eax
  mov $1, %edi
  lea result+64(%rip), %rsi
  mov $32, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
