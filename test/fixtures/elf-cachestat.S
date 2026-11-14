# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-cachestat.S -o /tmp/elf-cachestat && /tmp/elf-cachestat

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_pwrite64, 18
.equ SYS_ftruncate, 77
.equ SYS_memfd_create, 319
.equ SYS_cachestat, 451
.equ SYS_exit, 60
.equ MFD_CLOEXEC, 1

.section .rodata
.Lmemfd_name:
  .asciz "fex-cachestat-fixture"
.Lbyte:
  .byte 0x5a
.Lsuccess:
  .ascii "CACHESTAT_OK\n"
.Lsuccess_end:
.Lunsupported:
  .ascii "CACHESTAT_UNSUPPORTED\n"
.Lunsupported_end:

.section .data
.balign 8
.Lrange:
  .quad 0
  .quad 4096
.Lstats:
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
  .quad 0xfedcba9876543210
.Lfd:
  .long -1
.Lstage:
  .byte 0

.section .text
.global _start
.type _start,@function
_start:
  movb $1, .Lstage(%rip)
  mov $SYS_memfd_create, %eax
  lea .Lmemfd_name(%rip), %rdi
  mov $MFD_CLOEXEC, %esi
  syscall
  test %rax, %rax
  js .Lfail
  mov %eax, .Lfd(%rip)

  movb $2, .Lstage(%rip)
  mov $SYS_ftruncate, %eax
  mov .Lfd(%rip), %edi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne .Lfail

  movb $3, .Lstage(%rip)
  mov $SYS_pwrite64, %eax
  mov .Lfd(%rip), %edi
  lea .Lbyte(%rip), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  syscall
  cmp $1, %rax
  jne .Lfail

  # Require that the kernel replaced each sentinel with raw statistics. Do
  # not assume a fixed x86 page count: the backing kernel may use 64-KiB pages.
  movb $4, .Lstage(%rip)
  mov $SYS_cachestat, %eax
  mov .Lfd(%rip), %edi
  lea .Lrange(%rip), %rsi
  lea .Lstats(%rip), %rdx
  xor %r10d, %r10d
  syscall
  cmp $-38, %rax
  je .Lsyscall_unsupported
  test %rax, %rax
  jne .Lfail
  movabs $0xfedcba9876543210, %r11
  cmp %r11, .Lstats(%rip)
  je .Lfail
  cmp %r11, .Lstats+8(%rip)
  je .Lfail
  cmp %r11, .Lstats+16(%rip)
  je .Lfail
  cmp %r11, .Lstats+24(%rip)
  je .Lfail
  cmp %r11, .Lstats+32(%rip)
  je .Lfail
  mov .Lstats(%rip), %rax
  mov .Lstats+8(%rip), %rax
  cmp .Lstats(%rip), %rax
  ja .Lfail
  mov .Lstats+16(%rip), %rax
  cmp .Lstats(%rip), %rax
  ja .Lfail
  mov .Lstats+24(%rip), %rax
  cmp $1, %rax
  ja .Lfail
  mov .Lstats+32(%rip), %rax
  cmp .Lstats+24(%rip), %rax
  ja .Lfail

  # Flags are checked after FD/range handling and the permission check.
  movb $5, .Lstage(%rip)
  mov $SYS_cachestat, %eax
  mov .Lfd(%rip), %edi
  lea .Lrange(%rip), %rsi
  lea .Lstats(%rip), %rdx
  mov $1, %r10d
  syscall
  cmp $-22, %rax
  jne .Lfail

  movb $6, .Lstage(%rip)
  mov $SYS_cachestat, %eax
  mov $-1, %edi
  lea .Lrange(%rip), %rsi
  lea .Lstats(%rip), %rdx
  xor %r10d, %r10d
  syscall
  cmp $-9, %rax
  jne .Lfail

  # Linux resolves the FD before dereferencing the range pointer.
  movb $7, .Lstage(%rip)
  mov $SYS_cachestat, %eax
  mov $-1, %edi
  mov $1, %rsi
  lea .Lstats(%rip), %rdx
  xor %r10d, %r10d
  syscall
  cmp $-9, %rax
  jne .Lfail

  movb $8, .Lstage(%rip)
  mov $SYS_cachestat, %eax
  mov .Lfd(%rip), %edi
  lea .Lrange(%rip), %rsi
  mov $1, %rdx
  xor %r10d, %r10d
  syscall
  cmp $-14, %rax
  jne .Lfail

  movb $9, .Lstage(%rip)
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  test %rax, %rax
  jne .Lfail
  movl $-1, .Lfd(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $.Lsuccess_end-.Lsuccess, %edx
  syscall
  cmp $.Lsuccess_end-.Lsuccess, %rax
  jne .Lfail
  mov $7, %edi
  jmp .Lexit

.Lsyscall_unsupported:
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  movl $-1, .Lfd(%rip)
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lunsupported(%rip), %rsi
  mov $.Lunsupported_end-.Lunsupported, %edx
  syscall
  mov $77, %edi
  jmp .Lexit

.Lfail:
  mov .Lfd(%rip), %edi
  test %edi, %edi
  js .Lfailure_exit
  mov $SYS_close, %eax
  syscall
  movzbl .Lstage(%rip), %edi
.Lfailure_exit:
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2
