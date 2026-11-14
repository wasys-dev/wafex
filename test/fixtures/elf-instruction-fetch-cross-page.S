# SPDX-License-Identifier: MIT
# Build with: cc -nostdlib -static -no-pie -Wl,--build-id=none \
#   test/fixtures/elf-instruction-fetch-cross-page.S -o /tmp/elf-instruction-fetch-cross-page
.global _start
.type _start,@function

.equ SIGSEGV, 11
.equ SA_SIGINFO_RESTORER, 0x04000004
.equ RT_SIGACTION, 13
.equ RT_SIGRETURN, 15
.equ MMAP, 9
.equ MUNMAP, 11
.equ EXIT, 60
.equ WRITE, 1
.equ UCONTEXT_RIP, 168
.equ UCONTEXT_ERR, 192
.equ UCONTEXT_TRAPNO, 200
.equ UCONTEXT_CR2, 216

#ifndef FETCH_MAPPING_UNIT
#define FETCH_MAPPING_UNIT 4096
#endif
.equ PAGE_SIZE, FETCH_MAPPING_UNIT

.macro WRITE_TEXT label, length
  mov $WRITE, %eax
  mov $1, %edi
  lea \label(%rip), %rsi
  mov $\length, %edx
  syscall
.endm

.section .text
_start:
  lea sigsegv_handler(%rip), %rax
  mov %rax, sigsegv_action(%rip)
  movq $SA_SIGINFO_RESTORER, sigsegv_action+8(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, sigsegv_action+16(%rip)
  movq $0, sigsegv_action+24(%rip)

  mov $RT_SIGACTION, %rax
  mov $SIGSEGV, %rdi
  lea sigsegv_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10
  syscall
  test %rax, %rax
  js .Lfail_rt_sigaction

  # Allocate two pages so the second can be explicitly unmapped after code is
  # written into the last byte of the first page.
  mov $MMAP, %eax
  xor %edi, %edi
  mov $(2 * PAGE_SIZE), %esi
  mov $7, %edx                         # PROT_READ | PROT_WRITE | PROT_EXEC
  mov $0x22, %r10d                     # MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_mmap
  mov %rax, %r12

  # 0x0f is an opcode escape prefix. Its second byte is on the unmapped page,
  # so translation must fault at base+PAGE_SIZE while RIP remains base+4095.
  movb $0x0f, PAGE_SIZE-1(%r12)

  mov $MUNMAP, %eax
  lea PAGE_SIZE(%r12), %rdi
  mov $PAGE_SIZE, %esi
  syscall
  test %rax, %rax
  js .Lfail_munmap

  lea PAGE_SIZE-1(%r12), %r13
  lea PAGE_SIZE(%r12), %r14
  mov %r13, expected_rip(%rip)
  mov %r14, expected_fault_address(%rip)
  movl $1, stage(%rip)

  call *%r13
.Lrecover_fetch_fault:
  # CALL pushed its return address before target translation faulted.
  add $8, %rsp
  cmpl $1, handler_count(%rip)
  jne .Lfail_handler
  cmpl $0, handler_failed(%rip)
  jne .Lfail_handler

  mov $WRITE, %rax
  mov $1, %rdi
  lea success_token(%rip), %rsi
  mov $success_token_end-success_token, %rdx
  syscall
  mov $EXIT, %rax
  xor %rdi, %rdi
  syscall

.Lfail_rt_sigaction:
  lea fail_rt_sigaction(%rip), %rsi
  mov $fail_rt_sigaction_end-fail_rt_sigaction, %edx
  jmp .Lfail_syscall

.Lfail_mmap:
  lea fail_mmap(%rip), %rsi
  mov $fail_mmap_end-fail_mmap, %edx
  jmp .Lfail_syscall

.Lfail_munmap:
  lea fail_munmap(%rip), %rsi
  mov $fail_munmap_end-fail_munmap, %edx
  jmp .Lfail_syscall

.Lfail_syscall:
  mov %rax, diagnostic_value(%rip)
  mov $WRITE, %eax
  mov $1, %edi
  syscall
  mov diagnostic_value(%rip), %rax
  call write_hex64
  WRITE_TEXT newline, newline_end-newline
  jmp .Lexit_failure

.Lfail_handler:
  WRITE_TEXT fail_handler_signal, fail_handler_signal_end-fail_handler_signal
  mov observed_signal(%rip), %rax
  call write_hex64
  WRITE_TEXT fail_handler_code, fail_handler_code_end-fail_handler_code
  mov observed_code(%rip), %eax
  call write_hex64
  WRITE_TEXT fail_handler_addr, fail_handler_addr_end-fail_handler_addr
  mov observed_addr(%rip), %rax
  call write_hex64
  WRITE_TEXT fail_handler_cr2, fail_handler_cr2_end-fail_handler_cr2
  mov observed_cr2(%rip), %rax
  call write_hex64
  WRITE_TEXT fail_handler_rip, fail_handler_rip_end-fail_handler_rip
  mov observed_rip(%rip), %rax
  call write_hex64
  WRITE_TEXT fail_handler_trap, fail_handler_trap_end-fail_handler_trap
  mov observed_trap(%rip), %eax
  call write_hex64
  WRITE_TEXT fail_handler_err, fail_handler_err_end-fail_handler_err
  mov observed_err(%rip), %eax
  call write_hex64
  WRITE_TEXT fail_handler_count, fail_handler_count_end-fail_handler_count
  mov handler_count(%rip), %eax
  call write_hex64
  WRITE_TEXT fail_handler_expected, fail_handler_expected_end-fail_handler_expected
  mov expected_rip(%rip), %rax
  call write_hex64
  WRITE_TEXT fail_handler_expected_addr, fail_handler_expected_addr_end-fail_handler_expected_addr
  mov expected_fault_address(%rip), %rax
  call write_hex64
  WRITE_TEXT newline, newline_end-newline

.Lexit_failure:
  mov $EXIT, %rax
  mov $1, %rdi
  syscall

.type sigsegv_handler,@function
sigsegv_handler:
  incl handler_count(%rip)
  mov %edi, observed_signal(%rip)
  mov 8(%rsi), %eax
  mov %eax, observed_code(%rip)
  mov 16(%rsi), %rax
  mov %rax, observed_addr(%rip)
  mov UCONTEXT_CR2(%rdx), %rax
  mov %rax, observed_cr2(%rip)
  mov UCONTEXT_RIP(%rdx), %rax
  mov %rax, observed_rip(%rip)
  mov UCONTEXT_TRAPNO(%rdx), %eax
  mov %eax, observed_trap(%rip)
  mov UCONTEXT_ERR(%rdx), %eax
  mov %eax, observed_err(%rip)
  cmpl $SIGSEGV, %edi
  jne .Lhandler_bad
  cmpl $1, stage(%rip)
  jne .Lhandler_bad
  cmpl $1, 8(%rsi)                     # si_code == SEGV_MAPERR
  jne .Lhandler_bad
  mov expected_fault_address(%rip), %rax
  cmp %rax, 16(%rsi)                   # si_addr is first missing byte
  jne .Lhandler_bad
  cmp %rax, UCONTEXT_CR2(%rdx)
  jne .Lhandler_bad
  mov expected_rip(%rip), %rax
  cmp %rax, UCONTEXT_RIP(%rdx)         # RIP remains instruction start
  jne .Lhandler_bad
  cmpl $14, UCONTEXT_TRAPNO(%rdx)      # #PF
  jne .Lhandler_bad
  testl $16, UCONTEXT_ERR(%rdx)        # instruction-fetch fault
  jz .Lhandler_bad
  lea .Lrecover_fetch_fault(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret

.Lhandler_bad:
  movl $1, handler_failed(%rip)
  lea .Lrecover_fetch_fault(%rip), %rax
  mov %rax, UCONTEXT_RIP(%rdx)
  ret
.size sigsegv_handler, .-sigsegv_handler

.type signal_restorer,@function
signal_restorer:
  mov $RT_SIGRETURN, %rax
  syscall
  ud2
.size signal_restorer, .-signal_restorer

.type write_hex64,@function
write_hex64:
  mov %rax, %r8
  lea hex_digits(%rip), %r9
  lea hex_buffer+15(%rip), %rdi
  mov $16, %ecx
.Lwrite_hex64_loop:
  mov %r8, %rax
  and $0xf, %eax
  mov (%r9,%rax), %al
  mov %al, (%rdi)
  shr $4, %r8
  dec %rdi
  loop .Lwrite_hex64_loop
  mov $WRITE, %eax
  mov $1, %edi
  lea hex_buffer(%rip), %rsi
  mov $16, %edx
  syscall
  ret
.size write_hex64, .-write_hex64

.section .rodata
success_token:
  .ascii "FETCH_CROSS_PAGE_OK\n"
success_token_end:
fail_rt_sigaction:
  .ascii "FETCH_FAIL rt_sigaction errno=0x"
fail_rt_sigaction_end:
fail_mmap:
  .ascii "FETCH_FAIL mmap errno=0x"
fail_mmap_end:
fail_munmap:
  .ascii "FETCH_FAIL munmap errno=0x"
fail_munmap_end:
fail_handler_signal:
  .ascii "FETCH_FAIL handler sig=0x"
fail_handler_signal_end:
fail_handler_code:
  .ascii " code=0x"
fail_handler_code_end:
fail_handler_addr:
  .ascii " addr=0x"
fail_handler_addr_end:
fail_handler_cr2:
  .ascii " cr2=0x"
fail_handler_cr2_end:
fail_handler_rip:
  .ascii " rip=0x"
fail_handler_rip_end:
fail_handler_trap:
  .ascii " trap=0x"
fail_handler_trap_end:
fail_handler_err:
  .ascii " err=0x"
fail_handler_err_end:
fail_handler_count:
  .ascii " count=0x"
fail_handler_count_end:
fail_handler_expected:
  .ascii " expected_rip=0x"
fail_handler_expected_end:
fail_handler_expected_addr:
  .ascii " expected_addr=0x"
fail_handler_expected_addr_end:
newline:
  .ascii "\n"
newline_end:
hex_digits:
  .ascii "0123456789abcdef"

.section .data
.balign 8
sigsegv_action:
  .zero 32
expected_rip:
  .quad 0
expected_fault_address:
  .quad 0
stage:
  .long 0
handler_count:
  .long 0
handler_failed:
  .long 0
observed_signal:
  .quad 0
observed_code:
  .quad 0
observed_addr:
  .quad 0
observed_cr2:
  .quad 0
observed_rip:
  .quad 0
observed_trap:
  .quad 0
observed_err:
  .quad 0
diagnostic_value:
  .quad 0

.section .bss
.balign 16
hex_buffer:
  .zero 16

.section .note.GNU-stack,"",@progbits
