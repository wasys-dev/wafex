# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-affinity.S -o /tmp/elf-affinity && /tmp/elf-affinity
.global _start
.type _start,@function

.section .text
_start:
  # Keep a sentinel after the kernel-reported mask length to verify that only
  # the returned bytes are written.
  cld
  lea affinity_mask(%rip), %rdi
  mov $128, %ecx
  mov $0xa5, %al
  rep stosb

  mov $204, %eax                 # __NR_sched_getaffinity
  xor %edi, %edi                 # pid = 0 (current thread)
  mov $128, %esi                 # cpusetsize
  lea affinity_mask(%rip), %rdx
  syscall
  test %rax, %rax
  jle fail_getaffinity
  cmp $128, %rax
  ja fail_returned_length
  test $7, %eax                  # x86-64 kernel mask length is word aligned
  jnz fail_returned_alignment
  mov %rax, %r12

  # The returned affinity mask must contain at least one allowed CPU.
  xor %ebx, %ebx
  lea affinity_mask(%rip), %rsi
  mov %r12, %rcx
  shr $3, %rcx
.Lcheck_mask:
  orq (%rsi), %rbx
  add $8, %rsi
  loop .Lcheck_mask
  test %rbx, %rbx
  jz fail_empty_mask

  # Bytes beyond the actual syscall return length must retain the sentinel.
  lea affinity_mask(%rip), %rsi
  add %r12, %rsi
  mov $128, %rcx
  sub %r12, %rcx
  mov $0xa5, %al
.Lcheck_tail:
  test %rcx, %rcx
  jz .Lsuccess
  cmpb %al, (%rsi)
  jne fail_tail_changed
  inc %rsi
  dec %rcx
  jmp .Lcheck_tail

.Lsuccess:
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_getaffinity:        mov $21, %edi; jmp .Lfail
fail_returned_length:    mov $22, %edi; jmp .Lfail
fail_returned_alignment: mov $23, %edi; jmp .Lfail
fail_empty_mask:         mov $24, %edi; jmp .Lfail
fail_tail_changed:       mov $25, %edi
.Lfail:
  mov %edi, %r13d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "AFFINITY_OK\n"
success_message_end:
failure_message:
  .ascii "AFFINITY_FAIL\n"
failure_message_end:

.section .bss
.balign 8
affinity_mask:
  .zero 128

.section .note.GNU-stack,"",@progbits
