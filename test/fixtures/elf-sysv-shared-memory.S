// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-sysv-shared-memory.S -o /tmp/elf-sysv-shared-memory
.global _start
.type _start,@function

.section .data
.balign 8
segment_id:
  .long -1
.balign 8
shmget_result:
  .quad 0

.section .bss
.balign 8
first_address:
  .quad 0
second_address:
  .quad 0

.section .rodata
pass_token:
  .ascii "SYSV_SHARED_MEMORY_OK\n"
.set pass_token_len, .-pass_token
shmget_failure_prefix:
  .ascii "shmget return 0x"
.set shmget_failure_prefix_len, .-shmget_failure_prefix

.section .text
_start:
  cld

  // Create a private 4 KiB SysV segment.
  mov $29, %eax                  // __NR_shmget
  xor %edi, %edi                // IPC_PRIVATE
  mov $4096, %esi
  mov $0x180, %edx              // IPC_CREAT | 0600
  syscall
  test %rax, %rax
  js .Lfail_shmget
  mov %eax, segment_id(%rip)

  // Two independent guest attachments must refer to the same host segment.
  mov $30, %eax                  // __NR_shmat
  mov segment_id(%rip), %edi
  xor %esi, %esi                // guest address hint: choose one
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_attach_first
  mov %rax, first_address(%rip)

  mov $30, %eax
  mov segment_id(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_attach_second
  mov %rax, second_address(%rip)

  mov first_address(%rip), %r10
  movabs $0x123456789abcdef0, %rax
  mov %rax, (%r10)
  mov second_address(%rip), %r11
  cmp %rax, (%r11)
  jne .Lfail_alias_first_to_second

  movabs $0xfedcba9876543210, %rax
  mov %rax, (%r11)
  cmp %rax, (%r10)
  jne .Lfail_alias_second_to_first

  // Detaching one alias must leave the other attachment usable.
  mov $67, %eax                  // __NR_shmdt
  mov %r10, %rdi
  syscall
  test %rax, %rax
  jne .Lfail_detach_first
  mov second_address(%rip), %r11
  movabs $0x55aa55aa55aa55aa, %rax
  mov %rax, (%r11)
  cmp %rax, (%r11)
  jne .Lfail_after_detach

  // IPC_RMID marks the segment for removal; an existing attachment remains
  // valid until the final shmdt.
  mov $31, %eax                  // __NR_shmctl
  mov segment_id(%rip), %edi
  mov $0, %esi                   // IPC_RMID
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, segment_id(%rip)
  mov second_address(%rip), %r11
  movabs $0xa55aa55aa55aa55a, %rax
  mov %rax, (%r11)
  cmp %rax, (%r11)
  jne .Lfail_after_remove

  mov $67, %eax
  mov %r11, %rdi
  syscall
  test %rax, %rax
  jne .Lfail_detach_second
  movq $0, second_address(%rip)

  mov $1, %eax                   // __NR_write
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write

  mov $60, %eax                  // __NR_exit
  mov $7, %edi
  syscall

.Lfail_create:
  mov $1, %edi
  jmp .Lfail
.Lfail_shmget:
  mov %rax, shmget_result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea shmget_failure_prefix(%rip), %rsi
  mov $shmget_failure_prefix_len, %edx
  syscall
  mov shmget_result(%rip), %rax
  lea shmget_hex+16(%rip), %rsi
  mov $16, %ecx
.Lformat_shmget_hex:
  mov %al, %dl
  and $0xf, %edx
  cmp $10, %edx
  jb .Lshmget_hex_digit
  add $('a' - 10), %dl
  jmp .Lstore_shmget_hex
.Lshmget_hex_digit:
  add $'0', %dl
.Lstore_shmget_hex:
  dec %rsi
  mov %dl, (%rsi)
  shr $4, %rax
  loop .Lformat_shmget_hex
  mov $1, %eax
  mov $1, %edi
  lea shmget_hex(%rip), %rsi
  mov $16, %edx
  syscall
  mov $1, %eax
  mov $1, %edi
  lea newline(%rip), %rsi
  mov $1, %edx
  syscall
  mov $1, %edi
  jmp .Lfail
.Lfail_attach_first:
  mov $2, %edi
  jmp .Lfail
.Lfail_attach_second:
  mov $3, %edi
  jmp .Lfail
.Lfail_alias_first_to_second:
  mov $4, %edi
  jmp .Lfail
.Lfail_alias_second_to_first:
  mov $5, %edi
  jmp .Lfail
.Lfail_detach_first:
  mov $6, %edi
  jmp .Lfail
.Lfail_after_detach:
  mov $7, %edi
  jmp .Lfail
.Lfail_remove:
  mov $8, %edi
  jmp .Lfail
.Lfail_after_remove:
  mov $9, %edi
  jmp .Lfail
.Lfail_detach_second:
  mov $10, %edi
  jmp .Lfail
.Lfail_write:
  mov $11, %edi
.Lfail:
  mov %edi, %ebx
  mov first_address(%rip), %rdi
  test %rdi, %rdi
  jz .Lcleanup_second
  mov $67, %eax
  syscall
.Lcleanup_second:
  mov second_address(%rip), %rdi
  test %rdi, %rdi
  jz .Lcleanup_segment
  mov $67, %eax
  syscall
.Lcleanup_segment:
  mov segment_id(%rip), %edi
  test %edi, %edi
  js .Lexit_failure
  xor %esi, %esi
  mov $0, %edx
  mov $31, %eax
  syscall
.Lexit_failure:
  mov %ebx, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits

.section .data
.balign 8
shmget_hex:
  .zero 16
newline:
  .ascii "\n"
