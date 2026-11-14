// SPDX-License-Identifier: MIT
// Check that CALL FAR validates a not-present selector before pushing return
// state. Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-farcall-transaction.S \
//   -o /tmp/elf-farcall-transaction
.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_rt_sigreturn, 173
.equ SYS_rt_sigaction, 174
.equ SYS_modify_ldt, 123
.equ SYS_sigaltstack, 186
.equ SYS_munmap, 91
.equ SYS_mmap2, 192
.equ SIGBUS, 7
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ SA_ONSTACK, 0x08000000
.equ SI_KERNEL, 0x80
.equ SEGV_MAPERR, 1

.section .data
.align 4
sigbus_action:
  .long 0
  .long SA_SIGINFO_RESTORER
  .long 0
  .quad 0
sigsegv_action:
  .long 0
  .long SA_SIGINFO_RESTORER | SA_ONSTACK
  .long 0
  .quad 0
altstack:
  .long guard_altstack
  .long 0
  .long 16384
initial_esp:
  .long 0
original_esp:
  .long 0
original_cs:
  .long 0
expected_esp:
  .long 0
expected_eip:
  .long 0
resume_eip:
  .long 0
fault_seen:
  .long 0
handler_failure:
  .long 0
guard_mapping:
  .long 0
guard_page_start:
  .long 0
guard_old_sp:
  .long 0
guard_fault_address:
  .long 0
guard_expected_eip:
  .long 0
guard_resume_eip:
  .long 0
guard_fault_seen:
  .long 0
guard_failure:
  .long 0
user_desc_not_present:
  .long 1
  .long 0
  .long 0x000fffff
  .long 0x35 // 32-bit code, page limit, not present
far_pointer:
  .long .Lfar_target
  .word 0x0f // TI=1, LDT index 1, RPL=3
far_pointer_valid:
  .long .Lguard_target
  .word 0
guard_altstack:
  .space 16384

.section .rodata
success_token:
  .ascii "FAR_CALL_TRANSACTION_OK\n"
.set success_token_len, .-success_token

.section .text
.globl _start
.type _start,@function
_start:
  movl %esp, initial_esp
  movl $.Lsigbus_handler, sigbus_action
  movl $.Lsignal_restorer, sigbus_action+8
  movl $SYS_rt_sigaction, %eax
  movl $SIGBUS, %ebx
  movl $sigbus_action, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_setup

  movl $.Lsegv_handler, sigsegv_action
  movl $.Lsignal_restorer, sigsegv_action+8
  movl $SYS_rt_sigaction, %eax
  movl $SIGSEGV, %ebx
  movl $sigsegv_action, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_setup

  movl $SYS_sigaltstack, %eax
  movl $altstack, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_setup

  movl $SYS_modify_ldt, %eax
  movl $0x11, %ebx
  movl $user_desc_not_present, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_ldt

  movl %esp, original_esp
  movl %esp, expected_esp
  movw %cs, %ax
  movzwl %ax, %eax
  movl %eax, original_cs
  movl $0, fault_seen
  movl $0, handler_failure
  movl $.Lafter_fault, resume_eip
  movl $.Lfar_call, expected_eip
.Lfar_call:
  lcall *far_pointer
.Lafter_fault:
  cmpl $1, fault_seen
  jne .Lfail_fault
  cmpl $0, handler_failure
  jne .Lfail_fault
  movl original_esp, %esp

  // Map a writable stack page above a guard page. A valid same-CS far call
  // first writes CS at the page start, then faults writing its return IP just
  // below it. The handler checks that architectural ESP stayed unchanged and
  // records that the first stack-memory write is not rolled back.
  movl $SYS_mmap2, %eax
  xorl %ebx, %ebx
  movl $8192, %ecx
  movl $3, %edx
  movl $0x22, %esi // MAP_PRIVATE | MAP_ANONYMOUS
  movl $-1, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_guard_map
  movl %eax, guard_mapping
  addl $4096, %eax
  movl %eax, guard_page_start
  movl $SYS_munmap, %eax
  movl guard_mapping, %ebx
  movl $4096, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail_guard_map

  movl guard_page_start, %eax
  movl $0xdeadbeef, (%eax)
  movl original_cs, %edx
  movw %dx, far_pointer_valid+4
  movl $0, guard_fault_seen
  movl $0, guard_failure
  movl guard_page_start, %eax
  addl $4, %eax
  movl %eax, guard_old_sp
  movl %eax, expected_esp
  movl %eax, original_esp
  movl guard_page_start, %eax
  subl $4, %eax
  movl %eax, guard_fault_address
  movl $.Lguard_far_call, guard_expected_eip
  movl $.Lafter_guard_fault, guard_resume_eip
  movl %eax, %esp
  addl $8, %esp // restore ESP to page_start + 4
.Lguard_far_call:
  lcall *far_pointer_valid
.Lafter_guard_fault:
  cmpl $1, guard_fault_seen
  jne .Lfail_guard
  cmpl $0, guard_failure
  jne .Lfail_guard
  movl guard_page_start, %eax
  movl original_cs, %edx
  cmpl %edx, (%eax)
  jne .Lfail_guard_partial_write
  movl initial_esp, %esp

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $success_token, %ecx
  movl $success_token_len, %edx
  int $0x80
  cmpl $success_token_len, %eax
  jne .Lfail_write
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80
  ud2

.Lsigbus_handler:
  movl 12(%esp), %edx // ucontext
  cmpl $SIGBUS, 4(%esp)
  jne .Lhandler_signo
  movl 8(%esp), %esi // siginfo
  cmpl $SIGBUS, 0(%esi)
  jne .Lhandler_info_signo
  cmpl $SI_KERNEL, 8(%esi)
  jne .Lhandler_code
  cmpl $0, 12(%esi)
  jne .Lhandler_address
  cmpl $11, 68(%edx) // #NP
  jne .Lhandler_trap
  cmpl $12, 72(%edx) // selector 0x0f masked by 0xfffc
  jne .Lhandler_error
  movl expected_eip, %eax
  cmpl %eax, 76(%edx)
  jne .Lhandler_eip
  movl expected_esp, %eax
  cmpl %eax, 48(%edx)
  jne .Lhandler_esp
  movl original_cs, %eax
  cmpl %eax, 80(%edx)
  jne .Lhandler_cs
  jmp .Lhandler_resume

.Lhandler_signo:
  movl $1, handler_failure
  jmp .Lhandler_resume
.Lhandler_info_signo:
  movl $2, handler_failure
  jmp .Lhandler_resume
.Lhandler_code:
  movl $3, handler_failure
  jmp .Lhandler_resume
.Lhandler_address:
  movl $4, handler_failure
  jmp .Lhandler_resume
.Lhandler_trap:
  movl $5, handler_failure
  jmp .Lhandler_resume
.Lhandler_error:
  movl $6, handler_failure
  jmp .Lhandler_resume
.Lhandler_eip:
  movl $7, handler_failure
  jmp .Lhandler_resume
.Lhandler_esp:
  movl $8, handler_failure
  jmp .Lhandler_resume
.Lhandler_cs:
  movl $9, handler_failure
.Lhandler_resume:
  incl fault_seen
  movl resume_eip, %eax
  movl %eax, 76(%edx)
  movl expected_esp, %eax
  movl %eax, 48(%edx)
  movl original_cs, %eax
  movl %eax, 80(%edx)
  ret

.Lsegv_handler:
  movl 12(%esp), %edx // ucontext
  cmpl $SIGSEGV, 4(%esp)
  jne .Lguard_handler_signo
  movl 8(%esp), %esi // siginfo
  cmpl $SIGSEGV, 0(%esi)
  jne .Lguard_handler_info_signo
  cmpl $SEGV_MAPERR, 8(%esi)
  jne .Lguard_handler_code
  movl guard_fault_address, %eax
  cmpl %eax, 12(%esi)
  jne .Lguard_handler_address
  cmpl $14, 68(%edx) // #PF
  jne .Lguard_handler_trap
  cmpl $6, 72(%edx) // user write to a not-present page
  jne .Lguard_handler_error
  movl guard_expected_eip, %eax
  cmpl %eax, 76(%edx)
  jne .Lguard_handler_eip
  movl guard_old_sp, %eax
  cmpl %eax, 48(%edx)
  jne .Lguard_handler_esp
  movl original_cs, %eax
  cmpl %eax, 80(%edx)
  jne .Lguard_handler_cs
  jmp .Lguard_handler_resume
.Lguard_handler_signo:
  movl $1, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_info_signo:
  movl $2, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_code:
  movl $3, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_address:
  movl $4, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_trap:
  movl $5, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_error:
  movl $6, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_eip:
  movl $7, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_esp:
  movl $8, guard_failure
  jmp .Lguard_handler_resume
.Lguard_handler_cs:
  movl $9, guard_failure
.Lguard_handler_resume:
  incl guard_fault_seen
  movl guard_resume_eip, %eax
  movl %eax, 76(%edx)
  movl guard_old_sp, %eax
  movl %eax, 48(%edx)
  movl original_cs, %eax
  movl %eax, 80(%edx)
  ret

.Lsignal_restorer:
  movl $SYS_rt_sigreturn, %eax
  int $0x80
  ud2

.Lfar_target:
  ud2
.Lguard_target:
  lret
.Lfail_setup:
  movl $1, %ebx
  jmp .Lexit_failure
.Lfail_ldt:
  movl $2, %ebx
  jmp .Lexit_failure
.Lfail_fault:
  movl $3, %ebx
  jmp .Lexit_failure
.Lfail_guard_map:
  movl $5, %ebx
  jmp .Lexit_failure
.Lfail_guard:
  movl $6, %ebx
  jmp .Lexit_failure
.Lfail_guard_partial_write:
  movl $7, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $4, %ebx
.Lexit_failure:
  movl $SYS_exit, %eax
  int $0x80
  ud2

.section .note.GNU-stack,"",@progbits
