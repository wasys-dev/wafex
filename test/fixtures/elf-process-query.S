# SPDX-License-Identifier: MIT
# Read-only self process-prctl queries; this fixture does not change process
# or child state.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-process-query.S -o /tmp/elf-process-query && /tmp/elf-process-query
.section .text
.global _start
.type _start,@function
_start:
  mov $157, %eax                     # prctl(PR_GET_PDEATHSIG, &pdeath_signal)
  mov $2, %edi
  lea pdeath_signal(%rip), %rsi
  mov $0x1111, %edx                  # reserved arguments are ignored by this option
  mov $0x2222, %r10d
  mov $0x3333, %r8d
  syscall
  test %rax, %rax
  js fail_pdeath
  cmpl $0, pdeath_signal(%rip)
  jl fail_pdeath_value
  cmpl $64, pdeath_signal(%rip)
  ja fail_pdeath_value

  mov $157, %eax                     # prctl(PR_GET_CHILD_SUBREAPER, &value)
  mov $37, %edi
  lea subreaper(%rip), %rsi
  mov $0xaaaa, %edx
  mov $0xbbbb, %r10d
  mov $0xcccc, %r8d
  syscall
  test %rax, %rax
  js fail_subreaper
  cmpl $1, subreaper(%rip)
  ja fail_subreaper_value

  mov $157, %eax                     # Bad output pointers are reported by the kernel.
  mov $2, %edi
  mov $-1, %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-14, %rax
  jne fail_pdeath_fault

  mov $157, %eax
  mov $37, %edi
  mov $-1, %rsi
  xor %edx, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  syscall
  cmp $-14, %rax
  jne fail_subreaper_fault

  mov $1, %eax                       # write success token
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

fail_pdeath:             mov $31, %edi; jmp fail
fail_pdeath_value:       mov $32, %edi; jmp fail
fail_subreaper:          mov $33, %edi; jmp fail
fail_subreaper_value:    mov $34, %edi; jmp fail
fail_pdeath_fault:       mov $35, %edi; jmp fail
fail_subreaper_fault:    mov $36, %edi; jmp fail
fail_token:              mov $37, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
success_token:
  .ascii "PROCESS_QUERY_OK\n"
success_token_end:

.section .bss
.align 4
pdeath_signal:
  .long 0
subreaper:
  .long 0
