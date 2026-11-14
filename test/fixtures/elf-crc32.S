# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE4.2 CRC32 support:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-crc32.S -o /tmp/elf-crc32 && /tmp/elf-crc32
.section .text
.global _start
_start:
  # CRC32 byte, with the initial state read from the low 32 bits.
  movabs $0x11223344deadbeef, %rax
  mov $0x9a, %ecx
  crc32b %cl, %eax
  cmp $0x44b7edaf, %eax
  jne .Lfail

  # CRC32 word.
  mov $0x12345678, %eax
  mov $0x7654, %ecx
  crc32w %cx, %eax
  cmp $0x8ca8dd8c, %eax
  jne .Lfail

  # CRC32 dword.
  mov $0x80abcdef, %eax
  mov $0x01234567, %ecx
  crc32l %ecx, %eax
  cmp $0x01d86265, %eax
  jne .Lfail

  # CRC32 qword. The architectural result is still a zero-extended dword.
  movabs $0xfedcba9889abcdef, %rax
  movabs $0x0123456789abcdef, %rsi
  crc32q %rsi, %rax
  mov $0x207e8d83, %edx
  cmp %rdx, %rax
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .note.GNU-stack,"",@progbits
