# SPDX-License-Identifier: MIT
# Exercise x86 TF single-step delivery through rt_sigaction/rt_sigreturn.
# The first call warms the normal code cache. The caller then enables TF with
# POPF and calls that same function, checking every #DB/TRAP_TRACE boundary.
# The final trace handler clears saved TF so execution resumes in ordinary mode.
#
# Build a native reference with:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-single-step.S \
#   -o /tmp/elf-single-step && /tmp/elf-single-step

.section .rodata
.Lsuccess:
  .ascii "single-step PASS\n"
.Lsuccess_end:

.section .data
.balign 8
.Lsigaction:
  .quad 0  # handler, filled with a RIP-relative address at startup
  .quad 0x04000004 # SA_RESTORER | SA_SIGINFO
  .quad 0  # restorer, filled at startup
  .quad 0  # kernel-sized signal mask

.section .bss
.balign 8
.Lprogress:
  .zero 8
.Ltrap_count:
  .zero 8

.section .text
.global _start
.type _start,@function
_start:
  leaq .Ltrace_handler(%rip), %rax
  movq %rax, .Lsigaction(%rip)
  leaq .Lsignal_restorer(%rip), %rax
  movq %rax, .Lsigaction+16(%rip)

  # Install an SA_SIGINFO handler for SIGTRAP.
  movl $13, %eax # rt_sigaction
  movl $5, %edi # SIGTRAP
  leaq .Lsigaction(%rip), %rsi
  xorl %edx, %edx # old action
  movl $8, %r10d # kernel sigset size
  syscall
  testq %rax, %rax
  js .Lfail

  # Warm the same function and its ordinary block cache with TF clear.
  movq $0, .Lprogress(%rip)
  call .Lsingle_step_target
  cmpl $15, %eax
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail

  # Enable TF in the caller. The call itself is the first single-stepped
  # instruction, so its trace must report the callee entry RIP.
  movq $0, .Lprogress(%rip)
  movq $0, .Ltrap_count(%rip)
  pushfq
  orq $0x100, (%rsp)
  popfq
  call .Lsingle_step_target
.Lstep_return:
  cmpl $15, %eax
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail
  cmpq $7, .Ltrap_count(%rip)
  jne .Lfail

  # Verify that clearing TF in the final saved signal context resumes normal
  # execution through the code that was previously run under single-step.
  movq $0, .Lprogress(%rip)
  call .Lsingle_step_target
  cmpl $15, %eax
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail
  cmpq $7, .Ltrap_count(%rip)
  jne .Lfail

  movl $1, %edi # stdout
  leaq .Lsuccess(%rip), %rsi
  movl $(.Lsuccess_end-.Lsuccess), %edx
  movl $1, %eax # write
  syscall
  cmpq $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail
  xorl %edi, %edi
  movl $60, %eax # exit
  syscall
  ud2
.size _start, .-_start

.type .Lsingle_step_target,@function
.Lsingle_step_target:
.Lstep1:
  addq $1, .Lprogress(%rip)
.Lstep2:
  addq $2, .Lprogress(%rip)
.Lstep3:
  addq $4, .Lprogress(%rip)
.Lstep4:
  addq $8, .Lprogress(%rip)
.Lstep5:
  movl .Lprogress(%rip), %eax
.Lstep6:
  ret
.size .Lsingle_step_target, .-.Lsingle_step_target

.type .Ltrace_handler,@function
.Ltrace_handler:
  cmpl $5, %edi # signo is SIGTRAP
  jne .Lfail
  cmpl $2, 8(%rsi) # siginfo.si_code == TRAP_TRACE
  jne .Lfail
  cmpq $1, 200(%rdx) # ucontext gregs[REG_TRAPNO] == #DB
  jne .Lfail

  movl .Ltrap_count(%rip), %eax
  cmpl $0, %eax
  je .Lexpect_trace1
  cmpl $1, %eax
  je .Lexpect_trace2
  cmpl $2, %eax
  je .Lexpect_trace3
  cmpl $3, %eax
  je .Lexpect_trace4
  cmpl $4, %eax
  je .Lexpect_trace5
  cmpl $5, %eax
  je .Lexpect_trace6
  cmpl $6, %eax
  je .Lexpect_trace7
  jmp .Lfail

.Lexpect_trace1:
  leaq .Lsingle_step_target(%rip), %rcx
  cmpq %rcx, 168(%rdx) # ucontext RIP is the next instruction
  jne .Lfail
  cmpq $0, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace2:
  leaq .Lstep2(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $1, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace3:
  leaq .Lstep3(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $3, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace4:
  leaq .Lstep4(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $7, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace5:
  leaq .Lstep5(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace6:
  leaq .Lstep6(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail
  jmp .Ltrace_verified
.Lexpect_trace7:
  leaq .Lstep_return(%rip), %rcx
  cmpq %rcx, 168(%rdx)
  jne .Lfail
  cmpq $15, .Lprogress(%rip)
  jne .Lfail
  # uc_mcontext.gregs[REG_EFL] is at byte offset 176 in x86-64 ucontext_t.
  andq $-257, 176(%rdx)

.Ltrace_verified:
  incq .Ltrap_count(%rip)
  ret
.size .Ltrace_handler, .-.Ltrace_handler

.Lsignal_restorer:
  movl $15, %eax # rt_sigreturn
  syscall
  ud2

.Lfail:
  movl $1, %edi
  movl $60, %eax # exit
  syscall
  ud2

.section .note.GNU-stack,"",@progbits
