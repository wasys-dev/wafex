// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-cacheline-zero.S -o /tmp/elf-cacheline-zero
.global _start
.type _start,@function

.section .bss
.balign 64
cache_lines:
  .zero 192

.section .rodata
pass_token:
  .ascii "CACHELINE_ZERO_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // Fill the target line and both adjacent cache-line guards with nonzero data.
  lea cache_lines(%rip), %rdi
  mov $192, %ecx
  mov $0xa5, %eax
  rep stosb

  // CLZERO uses RAX and zeros the 64-byte line containing its address.
  lea cache_lines+71(%rip), %rax
  .byte 0x0f, 0x01, 0xfc

  lea cache_lines(%rip), %rsi
  mov $64, %ecx
.Lcheck_left:
  cmpb $0xa5, (%rsi)
  jne .Lfail_left
  inc %rsi
  dec %ecx
  jnz .Lcheck_left

  lea cache_lines+64(%rip), %rsi
  mov $64, %ecx
.Lcheck_zero:
  cmpb $0, (%rsi)
  jne .Lfail_middle
  inc %rsi
  dec %ecx
  jnz .Lcheck_zero

  lea cache_lines+128(%rip), %rsi
  mov $64, %ecx
.Lcheck_right:
  cmpb $0xa5, (%rsi)
  jne .Lfail_right
  inc %rsi
  dec %ecx
  jnz .Lcheck_right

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

.Lfail_left:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_middle:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_right:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $4, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
