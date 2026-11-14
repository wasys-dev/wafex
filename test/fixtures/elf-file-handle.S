# SPDX-License-Identifier: MIT
# Minimal static x86-64 consumer for name_to_handle_at/open_by_handle_at.
# The test creates only its own /tmp file. Filesystems or credentials that do
# not support file handles are reported as unavailable.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-file-handle.S -o /tmp/elf-file-handle && /tmp/elf-file-handle
.section .text
.global _start
.type _start,@function
_start:
  # Invalid flags are checked before name or file_handle pointers.
  mov $303, %eax                     # name_to_handle_at
  mov $-1, %rdi
  mov $-1, %rsi
  mov $-1, %rdx
  mov $-1, %r10
  mov $0x80000000, %r8d
  syscall
  cmp $-22, %rax
  jne fail_flag_order

  # Build a process-unique path suffix without relying on libc.
  mov $39, %eax                      # getpid
  syscall
  mov %rax, %rbx
  lea file_path+25(%rip), %rdi
  mov $10, %ecx
.Lwrite_pid_digits:
  mov %rbx, %rax
  xor %edx, %edx
  mov $10, %r8d
  div %r8
  add $'0', %dl
  mov %dl, (%rdi)
  mov %rax, %rbx
  dec %rdi
  dec %ecx
  jnz .Lwrite_pid_digits

  mov $257, %eax                     # openat(AT_FDCWD, path, O_CREAT|O_EXCL|O_RDWR, 0600)
  mov $-100, %edi
  lea file_path(%rip), %rsi
  mov $0xc2, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_create
  mov %eax, %r12d

  mov $1, %eax                       # write(fd, payload, length)
  mov %r12d, %edi
  lea payload(%rip), %rsi
  mov $(payload_end-payload), %edx
  syscall
  cmp $(payload_end-payload), %rax
  jne .Lfail_write

  movl $128, file_handle(%rip)       # name_to_handle_at capacity
  movl $0, file_handle+4(%rip)
  mov $303, %eax
  mov $-100, %edi
  lea file_path(%rip), %rsi
  lea file_handle(%rip), %rdx
  lea mount_id(%rip), %r10
  xor %r8d, %r8d
  syscall
  test %rax, %rax
  js .Lname_handle_error
  mov file_handle(%rip), %eax
  test %eax, %eax
  jz .Lfail_handle_size
  cmp $128, %eax
  ja .Lfail_handle_size
  jmp .Lopen_handle

.Lname_handle_error:
  cmp $-1, %rax                       # EPERM
  je .Lunsupported
  cmp $-13, %rax                      # EACCES
  je .Lunsupported
  cmp $-38, %rax                      # ENOSYS
  je .Lunsupported
  cmp $-75, %rax                      # EOVERFLOW
  je .Lunsupported
  cmp $-95, %rax                      # EOPNOTSUPP
  je .Lunsupported
  jmp .Lfail_name_handle

.Lopen_handle:
  mov $304, %eax                      # open_by_handle_at(original fd, handle, O_RDONLY|O_CLOEXEC)
  mov %r12d, %edi
  lea file_handle(%rip), %rsi
  mov $0x80000, %edx
  syscall
  test %rax, %rax
  js .Lopen_handle_error
  mov %eax, %r13d

  mov $0, %eax                        # read(reopened fd, buffer, payload length)
  mov %r13d, %edi
  lea readback(%rip), %rsi
  mov $(payload_end-payload), %edx
  syscall
  cmp $(payload_end-payload), %rax
  jne .Lfail_read
  lea payload(%rip), %rsi
  lea readback(%rip), %rdi
  mov $(payload_end-payload), %ecx
  repe cmpsb
  jne .Lfail_data

  mov $3, %eax                        # close(reopened fd)
  mov %r13d, %edi
  syscall
  test %rax, %rax
  js .Lfail_close_handle
  jmp .Lcleanup_success

.Lopen_handle_error:
  cmp $-1, %rax                       # EPERM
  je .Lunsupported
  cmp $-13, %rax                      # EACCES
  je .Lunsupported
  cmp $-38, %rax                      # ENOSYS
  je .Lunsupported
  cmp $-95, %rax                      # EOPNOTSUPP
  je .Lunsupported
  cmp $-116, %rax                     # ESTALE
  je .Lunsupported
  jmp .Lfail_open_handle

.Lunsupported:
  mov $3, %eax                        # close(original fd)
  mov %r12d, %edi
  syscall
  mov $87, %eax                       # unlink(path)
  lea file_path(%rip), %rdi
  syscall
  mov $1, %eax                        # write(1, unavailable token, 24)
  mov $1, %edi
  lea unavailable_token(%rip), %rsi
  mov $24, %edx
  syscall
  mov $60, %eax
  mov $77, %edi
  syscall

.Lcleanup_success:
  mov $3, %eax                        # close(original fd)
  mov %r12d, %edi
  syscall
  test %rax, %rax
  js fail_close_file
  mov $87, %eax                       # unlink(path)
  lea file_path(%rip), %rdi
  syscall
  test %rax, %rax
  js fail_unlink
  mov $1, %eax                        # write(1, success token, 15)
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $15, %edx
  syscall
  cmp $15, %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

fail_flag_order:        mov $31, %edi; jmp fail
fail_create:       mov $33, %edi; jmp fail
fail_close_file:   mov $41, %edi; jmp fail
fail_unlink:       mov $42, %edi; jmp fail
fail_token:        mov $43, %edi; jmp fail
.Lfail_write:        mov $34, %r14d; jmp .Lfail_file
.Lfail_handle_size:  mov $35, %r14d; jmp .Lfail_file
.Lfail_name_handle:  mov $36, %r14d; jmp .Lfail_file
.Lfail_open_handle:  mov $37, %r14d; jmp .Lfail_file
.Lfail_read:         mov $38, %r14d; jmp .Lfail_open_file
.Lfail_data:         mov $39, %r14d; jmp .Lfail_open_file
.Lfail_close_handle: mov $40, %r14d
.Lfail_open_file:
  mov $3, %eax
  mov %r13d, %edi
  syscall
.Lfail_file:
  mov $3, %eax
  mov %r12d, %edi
  syscall
  mov $87, %eax
  lea file_path(%rip), %rdi
  syscall
  mov %r14d, %edi
  jmp fail
fail:
  mov $60, %eax
  syscall

.section .data
file_path:
  .asciz "/tmp/fex-handle-0000000000"

.section .rodata
payload:
  .ascii "filehandle-data"
payload_end:
success_token:
  .ascii "FILE_HANDLE_OK\n"
unavailable_token:
  .ascii "FILE_HANDLE_UNAVAILABLE\n"

.section .bss
.align 8
file_handle:
  .skip 136
mount_id:
  .long 0
readback:
  .skip 16
