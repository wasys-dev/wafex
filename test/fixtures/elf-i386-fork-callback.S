// SPDX-License-Identifier: MIT
// Build with clang --target=i386-unknown-linux-gnu -nostdlib -static
// -Wl,--build-id=none -Wl,-e,_start.

.equ SYS_exit, 1
.equ SYS_fork, 2
.equ SYS_write, 4
.equ SYS_waitpid, 7
.equ SYS_getpid, 20
.equ SYS_getppid, 64
.equ SYS_clone, 120
.equ SYS_gettid, 224
.equ SYS_set_thread_area, 243
.equ CloneTIDFlags, 0x01300011 // SIGCHLD | PARENT_SETTID | CHILD_SETTID | CHILD_CLEARTID
.equ Canary, 0x789abcde

.section .text
.global _start
.type _start,@function
_start:
  movl $11, %ebp
  movl $.Luser_desc, %ebx
  movl $SYS_set_thread_area, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail
  movl .Luser_desc, %eax
  shll $3, %eax
  orl $3, %eax
  movw %ax, %gs
  cmpl $23, %gs:0
  jne .Lfail

  movl $SYS_getpid, %eax
  int $0x80
  movl %eax, .Lparent_pid
  pushl $37

  movl $12, %ebp
  movl $SYS_fork, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail
  jz .Lchild

  movl $13, %ebp
  movl %eax, %ebx
  call .Lwait
  cmpl $(31 << 8), .Lstatus
  jne .Lfail
  cmpl $17, .Lvalue
  jne .Lfail
  cmpl $23, %gs:0
  jne .Lfail
  cmpl $37, (%esp)
  jne .Lfail

  movl $14, %ebp
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $SuccessSize, %edx
  movl $SYS_write, %eax
  int $0x80
  cmpl $SuccessSize, %eax
  jne .Lfail
  xorl %ebx, %ebx
  jmp .Lexit

.Lchild:
  movl $21, %ebp
  movl $SYS_getppid, %eax
  int $0x80
  cmpl .Lparent_pid, %eax
  jne .Lfail
  cmpl $17, .Lvalue
  jne .Lfail
  cmpl $23, %gs:0
  jne .Lfail
  cmpl $37, (%esp)
  jne .Lfail
  movl $19, .Lvalue
  movl $29, %gs:0
  movl $41, (%esp)
  movl $SYS_getpid, %eax
  int $0x80
  movl %eax, .Lparent_pid
  movl $SYS_gettid, %eax
  int $0x80
  cmpl .Lparent_pid, %eax
  jne .Lfail

  // A zero-stack clone creates the nested fork and exposes the i386 TID ABI.
  movl $22, %ebp
  movl $CloneTIDFlags, %ebx
  xorl %ecx, %ecx
  movl $.Lparent_tid, %edx
  xorl %esi, %esi
  movl $.Lchild_tid, %edi
  movl $SYS_clone, %eax
  int $0x80
  testl %eax, %eax
  js .Lfail
  jz .Lgrandchild

  movl $24, %ebp
  cmpl %eax, .Lparent_tid
  jne .Lfail
  cmpl $Canary, .Lparent_tid+4
  jne .Lfail
  cmpl $0, .Lchild_tid
  jne .Lfail
  movl %eax, %ebx
  call .Lwait
  cmpl $(53 << 8), .Lstatus
  jne .Lfail
  cmpl $19, .Lvalue
  jne .Lfail
  cmpl $29, %gs:0
  jne .Lfail
  cmpl $41, (%esp)
  jne .Lfail
  movl $31, %ebx
  jmp .Lexit

.Lgrandchild:
  movl $51, %ebp
  movl $SYS_getppid, %eax
  int $0x80
  cmpl .Lparent_pid, %eax
  jne .Lfail
  movl $SYS_getpid, %eax
  int $0x80
  cmpl .Lchild_tid, %eax
  jne .Lfail
  movl $SYS_gettid, %eax
  int $0x80
  cmpl .Lchild_tid, %eax
  jne .Lfail
  cmpl $Canary, .Lchild_tid+4
  jne .Lfail
  cmpl $0, .Lparent_tid
  jne .Lfail
  cmpl $19, .Lvalue
  jne .Lfail
  cmpl $29, %gs:0
  jne .Lfail
  cmpl $41, (%esp)
  jne .Lfail
  movl $61, .Lvalue
  movl $67, %gs:0
  movl $71, (%esp)
  movl $53, %ebx
  jmp .Lexit

.Lwait:
  movl $.Lstatus, %ecx
  xorl %edx, %edx
  movl $SYS_waitpid, %eax
  int $0x80
  cmpl %ebx, %eax
  jne .Lfail
  ret

.Lfail:
  movl %ebp, %ebx
.Lexit:
  movl $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.Lsuccess:
  .ascii "I386_FORK_NESTED_PRIVATE_DATA_TLS_TID_OK\n"
.set SuccessSize, .-.Lsuccess

.section .data
.balign 4
.Luser_desc:
  .long -1, .Ltls_data, 0xfffff, 0x51
.Ltls_data:
  .long 23
.Lvalue:
  .long 17
.Lparent_tid:
  .long 0, Canary
.Lchild_tid:
  .long 0, Canary

.section .bss
.balign 4
.Lparent_pid:
  .zero 4
.Lstatus:
  .zero 4

.section .note.GNU-stack, "", @progbits
