# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-timerfd-growdown.S -o /tmp/elf-timerfd-growdown
.global _start
.type _start,@function

.section .text
_start:
  # Place one private anonymous MAP_GROWSDOWN page at a stable high guest VA.
  mov $9, %eax                   # __NR_mmap
  movabs $0x500000000000, %rdi
  mov $4096, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100122, %r10d           # MAP_FIXED_NOREPLACE | MAP_GROWSDOWN | PRIVATE | ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $0x500000000000, %r12
  cmp %r12, %rax
  jne fail_mapping
  movabs $0xa5a5a5a5a5a5a5a5, %rax
  mov %rax, (%r12)

  # An invalid descriptor must win before copyout and must not expand the VMA.
  mov $287, %eax                  # __NR_timerfd_gettime
  mov $-1, %edi
  lea -16(%r12), %rsi
  syscall
  cmp $-9, %rax                   # -EBADF
  jne fail_bad_fd_order
  # A fixed mapping can claim the lower page only if this failed gettime did
  # not expand the grow-down VMA.
  mov $9, %eax                    # __NR_mmap
  lea -4096(%r12), %r14
  mov %r14, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d            # MAP_FIXED_NOREPLACE | PRIVATE | ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp %r14, %rax
  jne fail_bad_fd_growth
  mov $11, %eax                   # __NR_munmap
  mov %r14, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_bad_fd_unmap

  mov $283, %eax                  # __NR_timerfd_create
  mov $1, %edi                    # CLOCK_MONOTONIC
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_create
  mov %eax, %r13d

  # The host operation succeeds first; writing its result grows the stack page.
  mov $287, %eax                  # __NR_timerfd_gettime
  mov %r13d, %edi
  lea -16(%r12), %rsi
  syscall
  test %rax, %rax
  js fail_gettime
  cmpq $0, -16(%r12)              # it_interval.tv_sec
  jne fail_interval_sec
  cmpq $0, -8(%r12)               # it_interval.tv_nsec
  jne fail_interval_nsec
  cmpq $0, 0(%r12)                # it_value.tv_sec
  jne fail_value_sec
  cmpq $0, 8(%r12)                # it_value.tv_nsec
  jne fail_value_nsec

  mov $11, %eax                   # __NR_munmap
  lea -4096(%r12), %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  jne fail_unmap
  mov $3, %eax                    # __NR_close
  mov %r13d, %edi
  syscall
  test %rax, %rax
  jne fail_close

  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  cmp $success_message_end-success_message, %rax
  jne fail_output
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_mapping:       mov $21, %edi; jmp .Lfail
fail_bad_fd_order:  mov $22, %edi; jmp .Lfail
fail_bad_fd_growth: mov $23, %edi; jmp .Lfail
fail_bad_fd_unmap:  mov $24, %edi; jmp .Lfail
fail_create:        mov $25, %edi; jmp .Lfail
fail_gettime:       mov $26, %edi; jmp .Lfail
fail_interval_sec:  mov $27, %edi; jmp .Lfail
fail_interval_nsec: mov $28, %edi; jmp .Lfail
fail_value_sec:     mov $29, %edi; jmp .Lfail
fail_value_nsec:    mov $30, %edi; jmp .Lfail
fail_unmap:         mov $31, %edi; jmp .Lfail
fail_close:         mov $32, %edi; jmp .Lfail
fail_output:        mov $33, %edi
.Lfail:
  mov %edi, %r14d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r14d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "TIMERFD_GROWDOWN_OK\n"
success_message_end:
failure_message:
  .ascii "TIMERFD_GROWDOWN_FAIL\n"
failure_message_end:

.section .note.GNU-stack,"",@progbits
