// SPDX-License-Identifier: MIT
// Exercises the x86-32 modify_ldt wire ABI, including an entry-zero LDT
// selector (TI=1), readback, both clear forms, read-default, and validation.
// Also checks bounded LDT selection and faults for missing descriptors.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-modify-ldt.S \
//   -o /tmp/elf-modify-ldt
.equ SYS_rt_sigaction, 174
.equ SYS_rt_sigreturn, 173
.equ SIGBUS, 7
.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ NONPRESENT_SI_CODE, 0x80 # SI_KERNEL from the kernel's force_sig path

.section .text
.globl _start
.type _start,@function
_start:
  // Install handlers that verify generated selector-fault metadata and
  // resume after each faulting segment load.
  movl $SYS_rt_sigaction, %eax
  movl $SIGSEGV, %ebx
  movl $SegvAction, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail

  movl $SYS_rt_sigaction, %eax
  movl $SIGBUS, %ebx
  movl $BusAction, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // Install a present 32-bit read/write data descriptor at LDT entry zero.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDesc, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // Index 100 is below the architectural LDT limit but has not been allocated
  // by modify_ldt. It must raise #GP without reading past the owner's table.
  movl $0, FaultSeen
  movl $0, FaultFailed
  movl $SIGSEGV, ExpectedSignal
  movl $0x80, ExpectedCode # SI_KERNEL
  movl $13, ExpectedTrap  # #GP
  movl $0x324, ExpectedError
  movl $0, ExpectedAddress
  movl $.Lafter_unallocated_ldt, ResumeIP
  movw $0x327, %ax         # TI=1, index=100, RPL=3
  movw %ax, %gs
.Lafter_unallocated_ldt:
  cmpl $1, FaultSeen
  jne .Lfail_unallocated
  cmpl $0, FaultFailed
  jne .Lfail_unallocated

  // The LDT's raw descriptor bytes should contain the requested base/limit.
  // Ask for more bytes than the single entry; Linux zero-fills the remainder.
  movl $123, %eax
  xorl %ebx, %ebx
  movl $Readback, %ecx
  movl $16, %edx
  int $0x80
  cmpl $16, %eax
  jne .Lfail
  cmpw $0xffff, Readback
  jne .Lfail
  cmpb $0xf3, Readback+5
  jne .Lfail
  cmpb $0xcf, Readback+6
  jne .Lfail

  movzbl Readback+2, %eax
  movzbl Readback+3, %ebx
  shll $8, %ebx
  orl %ebx, %eax
  movzbl Readback+4, %ebx
  shll $16, %ebx
  orl %ebx, %eax
  movzbl Readback+7, %ebx
  shll $24, %ebx
  orl %ebx, %eax
  cmpl $SegmentData, %eax
  jne .Lfail
  cmpl $0, Readback+8
  jne .Lfail
  cmpl $0, Readback+12
  jne .Lfail

  // Selector 0x7 has TI=1, RPL=3, and index zero. It must load the newly
  // installed LDT descriptor rather than be mistaken for a null selector.
  movw $7, %ax
  movw %ax, %gs
  movl %gs:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail

  // func=2 returns a zeroed prefix, capped by the x86-64 kernel ABI at 128B.
  movl $0xaaaaaaaa, DefaultRead
  movl $0xaaaaaaaa, DefaultRead+4
  movl $0xaaaaaaaa, DefaultRead+8
  movl $0xaaaaaaaa, DefaultRead+12
  movl $123, %eax
  movl $2, %ebx
  movl $DefaultRead, %ecx
  movl $16, %edx
  int $0x80
  cmpl $16, %eax
  jne .Lfail
  cmpl $0, DefaultRead
  jne .Lfail
  cmpl $0, DefaultRead+4
  jne .Lfail
  cmpl $0, DefaultRead+8
  jne .Lfail
  cmpl $0, DefaultRead+12
  jne .Lfail

  // Keep entry zero present while clearing entry one so a selector for entry
  // one reaches a non-present descriptor rather than an absent/undersized LDT.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescSecond, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // Keep a higher present entry so clearing entry one does not shrink the
  // table past the descriptor being tested.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescThird, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // A valid ordinary data descriptor with P=0 must raise #NP, not be treated
  // as a successful segment load.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescSecondNotPresent, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // A valid non-present data descriptor raises #NP, delivered as
  // SIGBUS/SI_KERNEL with si_addr=NULL.
  movl $0, FaultSeen
  movl $0, FaultFailed
  movl $SIGBUS, ExpectedSignal
  movl $NONPRESENT_SI_CODE, ExpectedCode
  movl $11, ExpectedTrap  # #NP
  movl $12, ExpectedError # selector 15 masked by 0xfffc
  movl $0, ExpectedAddress
  movl $.Lafter_nonpresent_ldt, ResumeIP
  movw $15, %ax
  movw %ax, %gs
.Lafter_nonpresent_ldt:
  cmpl $1, FaultSeen
  jne .Lfail_nonpresent
  cmpl $0, FaultFailed
  jne .Lfail_nonpresent

  // Clearing that slot creates an all-zero system descriptor. It raises #GP
  // (SIGSEGV/SI_KERNEL), and the retained higher entry keeps the table bound
  // valid so this checks the descriptor contents rather than table size.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescSecondEmpty, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail
  movl $0, FaultSeen
  movl $0, FaultFailed
  movl $SIGSEGV, ExpectedSignal
  movl $0x80, ExpectedCode # SI_KERNEL
  movl $13, ExpectedTrap  # #GP
  movl $12, ExpectedError # selector 15 masked by 0xfffc
  movl $0, ExpectedAddress
  movl $.Lafter_cleared_ldt, ResumeIP
  movw $15, %ax
  movw %ax, %gs
.Lafter_cleared_ldt:
  cmpl $1, FaultSeen
  jne .Lfail_cleared
  cmpl $0, FaultFailed
  jne .Lfail_cleared

  // Modern clear of entry zero remains covered by the readback below.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescModernEmpty, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // Legacy func=1 treats any zero base/limit descriptor as a clear request.
  movl $123, %eax
  movl $1, %ebx
  movl $UserDescLegacyEmpty, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  movl $123, %eax
  xorl %ebx, %ebx
  movl $Readback, %ecx
  movl $16, %edx
  int $0x80
  cmpl $16, %eax
  jne .Lfail
  cmpl $0, Readback
  jne .Lfail
  cmpl $0, Readback+4
  jne .Lfail
  cmpl $0, Readback+8
  jne .Lfail
  cmpl $0, Readback+12
  jne .Lfail

  // Invalid entry numbers fail with EINVAL; the valid input buffer proves the
  // error is the index bound rather than a pointer-copy failure.
  movl $123, %eax
  movl $0x11, %ebx
  movl $UserDescInvalidEntry, %ecx
  movl $16, %edx
  int $0x80
  cmpl $-22, %eax
  jne .Lfail

  // Exact write size is checked before the user pointer is read.
  movl $123, %eax
  movl $0x11, %ebx
  movl $-1, %ecx
  movl $15, %edx
  int $0x80
  cmpl $-22, %eax
  jne .Lfail

  movl $4, %eax
  movl $1, %ebx
  movl $Success, %ecx
  movl $(SuccessEnd-Success), %edx
  int $0x80
  cmpl $(SuccessEnd-Success), %eax
  jne .Lfail

  movl $1, %eax
  movl $7, %ebx
  int $0x80
.Lfail:
  movl $1, %eax
  movl $1, %ebx
  int $0x80
.Lfail_unallocated:
  movl $1, %eax
  movl FaultFailed, %ebx
  addl $60, %ebx
  int $0x80
.Lfail_cleared:
  movl $1, %eax
  movl FaultFailed, %ebx
  addl $80, %ebx
  int $0x80
.Lfail_nonpresent:
  movl $1, %eax
  movl FaultFailed, %ebx
  addl $70, %ebx
  int $0x80

.Lfault_handler:
  // i386 SA_SIGINFO arguments are signo, siginfo*, ucontext*.
  movl 4(%esp), %eax
  cmpl ExpectedSignal, %eax
  jne .Lfault_handler_signo_bad
  movl 8(%esp), %esi
  movl 0(%esi), %eax
  cmpl ExpectedSignal, %eax
  jne .Lfault_handler_info_signo_bad
  movl ExpectedCode, %eax
  cmpl %eax, 8(%esi)
  jne .Lfault_handler_code_bad
  movl ExpectedAddress, %eax
  cmpl %eax, 12(%esi)
  jne .Lfault_handler_address_bad

  movl 12(%esp), %edx
  movl ExpectedTrap, %eax
  cmpl %eax, 68(%edx) # ucontext mcontext gregs[TRAPNO]
  jne .Lfault_handler_trap_bad
  movl ExpectedError, %eax
  cmpl %eax, 72(%edx) # ucontext mcontext gregs[ERR]
  jne .Lfault_handler_error_bad
  jmp .Lfault_handler_resume
.Lfault_handler_signo_bad:
  // Preserve the unexpected trap number in the exit code for diagnostics.
  movl 12(%esp), %edx
  movl 68(%edx), %eax
  movl %eax, FaultFailed
  jmp .Lfault_handler_resume
.Lfault_handler_info_signo_bad:
  movl $2, FaultFailed
  jmp .Lfault_handler_resume
.Lfault_handler_code_bad:
  movl $3, FaultFailed
  jmp .Lfault_handler_resume
.Lfault_handler_address_bad:
  movl $4, FaultFailed
  jmp .Lfault_handler_resume
.Lfault_handler_trap_bad:
  movl $5, FaultFailed
  jmp .Lfault_handler_resume
.Lfault_handler_error_bad:
  movl $6, FaultFailed
.Lfault_handler_resume:
  incl FaultSeen
  movl 12(%esp), %edx
  movl ResumeIP, %eax
  movl %eax, 76(%edx) # ucontext mcontext gregs[EIP]
  ret

.Lsignal_restorer:
  movl $SYS_rt_sigreturn, %eax
  int $0x80
  ud2

.section .data
.align 4
SegvAction:
  .long .Lfault_handler
  .long SA_SIGINFO_RESTORER
  .long .Lsignal_restorer
  .quad 0
BusAction:
  .long .Lfault_handler
  .long SA_SIGINFO_RESTORER
  .long .Lsignal_restorer
  .quad 0
FaultSeen:
  .long 0
FaultFailed:
  .long 0
ExpectedSignal:
  .long 0
ExpectedCode:
  .long 0
ExpectedTrap:
  .long 0
ExpectedError:
  .long 0
ExpectedAddress:
  .long 0
ResumeIP:
  .long 0
UserDesc:
  .long 0
  .long SegmentData
  .long 0x000fffff
  .long 0x11 # seg_32bit | limit_in_pages
UserDescModernEmpty:
  .long 0
  .long 0
  .long 0
  .long 0x28 # read_exec_only | seg_not_present
UserDescSecond:
  .long 1
  .long SegmentData
  .long 0x000fffff
  .long 0x11 # seg_32bit | limit_in_pages
UserDescSecondEmpty:
  .long 1
  .long 0
  .long 0
  .long 0x28 # read_exec_only | seg_not_present
UserDescSecondNotPresent:
  .long 1
  .long SegmentData
  .long 0x000fffff
  .long 0x31 # seg_32bit | limit_in_pages | seg_not_present
UserDescThird:
  .long 2
  .long SegmentData
  .long 0x000fffff
  .long 0x11 # seg_32bit | limit_in_pages
UserDescLegacyEmpty:
  .long 0
  .long 0
  .long 0
  .long 0
UserDescInvalidEntry:
  .long 8192
  .long 0x1000
  .long 0x000fffff
  .long 0x11
Readback:
  .space 16
DefaultRead:
  .space 16
SegmentData:
  .long 0x13579bdf
Success:
  .ascii "MODIFY_LDT_GS_OK\n"
SuccessEnd:

.section .note.GNU-stack,"",@progbits
