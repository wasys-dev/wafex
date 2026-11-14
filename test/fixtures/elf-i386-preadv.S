// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-preadv.S -o /tmp/elf-i386-preadv
// Exercises 32-bit iovec and split 64-bit offsets for preadv/pwritev and v2.

.section .text
.global _start
.type _start,@function
_start:
  movl $20, %eax                    # getpid
  int $0x80
  movl %eax, %ecx
  leal file_pid+7, %edi
  movl $8, %edx
.Lpid_digits:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Lpid_decimal
  addl $('a'-10), %eax
  jmp .Lpid_store
.Lpid_decimal:
  addl $'0', %eax
.Lpid_store:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lpid_digits

  # O_LARGEFILE is needed for the >4GiB positioned I/O below.
  movl $5, %eax
  movl $file_path, %ebx
  movl $0x80c2, %ecx
  movl $0600, %edx
  int $0x80
  testl %eax, %eax
  js fail_open
  movl %eax, file_fd

  # pwritev at 4GiB+0x100. Its two iovecs use the packed 8-byte i386 layout.
  movl $334, %eax                   # __NR_pwritev
  movl file_fd, %ebx
  movl $write_iov, %ecx
  movl $2, %edx
  movl $0x100, %esi
  movl $1, %edi
  int $0x80
  cmpl $4, %eax
  jne fail_pwritev

  # Positioned I/O leaves the shared file offset unchanged.
  movl $19, %eax                    # lseek(fd, 0, SEEK_CUR)
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  int $0x80
  testl %eax, %eax
  jne fail_positioned_offset

  # preadv at the same split 64-bit offset returns both payload segments.
  movl $333, %eax                   # __NR_preadv
  movl file_fd, %ebx
  movl $read_iov, %ecx
  movl $2, %edx
  movl $0x100, %esi
  movl $1, %edi
  int $0x80
  cmpl $4, %eax
  jne fail_preadv
  cmpl $0x4241, read_first           # "AB"
  jne fail_data
  cmpl $0x4443, read_second          # "CD"
  jne fail_data

  # Reading the final two bytes is a partial vectored read: only the first
  # vector is filled and the second retains its sentinel.
  movl $0xaaaaaaaa, read_first
  movl $0xbbbbbbbb, read_second
  movl $333, %eax
  movl file_fd, %ebx
  movl $read_iov, %ecx
  movl $2, %edx
  movl $0x102, %esi
  movl $1, %edi
  int $0x80
  cmpl $2, %eax
  jne fail_partial
  cmpl $0xaaaa4443, read_first
  jne fail_partial
  cmpl $0xbbbbbbbb, read_second
  jne fail_partial

  # pwritev2 offset=-1 uses and advances the open-file-description position.
  movl $379, %eax                   # __NR_pwritev2
  movl file_fd, %ebx
  movl $single_write_iov, %ecx
  movl $1, %edx
  movl $-1, %esi
  movl $-1, %edi
  xorl %ebp, %ebp                   # flags=0
  int $0x80
  cmpl $1, %eax
  jne fail_pwritev2
  movl $19, %eax                    # position is now 1
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_v2_position

  # preadv2 offset=-1 reads from the current position and advances it.
  movl $19, %eax                    # seek back to zero
  movl file_fd, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  jne fail_v2_position
  movb $0, read_one
  movl $378, %eax                   # __NR_preadv2
  movl file_fd, %ebx
  movl $single_read_iov, %ecx
  movl $1, %edx
  movl $-1, %esi
  movl $-1, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $1, %eax
  jne fail_preadv2
  cmpb $'Z', read_one
  jne fail_preadv2_data
  movl $19, %eax                    # position is now 1
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_v2_position

  # Unknown RWF bits are rejected without advancing the file position.
  movl $379, %eax
  movl file_fd, %ebx
  movl $single_write_iov, %ecx
  movl $1, %edx
  movl $-1, %esi
  movl $-1, %edi
  movl $0x80000000, %ebp
  int $0x80
  cmpl $-95, %eax                   # -EOPNOTSUPP
  jne fail_v2_flags
  movl $19, %eax
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_v2_position

  movl $10, %eax                    # unlink(path)
  movl $file_path, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup
  movl $6, %eax                     # close(fd)
  movl file_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_cleanup

  movl $4, %eax                    # success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax
  movl $7, %ebx
  int $0x80

fail_open:             movl $1, %ebx; jmp fail_exit
fail_pwritev:          movl $2, %ebx; jmp fail_exit
fail_positioned_offset:movl $3, %ebx; jmp fail_exit
fail_preadv:           movl $4, %ebx; jmp fail_exit
fail_data:             movl $5, %ebx; jmp fail_exit
fail_partial:          movl $6, %ebx; jmp fail_exit
fail_pwritev2:         movl $7, %ebx; jmp fail_exit
fail_v2_position:      movl $8, %ebx; jmp fail_exit
fail_preadv2:          movl $9, %ebx; jmp fail_exit
fail_preadv2_data:     movl $10, %ebx; jmp fail_exit
fail_v2_flags:         movl $11, %ebx; jmp fail_exit
fail_cleanup:          movl $12, %ebx; jmp fail_exit
fail:                  movl $13, %ebx
fail_exit:
  movl $1, %eax
  int $0x80

.section .rodata
success: .ascii "I386_PREADV_OK\n"
.set success_len, . - success
payload_ab: .ascii "AB"
payload_cd: .ascii "CD"
payload_z: .ascii "Z"

.section .data
file_path: .ascii "/tmp/fex-i386-preadv-"
file_pid: .ascii "00000000"
          .byte 0
file_fd: .long 0
write_iov:
  .long payload_ab, 2
  .long payload_cd, 2
read_iov:
  .long read_first, 2
  .long read_second, 2
single_write_iov:
  .long payload_z, 1
single_read_iov:
  .long read_one, 1

.section .bss
.align 4
read_first: .space 4
read_second: .space 4
read_one: .space 1
