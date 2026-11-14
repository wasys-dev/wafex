# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start, @function
_start:
  # Keep the test self-contained: one writable page followed by a page that
  # becomes PROT_NONE, with a request crossing exactly at that boundary.
  mov $9, %eax                    # __NR_mmap
  xor %edi, %edi
  mov $8192, %esi
  mov $3, %edx                    # PROT_READ | PROT_WRITE
  mov $34, %r10d                  # MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lmmap_failed
  mov %rax, mapping(%rip)

  lea 4080(%rax), %rdi
  mov $16, %rcx
  mov $0xa5, %al
  rep stosb
  mov mapping(%rip), %rax
  lea 4096(%rax), %rdi
  mov $16, %rcx
  mov $0x5a, %al
  rep stosb

  mov $10, %eax                   # __NR_mprotect
  mov mapping(%rip), %rdi
  add $4096, %rdi
  mov $4096, %esi
  xor %edx, %edx                  # PROT_NONE
  syscall
  test %rax, %rax
  js .Lmprotect_failed

  # GRND_INSECURE avoids dependence on RNG initialization while still using
  # the real getrandom copyout path. The valid 16-byte prefix must be returned
  # as a short success when the following page faults.
  mov $318, %eax                  # __NR_getrandom
  mov mapping(%rip), %rdi
  add $4080, %rdi
  mov $32, %esi
  mov $4, %edx                    # GRND_INSECURE
  syscall
  cmp $16, %rax
  jne .Lgetrandom_failed

  mov $10, %eax                   # __NR_mprotect
  mov mapping(%rip), %rdi
  add $4096, %rdi
  mov $4096, %esi
  mov $3, %edx
  syscall
  test %rax, %rax
  js .Lmprotect_restore_failed

  # At least one random byte replaced the sentinel in the copied prefix.
  mov mapping(%rip), %rsi
  add $4080, %rsi
  mov $16, %ecx
.Lcheck_random_prefix:
  cmpb $0xa5, (%rsi)
  jne .Lrandom_prefix_changed
  inc %rsi
  loop .Lcheck_random_prefix
  jmp .Lprefix_unchanged

.Lrandom_prefix_changed:
  # The inaccessible-page portion must remain unchanged after it is made RW.
  mov mapping(%rip), %rsi
  add $4096, %rsi
  mov $16, %ecx
.Lcheck_inaccessible_tail:
  cmpb $0x5a, (%rsi)
  jne .Ltail_modified
  inc %rsi
  loop .Lcheck_inaccessible_tail

  mov $11, %eax                   # __NR_munmap
  mov mapping(%rip), %rdi
  mov $8192, %esi
  syscall
  test %rax, %rax
  js .Lmunmap_failed

  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  mov $60, %eax                   # __NR_exit
  mov $7, %edi
  syscall

.Lmmap_failed:           mov $11, %edi; jmp .Lcleanup
.Lmprotect_failed:       mov $12, %edi; jmp .Lcleanup
.Lgetrandom_failed:      mov $13, %edi; jmp .Lcleanup
.Lmprotect_restore_failed: mov $14, %edi; jmp .Lcleanup
.Lprefix_unchanged:      mov $15, %edi; jmp .Lcleanup
.Ltail_modified:         mov $16, %edi; jmp .Lcleanup
.Lmunmap_failed:         mov $17, %edi
.Lcleanup:
  mov %edi, exit_code(%rip)
  mov mapping(%rip), %rdi
  test %rdi, %rdi
  jz .Lexit_saved
  mov $11, %eax
  mov $8192, %esi
  syscall
.Lexit_saved:
  mov exit_code(%rip), %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .rodata
success_token:
  .ascii "GETRANDOM_PARTIAL_OK\n"
success_token_end:

.section .data
.align 8
mapping:   .quad 0
exit_code: .long 0

.section .note.GNU-stack,"",@progbits
