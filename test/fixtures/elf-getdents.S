# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function
_start:
  # Open the current directory and rewind it before each ABI variant.
  mov $2, %eax                 # __NR_open
  lea directory_path(%rip), %rdi
  xor %esi, %esi                # O_RDONLY
  mov $0200000, %edx            # O_DIRECTORY
  syscall
  test %rax, %rax
  js fail_open
  mov %eax, directory_fd(%rip)

  mov directory_fd(%rip), %edi
  xor %esi, %esi                # offset 0
  xor %edx, %edx                # SEEK_SET
  mov $8, %eax                  # __NR_lseek
  syscall
  test %rax, %rax
  js fail_seek64

  mov $217, %eax                # __NR_getdents64
  mov directory_fd(%rip), %edi
  lea directory_buffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jle fail_getdents64
  mov %rax, %r12
  xor %ebx, %ebx
  xor %r13d, %r13d              # validated record count
.Lparse_dirent64:
  cmp %r12, %rbx
  jae .Ldone_dirent64
  lea directory_buffer(%rip), %rsi
  add %rbx, %rsi
  movzwl 16(%rsi), %r14d        # d_reclen
  cmp $20, %r14d                # header + at least one NUL byte
  jb fail_bad_dirent64
  mov %r12, %rdx
  sub %rbx, %rdx
  cmp %rdx, %r14
  ja fail_bad_dirent64
  lea 19(%rsi), %rdi            # d_name
  mov %r14d, %ecx
  sub $19, %ecx
  xor %eax, %eax
  repne scasb
  jne fail_bad_dirent64
  add %r14, %rbx
  inc %r13d
  jmp .Lparse_dirent64
.Ldone_dirent64:
  test %r13d, %r13d
  jz fail_bad_dirent64

  mov directory_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %eax                  # __NR_lseek
  syscall
  test %rax, %rax
  js fail_seek

  mov $78, %eax                 # __NR_getdents (legacy x86-64 layout)
  mov directory_fd(%rip), %edi
  lea directory_buffer(%rip), %rsi
  mov $4096, %edx
  syscall
  test %rax, %rax
  jle fail_getdents
  mov %rax, %r12
  xor %ebx, %ebx
  xor %r13d, %r13d
.Lparse_dirent:
  cmp %r12, %rbx
  jae .Ldone_dirent
  lea directory_buffer(%rip), %rsi
  add %rbx, %rsi
  movzwl 16(%rsi), %r14d        # d_reclen
  cmp $24, %r14d                # d_name + NUL + trailing d_type
  jb fail_bad_dirent
  mov %r12, %rdx
  sub %rbx, %rdx
  cmp %rdx, %r14
  ja fail_bad_dirent
  lea 18(%rsi), %rdi            # d_name
  mov %r14d, %ecx
  sub $19, %ecx                # exclude the trailing d_type byte
  xor %eax, %eax
  repne scasb
  jne fail_bad_dirent
  add %r14, %rbx
  inc %r13d
  jmp .Lparse_dirent
.Ldone_dirent:
  test %r13d, %r13d
  jz fail_bad_dirent

  mov directory_fd(%rip), %edi
  mov $3, %eax                  # __NR_close
  syscall

  mov $1, %eax                  # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                 # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_open:
  mov $21, %edi
  jmp .Lfail
fail_seek64:
  mov $22, %edi
  jmp .Lfail
fail_getdents64:
  mov $23, %edi
  jmp .Lfail
fail_bad_dirent64:
  mov $24, %edi
  jmp .Lfail
fail_seek:
  mov $25, %edi
  jmp .Lfail
fail_getdents:
  mov $26, %edi
  jmp .Lfail
fail_bad_dirent:
  mov $27, %edi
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
directory_path:
  .asciz "."
success_message:
  .ascii "GETDENTS_OK\n"
success_message_end:
failure_message:
  .ascii "GETDENTS_FAIL\n"
failure_message_end:

.section .bss
.align 16
directory_buffer:
  .skip 4096
directory_fd:
  .long 0
