// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-waitid.S -o /tmp/elf-waitid
.global _start
.type _start,@function

.section .data
.balign 8
pipe_fds:
  .long -1, -1
child_one:
  .long 0
child_two:
  .long 0
release_needed:
  .long 0
failure_code:
  .long 0
gate_bytes:
  .ascii "xy"
child_byte:
  .byte 0
info_nohang:
  .fill 128, 1, 0xa5
info_bad_rusage:
  .fill 128, 1, 0xa5
info_success:
  .fill 128, 1, 0xa5
rusage_nohang:
  .fill 144, 1, 0x5a
rusage_success:
  .fill 144, 1, 0

.section .rodata
pass_token:
  .ascii "WAITID_COPY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // Keep both children blocked until the parent has tested WNOHANG.
  mov $293, %eax               // __NR_pipe2
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  jne .Lfail_pipe

  mov $57, %eax                // __NR_fork
  syscall
  test %rax, %rax
  js .Lfail_fork_one
  jz .Lchild_one
  mov %eax, child_one(%rip)
  movl $1, release_needed(%rip)

  mov $57, %eax
  syscall
  test %rax, %rax
  js .Lfail_fork_two
  jz .Lchild_two
  mov %eax, child_two(%rip)

  // Parent no longer reads from the gate pipe.
  mov pipe_fds(%rip), %edi
  mov $3, %eax                 // __NR_close
  syscall
  movl $-1, pipe_fds(%rip)

  // No child is ready. waitid returns zero, clears only the documented six
  // siginfo fields, and leaves both rusage and the unused siginfo tail intact.
  mov $1, %edi                 // P_PID
  mov child_one(%rip), %esi
  lea info_nohang(%rip), %rdx
  mov $5, %r10d                 // WEXITED | WNOHANG
  lea rusage_nohang(%rip), %r8
  mov $247, %eax               // __NR_waitid
  syscall
  test %rax, %rax
  jne .Lfail_nohang
  cmpl $0, info_nohang(%rip)
  jne .Lfail_nohang_info
  cmpl $0, info_nohang+4(%rip)
  jne .Lfail_nohang_info
  cmpl $0, info_nohang+8(%rip)
  jne .Lfail_nohang_info
  cmpl $0, info_nohang+16(%rip)
  jne .Lfail_nohang_info
  cmpl $0, info_nohang+20(%rip)
  jne .Lfail_nohang_info
  cmpl $0, info_nohang+24(%rip)
  jne .Lfail_nohang_info
  cmpb $0xa5, info_nohang+32(%rip)
  jne .Lfail_nohang_tail
  movabs $0x5a5a5a5a5a5a5a5a, %rax
  cmp %rax, rusage_nohang(%rip)
  jne .Lfail_nohang_usage
  cmpb $0x5a, rusage_nohang+143(%rip)
  jne .Lfail_nohang_usage

  // Release both children. Each reads one byte, then exits with a distinct
  // status so the two waitid results can be checked independently.
  mov $1, %eax                 // __NR_write
  mov pipe_fds+4(%rip), %edi
  lea gate_bytes(%rip), %rsi
  mov $2, %edx
  syscall
  cmp $2, %rax
  jne .Lfail_release
  movl $0, release_needed(%rip)

  // Linux reaps the first child before copying rusage. A bad rusage pointer
  // therefore yields EFAULT, leaves siginfo untouched, and cannot be undone.
  mov $1, %edi
  mov child_one(%rip), %esi
  lea info_bad_rusage(%rip), %rdx
  mov $4, %r10d                 // WEXITED
  movabs $-1, %r8
  mov $247, %eax
  syscall
  cmp $-14, %rax                // -EFAULT
  jne .Lfail_bad_rusage
  movabs $0xa5a5a5a5a5a5a5a5, %rax
  cmp %rax, info_bad_rusage(%rip)
  jne .Lfail_bad_info_touched

  // The failed copyout did not put the child back in the wait queue.
  mov $1, %edi
  mov child_one(%rip), %esi
  xor %edx, %edx                // NULL siginfo
  mov $5, %r10d                 // WEXITED | WNOHANG
  xor %r8d, %r8d                // NULL rusage
  mov $247, %eax
  syscall
  cmp $-10, %rax                // -ECHILD
  jne .Lfail_not_reaped

  // The second child is reaped normally, with both guest outputs.
  mov $1, %edi
  mov child_two(%rip), %esi
  lea info_success(%rip), %rdx
  mov $4, %r10d
  lea rusage_success(%rip), %r8
  mov $247, %eax
  syscall
  test %rax, %rax
  jne .Lfail_wait_success
  cmpl $17, info_success(%rip)  // SIGCHLD
  jne .Lfail_success_signo
  cmpl $0, info_success+4(%rip)
  jne .Lfail_success_errno
  cmpl $1, info_success+8(%rip) // CLD_EXITED
  jne .Lfail_success_code
  mov child_two(%rip), %eax
  cmp %eax, info_success+16(%rip)
  jne .Lfail_success_pid
  mov $102, %eax                // __NR_getuid
  syscall
  cmp %eax, info_success+20(%rip)
  jne .Lfail_success_uid
  cmpl $43, info_success+24(%rip)
  jne .Lfail_success_status
  cmpq $1000000, rusage_success+8(%rip) // ru_utime.tv_usec
  jae .Lfail_usage_time
  cmpq $1000000, rusage_success+24(%rip) // ru_stime.tv_usec
  jae .Lfail_usage_time

  mov pipe_fds+4(%rip), %edi
  mov $3, %eax
  syscall
  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write
  mov $60, %eax                // __NR_exit
  mov $7, %edi
  syscall

.Lchild_one:
  mov pipe_fds+4(%rip), %edi
  mov $3, %eax
  syscall
  mov pipe_fds(%rip), %edi
  lea child_byte(%rip), %rsi
  mov $1, %edx
  xor %eax, %eax                // __NR_read
  syscall
  cmp $1, %rax
  jne .Lchild_fail
  mov $60, %eax
  mov $42, %edi
  syscall
.Lchild_two:
  mov pipe_fds+4(%rip), %edi
  mov $3, %eax
  syscall
  mov pipe_fds(%rip), %edi
  lea child_byte(%rip), %rsi
  mov $1, %edx
  xor %eax, %eax
  syscall
  cmp $1, %rax
  jne .Lchild_fail
  mov $60, %eax
  mov $43, %edi
  syscall
.Lchild_fail:
  mov $60, %eax
  mov $90, %edi
  syscall

.Lfail_pipe:
  mov $1, %r12d
  jmp .Lcleanup_failure
.Lfail_fork_one:
  mov $2, %r12d
  jmp .Lcleanup_failure
.Lfail_fork_two:
  mov $3, %r12d
  jmp .Lcleanup_failure
.Lfail_nohang:
  mov $4, %r12d
  jmp .Lcleanup_failure
.Lfail_nohang_info:
  mov $5, %r12d
  jmp .Lcleanup_failure
.Lfail_nohang_tail:
  mov $6, %r12d
  jmp .Lcleanup_failure
.Lfail_nohang_usage:
  mov $7, %r12d
  jmp .Lcleanup_failure
.Lfail_release:
  mov $8, %r12d
  jmp .Lcleanup_failure
.Lfail_bad_rusage:
  mov $9, %r12d
  jmp .Lcleanup_failure
.Lfail_bad_info_touched:
  mov $10, %r12d
  jmp .Lcleanup_failure
.Lfail_not_reaped:
  mov $11, %r12d
  jmp .Lcleanup_failure
.Lfail_wait_success:
  mov $12, %r12d
  jmp .Lcleanup_failure
.Lfail_success_signo:
  mov $13, %r12d
  jmp .Lcleanup_failure
.Lfail_success_errno:
  mov $14, %r12d
  jmp .Lcleanup_failure
.Lfail_success_code:
  mov $15, %r12d
  jmp .Lcleanup_failure
.Lfail_success_pid:
  mov $16, %r12d
  jmp .Lcleanup_failure
.Lfail_success_uid:
  mov $17, %r12d
  jmp .Lcleanup_failure
.Lfail_success_status:
  mov $18, %r12d
  jmp .Lcleanup_failure
.Lfail_usage_time:
  mov $19, %r12d
  jmp .Lcleanup_failure
.Lfail_write:
  mov $20, %r12d
.Lcleanup_failure:
  cmpl $0, release_needed(%rip)
  je .Lcleanup_wait
  mov $1, %eax
  mov pipe_fds+4(%rip), %edi
  lea gate_bytes(%rip), %rsi
  mov $2, %edx
  syscall
  movl $0, release_needed(%rip)
.Lcleanup_wait:
  mov child_one(%rip), %edi
  test %edi, %edi
  jle .Lcleanup_child_two
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  mov $61, %eax                // __NR_wait4
  syscall
.Lcleanup_child_two:
  mov child_two(%rip), %edi
  test %edi, %edi
  jle .Lcleanup_close
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  mov $61, %eax
  syscall
.Lcleanup_close:
  mov pipe_fds(%rip), %edi
  cmp $0, %edi
  jl .Lcleanup_close_write
  mov $3, %eax
  syscall
.Lcleanup_close_write:
  mov pipe_fds+4(%rip), %edi
  cmp $0, %edi
  jl .Lcleanup_exit
  mov $3, %eax
  syscall
.Lcleanup_exit:
  mov %r12d, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
