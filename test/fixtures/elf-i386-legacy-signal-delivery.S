# SPDX-License-Identifier: MIT
# Linux i386 syscall 48 installs a one-shot, non-deferred legacy handler.
.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_getpid, 20
.equ SYS_kill, 37
.equ SYS_signal, 48
.equ SYS_sigreturn, 119
.equ SYS_rt_sigaction, 174
.equ SYS_rt_sigprocmask, 175
.equ SIGUSR1, 10

.section .text
.global _start
.type _start,@function
_start:
  movl $SYS_rt_sigprocmask, %eax
  movl $2, %ebx
  movl $.Lzero_mask, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_setup
  movl $SYS_signal, %eax
  movl $SIGUSR1, %ebx
  movl $.Lhandler, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_setup
  movl $SYS_getpid, %eax
  int $0x80
  testl %eax, %eax
  jle .Lfail_setup
  movl %eax, .Lpid
  movl %eax, %ebx
  movl $SIGUSR1, %ecx
  movl $0x12345678, %edx
  movl $0x23456789, %esi
  movl $0x3456789a, %edi
  movl $0x456789ab, %ebp
  movl %esp, .Lsaved_sp
  movl $SYS_kill, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_return
  cmpl .Lpid, %ebx
  jne .Lfail_return
  cmpl $SIGUSR1, %ecx
  jne .Lfail_return
  cmpl $0x12345678, %edx
  jne .Lfail_return
  cmpl $0x23456789, %esi
  jne .Lfail_return
  cmpl $0x3456789a, %edi
  jne .Lfail_return
  cmpl $0x456789ab, %ebp
  jne .Lfail_return
  cmpl .Lsaved_sp, %esp
  jne .Lfail_return
  cmpl $1, .Lcalls
  jne .Lfail_handler
  cmpl $0, .Lerror
  jne .Lfail_handler
  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $SUCCESS_LENGTH, %edx
  int $0x80
  cmpl $SUCCESS_LENGTH, %eax
  jne .Lfail_write
  xorl %ebx, %ebx
  jmp .Lexit

.Lhandler:
  incl .Lcalls
  cmpl $SIGUSR1, 4(%esp)
  jne .Lbad_signal
  # SA_RESETHAND has already restored the disposition to SIG_DFL.
  movl $SYS_rt_sigaction, %eax
  movl $SIGUSR1, %ebx
  xorl %ecx, %ecx
  movl $.Laction, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lbad_disposition
  cmpl $0, .Laction
  jne .Lbad_disposition
  # SA_NODEFER means delivery did not add SIGUSR1 to the live signal mask.
  movl $SYS_rt_sigprocmask, %eax
  movl $2, %ebx
  xorl %ecx, %ecx
  movl $.Lmask, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lbad_mask
  testl $0x200, .Lmask
  jne .Lbad_mask
  jmp .Lreturn
.Lbad_signal:
  movl $1, .Lerror
  jmp .Lreturn
.Lbad_disposition:
  movl $2, .Lerror
  jmp .Lreturn
.Lbad_mask:
  movl $3, .Lerror
.Lreturn:
  # Legacy i386 sigreturn takes ESP at frame+8. Skip pretcode and signal,
  # exactly as RET to the normal legacy restorer followed by its POP does.
  addl $8, %esp
  movl $SYS_sigreturn, %eax
  int $0x80
  ud2

.Lfail_setup: movl $10, %ebx; jmp .Lexit
.Lfail_return: movl $11, %ebx; jmp .Lexit
.Lfail_handler: movl $12, %ebx; jmp .Lexit
.Lfail_write: movl $13, %ebx
.Lexit:
  movl $SYS_exit, %eax
  int $0x80
  ud2

.section .rodata
.Lsuccess: .ascii "I386_LEGACY_SIGNAL_DELIVERY_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess
.balign 8
.Lzero_mask: .quad 0
.section .bss
.balign 4
.Lpid: .skip 4
.Lsaved_sp: .skip 4
.Lcalls: .skip 4
.Lerror: .skip 4
.Laction: .skip 20
.Lmask: .skip 8
.section .note.GNU-stack,"",@progbits
