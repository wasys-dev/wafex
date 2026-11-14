# Minimal static x86-64 syscall consumer for memfd_create guest-name handling.
.section .text
.global _start
.type _start,@function
_start:
  mov $319, %eax                     # memfd_create("owned-memfd", MFD_CLOEXEC)
  lea memfd_name(%rip), %rdi
  mov $1, %esi
  syscall
  test %rax, %rax
  js fail_create
  mov %eax, %r12d

  mov $72, %eax                      # fcntl(fd, F_GETFD)
  mov %r12d, %edi
  mov $1, %esi
  xor %edx, %edx
  syscall
  cmp $1, %rax                       # FD_CLOEXEC must be set
  jne fail_cloexec

  mov $1, %eax                       # write(fd, payload, sizeof(payload))
  mov %r12d, %edi
  lea payload(%rip), %rsi
  mov $16, %edx
  syscall
  cmp $16, %rax
  jne fail_write

  mov $8, %eax                       # lseek(fd, 0, SEEK_SET)
  mov %r12d, %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne fail_seek

  mov $0, %eax                       # read(fd, output, sizeof(payload))
  mov %r12d, %edi
  lea readback(%rip), %rsi
  mov $16, %edx
  syscall
  cmp $16, %rax
  jne fail_read
  lea payload(%rip), %rsi
  lea readback(%rip), %rdi
  mov $2, %ecx
  repe cmpsq
  jne fail_data

  mov $319, %eax                     # Invalid flags win over an inaccessible name.
  mov $-1, %rdi
  mov $0x80000000, %esi
  syscall
  cmp $-22, %rax
  jne fail_flags_order

  mov $319, %eax                     # A valid flag set reaches the invalid name and returns EFAULT.
  mov $-1, %rdi
  xor %esi, %esi
  syscall
  cmp $-14, %rax
  jne fail_bad_name

  mov $319, %eax                     # The kernel's NAME_MAX check returns EINVAL.
  lea overlong_name(%rip), %rdi
  xor %esi, %esi
  syscall
  cmp $-22, %rax
  jne fail_long_name

  mov $3, %eax                       # close(fd)
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne fail_close

  mov $1, %eax                       # write(1, token, token_len)
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $15, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall

fail_create:       mov $31, %edi; jmp fail
fail_cloexec:      mov $32, %edi; jmp fail
fail_write:        mov $33, %edi; jmp fail
fail_seek:         mov $34, %edi; jmp fail
fail_read:         mov $35, %edi; jmp fail
fail_data:         mov $36, %edi; jmp fail
fail_flags_order:  mov $37, %edi; jmp fail
fail_bad_name:     mov $38, %edi; jmp fail
fail_long_name:    mov $39, %edi; jmp fail
fail_close:        mov $40, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
memfd_name:
  .asciz "owned-memfd"
payload:
  .ascii "memfd-data-12345"
success_token:
  .ascii "MEMFD_OWNED_OK\n"
overlong_name:
  .rept 250
  .byte 0x41
  .endr
  .byte 0

.section .bss
.align 8
readback:
  .skip 16
