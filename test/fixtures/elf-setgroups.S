# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-setgroups.S -o /tmp/elf-setgroups && /tmp/elf-setgroups
.section .text
.global _start
.type _start,@function
_start:
  # Use the process's current gid as an input value that is valid in its user
  # namespace. A permitted child changes only its own supplementary groups.
  mov $104, %eax                 # __NR_getgid
  syscall
  mov %eax, requested_gid(%rip)

  # The low 32 bits are gidsetsize; the nonzero upper bits must not alter it.
  movabs $0x100000001, %rdi
  lea requested_gid(%rip), %rsi
  mov $116, %eax                 # __NR_setgroups
  syscall
  test %rax, %rax
  jns .Lpermitted
  cmp $-1, %rax                  # -EPERM: permission check precedes pointer/count
  jne fail_setgroups
  movl $1, path_kind(%rip)

  # A bad input pointer cannot outrank lack of permission.
  mov $116, %eax
  mov $1, %edi
  mov $-1, %rsi                  # UINT64_MAX
  syscall
  cmp $-1, %rax
  jne fail_permission_pointer

  # Even count zero needs permission; its pointer is otherwise ignored.
  mov $116, %eax
  xor %edi, %edi
  mov $-1, %rsi
  syscall
  cmp $-1, %rax
  jne fail_permission_zero
  jmp .Lsuccess

.Lpermitted:
  movl $2, path_kind(%rip)
  # Query the newly installed one-element supplementary group.
  mov $115, %eax                 # __NR_getgroups
  mov $1, %edi
  lea returned_gid(%rip), %rsi
  syscall
  cmp $1, %rax
  jne fail_getgroups_count
  mov requested_gid(%rip), %eax
  cmp returned_gid(%rip), %eax
  jne fail_getgroups_value

  # A positive count with UINT64_MAX must fault while copying the input array.
  mov $116, %eax
  mov $1, %edi
  mov $-1, %rsi
  syscall
  cmp $-14, %rax                # -EFAULT
  jne fail_bad_input

  # Zero count ignores the pointer but successfully installs an empty list.
  mov $116, %eax
  xor %edi, %edi
  mov $-1, %rsi
  syscall
  test %rax, %rax
  js fail_zero_setgroups
  mov $115, %eax
  xor %edi, %edi
  mov $-1, %rsi
  syscall
  test %rax, %rax
  jne fail_empty_groups
  jmp .Lsuccess

.Lsuccess:
  cmpl $2, path_kind(%rip)
  je .Lreport_permitted
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea unprivileged_message(%rip), %rsi
  mov $unprivileged_message_end-unprivileged_message, %edx
  syscall
  jmp .Lreport_success
.Lreport_permitted:
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea permitted_message(%rip), %rsi
  mov $permitted_message_end-permitted_message, %edx
  syscall
.Lreport_success:
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_setgroups:          mov $21, %edi; jmp .Lfail
fail_permission_pointer: mov $22, %edi; jmp .Lfail
fail_permission_zero:    mov $23, %edi; jmp .Lfail
fail_getgroups_count:    mov $24, %edi; jmp .Lfail
fail_getgroups_value:    mov $25, %edi; jmp .Lfail
fail_bad_input:          mov $26, %edi; jmp .Lfail
fail_zero_setgroups:     mov $27, %edi; jmp .Lfail
fail_empty_groups:       mov $28, %edi
.Lfail:
  mov %edi, %r12d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r12d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
permitted_message:
  .ascii "SETGROUPS_PERMITTED\n"
permitted_message_end:
unprivileged_message:
  .ascii "SETGROUPS_UNPRIVILEGED\n"
unprivileged_message_end:
success_message:
  .ascii "SETGROUPS_OK\n"
success_message_end:
failure_message:
  .ascii "SETGROUPS_FAIL\n"
failure_message_end:

.section .bss
.align 4
requested_gid:
  .long 0
returned_gid:
  .long 0
path_kind:
  .long 0
