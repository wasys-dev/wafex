# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-wait-query.S \
#   -o /tmp/elf-wait-query && /tmp/elf-wait-query

.equ SYS_write, 1
.equ SYS_wait4, 61
.equ SYS_exit, 60
.equ WNOHANG, 1
.equ ECHILD, 10

.section .rodata
.Lsuccess:
  .ascii "WAIT_QUERY_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  # With no children, wait4 must return ECHILD even when WNOHANG is set and
  # must leave both guest output buffers untouched.
  mov $SYS_wait4, %eax
  mov $-1, %edi
  lea .Lstatus(%rip), %rsi
  mov $WNOHANG, %edx
  lea .Lrusage(%rip), %r10
  syscall
  cmp $-ECHILD, %rax
  jne .Lfail_wait
  cmpl $0x13572468, .Lstatus(%rip)
  jne .Lfail_status_changed
  mov .Lrusage(%rip), %rax
  movabs $0x1122334455667788, %rdx
  cmp %rdx, %rax
  jne .Lfail_usage_changed
  mov .Lrusage+136(%rip), %rax
  movabs $0x8877665544332211, %rdx
  cmp %rdx, %rax
  jne .Lfail_usage_changed

  # The kernel reports ECHILD before attempting output copyout. Invalid guest
  # pointers therefore do not change this no-child result.
  mov $SYS_wait4, %eax
  mov $-1, %edi
  movabs $0xfffffffffffff000, %rsi
  mov $WNOHANG, %edx
  movabs $0xfffffffffffff000, %r10
  syscall
  cmp $-ECHILD, %rax
  jne .Lfail_invalid_pointer_order

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_wait:                 mov $1, %edi; jmp .Lexit_fail
.Lfail_status_changed:       mov $2, %edi; jmp .Lexit_fail
.Lfail_usage_changed:        mov $3, %edi; jmp .Lexit_fail
.Lfail_invalid_pointer_order: mov $4, %edi; jmp .Lexit_fail
.Lfail_write:                mov $5, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .data
.balign 16
.Lstatus:
  .long 0x13572468
.balign 8
.Lrusage:
  .quad 0x1122334455667788
  .zero 128
  .quad 0x8877665544332211

.section .note.GNU-stack,"",@progbits
