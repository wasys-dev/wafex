// SPDX-License-Identifier: MIT
// Child image for elf-execveat-memfd.S. It verifies the execveat argv/envp
// contract before emitting the success token and returning status 7.

.equ SYS_write, 1
.equ SYS_exit, 60

.section .rodata
.Largv0:
  .asciz "memfd-child"
.Largv1:
  .asciz "child-argument"
.Lenv0:
  .asciz "MEMFD_CHILD_ENV=present"
.Lenv_empty:
  .asciz "MEMFD_CHILD_ENV=empty"
.Lenv_null:
  .asciz "MEMFD_CHILD_ENV=null"
.Lempty_string:
  .byte 0
.Lsuccess:
  .ascii "MEMFD_EXECVEAT_OK\n"
.set SUCCESS_SIZE, .-.Lsuccess
.Lsuccess_empty:
  .ascii "MEMFD_EXECVEAT_EMPTY_ARGV_OK\n"
.set EMPTY_SUCCESS_SIZE, .-.Lsuccess_empty
.Lsuccess_null:
  .ascii "MEMFD_EXECVEAT_NULL_ARGV_OK\n"
.set NULL_SUCCESS_SIZE, .-.Lsuccess_null
.Ldiag_argc:
  .ascii "child argc="
.Ldiag_argv0:
  .ascii "child argv0="
.Ldiag_argv1:
  .ascii "child argv1="
.Ldiag_env0:
  .ascii "child env0="
.Ldiag_env1:
  .ascii "child env1="
.Ldiag_newline:
  .ascii "\n"
.Lnull_string:
  .asciz "<null>"

.section .text
.global _start
.type _start,@function
_start:
  mov %rsp, %r12
  mov 0(%r12), %rax
  lea 16(%r12,%rax,8), %r13
  mov (%r13), %rdi
  lea .Lenv_empty(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  je .Lvalidate_empty_argv
  mov (%r13), %rdi
  lea .Lenv_null(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  je .Lvalidate_null_argv

  cmpq $2, 0(%r12)
  jne .Lbad_argc
  mov 8(%r12), %rdi
  lea .Largv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  mov 16(%r12), %rdi
  lea .Largv1(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv1
  cmpq $0, 24(%r12)
  jne .Lbad_argv_terminator
  mov (%r13), %rdi
  lea .Lenv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_env
  cmpq $0, 8(%r13)
  jne .Lbad_env_terminator
  lea .Lsuccess(%rip), %rsi
  mov $SUCCESS_SIZE, %edx
  jmp .Lwrite_success

.Lvalidate_empty_argv:
  cmpq $1, 0(%r12)
  jne .Lbad_argc
  mov 8(%r12), %rdi
  lea .Lempty_string(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  cmpq $0, 16(%r12)
  jne .Lbad_argv_terminator
  cmpq $0, 8(%r13)
  jne .Lbad_env_terminator
  lea .Lsuccess_empty(%rip), %rsi
  mov $EMPTY_SUCCESS_SIZE, %edx
  jmp .Lwrite_success

.Lvalidate_null_argv:
  cmpq $1, 0(%r12)
  jne .Lbad_argc
  mov 8(%r12), %rdi
  lea .Lempty_string(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  cmpq $0, 16(%r12)
  jne .Lbad_argv_terminator
  cmpq $0, 8(%r13)
  jne .Lbad_env_terminator
  lea .Lsuccess_null(%rip), %rsi
  mov $NULL_SUCCESS_SIZE, %edx

.Lwrite_success:

  mov $SYS_write, %eax
  mov $1, %edi
  syscall
  cmp %rdx, %rax
  jne .Lwrite_error
  mov $7, %edi
  jmp .Lexit

.Lstrcmp:
  xor %eax, %eax
.Lstrcmp_loop:
  movzbl (%rdi), %ecx
  cmpb (%rsi), %cl
  jne .Lstrcmp_fail
  test %cl, %cl
  jz .Lstrcmp_done
  inc %rdi
  inc %rsi
  jmp .Lstrcmp_loop
.Lstrcmp_fail:
  mov $1, %eax
.Lstrcmp_done:
  ret

.Lbad_argc:
  mov $31, %edi
  jmp .Lreport_failure
.Lbad_argv0:
  mov $32, %edi
  jmp .Lreport_failure
.Lbad_argv1:
  mov $33, %edi
  jmp .Lreport_failure
.Lbad_argv_terminator:
  mov $34, %edi
  jmp .Lreport_failure
.Lbad_env:
  mov $35, %edi
  jmp .Lreport_failure
.Lbad_env_terminator:
  mov $36, %edi
  jmp .Lreport_failure
.Lwrite_error:
  mov $37, %edi
  jmp .Lreport_failure
.Lreport_failure:
  mov %edi, %r14d
  call .Lwrite_stack_diagnostic
  mov %r14d, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.Lwrite_stack_diagnostic:
  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_argc(%rip), %rsi
  mov $.Ldiag_argv0-.Ldiag_argc, %edx
  syscall
  mov 0(%r12), %rdi
  call .Lwrite_u64_decimal

  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_argv0(%rip), %rsi
  mov $.Ldiag_argv1-.Ldiag_argv0, %edx
  syscall
  mov 8(%r12), %rsi
  call .Lwrite_cstring

  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_argv1(%rip), %rsi
  mov $.Ldiag_env0-.Ldiag_argv1, %edx
  syscall
  mov 16(%r12), %rsi
  call .Lwrite_cstring

  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_env0(%rip), %rsi
  mov $.Ldiag_env1-.Ldiag_env0, %edx
  syscall
  mov 0(%r12), %rax
  add $2, %rax
  shl $3, %rax
  mov (%r12,%rax), %rsi
  call .Lwrite_cstring

  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_env1(%rip), %rsi
  mov $.Ldiag_newline-.Ldiag_env1, %edx
  syscall
  mov 0(%r12), %rax
  add $3, %rax
  shl $3, %rax
  mov (%r12,%rax), %rsi
  call .Lwrite_cstring
  ret

.Lwrite_cstring:
  test %rsi, %rsi
  jnz .Lwrite_cstring_length
  lea .Lnull_string(%rip), %rsi
.Lwrite_cstring_length:
  xor %edx, %edx
.Lwrite_cstring_scan:
  cmpb $0, (%rsi,%rdx)
  je .Lwrite_cstring_done
  inc %rdx
  jmp .Lwrite_cstring_scan
.Lwrite_cstring_done:
  mov $1, %eax
  mov $2, %edi
  syscall
  mov $1, %eax
  mov $2, %edi
  lea .Ldiag_newline(%rip), %rsi
  mov $1, %edx
  syscall
  ret

.Lwrite_u64_decimal:
  sub $40, %rsp
  lea 39(%rsp), %rsi
  movb $10, (%rsi)
  mov %rdi, %rax
  mov $10, %r8
.Lwrite_u64_decimal_loop:
  xor %edx, %edx
  div %r8
  add $'0', %dl
  dec %rsi
  mov %dl, (%rsi)
  test %rax, %rax
  jnz .Lwrite_u64_decimal_loop
  lea 40(%rsp), %rcx
  sub %rsi, %rcx
  mov %rcx, %rdx
  mov $1, %eax
  mov $2, %edi
  syscall
  add $40, %rsp
  ret

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
