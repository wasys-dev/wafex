// SPDX-License-Identifier: MIT
// Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
//   test/fixtures/elf-pread-short-regular.S -o /tmp/elf-pread-short-regular && /tmp/elf-pread-short-regular
.global _start
.type _start,@function

.equ SYS_close, 3
.equ SYS_write, 1
.equ SYS_pread64, 17
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_memfd_create, 319
.equ SYS_exit, 60

.equ PROT_READ_WRITE, 3
.equ MAP_FIXED_NOREPLACE_PRIVATE_ANONYMOUS, 0x100022
.equ MFD_CLOEXEC, 1
.equ GUEST_PAGE, 0x400000000000

.section .text
_start:
  movl $-1, backing_fd(%rip)
  movq $0, mapping_base(%rip)

  mov $SYS_memfd_create, %eax
  lea memfd_name(%rip), %rdi
  mov $MFD_CLOEXEC, %esi
  syscall
  test %rax, %rax
  js .Lfail_memfd
  mov %eax, backing_fd(%rip)

  mov $SYS_write, %eax
  mov backing_fd(%rip), %edi
  lea payload(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne .Lfail_write

  # One private guest page leaves the following page unmapped.
  mov $SYS_mmap, %eax
  movabs $GUEST_PAGE, %rdi
  mov $4096, %esi
  mov $PROT_READ_WRITE, %edx
  mov $MAP_FIXED_NOREPLACE_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  movabs $GUEST_PAGE, %r12
  cmp %r12, %rax
  jne .Lfail_mmap
  mov %rax, mapping_base(%rip)

  # A request that spans into the unmapped second page is a successful short
  # read because the four-byte file reaches EOF first.
  mov $SYS_pread64, %eax
  mov backing_fd(%rip), %edi
  mov %r12, %rsi
  mov $8192, %edx
  xor %r10d, %r10d
  syscall
  cmp $4, %rax
  jne .Lfail_short_read
  cmpl $0x44332211, (%r12)
  jne .Lfail_short_data

  # Two bytes fit at the end of the mapped page; the later fault returns that
  # copied prefix rather than discarding it.
  mov $SYS_pread64, %eax
  mov backing_fd(%rip), %edi
  lea 4094(%r12), %rsi
  mov $4, %edx
  xor %r10d, %r10d
  syscall
  cmp $2, %rax
  jne .Lfail_partial_read
  cmpw $0x2211, 4094(%r12)
  jne .Lfail_partial_data

  # A first-byte fault stays EFAULT.
  mov $SYS_pread64, %eax
  mov backing_fd(%rip), %edi
  lea 4096(%r12), %rsi
  mov $4, %edx
  xor %r10d, %r10d
  syscall
  cmp $-14, %rax
  jne .Lfail_first_fault

  # EOF performs no output copy, even for an unmapped destination.
  mov $SYS_pread64, %eax
  mov backing_fd(%rip), %edi
  lea 4096(%r12), %rsi
  mov $4, %edx
  mov $4, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_eof

  mov $SYS_munmap, %eax
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail_munmap
  movq $0, mapping_base(%rip)

  mov $SYS_close, %eax
  mov backing_fd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail_close
  movl $-1, backing_fd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $(success_end-success), %edx
  syscall
  mov $7, %edi
  jmp .Lexit

.Lfail_memfd:       mov $1, %r14d; jmp .Lcleanup
.Lfail_write:       mov $2, %r14d; jmp .Lcleanup
.Lfail_mmap:        mov $3, %r14d; jmp .Lcleanup
.Lfail_short_read:  mov $4, %r14d; jmp .Lcleanup
.Lfail_short_data:  mov $5, %r14d; jmp .Lcleanup
.Lfail_partial_read:mov $6, %r14d; jmp .Lcleanup
.Lfail_partial_data:mov $8, %r14d; jmp .Lcleanup
.Lfail_first_fault: mov $9, %r14d; jmp .Lcleanup
.Lfail_eof:         mov $10, %r14d; jmp .Lcleanup
.Lfail_munmap:      mov $11, %r14d; jmp .Lcleanup
.Lfail_close:       mov $12, %r14d
.Lcleanup:
  mov mapping_base(%rip), %rdi
  test %rdi, %rdi
  jz .Lcleanup_fd
  mov $SYS_munmap, %eax
  mov $4096, %esi
  syscall
.Lcleanup_fd:
  mov backing_fd(%rip), %edi
  test %edi, %edi
  js .Lexit_status
  mov $SYS_close, %eax
  syscall
.Lexit_status:
  mov %r14d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

.section .rodata
memfd_name:
  .asciz "guest-pread-short"
payload:
  .long 0x44332211
success:
  .ascii "regular pread: short/partial/EOF handling pass\n"
success_end:

.section .data
.balign 8
backing_fd:
  .long -1
mapping_base:
  .quad 0

.section .note.GNU-stack,"",@progbits
