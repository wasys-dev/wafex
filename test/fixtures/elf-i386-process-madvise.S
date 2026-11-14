/* SPDX-License-Identifier: MIT */
.code32
.global _start
.type _start,@function

.section .bss
.align 16
page:
  .skip 4096

.section .data
.align 4
iov:
  .long 0
  .long 4096

.section .rodata
token:
  .ascii "PROCESS_MADVISE32_OK\n"
.set token_len, . - token

.section .text
_start:
  /* Open a pidfd for this process, then advise one mapped page with MADV_NORMAL. */
  mov $20, %eax                   /* getpid */
  int $0x80
  mov %eax, %ebx                  /* pid */
  mov $434, %eax                  /* pidfd_open(pid, 0) */
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_pidfd
  mov %eax, %edi                  /* pidfd */
  mov %eax, pidfd

  mov $192, %eax                  /* mmap2(NULL, 4096, RW, PRIVATE|ANON, -1, 0) */
  xor %ebx, %ebx
  mov $4096, %ecx
  mov $3, %edx
  mov $0x22, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax               /* only the top errno range is failure */
  jae .Lfail_mmap
  mov %eax, page_ptr
  mov %eax, iov

  mov $440, %eax                  /* process_madvise(pidfd, &iov, 1, MADV_NORMAL, 0) */
  mov pidfd, %ebx
  mov $iov, %ecx
  mov $1, %edx
  xor %esi, %esi                  /* MADV_NORMAL */
  xor %edi, %edi                  /* flags */
  int $0x80
  cmp $4096, %eax
  jne .Lfail_madvise

  /* Flags are rejected before the kernel imports an invalid vector pointer. */
  mov $440, %eax
  mov pidfd, %ebx
  mov $-1, %ecx
  mov $1, %edx
  xor %esi, %esi
  mov $1, %edi
  int $0x80
  cmp $-22, %eax                  /* -EINVAL */
  jne .Lfail_flags

  /* compat iov_len is signed; import_iovec rejects -1 before checking pidfd. */
  movl $-1, iov
  movl $-1, iov+4
  mov $440, %eax
  mov $-1, %ebx                  /* invalid pidfd must be checked after iov_len */
  mov $iov, %ecx
  mov $1, %edx
  xor %esi, %esi
  xor %edi, %edi
  int $0x80
  cmp $-22, %eax                  /* -EINVAL, not -EBADF */
  jne .Lfail_negative_length

  mov $91, %eax                   /* munmap(page, 4096) */
  mov page_ptr, %ebx
  mov $4096, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_cleanup
  mov $6, %eax                    /* close(pidfd) */
  mov pidfd, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_cleanup

  mov $4, %eax                    /* write(1, token, token_len) */
  mov $1, %ebx
  mov $token, %ecx
  mov $token_len, %edx
  int $0x80
  cmp $token_len, %eax
  jne .Lfail_write
  mov $1, %eax                    /* exit(7) */
  mov $7, %ebx
  int $0x80

.Lfail_pidfd:
  mov $31, %ebx
  jmp .Lexit
.Lfail_mmap:
  mov $32, %ebx
  jmp .Lexit
.Lfail_madvise:
  mov $33, %ebx
  jmp .Lexit
.Lfail_flags:
  mov $34, %ebx
  jmp .Lexit
.Lfail_cleanup:
  mov $35, %ebx
  jmp .Lexit
.Lfail_negative_length:
  mov $37, %ebx
  jmp .Lexit
.Lfail_write:
  mov $36, %ebx
.Lexit:
  mov $1, %eax
  int $0x80

.section .bss
.align 4
pidfd:
  .long 0
page_ptr:
  .long 0
