// SPDX-License-Identifier: MIT
// Verify RETFAR's stack/selectors remain uncommitted on descriptor and second
// stack-read faults, and that a valid same-level LRETQ returns successfully.
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-retfar-transaction.S \
//   -o /tmp/elf-retfar-transaction
.equ SYS_rt_sigaction, 13
.equ SYS_rt_sigreturn, 15
.equ SYS_sigaltstack, 131
.equ SYS_mmap, 9
.equ SYS_munmap, 11
.equ SYS_write, 1
.equ SYS_exit, 60
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ SA_ONSTACK, 0x08000000
.equ SI_KERNEL, 0x80
.equ SEGV_MAPERR, 1

.section .data
.balign 8
sigsegv_action:
  .quad 0
  .quad SA_SIGINFO_RESTORER | SA_ONSTACK
  .quad 0
  .quad 0
altstack:
  .quad 0
  .long 0
  .long 0
  .quad 16384
startup_rsp:
  .quad 0
original_csgsfs:
  .quad 0
original_rflags:
  .quad 0
expected_signo:
  .quad 0
expected_code:
  .quad 0
expected_trap:
  .quad 0
expected_error:
  .quad 0
expected_address:
  .quad 0
expected_rip:
  .quad 0
resume_rip:
  .quad 0
expected_rsp:
  .quad 0
fault_seen:
  .quad 0
handler_failure:
  .quad 0
mapping_base:
  .quad 0
page_end:
  .quad 0
guard_altstack:
  .space 16384
iret_bad_cs_frame:
  .quad 0, 0
iret_second_read_frame:
  .quad 0
valid_lret_frame:
  .quad 0, 0

.section .rodata
success_token:
  .ascii "RETFAR_TRANSACTION_OK\n"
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

  lea guard_altstack(%rip), %rax
  mov %rax, altstack(%rip)
  mov $SYS_sigaltstack, %eax
  lea altstack(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  jne .Lfail_setup

  mov %rsp, startup_rsp(%rip)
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

  // A null target selector faults after both stack values are readable.
  movq $0, fault_seen(%rip)
  movq $0, handler_failure(%rip)
  movq $SIGSEGV, expected_signo(%rip)
  movq $SI_KERNEL, expected_code(%rip)
  movq $13, expected_trap(%rip) // #GP
  movq $0, expected_error(%rip)
  movq $0, expected_address(%rip)
  lea .Lafter_bad_selector(%rip), %rax
  mov %rax, resume_rip(%rip)
  lea .Lbad_selector_lret(%rip), %rax
  mov %rax, expected_rip(%rip)
  lea iret_bad_cs_frame(%rip), %rax
  mov %rax, expected_rsp(%rip)
  lea .Lbad_selector_target(%rip), %rax
  mov %rax, iret_bad_cs_frame(%rip)
  movq $0, iret_bad_cs_frame+8(%rip)
  lea iret_bad_cs_frame(%rip), %rsp
.Lbad_selector_lret:
  lretq
.Lafter_bad_selector:
  cmpq $1, fault_seen(%rip)
  jne .Lfail_bad_selector
  cmpq $0, handler_failure(%rip)
  jne .Lfail_bad_selector
  mov startup_rsp(%rip), %rsp

  // Map two pages and unmap the second. The first LRETQ stack read is valid
  // at page_end-8; its selector read at page_end must fault without advancing
  // the architectural RSP.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $0x2000, %esi
  mov $3, %edx
  mov $0x22, %r10d // MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  cmp $-4095, %rax
  jae .Lfail_map
  mov %rax, mapping_base(%rip)
  lea 0x1000(%rax), %rcx
  mov %rcx, page_end(%rip)
  mov $SYS_munmap, %eax
  mov %rcx, %rdi
  mov $0x1000, %esi
  syscall
  test %rax, %rax
  jne .Lfail_map

  movq $0, fault_seen(%rip)
  movq $0, handler_failure(%rip)
  movq $SIGSEGV, expected_signo(%rip)
  movq $SEGV_MAPERR, expected_code(%rip)
  movq $14, expected_trap(%rip) // #PF
  movq $4, expected_error(%rip) // user read from a not-present page
  mov page_end(%rip), %rax
  mov %rax, expected_address(%rip)
  lea .Lafter_second_read(%rip), %rax
  mov %rax, resume_rip(%rip)
  lea .Lsecond_read_lret(%rip), %rax
  mov %rax, expected_rip(%rip)
  mov page_end(%rip), %rax
  sub $8, %rax
  mov %rax, expected_rsp(%rip)
  lea .Lsecond_read_target(%rip), %rcx
  mov %rcx, (%rax)
  mov %rax, %rsp
.Lsecond_read_lret:
  lretq
.Lafter_second_read:
  cmpq $1, fault_seen(%rip)
  jne .Lfail_second_read
  cmpq $0, handler_failure(%rip)
  jne .Lfail_second_read
  mov startup_rsp(%rip), %rsp

  // Successful same-level return commits the selector and advances RSP past
  // the two-element frame.
  lea .Lafter_valid_lret(%rip), %rax
  mov %rax, valid_lret_frame(%rip)
  mov original_csgsfs(%rip), %rax
  and $0xffff, %rax
  mov %rax, valid_lret_frame+8(%rip)
  lea valid_lret_frame(%rip), %rsp
  lretq
.Lafter_valid_lret:
  lea valid_lret_frame+16(%rip), %rax
  cmp %rax, %rsp
  jne .Lfail_valid_lret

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

.Lbad_selector_target:
  ud2
.Lsecond_read_target:
  ud2

sigsegv_handler:
  cmp expected_signo(%rip), %rdi
  jne .Lhandler_signo
  cmpl %edi, 0(%rsi)
  jne .Lhandler_info_signo
  mov expected_code(%rip), %rax
  cmp %rax, 8(%rsi)
  jne .Lhandler_code
  mov expected_address(%rip), %rax
  cmp %rax, 16(%rsi)
  jne .Lhandler_address
  mov expected_trap(%rip), %rax
  cmp %rax, 200(%rdx)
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
  jmp .Lhandler_resume
.Lhandler_signo:
  movq $1, handler_failure(%rip)
  jmp .Lhandler_resume
.Lhandler_info_signo:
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
.Lfail_bad_selector:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_map:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_second_read:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_valid_lret:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $6, %edi
.Lexit_failure:
  mov $SYS_exit, %eax
  syscall
  ud2

.section .note.GNU-stack,"",@progbits
