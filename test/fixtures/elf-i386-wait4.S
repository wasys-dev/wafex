# SPDX-License-Identifier: MIT
# i386 wait4/waitpid outputs: WNOHANG, compat rusage, and post-reap faults.

.section .text
.globl _start
.type _start,@function
_start:
  movl $24, %eax                  # getuid
  int $0x80
  movl %eax, parent_uid

  movl $42, %eax                  # pipe(ready_pipe)
  movl $ready_pipe, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_pipe_ready
  movl $42, %eax                  # pipe(release_pipe)
  movl $release_pipe, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_pipe_release

  movl $2, %eax                   # fork child A
  int $0x80
  testl %eax, %eax
  js .Lfail_fork_a
  jz .Lchild_a
  movl %eax, child_a_pid

  # Parent keeps ready read + release write only.
  movl $6, %eax
  movl ready_pipe+4, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close
  movl $6, %eax
  movl release_pipe, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $3, %eax                   # wait for child readiness
  movl ready_pipe, %ebx
  movl $ready_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne .Lfail_ready_read

  movl $0x12345678, status_word
  call .Lreset_rusage
  movl $114, %eax                 # wait4(P_PID, status, WNOHANG, rusage)
  movl child_a_pid, %ebx
  movl $status_word, %ecx
  movl $1, %edx                   # WNOHANG
  movl $rusage_buffer, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_nohang
  cmpl $0x12345678, status_word   # no event writes neither output
  jne .Lfail_nohang_status
  cmpl $0xbbbbbbbb, rusage_buffer
  jne .Lfail_nohang_rusage

  # Release child A, which exits with status 42.
  movl $4, %eax
  movl release_pipe+4, %ebx
  movl $release_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne .Lfail_release_write
  movl $6, %eax
  movl release_pipe+4, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $0x12345678, status_word
  call .Lreset_rusage
  movl $114, %eax                 # wait4 child A with status + compat rusage
  movl child_a_pid, %ebx
  movl $status_word, %ecx
  xorl %edx, %edx
  movl $rusage_buffer, %esi
  int $0x80
  cmpl child_a_pid, %eax
  jne .Lfail_wait4
  cmpl $0x2a00, status_word       # exited with status 42
  jne .Lfail_status
  cmpl $0xbbbbbbbb, rusage_buffer
  je .Lfail_rusage
  cmpl $0xbbbbbbbb, rusage_buffer+4
  je .Lfail_rusage

  # waitpid is the same wait4 child path without rusage output.
  movl $2, %eax                   # fork child B
  int $0x80
  testl %eax, %eax
  js .Lfail_fork_b
  jz .Lchild_b
  movl %eax, child_b_pid
  movl $0x12345678, status_word
  movl $7, %eax                   # waitpid(child B, &status, 0)
  movl child_b_pid, %ebx
  movl $status_word, %ecx
  xorl %edx, %edx
  int $0x80
  cmpl child_b_pid, %eax
  jne .Lfail_waitpid
  cmpl $0x0900, status_word
  jne .Lfail_waitpid_status

  # ECHILD after consumption must not alter the caller's status word.
  movl $0x12345678, status_word
  movl $7, %eax
  movl child_b_pid, %ebx
  movl $status_word, %ecx
  movl $1, %edx                   # WNOHANG
  int $0x80
  cmpl $-10, %eax                 # ECHILD
  jne .Lfail_waitpid_echild
  cmpl $0x12345678, status_word
  jne .Lfail_waitpid_error_output

  # Child C checks kernel order: status copyout fails after reap, so rusage
  # must not be copied. The next waitpid sees ECHILD.
  movl $2, %eax                   # fork child C
  int $0x80
  testl %eax, %eax
  js .Lfail_fork_c
  jz .Lchild_c
  movl %eax, child_c_pid
  call .Lreset_rusage
  movl $114, %eax
  movl child_c_pid, %ebx
  movl $0xffffffff, %ecx         # invalid compat status output
  xorl %edx, %edx
  movl $rusage_buffer, %esi
  int $0x80
  cmpl $-14, %eax                 # EFAULT
  jne .Lfail_status_copyout
  cmpl $0xbbbbbbbb, rusage_buffer # rusage copy follows successful status
  jne .Lfail_status_before_ru
  movl $7, %eax                   # child was consumed by the failed copyout
  movl child_c_pid, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  int $0x80
  cmpl $-10, %eax
  jne .Lfail_copyout_reaped

  movl $4, %eax                   # write pass token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

.Lchild_a:
  movl $6, %eax
  movl ready_pipe, %ebx
  int $0x80
  movl $6, %eax
  movl release_pipe+4, %ebx
  int $0x80
  movl $4, %eax
  movl ready_pipe+4, %ebx
  movl $ready_byte, %ecx
  movl $1, %edx
  int $0x80
  movl $3, %eax                   # block until parent release
  movl release_pipe, %ebx
  movl $release_byte, %ecx
  movl $1, %edx
  int $0x80
  movl $1, %eax
  movl $42, %ebx
  int $0x80

.Lchild_b:
  movl $1, %eax
  movl $9, %ebx
  int $0x80

.Lchild_c:
  movl $1, %eax
  movl $11, %ebx
  int $0x80

.Lreset_rusage:
  cld
  movl $18, %ecx
  movl $0xbbbbbbbb, %eax
  movl $rusage_buffer, %edi
  rep stosl
  ret

.Lfail_pipe_ready:           movl $11, %ebx; jmp .Lexit_failure
.Lfail_pipe_release:         movl $12, %ebx; jmp .Lexit_failure
.Lfail_fork_a:               movl $13, %ebx; jmp .Lexit_failure
.Lfail_close:                movl $14, %ebx; jmp .Lexit_failure
.Lfail_ready_read:           movl $15, %ebx; jmp .Lexit_failure
.Lfail_nohang:               movl $16, %ebx; jmp .Lexit_failure
.Lfail_nohang_status:        movl $17, %ebx; jmp .Lexit_failure
.Lfail_nohang_rusage:        movl $18, %ebx; jmp .Lexit_failure
.Lfail_release_write:        movl $19, %ebx; jmp .Lexit_failure
.Lfail_wait4:                movl $20, %ebx; jmp .Lexit_failure
.Lfail_status:               movl $21, %ebx; jmp .Lexit_failure
.Lfail_rusage:               movl $22, %ebx; jmp .Lexit_failure
.Lfail_fork_b:               movl $23, %ebx; jmp .Lexit_failure
.Lfail_waitpid:              movl $24, %ebx; jmp .Lexit_failure
.Lfail_waitpid_status:       movl $25, %ebx; jmp .Lexit_failure
.Lfail_waitpid_echild:       movl $26, %ebx; jmp .Lexit_failure
.Lfail_waitpid_error_output: movl $27, %ebx; jmp .Lexit_failure
.Lfail_fork_c:               movl $28, %ebx; jmp .Lexit_failure
.Lfail_status_copyout:       movl $29, %ebx; jmp .Lexit_failure
.Lfail_status_before_ru:     movl $30, %ebx; jmp .Lexit_failure
.Lfail_copyout_reaped:       movl $31, %ebx; jmp .Lexit_failure
.Lfail_write:                movl $32, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 4
ready_pipe:    .long -1, -1
release_pipe:  .long -1, -1
parent_uid:    .long 0
child_a_pid:   .long 0
child_b_pid:   .long 0
child_c_pid:   .long 0
status_word:   .long 0
ready_byte:    .byte 0
release_byte:  .byte 0x5a
.align 4
rusage_buffer: .fill 72, 1, 0xbb

.section .rodata
success:
  .ascii "WAIT4_32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
