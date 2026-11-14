# SPDX-License-Identifier: MIT
# i386 waitid compat output: WNOHANG, WNOWAIT, rusage ordering, and copyout fault.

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

  # Wait until child A is blocked on release_pipe.
  movl $3, %eax                   # read(ready_pipe[0], &byte, 1)
  movl ready_pipe, %ebx
  movl $ready_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne .Lfail_ready_read

  call .Lreset_info
  call .Lreset_rusage
  movl $284, %eax                 # waitid(P_PID, child, info, WEXITED|WNOHANG, ru)
  movl $1, %ebx
  movl child_a_pid, %ecx
  movl $info_buffer, %edx
  movl $5, %esi                   # WEXITED | WNOHANG
  movl $rusage_buffer, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_nohang
  cmpl $0, info_buffer
  jne .Lfail_nohang_info
  cmpl $0, info_buffer+4
  jne .Lfail_nohang_info
  cmpl $0, info_buffer+8
  jne .Lfail_nohang_info
  cmpl $0, info_buffer+12
  jne .Lfail_nohang_info
  cmpl $0, info_buffer+16
  jne .Lfail_nohang_info
  cmpl $0, info_buffer+20
  jne .Lfail_nohang_info
  cmpl $0xaaaaaaaa, info_buffer+24 # union tail is not touched
  jne .Lfail_info_tail
  cmpl $0xbbbbbbbb, rusage_buffer # no event means no rusage output
  jne .Lfail_nohang_rusage

  # Release child A; it exits with status 42.
  movl $4, %eax                   # write(release_pipe[1], &byte, 1)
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

  call .Lreset_info
  call .Lreset_rusage
  movl $284, %eax                 # waitid(..., WEXITED|WNOWAIT, &ru)
  movl $1, %ebx
  movl child_a_pid, %ecx
  movl $info_buffer, %edx
  movl $0x01000004, %esi          # WEXITED | WNOWAIT
  movl $rusage_buffer, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_wnowait
  call .Lcheck_child_a_info
  cmpl $0xbbbbbbbb, rusage_buffer
  je .Lfail_rusage
  cmpl $0xbbbbbbbb, rusage_buffer+4
  je .Lfail_rusage

  # WNOWAIT must leave the same event available for a second waitid.
  call .Lreset_info
  movl $284, %eax
  movl $1, %ebx
  movl child_a_pid, %ecx
  movl $info_buffer, %edx
  movl $0x01000004, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_wnowait_again
  call .Lcheck_child_a_info

  # A normal WEXITED wait consumes it.
  call .Lreset_info
  movl $284, %eax
  movl $1, %ebx
  movl child_a_pid, %ecx
  movl $info_buffer, %edx
  movl $4, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_consume
  call .Lcheck_child_a_info

  # A consumed child reports ECHILD, while still writing the six zero fields.
  call .Lreset_info
  movl $284, %eax
  movl $1, %ebx
  movl child_a_pid, %ecx
  movl $info_buffer, %edx
  movl $5, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-10, %eax                # ECHILD
  jne .Lfail_echild
  cmpl $0, info_buffer
  jne .Lfail_error_info
  cmpl $0, info_buffer+4
  jne .Lfail_error_info
  cmpl $0, info_buffer+8
  jne .Lfail_error_info
  cmpl $0, info_buffer+12
  jne .Lfail_error_info
  cmpl $0, info_buffer+16
  jne .Lfail_error_info
  cmpl $0, info_buffer+20
  jne .Lfail_error_info

  # Child B exits immediately. An invalid compat siginfo range must report
  # EFAULT only after the event has been consumed by waitid.
  movl $2, %eax                   # fork child B
  int $0x80
  testl %eax, %eax
  js .Lfail_fork_b
  jz .Lchild_b
  movl %eax, child_b_pid
  call .Lreset_rusage
  movl $284, %eax
  movl $1, %ebx
  movl child_b_pid, %ecx
  movl $0xfffffff0, %edx          # 128-byte compat range crosses 32-bit end
  movl $4, %esi                   # WEXITED
  xorl %edi, %edi
  int $0x80
  cmpl $-14, %eax                 # EFAULT
  jne .Lfail_bad_copyout

  call .Lreset_info
  movl $284, %eax
  movl $1, %ebx
  movl child_b_pid, %ecx
  movl $info_buffer, %edx
  movl $5, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $-10, %eax                 # ECHILD: event was already consumed
  jne .Lfail_copyout_reaped
  cmpl $0, info_buffer
  jne .Lfail_error_info
  cmpl $0, info_buffer+4
  jne .Lfail_error_info
  cmpl $0, info_buffer+8
  jne .Lfail_error_info
  cmpl $0, info_buffer+12
  jne .Lfail_error_info
  cmpl $0, info_buffer+16
  jne .Lfail_error_info
  cmpl $0, info_buffer+20
  jne .Lfail_error_info

  # A compat siginfo whose six written fields fit but whose union tail is
  # inaccessible is valid: the kernel checks the 128-byte numeric range and
  # then faults individual stores, never touching the unused tail.
  movl $192, %eax                 # mmap2(NULL, 8192, RW, PRIVATE|ANON, -1, 0)
  xorl %ebx, %ebx
  movl $8192, %ecx
  movl $3, %edx
  movl $0x22, %esi
  movl $-1, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-4095, %eax               # mmap returns high user addresses too
  jae .Lfail_tail_mmap
  movl %eax, tail_map
  leal 4096(%eax), %ebx
  movl $125, %eax                 # mprotect(second page, PROT_NONE)
  movl $4096, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_tail_mprotect
  movl tail_map, %eax
  addl $4072, %eax                 # page end - 24 bytes
  movl %eax, tail_info

  movl $2, %eax                   # fork child C
  int $0x80
  testl %eax, %eax
  js .Lfail_fork_c
  jz .Lchild_c
  movl %eax, child_c_pid
  movl $284, %eax                 # waitid(P_PID, child, tail_info, WEXITED, NULL)
  movl $1, %ebx
  movl child_c_pid, %ecx
  movl tail_info, %edx
  movl $4, %esi
  xorl %edi, %edi
  int $0x80
  testl %eax, %eax
  jne .Lfail_unmapped_tail
  movl tail_info, %edi
  cmpl $17, 0(%edi)               # SIGCHLD
  jne .Lfail_tail_info
  cmpl $0, 4(%edi)
  jne .Lfail_tail_info
  cmpl $1, 8(%edi)                # CLD_EXITED
  jne .Lfail_tail_info
  movl child_c_pid, %eax
  cmpl %eax, 12(%edi)
  jne .Lfail_tail_info
  movl parent_uid, %eax
  cmpl %eax, 16(%edi)
  jne .Lfail_tail_info
  cmpl $11, 20(%edi)
  jne .Lfail_tail_info
  movl $91, %eax                  # munmap both pages
  movl tail_map, %ebx
  movl $8192, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_tail_unmap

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
  movl $4, %eax                   # signal readiness
  movl ready_pipe+4, %ebx
  movl $ready_byte, %ecx
  movl $1, %edx
  int $0x80
  movl $3, %eax                   # block until parent releases
  movl release_pipe, %ebx
  movl $release_byte, %ecx
  movl $1, %edx
  int $0x80
  movl $1, %eax                   # exit(42)
  movl $42, %ebx
  int $0x80

.Lchild_b:
  movl $1, %eax                   # exit(9)
  movl $9, %ebx
  int $0x80

.Lchild_c:
  movl $1, %eax                   # exit(11)
  movl $11, %ebx
  int $0x80

.Lcheck_child_a_info:
  cmpl $17, info_buffer           # SIGCHLD
  jne .Lfail_event_info
  cmpl $0, info_buffer+4
  jne .Lfail_event_info
  cmpl $1, info_buffer+8         # CLD_EXITED
  jne .Lfail_event_info
  movl child_a_pid, %eax
  cmpl %eax, info_buffer+12
  jne .Lfail_event_info
  movl parent_uid, %eax
  cmpl %eax, info_buffer+16
  jne .Lfail_event_info
  cmpl $42, info_buffer+20
  jne .Lfail_event_info
  cmpl $0xaaaaaaaa, info_buffer+24
  jne .Lfail_info_tail
  ret

.Lreset_info:
  cld
  movl $32, %ecx
  movl $info_template, %esi
  movl $info_buffer, %edi
  rep movsl
  ret

.Lreset_rusage:
  cld
  movl $18, %ecx
  movl $0xbbbbbbbb, %eax
  movl $rusage_buffer, %edi
  rep stosl
  ret

.Lfail_pipe_ready:       movl $11, %ebx; jmp .Lexit_failure
.Lfail_pipe_release:     movl $12, %ebx; jmp .Lexit_failure
.Lfail_fork_a:           movl $13, %ebx; jmp .Lexit_failure
.Lfail_ready_read:       movl $14, %ebx; jmp .Lexit_failure
.Lfail_nohang:           movl $15, %ebx; jmp .Lexit_failure
.Lfail_nohang_info:      movl $16, %ebx; jmp .Lexit_failure
.Lfail_info_tail:        movl $17, %ebx; jmp .Lexit_failure
.Lfail_nohang_rusage:    movl $18, %ebx; jmp .Lexit_failure
.Lfail_release_write:    movl $19, %ebx; jmp .Lexit_failure
.Lfail_wnowait:          movl $20, %ebx; jmp .Lexit_failure
.Lfail_rusage:           movl $21, %ebx; jmp .Lexit_failure
.Lfail_wnowait_again:    movl $22, %ebx; jmp .Lexit_failure
.Lfail_consume:          movl $23, %ebx; jmp .Lexit_failure
.Lfail_echild:           movl $24, %ebx; jmp .Lexit_failure
.Lfail_error_info:       movl $25, %ebx; jmp .Lexit_failure
.Lfail_fork_b:           movl $26, %ebx; jmp .Lexit_failure
.Lfail_bad_copyout:      movl $27, %ebx; jmp .Lexit_failure
.Lfail_copyout_reaped:   movl $28, %ebx; jmp .Lexit_failure
.Lfail_event_info:       movl $29, %ebx; jmp .Lexit_failure
.Lfail_close:            movl $30, %ebx; jmp .Lexit_failure
.Lfail_write:            movl $31, %ebx
.Lfail_tail_mmap:        movl $32, %ebx; jmp .Lexit_failure
.Lfail_tail_mprotect:    movl $33, %ebx; jmp .Lexit_failure
.Lfail_fork_c:           movl $34, %ebx; jmp .Lexit_failure
.Lfail_unmapped_tail:    movl $35, %ebx; jmp .Lexit_failure
.Lfail_tail_info:        movl $36, %ebx; jmp .Lexit_failure
.Lfail_tail_unmap:       movl $37, %ebx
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
tail_map:      .long 0
tail_info:     .long 0
ready_byte:    .byte 0
release_byte:  .byte 0x5a
.align 4
info_buffer:   .fill 128, 1, 0xaa
info_template: .fill 128, 1, 0xaa
rusage_buffer: .fill 72, 1, 0xbb

.section .rodata
success:
  .ascii "WAITID32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
