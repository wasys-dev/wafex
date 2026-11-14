// SPDX-License-Identifier: MIT
// Verify Linux exec inheritance after the private binfmt_misc launcher starts
// this x86-64 image through FEX.

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_rt_sigaction, 13
.equ SYS_rt_sigprocmask, 14
.equ SYS_pread64, 17
.equ SYS_getpid, 39
.equ SYS_kill, 62
.equ SYS_fcntl, 72
.equ SYS_rt_sigpending, 127
.equ F_GETFD, 1
.equ FD_CLOEXEC, 1
.equ SIG_BLOCK, 0
.equ SIGUSR1, 10
.equ SIGUSR2, 12
.equ SIGUSR1_MASK, 0x0200

.section .rodata
.Lexpected_argv0:
  .asciz "inherit-child-custom-argv0"
.Lexpected_environment:
  .asciz "EXEC_INHERIT_TEST=1"
.Lnormal_token:
  .asciz "EXEC_INHERIT_FD_TOKEN"
.Lnormal_token_end:
.Lcloexec_token:
  .asciz "EXEC_CLOEXEC_FD_SECRET"
.Lcloexec_token_end:
.Lsuccess:
  .ascii "FEX_EXEC_INHERIT_OK\n"
.set SUCCESS_SIZE, .-.Lsuccess

.section .text
.global _start
.type _start,@function
_start:
  mov %rsp, %r12
  cmpq $3, 0(%r12)
  jne .Lbad_argc
  mov 8(%r12), %rdi
  lea .Lexpected_argv0(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_argv0
  cmpq $0, 32(%r12)
  jne .Lbad_argv
  mov 40(%r12), %rdi
  lea .Lexpected_environment(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_environment
  cmpq $0, 48(%r12)
  jne .Lbad_environment

  mov 16(%r12), %rsi
  call .Lparse_decimal
  cmp $-1, %rax
  je .Lbad_normal_fd
  mov %rax, %r13
  mov 24(%r12), %rsi
  call .Lparse_decimal
  cmp $-1, %rax
  je .Lbad_cloexec_fd
  mov %rax, %r14

  sub $48, %rsp
  mov %rsp, %r15
  movq $0, 0(%r15)
  movq $0, 8(%r15)
  movq $0, 16(%r15)
  movq $0, 24(%r15)

  // A caught disposition must be reset to SIG_DFL by exec.
  mov $SYS_rt_sigaction, %eax
  mov $SIGUSR1, %edi
  xor %esi, %esi
  mov %r15, %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigaction
  cmpq $0, 0(%r15)
  jne .Lbad_caught_disposition

  // An ignored disposition must remain SIG_IGN across exec.
  mov $SYS_rt_sigaction, %eax
  mov $SIGUSR2, %edi
  xor %esi, %esi
  mov %r15, %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigaction
  cmpq $1, 0(%r15)
  jne .Lbad_ignored_disposition

  // SIGUSR1 must still be blocked before checking pending state, so the
  // default disposition cannot terminate the child during these checks.
  mov $SYS_rt_sigprocmask, %eax
  mov $SIG_BLOCK, %edi
  xor %esi, %esi
  mov %r15, %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lbad_sigmask
  testq $SIGUSR1_MASK, 0(%r15)
  jz .Lbad_sigmask

  mov $SYS_rt_sigpending, %eax
  lea 8(%r15), %rdi
  mov $8, %esi
  syscall
  test %rax, %rax
  js .Lbad_pending
  testq $SIGUSR1_MASK, 8(%r15)
  jz .Lbad_pending

  // The ordinary memfd must still be the same open file description and not
  // carry FD_CLOEXEC. The token is read with pread so its shared offset is not
  // changed by the child.
  mov $SYS_fcntl, %eax
  mov %r13d, %edi
  mov $F_GETFD, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lbad_normal_fd
  test $FD_CLOEXEC, %eax
  jnz .Lbad_normal_fd
  mov $SYS_pread64, %eax
  mov %r13d, %edi
  lea 16(%r15), %rsi
  mov $.Lnormal_token_end-.Lnormal_token, %edx
  xor %r10d, %r10d
  syscall
  cmp $.Lnormal_token_end-.Lnormal_token, %rax
  jne .Lbad_normal_fd
  lea 16(%r15), %rdi
  lea .Lnormal_token(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  jne .Lbad_normal_fd

  // FD_CLOEXEC closes the original object. If FEX reused its numeric slot for
  // an internal descriptor, verify that it is not the original memfd token.
  mov $SYS_fcntl, %eax
  mov %r14d, %edi
  mov $F_GETFD, %esi
  xor %edx, %edx
  syscall
  cmp $-9, %rax
  je .Lcloexec_fd_closed
  test %rax, %rax
  js .Lbad_cloexec_fd
  mov $SYS_pread64, %eax
  mov %r14d, %edi
  lea 16(%r15), %rsi
  mov $.Lcloexec_token_end-.Lcloexec_token, %edx
  xor %r10d, %r10d
  syscall
  cmp $.Lcloexec_token_end-.Lcloexec_token, %rax
  jne .Lcloexec_fd_closed
  lea 16(%r15), %rdi
  lea .Lcloexec_token(%rip), %rsi
  call .Lstrcmp
  test %eax, %eax
  je .Lbad_cloexec_fd
.Lcloexec_fd_closed:

  // Sending SIGUSR2 must not terminate this process if ignore disposition was
  // inherited. SIGUSR1 stays blocked and pending until the child exits.
  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lbad_kill
  mov %eax, %edi
  mov $SIGUSR2, %esi
  mov $SYS_kill, %eax
  syscall
  test %rax, %rax
  js .Lbad_kill

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $SUCCESS_SIZE, %edx
  syscall
  cmp $SUCCESS_SIZE, %rax
  jne .Lbad_write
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

.Lparse_decimal:
  xor %eax, %eax
  test %rsi, %rsi
  jz .Lparse_decimal_fail
.Lparse_decimal_loop:
  movzbl (%rsi), %ecx
  test %cl, %cl
  jz .Lparse_decimal_done
  sub $'0', %ecx
  cmp $9, %ecx
  ja .Lparse_decimal_fail
  imul $10, %rax, %rax
  add %rcx, %rax
  inc %rsi
  jmp .Lparse_decimal_loop
.Lparse_decimal_fail:
  mov $-1, %rax
.Lparse_decimal_done:
  ret

.Lbad_argc:
  mov $31, %edi
  jmp .Lexit
.Lbad_argv0:
  mov $32, %edi
  jmp .Lexit
.Lbad_argv:
  mov $33, %edi
  jmp .Lexit
.Lbad_environment:
  mov $34, %edi
  jmp .Lexit
.Lbad_normal_fd:
  mov $35, %edi
  jmp .Lexit
.Lbad_cloexec_fd:
  mov $36, %edi
  jmp .Lexit
.Lbad_sigaction:
  mov $37, %edi
  jmp .Lexit
.Lbad_caught_disposition:
  mov $38, %edi
  jmp .Lexit
.Lbad_ignored_disposition:
  mov $39, %edi
  jmp .Lexit
.Lbad_sigmask:
  mov $40, %edi
  jmp .Lexit
.Lbad_pending:
  mov $41, %edi
  jmp .Lexit
.Lbad_kill:
  mov $42, %edi
  jmp .Lexit
.Lbad_write:
  mov $43, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
