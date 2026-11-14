# SPDX-License-Identifier: MIT
# Build with:
#   as --32 test/fixtures/elf-i386-key-syscalls.S -o /tmp/elf-i386-key-syscalls.o
#   ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-key-syscalls /tmp/elf-i386-key-syscalls.o
# Exercises the i386 key syscall argument widths. The instantiate-iovec
# cases specifically require the 8-byte compat_iovec wire layout.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_add_key, 286
.equ SYS_request_key, 287
.equ SYS_keyctl, 288
.equ KEYCTL_ASSUME_AUTHORITY, 16
.equ KEYCTL_INSTANTIATE_IOV, 20

.section .rodata
.Ltype:
  .asciz "user"
.Ldescription:
  .asciz "i386-key-abi-check"
.Lsuccess:
  .ascii "I386_KEY_ABI_OK\n"

.section .data
.align 4
.Lzero_iovec:
  .long 0
  .long 0
.Lnegative_iovec:
  .long 0xffffffff
  .long 0xffffffff

.section .text
.globl _start
.type _start,@function
_start:
  cld

  # A zero authority value is a successful scalar keyctl operation and
  # verifies the fixed-width command and argument adaptation.
  movl $SYS_keyctl, %eax
  movl $KEYCTL_ASSUME_AUTHORITY, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_assume_authority

  # A zero-length iovec passes compat import and reaches missing-key
  # authorization. The descriptor is exactly the i386 8-byte form.
  movl $SYS_keyctl, %eax
  movl $KEYCTL_INSTANTIATE_IOV, %ebx
  movl $0x7ffffffe, %ecx
  movl $.Lzero_iovec, %edx
  movl $1, %esi
  movl $-1, %edi
  int $0x80
  cmpl $-1, %eax
  jne .Lfail_valid_iovec

  # compat_iovec.iov_len is compat_ssize_t for validation: a high-bit length
  # is rejected as EINVAL before the invalid base is examined.
  movl $SYS_keyctl, %eax
  movl $KEYCTL_INSTANTIATE_IOV, %ebx
  movl $0x7ffffffe, %ecx
  movl $.Lnegative_iovec, %edx
  movl $1, %esi
  movl $-1, %edi
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_negative_iovec

  # The compat descriptor pointer is guest32 and must not be forwarded as a
  # host pointer. Its 8-byte range straddles the 32-bit address-space end.
  movl $SYS_keyctl, %eax
  movl $KEYCTL_INSTANTIATE_IOV, %ebx
  movl $0x7ffffffe, %ecx
  movl $0xfffffffc, %edx
  movl $1, %esi
  movl $-1, %edi
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_bad_iovec

  # Invalid guest string pointers for both string-bearing key syscalls are
  # translated through owned buffers, then produce the kernel's EFAULT.
  movl $SYS_add_key, %eax
  movl $0xffffffff, %ebx
  movl $.Ldescription, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  movl $-3, %edi
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_add_key

  movl $SYS_request_key, %eax
  movl $0xffffffff, %ebx
  movl $.Ldescription, %ecx
  xorl %edx, %edx
  movl $-3, %esi
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_request_key

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $16, %edx
  int $0x80
  cmp $16, %eax
  jne .Lfail_write

  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80

.Lfail_valid_iovec:
  movl $11, %ebx
  jmp .Lexit_fail
.Lfail_assume_authority:
  movl $10, %ebx
  jmp .Lexit_fail
.Lfail_negative_iovec:
  movl $12, %ebx
  jmp .Lexit_fail
.Lfail_bad_iovec:
  movl $13, %ebx
  jmp .Lexit_fail
.Lfail_add_key:
  movl $14, %ebx
  jmp .Lexit_fail
.Lfail_request_key:
  movl $15, %ebx
  jmp .Lexit_fail
.Lfail_write:
  movl $16, %ebx
.Lexit_fail:
  movl $SYS_exit, %eax
  int $0x80
