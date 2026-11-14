# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-xattr-at.S -o /tmp/elf-xattr-at && /tmp/elf-xattr-at

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_getpid, 39
.equ SYS_openat, 257
.equ SYS_unlink, 87
.equ SYS_exit, 60
.equ SYS_setxattrat, 463
.equ SYS_getxattrat, 464
.equ SYS_listxattrat, 465
.equ SYS_removexattrat, 466
.equ AT_FDCWD, -100
.equ AT_EMPTY_PATH, 0x1000
.equ O_RDWR_CREAT_EXCL_CLOEXEC, 0x800c2

.section .rodata
.Lvalue:
  .ascii "xattr-value"
.Lvalue_end:
.Lname:
  .asciz "user.fex-at"
.Lname_end:
.Lsuccess:
  .ascii "XATTR_AT_OK\n"
.Lsuccess_end:
.Lhex:
  .ascii "0123456789abcdef"

.section .data
.Lpath:
  .ascii "/tmp/fex-xattr-at-"
.Lpid:
  .space 9
.balign 8
.Largs:
  .quad 0
  .long .Lvalue_end-.Lvalue
  .long 0
.Loutput:
  .space 64
.Llist:
  .space 256
.Lfd:
  .long -1
.Lcreated:
  .long 0
# Diagnostic stages: 1 getpid, 2 openat, 3 unlink, 4 set, 5 query, 6 get,
# 7 list, 8 remove, 9 post-remove query, 10 close, 11 success write.
.Lstage:
  .byte 0
.balign 8
.Lraw_result:
  .quad 0
.Lfailure_prefix:
  .ascii "XATTR_AT_FAIL stage="
.Lfailure_stage:
  .ascii "00"
.Lfailure_middle:
  .ascii " raw=0x"
.Lfailure_raw:
  .ascii "0000000000000000"
.Lfailure_end:
  .ascii "\n"
.Lfailure_end_label:

.section .text
.global _start
.type _start,@function
_start:
  # Generate a private pathname, create the file, then unlink it while the
  # descriptor remains open so the fixture leaves no filesystem artifact.
  movb $1, .Lstage(%rip)
  mov $SYS_getpid, %eax
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  js .Lfail
  mov %eax, %r8d
  lea .Lpid(%rip), %rdi
  lea .Lhex(%rip), %r9
  mov $8, %ecx
.Lwrite_pid:
  mov %r8d, %eax
  shr $28, %eax
  and $15, %eax
  movb (%r9,%rax), %dl
  movb %dl, (%rdi)
  inc %rdi
  shl $4, %r8d
  dec %ecx
  jnz .Lwrite_pid
  movb $0, (%rdi)

  movb $2, .Lstage(%rip)
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lpath(%rip), %rsi
  mov $O_RDWR_CREAT_EXCL_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  js .Lfail
  mov %eax, .Lfd(%rip)
  movl $1, .Lcreated(%rip)

  movb $3, .Lstage(%rip)
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  jne .Lfail
  movl $0, .Lcreated(%rip)

  # setxattrat on a NULL pathname exercises AT_EMPTY_PATH and the nested
  # 16-byte xattr_args.value user pointer.
  lea .Lvalue(%rip), %rax
  mov %rax, .Largs(%rip)
  movb $4, .Lstage(%rip)
  mov $SYS_setxattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Lname(%rip), %r10
  lea .Largs(%rip), %r8
  mov $16, %r9d
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  jne .Lfail

  # A size-zero query must ignore the value pointer.
  movq $-1, .Largs(%rip)
  movl $0, .Largs+8(%rip)
  movb $5, .Lstage(%rip)
  mov $SYS_getxattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Lname(%rip), %r10
  lea .Largs(%rip), %r8
  mov $16, %r9d
  syscall
  mov %rax, .Lraw_result(%rip)
  cmp $.Lvalue_end-.Lvalue, %rax
  jne .Lfail

  # Read the value through a host-owned/guest-owned output buffer.
  lea .Loutput(%rip), %rax
  mov %rax, .Largs(%rip)
  movl $64, .Largs+8(%rip)
  movb $6, .Lstage(%rip)
  mov $SYS_getxattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Lname(%rip), %r10
  lea .Largs(%rip), %r8
  mov $16, %r9d
  syscall
  mov %rax, .Lraw_result(%rip)
  cmp $.Lvalue_end-.Lvalue, %rax
  jne .Lfail
  lea .Loutput(%rip), %rsi
  lea .Lvalue(%rip), %rdi
  mov $.Lvalue_end-.Lvalue, %ecx
  repe cmpsb
  jne .Lfail

  # The newly created file has only this user attribute.
  movb $7, .Lstage(%rip)
  mov $SYS_listxattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Llist(%rip), %r10
  mov $256, %r8d
  syscall
  mov %rax, .Lraw_result(%rip)
  cmp $.Lname_end-.Lname, %rax
  jne .Lfail
  lea .Llist(%rip), %rsi
  lea .Lname(%rip), %rdi
  mov $.Lname_end-.Lname, %ecx
  repe cmpsb
  jne .Lfail

  movb $8, .Lstage(%rip)
  mov $SYS_removexattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Lname(%rip), %r10
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  jne .Lfail

  # Verify the removal is visible through the same descriptor.
  movq $-1, .Largs(%rip)
  movl $0, .Largs+8(%rip)
  movb $9, .Lstage(%rip)
  mov $SYS_getxattrat, %eax
  mov .Lfd(%rip), %edi
  xor %esi, %esi
  mov $AT_EMPTY_PATH, %edx
  lea .Lname(%rip), %r10
  lea .Largs(%rip), %r8
  mov $16, %r9d
  syscall
  mov %rax, .Lraw_result(%rip)
  cmp $-61, %rax
  jne .Lfail

  movb $10, .Lstage(%rip)
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
  mov %rax, .Lraw_result(%rip)
  test %rax, %rax
  jne .Lfail
  movl $-1, .Lfd(%rip)
  movl $0, .Lcreated(%rip)

  movb $11, .Lstage(%rip)
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $.Lsuccess_end-.Lsuccess, %edx
  syscall
  mov %rax, .Lraw_result(%rip)
  cmp $.Lsuccess_end-.Lsuccess, %rax
  jne .Lfail
  mov $7, %edi
  jmp .Lexit

.Lfail:
  cmpl $0, .Lcreated(%rip)
  je .Lcleanup_close
  mov $SYS_unlink, %eax
  lea .Lpath(%rip), %rdi
  syscall
.Lcleanup_close:
  cmpl $-1, .Lfd(%rip)
  je .Lprint_fail
  mov $SYS_close, %eax
  mov .Lfd(%rip), %edi
  syscall
.Lprint_fail:
  # Format the saved stage and raw syscall result before diagnostic writes or
  # cleanup syscalls can overwrite RAX.
  lea .Lhex(%rip), %r9
  movzbl .Lstage(%rip), %eax
  mov %eax, %edx
  shr $4, %edx
  and $15, %edx
  movb (%r9,%rdx), %bl
  movb %bl, .Lfailure_stage(%rip)
  and $15, %eax
  movb (%r9,%rax), %bl
  movb %bl, .Lfailure_stage+1(%rip)

  mov .Lraw_result(%rip), %rax
  lea .Lfailure_raw+15(%rip), %rdi
  mov $16, %ecx
.Lformat_raw_result:
  mov %rax, %rdx
  and $15, %edx
  movb (%r9,%rdx), %bl
  movb %bl, (%rdi)
  dec %rdi
  shr $4, %rax
  dec %ecx
  jnz .Lformat_raw_result

  mov $SYS_write, %eax
  mov $2, %edi
  lea .Lfailure_prefix(%rip), %rsi
  mov $.Lfailure_end_label-.Lfailure_prefix, %edx
  syscall
  mov $1, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.size _start, .-_start
