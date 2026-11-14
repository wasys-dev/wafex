# SPDX-License-Identifier: MIT
# Build and run natively with:
#   cc -nostdlib -no-pie -Wl,--build-id=none test/fixtures/elf-mmx-saturating-shift.S \
#     -o /tmp/elf-mmx-saturating-shift && /tmp/elf-mmx-saturating-shift | od -An -tx1
#
# The x86 PSIGN fallback lowers to VSQSHL+VSRSHR for 64-bit MMX values when
# PreferVectorSignSelect is false. Wasm's default feature preference uses
# compare/select instead, so a probe must disable that preference to exercise
# this generic lowering path. The 64-bit IR is intentionally outside the
# current NormalizeSignControl 128-bit pattern.

.global _start
.type _start,@function

.section .data
.p2align 3
byte_data:  .quad 0x807f0180ff7f8001
byte_sign:  .quad 0x8001ff0001ff0000
word_data:  .quad 0x80007fff0001ffff
word_sign:  .quad 0x80000001ffff0000
dword_data: .quad 0x7fffffff80000000
dword_sign: .quad 0x80000001ffffffff
.p2align 3
result: .zero 24

.section .text
_start:
  movq byte_data(%rip), %mm0
  movq byte_sign(%rip), %mm1
  psignb %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq word_data(%rip), %mm0
  movq word_sign(%rip), %mm1
  psignw %mm1, %mm0
  movq %mm0, result+8(%rip)

  movq dword_data(%rip), %mm0
  movq dword_sign(%rip), %mm1
  psignd %mm1, %mm0
  movq %mm0, result+16(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $24, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
