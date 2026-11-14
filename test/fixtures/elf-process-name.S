# SPDX-License-Identifier: MIT
# Self-thread PR_SET_NAME/PR_GET_NAME consumer. The original name is restored
# before exit; no other process or thread is modified.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-process-name.S -o /tmp/elf-process-name && /tmp/elf-process-name
.section .text
.global _start
.type _start,@function
_start:
  mov $157, %eax                     # prctl(PR_GET_NAME, original_name)
  mov $16, %edi
  lea original_name(%rip), %rsi
  mov $0x1111, %edx                  # ignored by PR_GET_NAME
  mov $0x2222, %r10d
  mov $0x3333, %r8d
  syscall
  test %rax, %rax
  js fail_get_original

  mov $157, %eax                     # prctl(PR_SET_NAME, "guest-thread")
  mov $15, %edi
  lea requested_name(%rip), %rsi
  mov $0x1111, %edx                  # ignored by PR_SET_NAME
  mov $0x2222, %r10d
  mov $0x3333, %r8d
  syscall
  test %rax, %rax
  js fail_set

  mov $157, %eax                     # PR_GET_NAME writes exactly 16 bytes
  mov $16, %edi
  lea observed_name(%rip), %rsi
  mov $0xaaaa, %edx
  mov $0xbbbb, %r10d
  mov $0xcccc, %r8d
  syscall
  test %rax, %rax
  js fail_get
  lea requested_name_padded(%rip), %rsi
  lea observed_name(%rip), %rdi
  mov $16, %ecx
  repe cmpsb
  jne fail_compare

  mov $157, %eax                     # restore the original name
  mov $15, %edi
  lea original_name(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  js fail_restore

  mov $157, %eax                     # verify restoration
  mov $16, %edi
  lea observed_name(%rip), %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  js fail_get_restored
  lea original_name(%rip), %rsi
  lea observed_name(%rip), %rdi
  mov $16, %ecx
  repe cmpsb
  jne fail_compare_restored

  mov $1, %eax                       # write success token
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

fail_get_original:      mov $31, %edi; jmp fail
fail_set:               mov $32, %edi; jmp fail
fail_get:               mov $33, %edi; jmp fail
fail_compare:           mov $34, %edi; jmp fail
fail_restore:            mov $35, %edi; jmp fail
fail_get_restored:      mov $36, %edi; jmp fail
fail_compare_restored:  mov $37, %edi; jmp fail
fail_token:             mov $38, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
requested_name:
  .asciz "guest-thread"
requested_name_padded:
  .ascii "guest-thread"
  .zero 4
success_token:
  .ascii "PROCESS_NAME_OK\n"
success_token_end:

.section .bss
.align 8
original_name:
  .skip 16
observed_name:
  .skip 16
