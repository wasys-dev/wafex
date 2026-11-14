// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-file-eof-bus.S -o /tmp/elf-file-eof-bus
.global _start
.type _start,@function

.section .data
.balign 8
signal_action:
  .quad 0
  .quad 0x04000004             // SA_RESTORER | SA_SIGINFO
  .quad 0
  .quad 0
file_descriptor:
  .quad 0
mapping_base:
  .quad 0
expected_fault_address:
  .quad 0
file_byte:
  .byte 'x'

.section .rodata
file_path:
  .asciz "/tmp/fex-file-eof-bus"
pass_token:
  .ascii "FILE_EOF_SIGBUS_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // This static PIE is entered without a dynamic loader, so initialize the
  // absolute signal-handler pointers with runtime-relative addresses.
  lea sigbus_handler(%rip), %rax
  mov %rax, signal_action(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, signal_action+16(%rip)

  // Create a nonempty file, then map two pages. Page one is file-backed;
  // page two is within the VMA but starts beyond EOF.
  mov $2, %eax                 // __NR_open
  lea file_path(%rip), %rdi
  mov $0x242, %esi             // O_CREAT | O_RDWR | O_TRUNC
  mov $0600, %edx
  syscall
  test %rax, %rax
  js .Lfail_open
  mov %rax, file_descriptor(%rip)

  mov $1, %eax                 // __NR_write
  mov file_descriptor(%rip), %edi
  lea file_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_write_file

  mov $13, %eax                // __NR_rt_sigaction
  mov $7, %edi                 // SIGBUS
  lea signal_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne .Lfail_sigaction

  mov $9, %eax                 // __NR_mmap
  xor %edi, %edi
  mov $0x2000, %esi
  mov $3, %edx                 // PROT_READ | PROT_WRITE
  mov $2, %r10d                // MAP_PRIVATE
  mov file_descriptor(%rip), %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_mmap
  mov %rax, mapping_base(%rip)
  lea 0x1000(%rax), %rcx
  mov %rcx, expected_fault_address(%rip)

  // This is a valid VMA access with valid permissions, but the selected page
  // has no file backing and must be delivered as SIGBUS/BUS_ADRERR.
  mov (%rcx), %al
  jmp .Lfail_missing_sigbus

sigbus_handler:
  cmp $7, %edi                 // signal number
  jne .Lhandler_fail
  cmpl $7, 0(%rsi)             // si_signo
  jne .Lhandler_fail
  cmpl $2, 8(%rsi)             // BUS_ADRERR
  jne .Lhandler_fail
  mov expected_fault_address(%rip), %rax
  cmp %rax, 16(%rsi)           // si_addr
  jne .Lhandler_fail

  mov $1, %eax                 // __NR_write
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lhandler_fail
  mov $60, %eax                // __NR_exit
  mov $7, %edi
  syscall
  ud2

.Lhandler_fail:
  mov $60, %eax
  mov $90, %edi
  syscall
  ud2

signal_restorer:
  mov $15, %eax                // __NR_rt_sigreturn
  syscall
  ud2

.Lfail_open:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_write_file:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_sigaction:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_mmap:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_missing_sigbus:
  mov $5, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
