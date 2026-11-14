// SPDX-License-Identifier: MIT
// Check that descriptor faults during IRET do not commit selectors, flags, or
// RSP, and that a valid same-privilege IRET still transfers successfully.
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-iret-transaction.S \
//   -o /tmp/elf-iret-transaction
.equ SYS_rt_sigaction, 13
.equ SYS_rt_sigreturn, 15
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ SI_KERNEL, 0x80

.section .data
.balign 8
sigsegv_action:
  .quad 0
  .quad SA_SIGINFO_RESTORER
  .quad 0
  .quad 0
original_rsp:
  .quad 0
original_csgsfs:
  .quad 0
original_rflags:
  .quad 0
expected_rsp:
  .quad 0
expected_rip:
  .quad 0
resume_rip:
  .quad 0
expected_error:
  .quad 0
expected_flags_mask:
  .quad 0
expected_flags_value:
  .quad 0
fault_seen:
  .quad 0
handler_failure:
  .quad 0
alternate_stack:
  .space 4096
alternate_stack_top:
valid_stack:
  .space 4096
valid_stack_top:

.section .rodata
success_token:
  .ascii "IRET_TRANSACTION_OK\n"
.set success_token_len, .-success_token

.section .text
.global _start
.type _start,@function
_start:
  lea sigsegv_handler(%rip), %rax
  mov %rax, sigsegv_action(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, sigsegv_action+16(%rip)

  mov $SYS_rt_sigaction, %eax
  mov $SIGSEGV, %edi
  lea sigsegv_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_setup

  mov %rsp, original_rsp(%rip)
  mov %cs, %ax
  movzwq %ax, %rax
  mov %rax, original_csgsfs(%rip)
  mov %gs, %ax
  movzwq %ax, %rax
  shl $16, %rax
  or %rax, original_csgsfs(%rip)
  mov %fs, %ax
  movzwq %ax, %rax
  shl $32, %rax
  or %rax, original_csgsfs(%rip)
  mov %ss, %ax
  movzwq %ax, %rax
  shl $48, %rax
  or %rax, original_csgsfs(%rip)
  pushfq
  pop %rax
  mov %rax, original_rflags(%rip)

  // A null CS faults before any return-frame state can be committed.
  movq $0, fault_seen(%rip)
  movq $0, handler_failure(%rip)
  movq $0, expected_error(%rip)
  movq $1, expected_flags_mask(%rip)
  mov original_rflags(%rip), %rax
  and $1, %rax
  mov %rax, expected_flags_value(%rip)
  lea .Lafter_bad_cs(%rip), %rax
  mov %rax, resume_rip(%rip)
  lea .Lbad_cs_iret(%rip), %rax
  mov %rax, expected_rip(%rip)
  lea iret_null_cs_frame(%rip), %rax
  mov %rax, expected_rsp(%rip)
  lea .Lbad_cs_target(%rip), %rax
  mov %rax, iret_null_cs_frame+0(%rip)
  movq $0, iret_null_cs_frame+8(%rip)
  mov original_rflags(%rip), %rax
  xor $1, %rax
  mov %rax, iret_null_cs_frame+16(%rip)
  lea alternate_stack_top(%rip), %rax
  mov %rax, iret_null_cs_frame+24(%rip)
  mov original_csgsfs(%rip), %rax
  shr $48, %rax
  mov %rax, iret_null_cs_frame+32(%rip)
  lea iret_null_cs_frame(%rip), %rsp
.Lbad_cs_iret:
  iretq
.Lafter_bad_cs:
  cmpq $1, fault_seen(%rip)
  jne .Lfail_bad_cs
  cmpq $0, handler_failure(%rip)
  jne .Lfail_bad_cs

  // A valid CS followed by a null SS faults after both selectors have been
  // decoded. The changed RFLAGS and target RSP must still remain uncommitted.
  movq $0, fault_seen(%rip)
  movq $0, handler_failure(%rip)
  movq $0, expected_error(%rip)
  movq $1, expected_flags_mask(%rip)
  mov original_rflags(%rip), %rax
  and $1, %rax
  mov %rax, expected_flags_value(%rip)
  lea .Lafter_bad_ss(%rip), %rax
  mov %rax, resume_rip(%rip)
  lea .Lbad_ss_iret(%rip), %rax
  mov %rax, expected_rip(%rip)
  lea iret_null_ss_frame(%rip), %rax
  mov %rax, expected_rsp(%rip)
  lea .Lbad_ss_target(%rip), %rax
  mov %rax, iret_null_ss_frame+0(%rip)
  mov original_csgsfs(%rip), %rax
  and $0xffff, %rax
  mov %rax, iret_null_ss_frame+8(%rip)
  mov original_rflags(%rip), %rax
  xor $1, %rax
  mov %rax, iret_null_ss_frame+16(%rip)
  lea alternate_stack_top(%rip), %rax
  mov %rax, iret_null_ss_frame+24(%rip)
  movq $0, iret_null_ss_frame+32(%rip)
  lea iret_null_ss_frame(%rip), %rsp
.Lbad_ss_iret:
  iretq
.Lafter_bad_ss:
  cmpq $1, fault_seen(%rip)
  jne .Lfail_bad_ss
  cmpq $0, handler_failure(%rip)
  jne .Lfail_bad_ss

  // A valid same-privilege frame exercises the successful commit path.
  lea .Lafter_valid_iret(%rip), %rax
  mov %rax, valid_iret_frame+0(%rip)
  mov original_csgsfs(%rip), %rax
  and $0xffff, %rax
  mov %rax, valid_iret_frame+8(%rip)
  mov original_rflags(%rip), %rax
  mov %rax, valid_iret_frame+16(%rip)
  lea valid_stack_top(%rip), %rax
  mov %rax, valid_iret_frame+24(%rip)
  mov original_csgsfs(%rip), %rax
  shr $48, %rax
  mov %rax, valid_iret_frame+32(%rip)
  lea valid_iret_frame(%rip), %rsp
  iretq
.Lafter_valid_iret:
  lea valid_stack_top(%rip), %rax
  cmp %rax, %rsp
  jne .Lfail_valid_iret

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $success_token_len, %edx
  syscall
  cmp $success_token_len, %rax
  jne .Lfail_write
  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lbad_cs_target:
  ud2
.Lbad_ss_target:
  ud2

sigsegv_handler:
  cmp $SIGSEGV, %edi
  jne .Lhandler_signo
  cmpl $SIGSEGV, 0(%rsi)
  jne .Lhandler_siginfo_signo
  cmpl $SI_KERNEL, 8(%rsi)
  jne .Lhandler_code
  cmpq $0, 16(%rsi)
  jne .Lhandler_address
  cmpq $13, 200(%rdx) // #GP
  jne .Lhandler_trap
  mov expected_error(%rip), %rax
  cmp %rax, 192(%rdx)
  jne .Lhandler_error
  mov expected_rip(%rip), %rax
  cmp %rax, 168(%rdx)
  jne .Lhandler_rip
  mov expected_rsp(%rip), %rax
  cmp %rax, 160(%rdx)
  jne .Lhandler_rsp
  mov original_csgsfs(%rip), %rax
  cmp %rax, 184(%rdx)
  jne .Lhandler_selectors
  mov expected_flags_mask(%rip), %rcx
  mov expected_flags_value(%rip), %rax
  mov 176(%rdx), %r8
  and %rcx, %r8
  cmp %rax, %r8
  jne .Lhandler_flags
  jmp .Lhandler_resume

.Lhandler_signo:
  movq $1, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_siginfo_signo:
  movq $2, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_code:
  movq $3, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_address:
  movq $4, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_trap:
  movq $5, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_error:
  movq $6, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_rip:
  movq $7, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_rsp:
  movq $8, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_selectors:
  movq $9, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_flags:
  movq $10, handler_failure(%rip)
.Lhandler_resume:
  incq fault_seen(%rip)
  mov resume_rip(%rip), %rax
  mov %rax, 168(%rdx)
  mov expected_rsp(%rip), %rax
  mov %rax, 160(%rdx)
  mov original_csgsfs(%rip), %rax
  mov %rax, 184(%rdx)
  mov original_rflags(%rip), %rax
  mov %rax, 176(%rdx)
  ret

signal_restorer:
  mov $SYS_rt_sigreturn, %eax
  syscall
  ud2

.Lfail_setup:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_bad_cs:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_bad_ss:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_valid_iret:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $5, %edi
.Lexit_failure:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .data
.balign 8
iret_null_cs_frame:
  .quad 0, 0, 0, 0, 0
iret_null_ss_frame:
  .quad 0, 0, 0, 0, 0
valid_iret_frame:
  .quad 0, 0, 0, 0, 0

.section .note.GNU-stack,"",@progbits
