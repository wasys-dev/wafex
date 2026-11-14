# SPDX-License-Identifier: MIT
# Build and run on an x86-64 host with SSSE3 support:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-mmx-saturating-narrow.S \
#   -o /tmp/elf-mmx-saturating-narrow && /tmp/elf-mmx-saturating-narrow
.text
.global _start

_start:
  # MMX PMADDUBSW covers positive/negative saturation and in-range sums.
  movq input_unsigned(%rip), %mm0
  movq input_signed(%rip), %mm1
  pmaddubsw %mm1, %mm0
  movq %mm0, result(%rip)

  movabs $0x0476007d80007fff, %rax
  cmp %rax, result(%rip)
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 8
input_unsigned:
  .byte 255, 255, 255, 255, 2, 3, 10, 1
input_signed:
  .byte 127, 127, 0x80, 0x80, 0x80, 127, 127, 0x80
result:
  .quad 0

.section .note.GNU-stack,"",@progbits
