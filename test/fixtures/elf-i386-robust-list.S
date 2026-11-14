// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-robust-list.S \
//   -o /tmp/elf-i386-robust-list
// Verifies compat set/get_robust_list and Linux's len-before-head copyout order.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_set_robust_list, 311
.equ SYS_get_robust_list, 312
.equ EFAULT, 14
.equ EINVAL, 22
.equ ESRCH, 3
.equ ROBUST_HEAD_SIZE, 12

.section .rodata
.Lsuccess:
  .ascii "I386_ROBUST_LIST_OK\n"
.set SUCCESS_SIZE, .-.Lsuccess

.section .data
.balign 4
.Lrobust_head:
  // set_robust_list records this pointer and must not dereference it.
  .long 0
  .long 0
  .long 0
.Lhead_out:
  .long 0
.Llen_out:
  .long 0

.section .text
.global _start
.type _start,@function
_start:
  // A compat robust_list_head is 12 bytes. Any other length is rejected.
  mov $.Lrobust_head, %ebx
  mov $ROBUST_HEAD_SIZE, %ecx
  mov $SYS_set_robust_list, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_set

  // Linux records the head pointer without dereferencing it. A bad pointer
  // with the correct length is accepted and can be read back unchanged.
  mov $-1, %ebx
  mov $ROBUST_HEAD_SIZE, %ecx
  mov $SYS_set_robust_list, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_unmapped_set
  xor %ebx, %ebx
  mov $.Lhead_out, %ecx
  mov $.Llen_out, %edx
  mov $SYS_get_robust_list, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_unmapped_get
  cmpl $-1, .Lhead_out
  jne .Lbad_unmapped_head

  mov $.Lrobust_head, %ebx
  mov $11, %ecx
  mov $SYS_set_robust_list, %eax
  int $0x80
  cmpl $-EINVAL, %eax
  jne .Lbad_set_length

  // Restore a normal pointer before testing the usual query path.
  mov $.Lrobust_head, %ebx
  mov $ROBUST_HEAD_SIZE, %ecx
  mov $SYS_set_robust_list, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_restore_set

  // pid=0 queries the current task. The kernel writes length before head.
  movl $0, .Lhead_out
  movl $0, .Llen_out
  xor %ebx, %ebx
  mov $.Lhead_out, %ecx
  mov $.Llen_out, %edx
  mov $SYS_get_robust_list, %eax
  int $0x80
  test %eax, %eax
  jne .Lbad_get
  cmpl $.Lrobust_head, .Lhead_out
  jne .Lbad_head
  cmpl $ROBUST_HEAD_SIZE, .Llen_out
  jne .Lbad_length

  // An invalid second output must leave the already-written length visible.
  movl $0, .Llen_out
  xor %ebx, %ebx
  mov $-1, %ecx
  mov $.Llen_out, %edx
  mov $SYS_get_robust_list, %eax
  int $0x80
  cmpl $-EFAULT, %eax
  jne .Lbad_head_fault
  cmpl $ROBUST_HEAD_SIZE, .Llen_out
  jne .Lbad_partial_length

  // If the first output faults, the later head output must remain untouched.
  movl $0x12345678, .Lhead_out
  xor %ebx, %ebx
  mov $.Lhead_out, %ecx
  mov $-1, %edx
  mov $SYS_get_robust_list, %eax
  int $0x80
  cmpl $-EFAULT, %eax
  jne .Lbad_length_fault
  cmpl $0x12345678, .Lhead_out
  jne .Lbad_partial_head

  // An untracked task id follows the kernel's ESRCH/permission path.
  mov $-1, %ebx
  mov $.Lhead_out, %ecx
  mov $.Llen_out, %edx
  mov $SYS_get_robust_list, %eax
  int $0x80
  cmpl $-ESRCH, %eax
  jne .Lbad_pid

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_SIZE, %edx
  int $0x80
  cmpl $SUCCESS_SIZE, %eax
  jne .Lbad_write
  mov $7, %ebx
  jmp .Lexit

.Lbad_set:
  mov $31, %ebx
  jmp .Lexit
.Lbad_set_length:
  mov $32, %ebx
  jmp .Lexit
.Lbad_unmapped_set:
  mov $42, %ebx
  jmp .Lexit
.Lbad_unmapped_get:
  mov $43, %ebx
  jmp .Lexit
.Lbad_unmapped_head:
  mov $44, %ebx
  jmp .Lexit
.Lbad_restore_set:
  mov $45, %ebx
  jmp .Lexit
.Lbad_get:
  mov $33, %ebx
  jmp .Lexit
.Lbad_head:
  mov $34, %ebx
  jmp .Lexit
.Lbad_length:
  mov $35, %ebx
  jmp .Lexit
.Lbad_head_fault:
  mov $36, %ebx
  jmp .Lexit
.Lbad_partial_length:
  mov $37, %ebx
  jmp .Lexit
.Lbad_length_fault:
  mov $38, %ebx
  jmp .Lexit
.Lbad_partial_head:
  mov $39, %ebx
  jmp .Lexit
.Lbad_pid:
  mov $40, %ebx
  jmp .Lexit
.Lbad_write:
  mov $41, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
