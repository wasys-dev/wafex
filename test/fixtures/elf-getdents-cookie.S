// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-getdents-cookie.S -o /tmp/elf-getdents-cookie
// Check that the final visible entry's resume cookie matches the directory
// position after filtering, for both x86 getdents record formats.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_lseek, 8
.equ SYS_getdents, 78
.equ SYS_exit, 60
.equ SYS_openat, 257
.equ SYS_getdents64, 217
.equ AT_FDCWD, -100
.equ SEEK_SET, 0
.equ SEEK_CUR, 1
.equ O_CLOEXEC, 0x80000
.equ O_DIRECTORY, 0x10000

.section .rodata
.Lproc_fd:
  .asciz "/proc/self/fd"
.Ldev_null:
  .asciz "/dev/null"
.Lok:
  .ascii "GETDENTS_COOKIE_OK\n"
.Lok_end:
.Lfail:
  .ascii "GETDENTS_COOKIE_FAIL\n"
.Lfail_end:

.section .text
.global _start
.type _start,@function
_start:
  cld
  mov $-1, %r12d
  mov $-1, %r13d

  # Keep the directory and one later visible fd in the procfs listing.
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lproc_fd(%rip), %rsi
  mov $(O_DIRECTORY|O_CLOEXEC), %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_dir
  mov %eax, %r12d

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldev_null(%rip), %rsi
  mov $O_CLOEXEC, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_file
  mov %eax, %r13d

  # Read a full batch through getdents64 and retain its final visible cookie.
  mov $SYS_getdents64, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jle .Lfail_getdents64
  mov %rax, .Lraw_size(%rip)
  movq $0, .Loffset(%rip)
  movq $0, .Lcookie(%rip)
.Lparse64:
  mov .Loffset(%rip), %rax
  cmp .Lraw_size(%rip), %rax
  jae .Lcheck64
  lea .Lbuffer(%rip), %rsi
  add %rax, %rsi
  movzwl 16(%rsi), %r14d
  cmp $20, %r14d
  jb .Lfail_record64
  mov .Lraw_size(%rip), %rax
  sub .Loffset(%rip), %rax
  cmp %rax, %r14
  ja .Lfail_record64
  mov 8(%rsi), %rax
  mov %rax, .Lcookie(%rip)
  mov .Loffset(%rip), %rax
  add %r14, %rax
  mov %rax, .Loffset(%rip)
  jmp .Lparse64

.Lcheck64:
  # getdents returns the batch's resume cookie in the final visible d_off.
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  mov $SEEK_CUR, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek64
  cmp .Lcookie(%rip), %rax
  jne .Lfail_cookie64

  # The returned cookie must be a usable seekdir cookie at end of stream.
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  mov .Lcookie(%rip), %rsi
  mov $SEEK_SET, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek64
  mov $SYS_getdents64, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jne .Lfail_resume64

  # Repeat after rewind for legacy x86 linux_dirent conversion.
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  mov $SEEK_SET, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek_legacy
  mov $SYS_getdents, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jle .Lfail_getdents_legacy
  mov %rax, .Lraw_size(%rip)
  movq $0, .Loffset(%rip)
  movq $0, .Lcookie(%rip)
.Lparse_legacy:
  mov .Loffset(%rip), %rax
  cmp .Lraw_size(%rip), %rax
  jae .Lcheck_legacy
  lea .Lbuffer(%rip), %rsi
  add %rax, %rsi
  movzwl 16(%rsi), %r14d
  cmp $20, %r14d
  jb .Lfail_record_legacy
  mov .Lraw_size(%rip), %rax
  sub .Loffset(%rip), %rax
  cmp %rax, %r14
  ja .Lfail_record_legacy
  mov 8(%rsi), %rax
  mov %rax, .Lcookie(%rip)
  mov .Loffset(%rip), %rax
  add %r14, %rax
  mov %rax, .Loffset(%rip)
  jmp .Lparse_legacy

.Lcheck_legacy:
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  mov $SEEK_CUR, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek_legacy
  cmp .Lcookie(%rip), %rax
  jne .Lfail_cookie_legacy
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  mov .Lcookie(%rip), %rsi
  mov $SEEK_SET, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek_legacy
  mov $SYS_getdents, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jne .Lfail_resume_legacy

  xor %ebx, %ebx
  jmp .Lcleanup

.Lfail_open_dir:       mov $1, %ebx; jmp .Lcleanup
.Lfail_open_file:      mov $2, %ebx; jmp .Lcleanup
.Lfail_getdents64:     mov $3, %ebx; jmp .Lcleanup
.Lfail_record64:       mov $4, %ebx; jmp .Lcleanup
.Lfail_seek64:         mov $5, %ebx; jmp .Lcleanup
.Lfail_cookie64:       mov $6, %ebx; jmp .Lcleanup
.Lfail_resume64:       mov $7, %ebx; jmp .Lcleanup
.Lfail_seek_legacy:    mov $8, %ebx; jmp .Lcleanup
.Lfail_getdents_legacy:mov $9, %ebx; jmp .Lcleanup
.Lfail_record_legacy:  mov $10, %ebx; jmp .Lcleanup
.Lfail_cookie_legacy:  mov $11, %ebx; jmp .Lcleanup
.Lfail_resume_legacy:  mov $12, %ebx

.Lcleanup:
  cmp $-1, %r12d
  je .Lcleanup_file
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lcleanup_file:
  cmp $-1, %r13d
  je .Lreport
  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
.Lreport:
  test %ebx, %ebx
  jnz .Lreport_failure
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lok(%rip), %rsi
  mov $(.Lok_end-.Lok), %edx
  syscall
  mov $7, %edi
  jmp .Lexit
.Lreport_failure:
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lfail(%rip), %rsi
  mov $(.Lfail_end-.Lfail), %edx
  syscall
  mov %ebx, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .bss
.balign 16
.Lbuffer:   .zero 4096
.Lraw_size: .quad 0
.Loffset:   .quad 0
.Lcookie:   .quad 0
