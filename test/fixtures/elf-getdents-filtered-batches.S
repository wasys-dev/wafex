// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-getdents-filtered-batches.S -o /tmp/elf-getdents-filtered-batches
// This exercises both x86 getdents ABIs through /proc/self/fd. Descriptors
// opened by the fixture sort after FEX's internal descriptors, so filtered
// one-record host batches must be skipped to find the final visible entry.

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_lseek, 8
.equ SYS_getdents, 78
.equ SYS_exit, 60
.equ SYS_openat, 257
.equ SYS_getdents64, 217
.equ AT_FDCWD, -100
.equ O_CLOEXEC, 0x80000
.equ O_DIRECTORY, 0x10000
.equ EXTRA_FDS, 32
.equ DENTS_BUFFER_SIZE, 32

.section .rodata
.Lproc_fd:
  .asciz "/proc/self/fd"
.Ldev_null:
  .asciz "/dev/null"
.Lsuccess:
  .ascii "GETDENTS_FILTERED_BATCH_OK\n"
.Lsuccess_end:
.Lfailure:
  .ascii "GETDENTS_FILTERED_BATCH_FAIL\n"
.Lfailure_end:

.section .text
.global _start
.type _start,@function
_start:
  cld
  mov $-1, %r12                    # directory fd
  lea .Lextra_fds(%rip), %r15
  movl $0, .Lextra_count(%rip)

  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Lproc_fd(%rip), %rsi
  mov $(O_DIRECTORY|O_CLOEXEC), %edx
  syscall
  test %rax, %rax
  js .Lfail_open_directory
  mov %eax, %r12d

  xor %r13d, %r13d
.Lopen_extra:
  cmp $EXTRA_FDS, %r13d
  jae .Lformat_last_fd
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %edi
  lea .Ldev_null(%rip), %rsi
  mov $O_CLOEXEC, %edx
  syscall
  test %rax, %rax
  js .Lfail_open_extra
  mov %eax, (%r15,%r13,4)
  mov %eax, .Llast_fd(%rip)
  incl .Lextra_count(%rip)
  inc %r13d
  jmp .Lopen_extra

.Lformat_last_fd:
  # Cache the final visible descriptor name in decimal for both parsers.
  mov .Llast_fd(%rip), %eax
  lea .Llast_name_end(%rip), %rdi
  movb $0, (%rdi)
  mov $10, %esi
.Lformat_digit:
  xor %edx, %edx
  div %esi
  dec %rdi
  add $'0', %dl
  mov %dl, (%rdi)
  test %eax, %eax
  jnz .Lformat_digit
  mov %rdi, .Llast_name_start(%rip)
  lea .Llast_name_end(%rip), %rax
  sub %rdi, %rax
  mov %eax, .Llast_name_length(%rip)

  # First drain getdents64. Count=32 fits each short proc-fd record alone.
  movl $0, .Lfound_last(%rip)
  movl $0, .Lattempts(%rip)
.Lread64:
  incl .Lattempts(%rip)
  cmpl $256, .Lattempts(%rip)
  ja .Lfail_limit64
  mov $SYS_getdents64, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $DENTS_BUFFER_SIZE, %edx
  syscall
  test %rax, %rax
  js .Lfail_getdents64
  jz .Lfail_eof64
  mov %rax, .Lraw_size(%rip)
  movq $0, .Loffset(%rip)
.Lparse64:
  mov .Loffset(%rip), %rax
  cmp .Lraw_size(%rip), %rax
  jae .Lnext64
  lea .Lbuffer(%rip), %rsi
  add %rax, %rsi
  movzwl 16(%rsi), %r14d
  cmp $20, %r14d
  jb .Lfail_record64
  mov .Lraw_size(%rip), %rax
  sub .Loffset(%rip), %rax
  cmp %rax, %r14
  ja .Lfail_record64

  lea 19(%rsi), %r9
  mov %r9, %rdi
  mov %r14d, %ecx
  sub $19, %ecx
  xor %eax, %eax
  repne scasb
  jne .Lfail_name64
  mov %rdi, %r10
  sub %r9, %r10
  dec %r10
  cmp .Llast_name_length(%rip), %r10d
  jne .Ladvance64
  mov %r9, %rsi
  mov .Llast_name_start(%rip), %rdi
  mov %r10d, %ecx
  repe cmpsb
  jne .Ladvance64
  movl $1, .Lfound_last(%rip)
  jmp .Lfound64

.Ladvance64:
  mov .Loffset(%rip), %rax
  add %r14, %rax
  mov %rax, .Loffset(%rip)
  jmp .Lparse64
.Lnext64:
  jmp .Lread64
.Lfound64:
  mov $SYS_lseek, %eax
  mov %r12d, %edi
  xor %esi, %esi
  xor %edx, %edx                  # SEEK_SET
  syscall
  test %rax, %rax
  js .Lfail_rewind

  # Repeat through the legacy x86 linux_dirent translation path.
  movl $0, .Lfound_last(%rip)
  movl $0, .Lattempts(%rip)
.Lread_legacy:
  incl .Lattempts(%rip)
  cmpl $256, .Lattempts(%rip)
  ja .Lfail_limit_legacy
  mov $SYS_getdents, %eax
  mov %r12d, %edi
  lea .Lbuffer(%rip), %rsi
  mov $DENTS_BUFFER_SIZE, %edx
  syscall
  test %rax, %rax
  js .Lfail_getdents_legacy
  jz .Lfail_eof_legacy
  mov %rax, .Lraw_size(%rip)
  movq $0, .Loffset(%rip)
.Lparse_legacy:
  mov .Loffset(%rip), %rax
  cmp .Lraw_size(%rip), %rax
  jae .Lnext_legacy
  lea .Lbuffer(%rip), %rsi
  add %rax, %rsi
  movzwl 16(%rsi), %r14d
  cmp $20, %r14d                  # name NUL plus trailing d_type
  jb .Lfail_record_legacy
  mov .Lraw_size(%rip), %rax
  sub .Loffset(%rip), %rax
  cmp %rax, %r14
  ja .Lfail_record_legacy

  lea 18(%rsi), %r9
  mov %r9, %rdi
  mov %r14d, %ecx
  sub $19, %ecx                  # exclude d_type at the final byte
  xor %eax, %eax
  repne scasb
  jne .Lfail_name_legacy
  mov %rdi, %r10
  sub %r9, %r10
  dec %r10
  cmp .Llast_name_length(%rip), %r10d
  jne .Ladvance_legacy
  mov %r9, %rsi
  mov .Llast_name_start(%rip), %rdi
  mov %r10d, %ecx
  repe cmpsb
  jne .Ladvance_legacy
  movl $1, .Lfound_last(%rip)
  jmp .Lsuccess_path

.Ladvance_legacy:
  mov .Loffset(%rip), %rax
  add %r14, %rax
  mov %rax, .Loffset(%rip)
  jmp .Lparse_legacy
.Lnext_legacy:
  jmp .Lread_legacy

.Lsuccess_path:
  mov $0, %ebx
  jmp .Lcleanup
.Lfail_open_directory:   mov $1, %ebx; jmp .Lcleanup
.Lfail_open_extra:       mov $2, %ebx; jmp .Lcleanup
.Lfail_limit64:          mov $3, %ebx; jmp .Lcleanup
.Lfail_getdents64:       mov $4, %ebx; jmp .Lcleanup
.Lfail_eof64:            mov $5, %ebx; jmp .Lcleanup
.Lfail_record64:         mov $6, %ebx; jmp .Lcleanup
.Lfail_name64:           mov $7, %ebx; jmp .Lcleanup
.Lfail_rewind:           mov $8, %ebx; jmp .Lcleanup
.Lfail_limit_legacy:     mov $9, %ebx; jmp .Lcleanup
.Lfail_getdents_legacy:  mov $10, %ebx; jmp .Lcleanup
.Lfail_eof_legacy:       mov $11, %ebx; jmp .Lcleanup
.Lfail_record_legacy:    mov $12, %ebx; jmp .Lcleanup
.Lfail_name_legacy:      mov $13, %ebx

.Lcleanup:
  cmp $-1, %r12
  je .Lcleanup_extras
  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
.Lcleanup_extras:
  lea .Lextra_fds(%rip), %r15
  movl $0, .Lclose_index(%rip)
.Lclose_extra_loop:
  mov .Lclose_index(%rip), %eax
  cmp .Lextra_count(%rip), %eax
  jae .Lreport
  mov (%r15,%rax,4), %edi
  mov $SYS_close, %eax
  syscall
  incl .Lclose_index(%rip)
  jmp .Lclose_extra_loop
.Lreport:
  test %ebx, %ebx
  jnz .Lreport_failure
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  xor %edi, %edi
  jmp .Lexit
.Lreport_failure:
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lfailure(%rip), %rsi
  mov $(.Lfailure_end-.Lfailure), %edx
  syscall
  mov %ebx, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .bss
.balign 8
.Lextra_fds:        .zero EXTRA_FDS*4
.Lextra_count:      .long 0
.Llast_fd:          .long 0
.Llast_name:        .zero 17
.Llast_name_end:
.Llast_name_start:  .quad 0
.Llast_name_length: .long 0
.Lfound_last:       .long 0
.Lattempts:         .long 0
.Lclose_index:      .long 0
.Lraw_size:         .quad 0
.Loffset:           .quad 0
.Lbuffer:           .zero 64
