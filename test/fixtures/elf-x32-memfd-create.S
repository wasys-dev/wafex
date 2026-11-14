# SPDX-License-Identifier: MIT
# Exercises the i386 memfd_create syscall with a 32-bit guest name pointer.
# Build with: clang-18 -m32 -nostdlib -static -Wl,-m,elf_i386 -Wl,-e,_start \
#   test/fixtures/elf-x32-memfd-create.S -o /tmp/elf-x32-memfd-create

.section .text
.global _start
.type _start,@function
_start:
  mov $356, %eax                    # memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING)
  mov $memfd_name, %ebx
  mov $3, %ecx
  int $0x80
  test %eax, %eax
  js fail_create
  mov %eax, memfd_fd

  mov $55, %eax                     # fcntl(fd, F_GETFD)
  mov memfd_fd, %ebx
  mov $1, %ecx
  xor %edx, %edx
  int $0x80
  test $1, %eax                     # FD_CLOEXEC must be retained
  jz fail_cloexec

  mov $55, %eax                     # fcntl(fd, F_GET_SEALS)
  mov memfd_fd, %ebx
  mov $1034, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax                   # ALLOW_SEALING starts with no seals
  jne fail_seals

  mov $4, %eax                      # write(fd, payload, 8)
  mov memfd_fd, %ebx
  mov $payload, %ecx
  mov $8, %edx
  int $0x80
  cmp $8, %eax
  jne fail_write

  mov $19, %eax                     # lseek(fd, 0, SEEK_SET)
  mov memfd_fd, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne fail_seek

  mov $3, %eax                      # read(fd, readback, 8)
  mov memfd_fd, %ebx
  mov $readback, %ecx
  mov $8, %edx
  int $0x80
  cmp $8, %eax
  jne fail_read
  mov payload, %eax
  cmp %eax, readback
  jne fail_contents
  mov payload+4, %eax
  cmp %eax, readback+4
  jne fail_contents

  mov $6, %eax                      # close(fd)
  mov memfd_fd, %ebx
  int $0x80
  test %eax, %eax
  js fail_close

  mov $356, %eax                    # an unterminated NAME_MAX-sized name is EINVAL
  mov $long_name, %ebx
  mov $2, %ecx
  int $0x80
  cmp $-22, %eax
  jne fail_long_name

  # Use a 64 KiB boundary, which is also a valid i386 page boundary on a
  # 4 KiB host. Unmap the second region so the name's next byte faults.
  mov $192, %eax                    # mmap2(NULL, 128 KiB, RW, PRIVATE|ANON, -1, 0)
  xor %ebx, %ebx
  mov $131072, %ecx
  mov $3, %edx
  mov $0x22, %esi
  mov $-1, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $-4095, %eax                   # Linux errors occupy the top unsigned range
  jae fail_map
  mov %eax, bad_name_map

  mov $91, %eax                     # munmap(second 64 KiB)
  mov bad_name_map, %ebx
  add $65536, %ebx
  mov $65536, %ecx
  int $0x80
  test %eax, %eax
  js fail_unmap

  mov bad_name_map, %ebx
  add $65535, %ebx
  movb $'x', (%ebx)
  mov $356, %eax                    # next byte is unmapped: expect EFAULT
  mov $2, %ecx
  int $0x80
  cmp $-14, %eax
  jne fail_bad_name

  mov $91, %eax                     # munmap(first 64 KiB)
  mov bad_name_map, %ebx
  mov $65536, %ecx
  int $0x80
  test %eax, %eax
  js fail_unmap_first

  mov $4, %eax                      # write success token
  mov $1, %ebx
  mov $success_token, %ecx
  mov $(success_token_end-success_token), %edx
  int $0x80
  cmp $(success_token_end-success_token), %eax
  jne fail_token
  mov $1, %eax                      # exit(7), the FEX fixture success status
  mov $7, %ebx
  int $0x80

fail_create:       mov $31, %ebx; jmp fail
fail_cloexec:      mov $32, %ebx; jmp fail
fail_seals:        mov $33, %ebx; jmp fail
fail_write:        mov $34, %ebx; jmp fail
fail_seek:         mov $35, %ebx; jmp fail
fail_read:         mov $36, %ebx; jmp fail
fail_contents:     mov $37, %ebx; jmp fail
fail_close:        mov $38, %ebx; jmp fail
fail_long_name:    mov $39, %ebx; jmp fail
fail_map:          mov $40, %ebx; jmp fail
fail_unmap:        mov $41, %ebx; jmp fail
fail_bad_name:     mov $42, %ebx; jmp fail
fail_unmap_first:  mov $43, %ebx; jmp fail
fail_token:        mov $44, %ebx
fail:
  mov $1, %eax
  int $0x80

.section .rodata
memfd_name:
  .asciz "x32-memfd-create"
payload:
  .ascii "mfd32-ok"
long_name:
  .fill 250, 1, 0x78
success_token:
  .ascii "X32_MEMFD_CREATE_OK\n"
success_token_end:

.section .data
.align 4
memfd_fd:
  .long -1
bad_name_map:
  .long 0

.section .bss
.align 4
readback:
  .skip 8
