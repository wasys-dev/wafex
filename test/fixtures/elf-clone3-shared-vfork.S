# SPDX-License-Identifier: MIT
.text
.global _start
.type _start,@function
_start:
  leaq .Lchild_stack(%rip), %rax
  movq %rax, .Lclone_args+40(%rip)
  leaq .Lclone_args(%rip), %rdi
  movl $.Lclone_args_size, %esi
  movl $435, %eax # clone3
  syscall
  testq %rax, %rax
  jz .Lchild
  js .Lclone_failed

  # CLONE_VFORK must suspend this parent until the child has written the
  # shared marker and exited. Observe the marker before calling wait4.
  movl .Lshared_marker(%rip), %ecx
  cmpl $2, %ecx
  je .Lwrong_stack
  cmpl $0x125aab7c, %ecx
  jne .Lmissing_write
  movq %rax, %r12
  movq %rax, %rdi
  leaq .Lwait_status(%rip), %rsi
  xorl %edx, %edx
  xorl %r10d, %r10d
  movl $61, %eax # wait4
  syscall
  cmpq %r12, %rax
  jne .Lwrong_pid
  cmpl $(37 << 8), .Lwait_status(%rip)
  jne .Lwrong_status

  movl $1, %eax # write
  movl $1, %edi
  leaq .Lsuccess(%rip), %rsi
  movl $.Lsuccess_size, %edx
  syscall
  cmpq $.Lsuccess_size, %rax
  jne .Lwrite_failed
  movl $7, %edi
  jmp .Lexit

.Lchild:
  leaq .Lchild_stack_end(%rip), %rcx
  cmpq %rcx, %rsp
  jne .Lchild_wrong_stack
  movl $0x125aab7c, .Lshared_marker(%rip)
  movl $37, %edi
  jmp .Lexit
.Lchild_wrong_stack:
  movl $2, .Lshared_marker(%rip)
  movl $41, %edi
  jmp .Lexit

.Lclone_failed:
  # A host filter may reject clone3 as ENOSYS.
  movl $77, %edi
  cmpq $-38, %rax
  je .Lexit
  movl $1, %edi
  jmp .Lexit
.Lwrong_stack:
  movl $2, %edi
  jmp .Lexit
.Lmissing_write:
  movl $3, %edi
  jmp .Lexit
.Lwrong_pid:
  movl $4, %edi
  jmp .Lexit
.Lwrong_status:
  movl $5, %edi
  jmp .Lexit
.Lwrite_failed:
  movl $6, %edi
.Lexit:
  movl $231, %eax # exit_group
  syscall
  ud2
.size _start, .-_start

.section .rodata
.Lsuccess:
  .ascii "CLONE3_SHARED_VFORK_OK\n"
.set .Lsuccess_size, .-.Lsuccess

.data
.p2align 3
.Lclone_args:
  .quad 0x100004100 # CLONE_CLEAR_SIGHAND | CLONE_VFORK | CLONE_VM
  .quad 0 # pidfd
  .quad 0 # child_tid
  .quad 0 # parent_tid
  .quad 17 # exit_signal (SIGCHLD)
  .quad 0 # stack, set above
  .quad .Lchild_stack_end-.Lchild_stack # stack_size
  .quad 0 # tls
  .quad 0 # set_tid
  .quad 0 # set_tid_size
  .quad 0 # cgroup
.set .Lclone_args_size, .-.Lclone_args
.Lwait_status:
  .long -1
.Lshared_marker:
  .long 0

.bss
.p2align 12
.Lchild_stack:
  .skip 8192
.Lchild_stack_end:

.section .note.GNU-stack,"",@progbits
