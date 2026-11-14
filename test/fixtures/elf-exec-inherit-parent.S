// SPDX-License-Identifier: MIT
// Parent for the private binfmt_misc exec-inheritance test. The launcher starts
// this x86 ELF through binfmt_misc with argv[0] preserved; it then installs
// guest signal state and execs a second x86 ELF by pathname.

.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_execve, 59
.equ SYS_rt_sigaction, 13
.equ SYS_rt_sigprocmask, 14
.equ SYS_getpid, 39
.equ SYS_kill, 62
.equ SYS_memfd_create, 319
.equ SYS_rt_sigpending, 127
.equ MFD_CLOEXEC, 0x0001
.equ SIG_BLOCK, 0
.equ SIGUSR1, 10
.equ SIGUSR2, 12
.equ SIGUSR1_MASK, 0x0200

.section .rodata
.Lexpected_argv0:
  .asciz "binfmt-custom-argv0"
.Lexpected_argument:
  .asciz "inherit"
.Lnormal_name:
  .asciz "exec-inherit-normal"
.Lcloexec_name:
  .asciz "exec-inherit-cloexec"
.Lnormal_token:
  .asciz "EXEC_INHERIT_FD_TOKEN"
.Lnormal_token_end:
.Lcloexec_token:
  .asciz "EXEC_CLOEXEC_FD_SECRET"
.Lcloexec_token_end:
.Lchild_path:
  .asciz "x86-exec-inherit-child.elf"
.Lchild_argv0:
  .asciz "inherit-child-custom-argv0"
.Lchild_environment:
  .asciz "EXEC_INHERIT_TEST=1"
.Lsigmask:
  .quad SIGUSR1_MASK

.section .text
.global _start
.type _start,@function
_start:
  mov %rsp, %r12
  cmpq $2, 0(%r12)
  jne .Lbad_parent_argc
  mov 8(%r12), %rdi
  lea .Lexpected_argv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_parent_argv0
  mov 16(%r12), %rdi
  lea .Lexpected_argument(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_parent_argument
  cmpq $0, 24(%r12)
  jne .Lbad_parent_argument

  // x86-64 kernel sigaction layout: handler, flags, restorer, mask.
  sub $160, %rsp
  mov %rsp, %r15
  lea .Lcaught_handler(%rip), %rax
  mov %rax, 0(%r15)
  movq $0, 8(%r15)
  movq $0, 16(%r15)
  movq $0, 24(%r15)
  mov $SYS_rt_sigaction, %eax
  mov $SIGUSR1, %edi
  mov %r15, %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigaction

  movq $1, 0(%r15)
  mov $SYS_rt_sigaction, %eax
  mov $SIGUSR2, %edi
  mov %r15, %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigaction

  mov $SYS_rt_sigprocmask, %eax
  mov $SIG_BLOCK, %edi
  lea .Lsigmask(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigmask

  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lbad_kill
  mov %eax, %edi
  mov $SIGUSR1, %esi
  mov $SYS_kill, %eax
  syscall
  test %rax, %rax
  js .Lbad_kill

  mov $SYS_rt_sigpending, %eax
  lea 32(%r15), %rdi
  mov $8, %esi
  syscall
  test %rax, %rax
  js .Lbad_pending
  testq $SIGUSR1_MASK, 32(%r15)
  jz .Lbad_pending

  mov $SYS_memfd_create, %eax
  lea .Lnormal_name(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lbad_normal_fd
  mov %rax, %r13
  mov $SYS_write, %eax
  mov %r13d, %edi
  lea .Lnormal_token(%rip), %rsi
  mov $.Lnormal_token_end-.Lnormal_token, %edx
  syscall
  cmp $.Lnormal_token_end-.Lnormal_token, %rax
  jne .Lbad_normal_fd

  mov $SYS_memfd_create, %eax
  lea .Lcloexec_name(%rip), %rdi
  mov $MFD_CLOEXEC, %esi
  syscall
  test %rax, %rax
  js .Lbad_cloexec_fd_create
  mov %rax, %r14
  mov $SYS_write, %eax
  mov %r14d, %edi
  lea .Lcloexec_token(%rip), %rsi
  mov $.Lcloexec_token_end-.Lcloexec_token, %edx
  syscall
  cmp $.Lcloexec_token_end-.Lcloexec_token, %rax
  jne .Lbad_cloexec_fd_write

  // Format actual descriptor numbers into child argv; do not assume the
  // interpreter or FEXServer left fixed descriptor slots available.
  mov %r13, %rdi
  lea 40(%r15), %rsi
  call .Lformat_decimal
  mov %rax, 96(%r15)
  mov %r14, %rdi
  lea 64(%r15), %rsi
  call .Lformat_decimal
  mov %rax, 104(%r15)
  lea .Lchild_argv0(%rip), %rax
  mov %rax, 88(%r15)
  movq $0, 112(%r15)
  lea .Lchild_environment(%rip), %rax
  mov %rax, 120(%r15)
  movq $0, 128(%r15)

  mov $SYS_execve, %eax
  lea .Lchild_path(%rip), %rdi
  lea 88(%r15), %rsi
  lea 120(%r15), %rdx
  syscall
  neg %eax
  add $40, %eax
  mov %eax, %edi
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

// Input: RDI number, RSI buffer start. Returns pointer to decimal string in RAX.
.Lformat_decimal:
  lea 20(%rsi), %r9
  movb $0, (%r9)
  mov %rdi, %rax
  mov $10, %r10
.Lformat_decimal_loop:
  xor %edx, %edx
  div %r10
  add $'0', %dl
  dec %r9
  mov %dl, (%r9)
  test %rax, %rax
  jnz .Lformat_decimal_loop
  mov %r9, %rax
  ret

.Lbad_parent_argc:
  mov $31, %edi
  jmp .Lexit
.Lbad_parent_argv0:
  mov $32, %edi
  jmp .Lexit
.Lbad_parent_argument:
  mov $33, %edi
  jmp .Lexit
.Lbad_sigaction:
  mov $34, %edi
  jmp .Lexit
.Lbad_sigmask:
  mov $35, %edi
  jmp .Lexit
.Lbad_kill:
  mov $36, %edi
  jmp .Lexit
.Lbad_pending:
  mov $37, %edi
  jmp .Lexit
.Lbad_normal_fd:
  mov $38, %edi
  jmp .Lexit
.Lbad_cloexec_fd_create:
  neg %eax
  add $50, %eax
  mov %eax, %edi
  jmp .Lexit
.Lbad_cloexec_fd_write:
  mov $44, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.Lcaught_handler:
  ret

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
