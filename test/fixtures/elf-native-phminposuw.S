# SPDX-License-Identifier: MIT
# Native x86-64 oracle for the unsigned dword VUMinV path used by PHMINPOSUW.
# Build and run:
#   cc -msse4.1 -nostdlib -static -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-native-phminposuw.S -o /tmp/elf-native-phminposuw && \
#     /tmp/elf-native-phminposuw
.global _start
.text

.macro CHECK expected
  movdqa \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

_start:
  # Equal minima at indexes 1 and 3 must report the first; separate operands.
  movdqa tie_input(%rip), %xmm0
  movdqa %xmm0, %xmm1
  phminposuw %xmm1, %xmm0
  CHECK tie_expected

  # The minimum at the final word keeps index 7.
  movdqa last_input(%rip), %xmm0
  phminposuw %xmm0, %xmm0
  CHECK last_expected

  # All 0xffff values select index 0 and preserve the full unsigned value.
  movdqa all_max_input(%rip), %xmm0
  phminposuw %xmm0, %xmm0
  CHECK all_max_expected

  # In-place source/destination with a unique minimum at index 3.
  movdqa alias_input(%rip), %xmm0
  phminposuw %xmm0, %xmm0
  CHECK alias_expected

  mov $1, %edi
  lea .Lok(%rip), %rsi
  mov $21, %edx
  mov $1, %eax
  syscall
  cmp $21, %rax
  jne .Lfail
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
tie_input:
  .word 9, 1, 7, 1, 0xffff, 2, 3, 4
tie_expected:
  .long 0x00010001, 0, 0, 0
last_input:
  .word 100, 90, 80, 70, 60, 50, 40, 0
last_expected:
  .long 0x00070000, 0, 0, 0
all_max_input:
  .word 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff
all_max_expected:
  .long 0x0000ffff, 0, 0, 0
alias_input:
  .word 100, 90, 80, 2, 3, 4, 5, 6
alias_expected:
  .long 0x00030002, 0, 0, 0

.section .rodata
.Lok:
  .ascii "PHMINPOSUW_REDUCE_OK\n"

.section .note.GNU-stack,"",@progbits
