// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-getdents.S \
//   -o /tmp/elf-i386-getdents
// Run only inside the isolated FEX VM.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_lseek, 19
.equ SYS_getdents, 141
.equ SYS_getdents64, 220
.equ O_DIRECTORY, 0x10000
.equ O_CLOEXEC, 0x80000
.equ DT_DIR, 4
.equ MAX_DTYPE, 14

.section .rodata
.Ldirectory:
  .asciz "."
.Lsuccess:
  .ascii "I386_GETDENTS_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  # Open the current directory. Both getdents syscalls below read this same
  # open-file description so the legacy record cookie can be used with lseek.
  mov $SYS_open, %eax
  lea .Ldirectory, %ebx
  mov $(O_DIRECTORY|O_CLOEXEC), %ecx
  xor %edx, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_open
  mov %eax, fd

  # The compat linux_dirent layout is {u32 ino,u32 off,u16 reclen,name...};
  # each record is four-byte aligned and stores d_type in its final byte.
  mov $SYS_getdents, %eax
  mov fd, %ebx
  lea legacy_buffer, %ecx
  mov $4096, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_legacy_getdents
  test %eax, %eax
  jz .Lfail_legacy_empty
  mov %eax, legacy_length

  movl $0, legacy_offset
  movl $0, legacy_dot_seen
  movl $0, legacy_dotdot_seen
.Llegacy_next:
  mov legacy_offset, %edi
  cmp legacy_length, %edi
  jae .Llegacy_done

  movzwl legacy_buffer+8(%edi), %ebp
  cmp $16, %ebp
  jb .Lfail_legacy_reclen
  test $3, %ebp
  jnz .Lfail_legacy_alignment
  mov %edi, %eax
  add %ebp, %eax
  cmp legacy_length, %eax
  ja .Lfail_legacy_bounds

  # Check that the NUL terminator occurs before the last-byte d_type field.
  mov $10, %ecx
  lea -1(%ebp), %edx
.Llegacy_name_scan:
  cmp %edx, %ecx
  jae .Lfail_legacy_name
  cmpb $0, legacy_buffer(%edi,%ecx)
  je .Llegacy_name_ok
  inc %ecx
  jmp .Llegacy_name_scan
.Llegacy_name_ok:
  movzbl legacy_buffer-1(%edi,%ebp), %eax
  cmp $MAX_DTYPE, %eax
  ja .Lfail_legacy_dtype
  cmpl $0, legacy_buffer(%edi)
  je .Lfail_legacy_inode

  # Record the first record's kernel cookie for a seekdir-style round trip.
  cmpl $0, legacy_offset
  jne .Llegacy_not_first
  mov legacy_buffer+4(%edi), %eax
  mov %eax, legacy_first_cookie
.Llegacy_not_first:

  cmpb $'.', legacy_buffer+10(%edi)
  jne .Llegacy_not_dot
  cmpb $0, legacy_buffer+11(%edi)
  jne .Llegacy_maybe_dotdot
  movzbl legacy_buffer-1(%edi,%ebp), %eax
  cmp $DT_DIR, %eax
  jne .Lfail_legacy_dot_type
  movl $1, legacy_dot_seen
  jmp .Llegacy_advance
.Llegacy_maybe_dotdot:
  cmpb $'.', legacy_buffer+11(%edi)
  jne .Llegacy_not_dot
  cmpb $0, legacy_buffer+12(%edi)
  jne .Llegacy_not_dot
  movzbl legacy_buffer-1(%edi,%ebp), %eax
  cmp $DT_DIR, %eax
  jne .Lfail_legacy_dotdot_type
  movl $1, legacy_dotdot_seen
  jmp .Llegacy_advance
.Llegacy_not_dot:
.Llegacy_advance:
  add %ebp, legacy_offset
  jmp .Llegacy_next

.Llegacy_done:
  cmpl $1, legacy_dot_seen
  jne .Lfail_legacy_dot
  cmpl $1, legacy_dotdot_seen
  jne .Lfail_legacy_dotdot

  # The first legacy cookie points at the next directory entry; seeking to it
  # should begin with ".." in this stable initial portion of the directory.
  mov $SYS_lseek, %eax
  mov fd, %ebx
  mov legacy_first_cookie, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_legacy_seek
  mov $SYS_getdents, %eax
  mov fd, %ebx
  lea seek_buffer, %ecx
  mov $256, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_legacy_seek_getdents
  test %eax, %eax
  jz .Lfail_legacy_seek_empty
  cmpw $16, seek_buffer+8
  jb .Lfail_legacy_seek_reclen
  cmpb $'.', seek_buffer+10
  jne .Lfail_legacy_seek_name
  cmpb $'.', seek_buffer+11
  jne .Lfail_legacy_seek_name
  cmpb $0, seek_buffer+12
  jne .Lfail_legacy_seek_name
  movzwl seek_buffer+8, %ecx
  movzbl seek_buffer-1(,%ecx), %eax
  cmp $DT_DIR, %eax
  jne .Lfail_legacy_seek_dtype

  # Reset and validate the x86 getdents64 record layout. Its d_off remains the
  # kernel's 64-bit cookie and d_type precedes the NUL-terminated name.
  mov $SYS_lseek, %eax
  mov fd, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_64_seek
  mov $SYS_getdents64, %eax
  mov fd, %ebx
  lea buffer64, %ecx
  mov $4096, %edx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_64_getdents
  test %eax, %eax
  jz .Lfail_64_empty
  mov %eax, length64

  movl $0, offset64
  movl $0, dot64_seen
  movl $0, dotdot64_seen
.L64_next:
  mov offset64, %edi
  cmp length64, %edi
  jae .L64_done
  movzwl buffer64+16(%edi), %ebp
  cmp $24, %ebp
  jb .Lfail_64_reclen
  test $7, %ebp
  jnz .Lfail_64_alignment
  mov %edi, %eax
  add %ebp, %eax
  cmp length64, %eax
  ja .Lfail_64_bounds
  movzbl buffer64+18(%edi), %eax
  cmp $MAX_DTYPE, %eax
  ja .Lfail_64_dtype

  # Scan the name to its NUL terminator, bounded by this record.
  mov $19, %ecx
.L64_name_scan:
  cmp %ebp, %ecx
  jae .Lfail_64_name
  cmpb $0, buffer64(%edi,%ecx)
  je .L64_name_ok
  inc %ecx
  jmp .L64_name_scan
.L64_name_ok:
  cmpb $'.', buffer64+19(%edi)
  jne .L64_advance
  cmpb $0, buffer64+20(%edi)
  jne .L64_maybe_dotdot
  cmpb $DT_DIR, buffer64+18(%edi)
  jne .Lfail_64_dot_type
  movl $1, dot64_seen
  jmp .L64_advance
.L64_maybe_dotdot:
  cmpb $'.', buffer64+20(%edi)
  jne .L64_advance
  cmpb $0, buffer64+21(%edi)
  jne .L64_advance
  cmpb $DT_DIR, buffer64+18(%edi)
  jne .Lfail_64_dotdot_type
  movl $1, dotdot64_seen
.L64_advance:
  add %ebp, offset64
  jmp .L64_next

.L64_done:
  cmpl $1, dot64_seen
  jne .Lfail_64_dot
  cmpl $1, dotdot64_seen
  jne .Lfail_64_dotdot

  mov $SYS_close, %eax
  mov fd, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_close

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_write
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_open:                  mov $11, %ebx; jmp .Lexit
.Lfail_legacy_getdents:       mov $12, %ebx; jmp .Lexit
.Lfail_legacy_empty:          mov $13, %ebx; jmp .Lexit
.Lfail_legacy_reclen:         mov $14, %ebx; jmp .Lexit
.Lfail_legacy_alignment:      mov $15, %ebx; jmp .Lexit
.Lfail_legacy_bounds:         mov $16, %ebx; jmp .Lexit
.Lfail_legacy_name:           mov $17, %ebx; jmp .Lexit
.Lfail_legacy_dtype:          mov $18, %ebx; jmp .Lexit
.Lfail_legacy_inode:          mov $19, %ebx; jmp .Lexit
.Lfail_legacy_dot_type:       mov $20, %ebx; jmp .Lexit
.Lfail_legacy_dotdot_type:    mov $21, %ebx; jmp .Lexit
.Lfail_legacy_dot:            mov $22, %ebx; jmp .Lexit
.Lfail_legacy_dotdot:         mov $23, %ebx; jmp .Lexit
.Lfail_legacy_seek:           mov $24, %ebx; jmp .Lexit
.Lfail_legacy_seek_getdents:  mov $25, %ebx; jmp .Lexit
.Lfail_legacy_seek_empty:     mov $26, %ebx; jmp .Lexit
.Lfail_legacy_seek_reclen:    mov $27, %ebx; jmp .Lexit
.Lfail_legacy_seek_name:      mov $28, %ebx; jmp .Lexit
.Lfail_legacy_seek_dtype:     mov $29, %ebx; jmp .Lexit
.Lfail_64_seek:               mov $30, %ebx; jmp .Lexit
.Lfail_64_getdents:           mov $31, %ebx; jmp .Lexit
.Lfail_64_empty:              mov $32, %ebx; jmp .Lexit
.Lfail_64_reclen:             mov $33, %ebx; jmp .Lexit
.Lfail_64_alignment:          mov $34, %ebx; jmp .Lexit
.Lfail_64_bounds:             mov $35, %ebx; jmp .Lexit
.Lfail_64_dtype:              mov $36, %ebx; jmp .Lexit
.Lfail_64_name:               mov $37, %ebx; jmp .Lexit
.Lfail_64_dot_type:           mov $38, %ebx; jmp .Lexit
.Lfail_64_dotdot_type:        mov $39, %ebx; jmp .Lexit
.Lfail_64_dot:                mov $40, %ebx; jmp .Lexit
.Lfail_64_dotdot:             mov $41, %ebx; jmp .Lexit
.Lfail_close:                 mov $42, %ebx; jmp .Lexit
.Lfail_write:                 mov $43, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .bss
.balign 8
fd: .skip 4
legacy_length: .skip 4
legacy_offset: .skip 4
legacy_first_cookie: .skip 4
legacy_dot_seen: .skip 4
legacy_dotdot_seen: .skip 4
length64: .skip 4
offset64: .skip 4
dot64_seen: .skip 4
dotdot64_seen: .skip 4
legacy_buffer: .skip 4096
seek_buffer: .skip 256
.balign 8
buffer64: .skip 4096

.section .note.GNU-stack,"",@progbits
