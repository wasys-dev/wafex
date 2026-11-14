// SPDX-License-Identifier: MIT
// Verify i386 POP-segment success widths and fault-atomic stack/segment state.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-pop-segment-transaction.S \
//   -o /tmp/elf-i386-pop-segment-transaction
.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_munmap, 91
.equ SYS_modify_ldt, 123
.equ SYS_rt_sigaction, 174
.equ SYS_rt_sigreturn, 173
.equ SYS_sigaltstack, 186
.equ SYS_mmap2, 192
.equ SIGSEGV, 11
.equ SI_KERNEL, 0x80
.equ SEGV_ACCERR, 2
.equ SA_SIGINFO_RESTORER_ONSTACK, 0x0c000004
.equ EFAULT_TRAP, 14

.section .text
.globl _start
.type _start,@function
_start:
  // Save the initial DS selector so the test can use the LDT-backed DS
  // descriptor while continuing to access globals through flat SS.
  movw %ds, %ax
  movzwl %ax, %eax
  movl %eax, InitialDS

  // Install a SIGSEGV handler on a separate stack so a POP from an
  // inaccessible guest stack can still report its saved context.
  movl $SYS_rt_sigaction, %eax
  movl $SIGSEGV, %ebx
  movl $SegvAction, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail

  movl $SYS_sigaltstack, %eax
  movl $AltStack, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  // Reserve a readable range only as an address; PROT_NONE makes the POP
  // load fault while keeping the signal's si_addr deterministic.
  movl $SYS_mmap2, %eax
  xorl %ebx, %ebx
  movl $4096, %ecx
  xorl %edx, %edx
  movl $0x22, %esi                 // MAP_PRIVATE | MAP_ANONYMOUS
  movl $-1, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail
  movl %eax, FaultPage

  // Install a present LDT data descriptor with a distinctive base. A later
  // DS:0 load checks that a failed POP did not replace the cached descriptor.
  movl $SYS_modify_ldt, %eax
  movl $0x11, %ebx
  movl $UserDesc, %ecx
  movl $16, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail
  movw $7, %ax                     // LDT entry 0, RPL3
  movw %ax, %ds

  // A valid default-width POP DS consumes four bytes in i386 mode.
  movl %esp, %ebp
  pushl $7
  pop %ds
  cmpl %ebp, %esp
  jne .Lfail_width32
  movl %ds:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail_cache32

  // Operand-size override changes the POP DS stack advance to two bytes.
  movl %esp, %ebp
  pushw $7
  .byte 0x66, 0x1f                // popw %ds
  cmpl %ebp, %esp
  jne .Lfail_width16
  movl %ds:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail_cache16

  // A bad selector faults after the stack value was read. RSP and DS must
  // remain at their pre-instruction values, including the descriptor cache.
  movl $0, %ss:FaultSeen
  movl $0, %ss:FaultFailed
  movl $SIGSEGV, %ss:ExpectedSignal
  movl $SI_KERNEL, %ss:ExpectedCode
  movl $13, %ss:ExpectedTrap             // #GP
  movl $0x324, %ss:ExpectedError         // selector 0x327 without RPL bits
  movl $0, %ss:ExpectedAddress
  movl %esp, %ss:SafeESP
  movl $0, %ss:ResumeIP
  pushl $0x327                       // unallocated LDT index 100
  movl %esp, %ss:ExpectedSP
  movw %ds, %ax
  movzwl %ax, %eax
  movl %eax, %ss:ExpectedDS
  movl $.Lafter_bad_selector, %eax
  movl %eax, %ss:ResumeIP
  pop %ds
.Lafter_bad_selector:
  cmpl $1, %ss:FaultSeen
  jne .Lfail_bad_selector
  cmpl $0, %ss:FaultFailed
  jne .Lfail_bad_selector
  cmpl %ss:ExpectedSP, %esp
  jne .Lfail_bad_selector
  movw %ds, %ax
  movzwl %ax, %eax
  cmpl %ss:ExpectedDS, %eax
  jne .Lfail_bad_selector
  movl %ds:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail_bad_selector
  addl $4, %esp                    // discard the unpopped selector

  // Repeat with an operand-size override; the fault still leaves the old
  // two-byte stack slot and the old DS selector/cache intact.
  movl $0, %ss:FaultSeen
  movl $0, %ss:FaultFailed
  movl %esp, %ss:SafeESP
  pushw $0x327
  movl %esp, %ss:ExpectedSP
  movl $.Lafter_bad_selector16, %eax
  movl %eax, %ss:ResumeIP
  .byte 0x66, 0x1f                // popw %ds
.Lafter_bad_selector16:
  cmpl $1, %ss:FaultSeen
  jne .Lfail_bad_selector16
  cmpl $0, %ss:FaultFailed
  jne .Lfail_bad_selector16
  cmpl %ss:ExpectedSP, %esp
  jne .Lfail_bad_selector16
  movw %ds, %ax
  movzwl %ax, %eax
  cmpl %ss:ExpectedDS, %eax
  jne .Lfail_bad_selector16
  movl %ds:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail_bad_selector16
  addl $2, %esp

  // A stack-load fault must likewise preserve ESP and the loaded DS cache.
  // The handler resumes with ESP still pointing into the PROT_NONE page; the
  // first recovery instruction switches back to the saved safe stack.
  movl $0, %ss:FaultSeen
  movl $0, %ss:FaultFailed
  movl $SIGSEGV, %ss:ExpectedSignal
  movl $SEGV_ACCERR, %ss:ExpectedCode
  movl $EFAULT_TRAP, %ss:ExpectedTrap  // #PF
  movl $4, %ss:ExpectedError           // user read, not-present/protection
  movl %ss:FaultPage, %eax
  addl $64, %eax
  movl %eax, %ss:ExpectedAddress
  movl %esp, %ss:SafeESP
  movl %eax, %ss:ExpectedSP
  movl %eax, %esp
  movl $.Lafter_stack_fault, %eax
  movl %eax, %ss:ResumeIP
  pop %ds
.Lafter_stack_fault:
  movl %ss:SafeESP, %esp
  cmpl $1, %ss:FaultSeen
  jne .Lfail_stack_fault
  cmpl $0, %ss:FaultFailed
  jne .Lfail_stack_fault
  movw %ds, %ax
  movzwl %ax, %eax
  cmpl %ss:ExpectedDS, %eax
  jne .Lfail_stack_fault
  movl %ds:0, %eax
  cmpl $0x13579bdf, %eax
  jne .Lfail_stack_fault

  movw %ss:InitialDS, %ax
  movw %ax, %ds

  movl $SYS_munmap, %eax
  movl FaultPage, %ebx
  movl $4096, %ecx
  int $0x80
  testl %eax, %eax
  jne .Lfail

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $Success, %ecx
  movl $(SuccessEnd-Success), %edx
  int $0x80
  cmpl $(SuccessEnd-Success), %eax
  jne .Lfail
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80

.Lsegv_handler:
  // i386 SA_SIGINFO arguments are signo, siginfo*, ucontext*.
  movl 4(%esp), %eax
  cmpl %ss:ExpectedSignal, %eax
  jne .Lhandler_signo
  movl 8(%esp), %esi
  cmpl $SIGSEGV, %ss:0(%esi)
  jne .Lhandler_info_signo
  movl %ss:ExpectedCode, %eax
  cmpl %eax, %ss:8(%esi)
  jne .Lhandler_code
  movl %ss:ExpectedAddress, %eax
  cmpl %eax, %ss:12(%esi)
  jne .Lhandler_address

  movl 12(%esp), %edx
  movl %ss:ExpectedTrap, %eax
  cmpl %eax, %ss:68(%edx)          // ucontext gregs[TRAPNO]
  jne .Lhandler_trap
  movl %ss:ExpectedError, %eax
  cmpl %eax, %ss:72(%edx)          // ucontext gregs[ERR]
  jne .Lhandler_error
  movl %ss:ExpectedSP, %eax
  cmpl %eax, %ss:48(%edx)          // ucontext gregs[ESP]
  jne .Lhandler_stack
  movl %ss:ExpectedDS, %eax
  cmpl %eax, %ss:32(%edx)          // ucontext gregs[DS]
  jne .Lhandler_ds
  jmp .Lhandler_resume
.Lhandler_signo:      movl $1, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_info_signo: movl $2, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_code:       movl $3, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_address:    movl $4, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_trap:       movl $5, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_error:      movl $6, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_stack:      movl $7, %ss:FaultFailed; jmp .Lhandler_resume
.Lhandler_ds:          movl $8, %ss:FaultFailed
.Lhandler_resume:
  movl 12(%esp), %edx
  movl %ss:ResumeIP, %eax
  movl %eax, %ss:76(%edx)          // ucontext gregs[EIP]
  incl %ss:FaultSeen
  ret

.Lsignal_restorer:
  movl $SYS_rt_sigreturn, %eax
  int $0x80
  ud2

.Lfail_width32:        movl $11, %ebx; jmp .Lfail_exit
.Lfail_cache32:        movl $12, %ebx; jmp .Lfail_exit
.Lfail_width16:        movl $13, %ebx; jmp .Lfail_exit
.Lfail_cache16:        movl $14, %ebx; jmp .Lfail_exit
.Lfail_bad_selector:   movl $15, %ebx; jmp .Lfail_exit
.Lfail_bad_selector16: movl $16, %ebx; jmp .Lfail_exit
.Lfail_stack_fault:    movl $17, %ebx; jmp .Lfail_exit
.Lfail_exit:
  movl $SYS_exit, %eax
  int $0x80
.Lfail:
  movl $SYS_exit, %eax
  movl $1, %ebx
  int $0x80
.size _start, .-_start

.section .data
.align 4
SegvAction:
  .long .Lsegv_handler
  .long SA_SIGINFO_RESTORER_ONSTACK
  .long .Lsignal_restorer
  .quad 0
AltStack:
  .long AltStackMemory
  .long 0
  .long 16384
UserDesc:
  .long 0
  .long SegmentData
  .long 0x000fffff
  .long 0x11                       // seg_32bit | limit_in_pages
InitialDS:       .long 0
FaultSeen:       .long 0
FaultFailed:     .long 0
ExpectedSignal:  .long 0
ExpectedCode:    .long 0
ExpectedTrap:    .long 0
ExpectedError:   .long 0
ExpectedAddress: .long 0
ExpectedSP:      .long 0
ExpectedDS:      .long 0
ResumeIP:        .long 0
SafeESP:         .long 0
FaultPage:       .long 0
SegmentData:     .long 0x13579bdf
Success:
  .ascii "POP_SEGMENT_TRANSACTION_I386_OK\n"
SuccessEnd:

.section .bss
.align 16
AltStackMemory:
  .skip 16384

.section .note.GNU-stack,"",@progbits
