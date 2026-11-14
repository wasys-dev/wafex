# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function
_start:
  xor %ebp, %ebp                  # whether this process created its directory
  xor %r12d, %r12d                # whether the second page was unmapped
  xor %r13d, %r13d                # directory fd, initialized below
  xor %r15d, %r15d                # mapping base

  # Read AT_PAGESZ from the initial stack so the same fixture uses the guest
  # mapping unit under Wasm and the native host mapping unit when run directly.
  mov (%rsp), %rcx
  lea 8(%rsp,%rcx,8), %rsi        # argv NULL
  add $8, %rsi
.Lfind_env_end:
  cmpq $0, (%rsi)
  je .Lfind_auxv
  add $8, %rsi
  jmp .Lfind_env_end
.Lfind_auxv:
  add $8, %rsi
.Lfind_auxv_entry:
  mov (%rsi), %rax
  test %rax, %rax
  jz fail_auxv
  cmp $6, %rax                    # AT_PAGESZ
  je .Lgot_pagesz
  add $16, %rsi
  jmp .Lfind_auxv_entry
.Lgot_pagesz:
  mov 8(%rsi), %r14
  cmp $128, %r14
  jb fail_auxv
  cmp $0x3fffffff, %r14
  ja fail_auxv

  # Use a PID-specific directory so the fixture always sees just dot entries.
  mov $39, %eax                   # __NR_getpid
  syscall
  test %rax, %rax
  jle fail_mkdir
  lea test_directory+22(%rip), %rdi
  mov $10, %ecx
.Lformat_pid:
  xor %edx, %edx
  mov $10, %esi
  div %rsi
  add $'0', %dl
  dec %rdi
  mov %dl, (%rdi)
  loop .Lformat_pid

  mov $83, %eax                   # __NR_mkdir
  lea test_directory(%rip), %rdi
  mov $0700, %esi
  syscall
  test %rax, %rax
  js fail_mkdir
  mov $1, %ebp

  mov $2, %eax                    # __NR_open
  lea test_directory(%rip), %rdi
  mov $0x90000, %esi              # O_DIRECTORY | O_CLOEXEC
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_open
  mov %eax, %r13d

  mov $9, %eax                    # __NR_mmap
  xor %edi, %edi
  lea (%r14,%r14), %rsi
  mov $3, %edx                    # PROT_READ | PROT_WRITE
  mov $0x22, %r10d                # MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js fail_mmap
  mov %rax, %r15

  # Leave a mapped prefix and an actually unmapped tail. The requested count
  # spans both, while the two directory records fit wholly in the prefix.
  mov $11, %eax                   # __NR_munmap
  lea (%r15,%r14), %rdi
  mov %r14, %rsi
  syscall
  test %rax, %rax
  js fail_munmap_tail
  mov $1, %r12d

  mov $217, %eax                  # __NR_getdents64
  mov %r13d, %edi
  lea -128(%r15,%r14), %rsi
  lea (%r14,%r14), %edx
  syscall
  test %rax, %rax
  jle fail_short64
  cmp $128, %rax
  ja fail_short64

  mov $8, %eax                    # __NR_lseek(fd, 0, SEEK_SET)
  mov %r13d, %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_seek

  mov $78, %eax                   # __NR_getdents
  mov %r13d, %edi
  lea -128(%r15,%r14), %rsi
  lea (%r14,%r14), %edx
  syscall
  test %rax, %rax
  jle fail_short32
  cmp $48, %rax                  # exactly two 24-byte legacy records
  ja fail_short32
  jb fail_short32
  lea -128(%r15,%r14), %rsi
  cmpw $24, 16(%rsi)
  jne fail_bad32
  cmpw $24, 40(%rsi)
  jne fail_bad32
  cmpb $'.', 18(%rsi)
  jne fail_bad32
  cmpb $0, 19(%rsi)
  je .Llegacy_first_dot
  cmpb $'.', 19(%rsi)
  jne fail_bad32
  cmpb $0, 20(%rsi)
  jne fail_bad32
  cmpb $'.', 42(%rsi)
  jne fail_bad32
  cmpb $0, 43(%rsi)
  jne fail_bad32
  jmp .Llegacy_types
.Llegacy_first_dot:
  cmpb $'.', 42(%rsi)
  jne fail_bad32
  cmpb $'.', 43(%rsi)
  jne fail_bad32
  cmpb $0, 44(%rsi)
  jne fail_bad32
.Llegacy_types:
  cmpb $4, 23(%rsi)              # DT_DIR occupies the final record byte
  jne fail_bad32
  cmpb $4, 47(%rsi)
  jne fail_bad32

  # Both calls have drained the directory. EOF must win over an invalid output
  # pointer because Linux does not access the buffer when it has no records.
  mov $217, %eax
  mov %r13d, %edi
  mov $-1, %rsi
  mov $64, %edx
  syscall
  test %rax, %rax
  jne fail_eof64

  mov $78, %eax
  mov %r13d, %edi
  mov $-1, %rsi
  mov $64, %edx
  syscall
  test %rax, %rax
  jne fail_eof32

  # The invalid descriptor is checked before the output pointer.
  mov $217, %eax
  mov $-1, %edi
  mov $-1, %rsi
  mov $64, %edx
  syscall
  cmp $-9, %rax                   # -EBADF
  jne fail_badfd

  xor %ebx, %ebx
  jmp .Lcleanup

fail_auxv:
  mov $31, %ebx
  jmp .Lcleanup
fail_mkdir:
  mov $32, %ebx
  jmp .Lcleanup
fail_open:
  mov $33, %ebx
  jmp .Lcleanup
fail_mmap:
  mov $34, %ebx
  jmp .Lcleanup
fail_munmap_tail:
  mov $35, %ebx
  jmp .Lcleanup
fail_short64:
  mov $36, %ebx
  jmp .Lcleanup
fail_seek:
  mov $37, %ebx
  jmp .Lcleanup
fail_short32:
  mov %rax, short32_raw_return(%rip)
  mov $38, %ebx
  jmp .Lcleanup
fail_eof64:
  mov $39, %ebx
  jmp .Lcleanup
fail_eof32:
  mov $40, %ebx
  jmp .Lcleanup
fail_badfd:
  mov $41, %ebx
  jmp .Lcleanup
fail_bad32:
  mov $42, %ebx

.Lcleanup:
  test %r13d, %r13d
  jz .Lcleanup_mapping
  mov $3, %eax                    # __NR_close
  mov %r13d, %edi
  syscall
.Lcleanup_mapping:
  test %r15, %r15
  jz .Lcleanup_directory
  mov $11, %eax                   # __NR_munmap
  mov %r15, %rdi
  mov %r14, %rsi
  syscall
  test %r12d, %r12d
  jnz .Lcleanup_directory
  mov $11, %eax
  lea (%r15,%r14), %rdi
  mov %r14, %rsi
  syscall
.Lcleanup_directory:
  test %ebp, %ebp
  jz .Lexit
  mov $84, %eax                   # __NR_rmdir
  lea test_directory(%rip), %rdi
  syscall
.Lexit:
  test %ebx, %ebx
  jnz .Lreport_failure
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  xor %edi, %edi
  jmp .Lterminate
.Lreport_failure:
  mov $1, %eax                    # __NR_write
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  cmp $38, %ebx
  jne .Lreport_failure_code
  mov $1, %eax
  mov $2, %edi
  lea short32_raw_label(%rip), %rsi
  mov $short32_raw_label_end-short32_raw_label, %edx
  syscall
  mov short32_raw_return(%rip), %rax
  lea short32_raw_hex+16(%rip), %rdi
  mov $16, %ecx
.Lformat_short32_raw:
  mov %rax, %rdx
  and $15, %edx
  cmp $9, %edx
  jbe .Lshort32_raw_digit
  add $('a'-10), %dl
  jmp .Lshort32_raw_store
.Lshort32_raw_digit:
  add $'0', %dl
.Lshort32_raw_store:
  dec %rdi
  mov %dl, (%rdi)
  shr $4, %rax
  loop .Lformat_short32_raw
  mov $1, %eax
  mov $2, %edi
  lea short32_raw_hex(%rip), %rsi
  mov $17, %edx                 # 16 hex digits and newline
  syscall
.Lreport_failure_code:
  mov %ebx, %edi
.Lterminate:
  mov $60, %eax                   # __NR_exit
  syscall
  ud2
.size _start, .-_start

.section .rodata
.section .data
test_directory:
  .ascii "/tmp/fex-gd-"
  .space 10
  .byte 0
.section .rodata
success_message:
  .ascii "GETDENTS_BOUNDARY_OK\n"
success_message_end:
failure_message:
  .ascii "GETDENTS_BOUNDARY_FAIL\n"
failure_message_end:
short32_raw_label:
  .ascii "getdents32 raw return: 0x"
short32_raw_label_end:

.section .data
short32_raw_hex:
  .ascii "0000000000000000\n"
short32_raw_return:
  .quad 0
