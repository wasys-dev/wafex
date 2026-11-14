# SPDX-License-Identifier: MIT
# Build and run on x86-64 with PCLMULQDQ support:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-pclmul.S -o /tmp/elf-pclmul && /tmp/elf-pclmul
.text
.global _start

.macro CHECK_PCLMUL selector, low, high
  movdqu source1(%rip), %xmm0
  movdqu source2(%rip), %xmm1
  pclmulqdq $\selector, %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  movabs $\low, %rax
  cmp %rax, result(%rip)
  jne .Lfail
  movabs $\high, %rax
  cmp %rax, result+8(%rip)
  jne .Lfail
.endm

_start:
  CHECK_PCLMUL 0x00, 0xdeadbeefcafebabe, 0x6f56df77e57f5d5f
  CHECK_PCLMUL 0x01, 0xf099825fe2af618a, 0x00c42fde8b6b5592
  CHECK_PCLMUL 0x10, 0x0000000000000001, 0x4000000000000000
  CHECK_PCLMUL 0x11, 0x8123456789abcdef, 0x0091a2b3c4d5e6f7

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
source1:
  .quad 0x8000000000000001, 0x0123456789abcdef
source2:
  .quad 0xdeadbeefcafebabe, 0x8000000000000001
result:
  .zero 16

.section .note.GNU-stack,"",@progbits
