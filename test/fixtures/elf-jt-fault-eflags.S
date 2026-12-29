# SPDX-License-Identifier: MIT
# Native Linux x86-64 oracle verifying that a faulting guest memory load before
# a guarded indirect jump-table dispatch preserves the guard compare's EFLAGS
# (CF/ZF/SF/OF) in SIGSEGV ucontext.uc_mcontext.gregs[REG_EFL].
# Placed outside elf-native-*.S because test/run-elf.mjs supports write/exit only.
.global _start
.text

.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ RT_SIGACTION, 13
.equ RT_SIGRETURN, 15
.equ WRITE, 1
.equ EXIT, 60
.equ UCONTEXT_RIP, 168
.equ UCONTEXT_EFL, 176
.equ EFL_MASK, 0x8c1 # OF(11) | SF(7) | ZF(6) | CF(0)

_start:
  lea sigsegv_handler(%rip), %rax
  mov %rax, sigsegv_action(%rip)
  movq $SA_SIGINFO_RESTORER, sigsegv_action+8(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, sigsegv_action+16(%rip)
  movq $0, sigsegv_action+24(%rip)

  mov $RT_SIGACTION, %eax
  mov $SIGSEGV, %edi
  lea sigsegv_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lfail

  xor %r15d, %r15d
.Lloop:
  cmp $4, %r15
  jae .Ldone
  movl $0x081, expected_efl(%rip)
  lea .Lresume(%rip), %r10
  mov %r10, resume_rip(%rip)
  xor %r8d, %r8d
  mov %r15, %rax
  lea jt_fault(%rip), %rbx
  cmp $4, %rax # idx < 4 -> CF=1, SF=1, ZF=0, OF=0 -> 0x081
  jae .Ldefault
  mov (%r8), %r9 # synchronous #PF before jump-table load
  mov (%rbx,%rax,8), %rcx
  jmp *%rcx
.Lt0:
.Lt1:
.Lt2:
.Lt3:
.Ldefault:
  jmp .Lfail
.Lresume:
  cmpl $0, handler_failed(%rip)
  jne .Lfail
  inc %r15
  jmp .Lloop

.Ldone:
  cmpl $4, trap_count(%rip)
  jne .Lfail
  mov $WRITE, %eax
  mov $1, %edi
  lea ok_msg(%rip), %rsi
  mov $20, %edx
  syscall
  mov $EXIT, %eax
  xor %edi, %edi
  syscall

.Lfail:
  mov $EXIT, %eax
  mov $2, %edi
  syscall

sigsegv_handler:
  mov UCONTEXT_EFL(%rdx), %eax
  and $EFL_MASK, %eax
  cmp expected_efl(%rip), %eax
  je .Lhandler_ok
  movl $1, handler_failed(%rip)
.Lhandler_ok:
  incl trap_count(%rip)
  mov resume_rip(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

signal_restorer:
  mov $RT_SIGRETURN, %eax
  syscall

.section .rodata
.align 8
jt_fault:
  .quad .Lt0
  .quad .Lt1
  .quad .Lt2
  .quad .Lt3

.data
.align 8
sigsegv_action:
  .space 32
resume_rip:
  .quad 0
expected_efl:
  .long 0
handler_failed:
  .long 0
trap_count:
  .long 0
ok_msg:
  .ascii "JT_FAULT_EFL_OK_4X!\n"
