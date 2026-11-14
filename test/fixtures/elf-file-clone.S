# SPDX-License-Identifier: MIT
# Build only for local development; execute under the isolated target VM on a
# filesystem that supports both file range cloning and deduplication.
#   clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#     -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-file-clone.S \
#     -o /tmp/elf-file-clone

.equ SYS_read, 0
.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_lseek, 8
.equ SYS_mmap, 9
.equ SYS_mprotect, 10
.equ SYS_munmap, 11
.equ SYS_getpid, 39
.equ SYS_exit, 60
.equ SYS_openat, 257
.equ SYS_unlinkat, 263
.equ SYS_ioctl, 16
.equ AT_FDCWD, -100
.equ O_RDWR_CREAT_EXCL_CLOEXEC, 0x800c2
.equ PROT_READ, 1
.equ PROT_WRITE, 2
.equ MAP_PRIVATE_ANONYMOUS, 0x22
.equ FICLONERANGE, 0x4020940d
.equ FIDEDUPERANGE, 0xc0189436
.equ EINVAL, 22
.equ ENOTTY, 25
.equ EXDEV, 18
.equ EOPNOTSUPP, 95

.section .rodata
.Lhex:
  .ascii "0123456789abcdef"
.Lpayload:
  .ascii "guest-file-clone-range"
.Lpayload_end:
.Lsuccess:
  .ascii "FILE_CLONE_OK\n"
.Lsuccess_end:
.Lunavailable:
  .ascii "FILE_CLONE_UNAVAILABLE\n"
.Lunavailable_end:

.section .data
.Lsource_path:
  .ascii "/tmp/fex-file-clone-source-"
.Lsource_pid:
  .ascii "00000000"
  .byte 0
.Ldestination_path:
  .ascii "/tmp/fex-file-clone-destination-"
.Ldestination_pid:
  .ascii "00000000"
  .byte 0

.section .bss
.balign 8
.Lclone_range:
  .zero 32
.Ldedupe_range:
  .zero 24 + (2 * 32)
.balign 8
.Lpartial_dedupe_range:
  .zero 24 + 32
.Lreadback:
  .zero (.Lpayload_end-.Lpayload)

.section .text
.global _start
.type _start,@function
_start:
  mov $-1, %r12d
  mov $-1, %r13d
  mov $-1, %r15

  # Make per-process temporary files and remove leftovers from interrupted
  # runs before creating them with O_EXCL.
  mov $SYS_getpid, %eax
  syscall
  test %rax, %rax
  js .Lfail_getpid
  mov %eax, %r8d
  lea .Lsource_pid(%rip), %rdi
  lea .Ldestination_pid(%rip), %rsi
  lea .Lhex(%rip), %r9
  mov $8, %ecx
.Lformat_pid:
  mov %r8d, %eax
  shr $28, %eax
  and $15, %eax
  movzbl (%r9,%rax), %edx
  mov %dl, (%rdi)
  mov %dl, (%rsi)
  inc %rdi
  inc %rsi
  shl $4, %r8d
  dec %ecx
  jnz .Lformat_pid

  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lsource_path(%rip), %rsi
  xor %edx, %edx
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldestination_path(%rip), %rsi
  xor %edx, %edx
  syscall

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lsource_path(%rip), %rsi
  mov $O_RDWR_CREAT_EXCL_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_source
  mov %eax, %r12d

  mov $SYS_write, %eax
  mov %r12d, %edi
  lea .Lpayload(%rip), %rsi
  mov $(.Lpayload_end-.Lpayload), %edx
  syscall
  cmp $(.Lpayload_end-.Lpayload), %rax
  jne .Lfail_write_source

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldestination_path(%rip), %rsi
  mov $O_RDWR_CREAT_EXCL_CLOEXEC, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js .Lfail_open_destination
  mov %eax, %r13d

  # FICLONERANGE has a fixed x86-64 32-byte argument. The data is cloned from
  # the source FD into the destination FD at offset zero.
  mov %r12, .Lclone_range(%rip)
  movq $0, .Lclone_range+8(%rip)
  movq $(.Lpayload_end-.Lpayload), .Lclone_range+16(%rip)
  movq $0, .Lclone_range+24(%rip)
  mov $SYS_ioctl, %eax
  mov %r13d, %edi
  mov $FICLONERANGE, %esi
  lea .Lclone_range(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lclone_error

  # Verify bytes through the destination FD, not merely ioctl success.
  mov $SYS_lseek, %eax
  mov %r13d, %edi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_seek
  mov $SYS_read, %eax
  mov %r13d, %edi
  lea .Lreadback(%rip), %rsi
  mov $(.Lpayload_end-.Lpayload), %edx
  syscall
  cmp $(.Lpayload_end-.Lpayload), %rax
  jne .Lfail_read
  lea .Lpayload(%rip), %rsi
  lea .Lreadback(%rip), %rdi
  mov $(.Lpayload_end-.Lpayload), %ecx
  repe cmpsb
  jne .Lfail_data

  # FIDEDUPERANGE reports each destination independently. The first entry
  # must deduplicate all bytes; the invalid second FD must be reported in its
  # own status while the ioctl itself succeeds.
  movq $0, .Ldedupe_range(%rip)
  movq $(.Lpayload_end-.Lpayload), .Ldedupe_range+8(%rip)
  movw $2, .Ldedupe_range+16(%rip)
  movw $0, .Ldedupe_range+18(%rip)
  movl $0, .Ldedupe_range+20(%rip)
  mov %r13, .Ldedupe_range+24(%rip)
  movq $0, .Ldedupe_range+32(%rip)
  movq $-1, .Ldedupe_range+56(%rip)
  movq $0, .Ldedupe_range+64(%rip)
  movq $-1, .Ldedupe_range+72(%rip)
  movl $0, .Ldedupe_range+80(%rip)
  movl $0, .Ldedupe_range+84(%rip)
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIDEDUPERANGE, %esi
  lea .Ldedupe_range(%rip), %rdx
  syscall
  test %rax, %rax
  js .Ldedupe_error
  cmpw $2, .Ldedupe_range+16(%rip)
  jne .Lfail_dedupe_count
  cmpq $(.Lpayload_end-.Lpayload), .Ldedupe_range+40(%rip)
  jne .Lfail_dedupe_bytes
  cmpl $0, .Ldedupe_range+48(%rip)
  jne .Lfail_dedupe_status
  cmpq $0, .Ldedupe_range+72(%rip)
  jne .Lfail_invalid_bytes
  cmpl $-9, .Ldedupe_range+80(%rip) # per-destination -EBADF
  jne .Lfail_invalid_status

  # Copy the dedupe result across a guest mapping boundary. The first 48
  # bytes (including bytes_deduped) remain writable; the status word is in a
  # read-only page. The helper must expose the valid prefix and return EFAULT.
  mov $SYS_mmap, %eax
  xor %edi, %edi
  mov $8192, %esi
  mov $(PROT_READ | PROT_WRITE), %edx
  mov $MAP_PRIVATE_ANONYMOUS, %r10d
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lfail_partial_mmap
  mov %rax, %r15

  movq $0, .Lpartial_dedupe_range(%rip)
  movq $(.Lpayload_end-.Lpayload), .Lpartial_dedupe_range+8(%rip)
  movw $1, .Lpartial_dedupe_range+16(%rip)
  movw $0, .Lpartial_dedupe_range+18(%rip)
  movl $0, .Lpartial_dedupe_range+20(%rip)
  mov %r13, .Lpartial_dedupe_range+24(%rip)
  movq $0, .Lpartial_dedupe_range+32(%rip)
  movq $-1, .Lpartial_dedupe_range+40(%rip)
  movl $0x12345678, .Lpartial_dedupe_range+48(%rip)
  movl $0, .Lpartial_dedupe_range+52(%rip)
  lea .Lpartial_dedupe_range(%rip), %rsi
  lea 4096-48(%r15), %rdi
  mov $56, %ecx
  rep movsb

  lea 4096(%r15), %rdi
  mov $4096, %esi
  mov $PROT_READ, %edx
  mov $SYS_mprotect, %eax
  syscall
  test %rax, %rax
  js .Lfail_partial_protect

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $FIDEDUPERANGE, %esi
  lea 4096-48(%r15), %rdx
  syscall
  cmp $-14, %rax # result copyout fault after the operation succeeds
  jne .Lfail_partial_result
  cmpq $(.Lpayload_end-.Lpayload), 4096-8(%r15)
  jne .Lfail_partial_bytes
  cmpl $0x12345678, 4096(%r15)
  jne .Lfail_partial_status

  xor %r14d, %r14d
  jmp .Lcleanup

.Lclone_error:
  cmp $-EOPNOTSUPP, %rax
  je .Lunavailable_exit
  cmp $-ENOTTY, %rax
  je .Lunavailable_exit
  cmp $-EXDEV, %rax
  je .Lunavailable_exit
  cmp $-EINVAL, %rax
  je .Lunavailable_exit
  mov $21, %r14d
  jmp .Lcleanup
.Ldedupe_error:
  cmp $-EOPNOTSUPP, %rax
  je .Lunavailable_exit
  cmp $-ENOTTY, %rax
  je .Lunavailable_exit
  cmp $-EXDEV, %rax
  je .Lunavailable_exit
  cmp $-EINVAL, %rax
  je .Lunavailable_exit
  mov $22, %r14d
  jmp .Lcleanup

.Lunavailable_exit:
  mov $1, %eax
  mov $1, %edi
  lea .Lunavailable(%rip), %rsi
  mov $(.Lunavailable_end-.Lunavailable), %edx
  syscall
  mov $77, %r14d
  jmp .Lcleanup

.Lfail_getpid:           mov $1, %r14d; jmp .Lexit
.Lfail_open_source:      mov $2, %r14d; jmp .Lcleanup
.Lfail_write_source:     mov $3, %r14d; jmp .Lcleanup
.Lfail_open_destination: mov $4, %r14d; jmp .Lcleanup
.Lfail_seek:             mov $5, %r14d; jmp .Lcleanup
.Lfail_read:             mov $6, %r14d; jmp .Lcleanup
.Lfail_data:             mov $7, %r14d; jmp .Lcleanup
.Lfail_dedupe_count:     mov $23, %r14d; jmp .Lcleanup
.Lfail_dedupe_bytes:     mov $24, %r14d; jmp .Lcleanup
.Lfail_dedupe_status:    mov $25, %r14d; jmp .Lcleanup
.Lfail_invalid_bytes:    mov $26, %r14d; jmp .Lcleanup
.Lfail_invalid_status:   mov $27, %r14d; jmp .Lcleanup
.Lfail_partial_mmap:     mov $28, %r14d; jmp .Lcleanup
.Lfail_partial_protect:  mov $29, %r14d; jmp .Lcleanup
.Lfail_partial_result:   mov $30, %r14d; jmp .Lcleanup
.Lfail_partial_bytes:    mov $31, %r14d; jmp .Lcleanup
.Lfail_partial_status:   mov $32, %r14d; jmp .Lcleanup

.Lcleanup:
  cmp $-1, %r15
  je .Lcleanup_destination
  mov $SYS_munmap, %eax
  mov %r15, %rdi
  mov $8192, %esi
  syscall
.Lcleanup_destination:
  test %r13d, %r13d
  js .Lcleanup_source
  mov $SYS_close, %eax
  mov %r13d, %edi
  syscall
.Lcleanup_source:
  test %r12d, %r12d
  js .Lcleanup_unlink
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lcleanup_unlink:
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Lsource_path(%rip), %rsi
  xor %edx, %edx
  syscall
  mov $SYS_unlinkat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldestination_path(%rip), %rsi
  xor %edx, %edx
  syscall
  test %r14d, %r14d
  jne .Lexit
  mov $1, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
.Lexit:
  mov $SYS_exit, %eax
  mov %r14d, %edi
  syscall

.section .note.GNU-stack,"",@progbits
