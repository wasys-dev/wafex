# SPDX-License-Identifier: MIT
# Build only; run under the software-mapping backend:
#   gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-madvise-willneed-file.S -o /tmp/elf-madvise-willneed-file
.global _start
.type _start,@function

.section .text
_start:
  # Put data at a nonzero file offset so the advice path must use the backing
  # mapping's saved file offset rather than treating the guest address as host.
  mov $319, %eax                 # __NR_memfd_create
  lea memfd_name(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js fail_memfd_create
  mov %rax, %r12

  mov $18, %eax                  # __NR_pwrite64
  mov %r12, %rdi
  lea initial_word(%rip), %rsi
  mov $8, %edx
  mov $4096, %r10d
  syscall
  cmp $8, %rax
  jne fail_file_write

  mov $9, %eax                   # __NR_mmap
  movabs $0x400000040000, %rdi
  mov $4096, %esi
  mov $3, %edx                   # PROT_READ | PROT_WRITE
  mov $0x100002, %r10d           # MAP_FIXED_NOREPLACE | MAP_PRIVATE
  mov %r12, %r8
  mov $4096, %r9d
  syscall
  movabs $0x400000040000, %r14
  cmp %r14, %rax
  jne fail_mapping

  # The mapping owns a stable file source even after the guest fd closes.
  mov $3, %eax                   # __NR_close
  mov %r12, %rdi
  syscall
  test %rax, %rax
  jne fail_close

  mov $28, %eax                  # __NR_madvise
  mov %r14, %rdi
  mov $4096, %esi
  mov $3, %edx                   # MADV_WILLNEED
  syscall
  test %rax, %rax
  jne fail_willneed

  mov initial_word(%rip), %rax
  cmp %rax, (%r14)
  jne fail_contents

  mov $11, %eax                  # __NR_munmap
  mov %r14, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_unmap

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  xor %edi, %edi
  syscall
  ud2

fail_memfd_create: mov $21, %edi; jmp .Lfail
fail_file_write:   mov $22, %edi; jmp .Lfail
fail_mapping:      mov $23, %edi; jmp .Lfail
fail_close:        mov $24, %edi; jmp .Lfail
fail_willneed:     mov $25, %edi; jmp .Lfail
fail_contents:     mov $26, %edi; jmp .Lfail
fail_unmap:        mov $27, %edi
.Lfail:
  mov %edi, %r15d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r15d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
memfd_name:
  .asciz "madvise-willneed-file"
initial_word:
  .quad 0x1122334455667788
success_message:
  .ascii "MADVISE_WILLNEED_FILE_OK\n"
success_message_end:
failure_message:
  .ascii "MADVISE_WILLNEED_FILE_FAIL\n"
failure_message_end:
