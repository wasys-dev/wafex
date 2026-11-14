# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-syslog.S -o /tmp/elf-syslog
# The default mode never copies log contents and never clears the host log.
# Pass "read" only in a private Linux/Wasm VM to exercise actions 2/3/4.
.section .text
.global _start
.type _start,@function
_start:
  mov (%rsp), %rax
  cmp $2, %rax
  jb .Lnative_default
  mov 16(%rsp), %rsi
  lea read_mode(%rip), %rdi
  mov $5, %ecx
  repe cmpsb
  je .Lvm_read

.Lnative_default:
  # SIZE_BUFFER and SIZE_UNREAD ignore both buf and len. Deliberately use
  # invalid values to ensure the native path never dereferences the pointer.
  mov $103, %eax                 # __NR_syslog
  mov $10, %edi                  # SYSLOG_ACTION_SIZE_BUFFER
  mov $-1, %rsi
  mov $-1, %edx
  syscall
  test %rax, %rax
  jns .Lsize_buffer_ok
  cmp $-1, %rax                  # EPERM when syslog access is restricted
  jne fail_size_buffer
.Lsize_buffer_ok:
  mov $103, %eax
  mov $9, %edi                   # SYSLOG_ACTION_SIZE_UNREAD
  mov $-1, %rsi
  mov $-1, %edx
  syscall
  test %rax, %rax
  jns .Lsize_unread_ok
  cmp $-1, %rax
  jne fail_size_unread
.Lsize_unread_ok:

  # NULL buffers stop before reading or clearing any log data. Permission
  # denial is also expected on a host without CAP_SYSLOG.
  mov $103, %eax
  mov $2, %edi                   # SYSLOG_ACTION_READ
  xor %esi, %esi
  mov $1, %edx
  syscall
  cmp $-1, %rax                  # EPERM
  je .Lnative_denied
  cmp $-22, %rax                 # EINVAL when permitted (NULL buf)
  jne fail_read_guard

  mov $103, %eax
  mov $3, %edi                   # SYSLOG_ACTION_READ_ALL
  xor %esi, %esi
  mov $1, %edx
  syscall
  cmp $-1, %rax
  je .Lnative_read_all_guarded
  cmp $-22, %rax
  jne fail_read_all_guard
.Lnative_read_all_guarded:
  mov $103, %eax
  mov $4, %edi                   # SYSLOG_ACTION_READ_CLEAR
  xor %esi, %esi
  mov $1, %edx
  syscall
  cmp $-1, %rax
  je .Lnative_finish
  cmp $-22, %rax
  jne fail_read_clear_guard
  jmp .Lnative_finish

.Lnative_denied:
  mov $native_denied_end-native_denied, %edx
  lea native_denied(%rip), %rsi
  call .Lwrite_token
  # Verify the other two read actions remain non-mutating with NULL buffers.
  mov $103, %eax
  mov $3, %edi
  xor %esi, %esi
  mov $1, %edx
  syscall
  cmp $-1, %rax
  je .Lnative_denied_read_clear
  cmp $-22, %rax
  jne fail_read_all_guard
.Lnative_denied_read_clear:
  mov $103, %eax
  mov $4, %edi
  xor %esi, %esi
  mov $1, %edx
  syscall
  cmp $-1, %rax
  je .Lnative_finish
  cmp $-22, %rax
  jne fail_read_clear_guard

.Lnative_finish:
  mov $native_safe_end-native_safe_message, %edx
  lea native_safe_message(%rip), %rsi
  call .Lwrite_token
  jmp .Lexit_success

.Lvm_read:
  # In this opt-in mode, read bytes only from the isolated VM's kernel log.
  # The message bytes are never copied to stdout.
  mov $103, %eax
  mov $9, %edi                   # SIZE_UNREAD
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_vm_size
  test %rax, %rax
  jz .Lvm_empty

  mov $103, %eax
  mov $2, %edi                   # READ, bounded by unread byte count
  lea log_buffer(%rip), %rsi
  mov $256, %edx
  syscall
  test %rax, %rax
  js fail_vm_read
  jmp .Lvm_read_all

.Lvm_empty:
  mov $vm_empty_end-vm_empty_message, %edx
  lea vm_empty_message(%rip), %rsi
  call .Lwrite_token

.Lvm_read_all:
  mov $103, %eax
  mov $3, %edi                   # READ_ALL
  lea log_buffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  js fail_vm_read_all

  mov $103, %eax
  mov $4, %edi                   # READ_CLEAR, private VM only
  lea log_buffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  js fail_vm_read_clear

  mov $vm_read_end-vm_read_message, %edx
  lea vm_read_message(%rip), %rsi
  call .Lwrite_token
  jmp .Lexit_success

.Lwrite_token:
  mov $1, %eax                   # __NR_write
  mov $1, %edi
  syscall
  ret

.Lexit_success:
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_size_buffer:       mov $21, %edi; jmp .Lfail
fail_size_unread:       mov $22, %edi; jmp .Lfail
fail_read_guard:        mov $23, %edi; jmp .Lfail
fail_read_all_guard:    mov $24, %edi; jmp .Lfail
fail_read_clear_guard:  mov $25, %edi; jmp .Lfail
fail_vm_size:           mov $31, %edi; jmp .Lfail
fail_vm_read:           mov $32, %edi; jmp .Lfail
fail_vm_read_all:       mov $33, %edi; jmp .Lfail
fail_vm_read_clear:     mov $34, %edi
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
read_mode:
  .asciz "read"
native_denied:
  .ascii "SYSLOG_NATIVE_NO_PERMISSION\n"
native_denied_end:
native_safe_message:
  .ascii "SYSLOG_NATIVE_SAFE_OK\n"
native_safe_end:
vm_read_message:
  .ascii "SYSLOG_VM_READ_OK\n"
vm_read_end:
vm_empty_message:
  .ascii "SYSLOG_VM_UNREAD_EMPTY\n"
vm_empty_end:
failure_message:
  .ascii "SYSLOG_FIXTURE_FAIL\n"
failure_message_end:

.section .bss
.align 16
log_buffer:
  .skip 4096
