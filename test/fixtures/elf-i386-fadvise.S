// SPDX-License-Identifier: MIT

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_pipe, 42
.equ SYS_fadvise64, 250
.equ SYS_fadvise64_64, 272
.equ SYS_memfd_create, 356
.equ EBADF, 9
.equ EINVAL, 22
.equ ESPIPE, 29

// The pinned kernel checks negative offsets. Older native Linux kernels
// accept them for NORMAL advice; set FADVISE_NEGATIVE_OFFSET_RESULT=0 there.
#ifndef FADVISE_NEGATIVE_OFFSET_RESULT
#define FADVISE_NEGATIVE_OFFSET_RESULT -EINVAL
#endif

.section .rodata
.Lname: .asciz "fadvise-wire"
.Lsuccess: .ascii "I386_FADVISE_WIRE_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 4
.Lstage: .long 1

.section .bss
.balign 4
.Lfile: .skip 4
.Lpipe: .skip 8

.macro advise nr, fd, olo, ohi, llo, lhi, advice, result
  mov $\nr, %eax
  mov \fd, %ebx
  mov \olo, %ecx
  mov \ohi, %edx
  mov \llo, %esi
  .if \nr == SYS_fadvise64
    mov \advice, %edi
  .else
    mov \lhi, %edi
    mov \advice, %ebp
  .endif
  int $0x80
  cmp $\result, %eax
  jne .Lfail
  incl .Lstage
.endm

.section .text
.globl _start
.type _start,@function
_start:
  mov $SYS_memfd_create, %eax
  mov $.Lname, %ebx
  mov $1, %ecx  // MFD_CLOEXEC
  int $0x80
  test %eax, %eax
  js .Lfail
  mov %eax, .Lfile
  mov $SYS_pipe, %eax
  mov $.Lpipe, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  incl .Lstage

  // A 32-bit size_t length is unsigned, but the offset is signed.
  advise SYS_fadvise64, .Lfile, $27, $1, $-1, $0, $0, 0
  advise SYS_fadvise64, .Lfile, $-1, $-1, $1, $0, $0, FADVISE_NEGATIVE_OFFSET_RESULT
  advise SYS_fadvise64, .Lfile, $0, $0, $1, $0, $-1, -EINVAL
  advise SYS_fadvise64, $-1, $-1, $-1, $1, $0, $-1, -EBADF
  advise SYS_fadvise64, .Lpipe, $-1, $-1, $1, $0, $-1, -ESPIPE

  // The wider form has a signed 64-bit length and the same VFS errors.
  advise SYS_fadvise64_64, .Lfile, $27, $1, $9, $1, $0, 0
  advise SYS_fadvise64_64, .Lfile, $-1, $-1, $1, $0, $0, FADVISE_NEGATIVE_OFFSET_RESULT
  advise SYS_fadvise64_64, .Lfile, $0, $0, $1, $-1, $0, -EINVAL
  advise SYS_fadvise64_64, .Lfile, $0, $0, $1, $0, $-1, -EINVAL
  advise SYS_fadvise64_64, $-1, $-1, $-1, $1, $-1, $-1, -EBADF
  advise SYS_fadvise64_64, .Lpipe, $-1, $-1, $1, $-1, $-1, -ESPIPE

  mov $SYS_close, %eax
  mov .Lpipe, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  mov $SYS_close, %eax
  mov .Lpipe + 4, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  mov $SYS_close, %eax
  mov .Lfile, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail
  xor %ebx, %ebx
  jmp .Lexit
.Lfail:
  mov .Lstage, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start
