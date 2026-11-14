# SPDX-License-Identifier: MIT
# Build with:
#   as --32 -o /tmp/elf-i386-block-zeroout.o test/fixtures/elf-i386-block-zeroout.S
#   ld -m elf_i386 -static -e _start -o /tmp/elf-i386-block-zeroout /tmp/elf-i386-block-zeroout.o
# Run with a fresh writable 4 MiB raw image attached as the first disk. The
# runner must use its writable-disk mode (without --snapshot-first-disk).

.section .text
.globl _start
.type _start,@function
_start:
  movl $5, %eax                  # open("/dev/vda", O_RDWR)
  movl $device_path, %ebx
  movl $2, %ecx
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_open
  movl %eax, device_fd

  # Seed a 128-byte region immediately before the target, one 512-byte
  # sector, and a 128-byte region immediately after it.
  movl $181, %eax                # pwrite64(fd, before, 128, 384)
  movl device_fd, %ebx
  movl $seed_before, %ecx
  movl $128, %edx
  movl $384, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $128, %eax
  jne .Lfail_seed_before

  movl $181, %eax                # pwrite64(fd, sector, 512, 512)
  movl device_fd, %ebx
  movl $seed_sector, %ecx
  movl $512, %edx
  movl $512, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $512, %eax
  jne .Lfail_seed_sector

  movl $181, %eax                # pwrite64(fd, after, 128, 1024)
  movl device_fd, %ebx
  movl $seed_after, %ecx
  movl $128, %edx
  movl $1024, %esi
  xorl %edi, %edi
  int $0x80
  cmpl $128, %eax
  jne .Lfail_seed_after

  movl device_fd, %ebx
  movl $0x127F, %ecx             # BLKZEROOUT [512, 1024)
  movl $zeroout_range, %edx
  movl $54, %eax                  # ioctl
  int $0x80
  testl %eax, %eax
  jne .Lfail_zeroout

  # Verify the final byte of the 128-byte region before the target, both
  # target-sector endpoints, and the first byte after the target.
  movl device_fd, %ebx
  movl $probe_byte, %ecx
  movl $1, %edx
  movl $511, %esi
  xorl %edi, %edi
  movl $180, %eax
  int $0x80
  cmpl $1, %eax
  jne .Lfail_pread_before
  cmpb $0xA5, probe_byte
  jne .Lfail_value_before

  movl device_fd, %ebx
  movl $probe_byte, %ecx
  movl $1, %edx
  movl $512, %esi
  xorl %edi, %edi
  movl $180, %eax
  int $0x80
  cmpl $1, %eax
  jne .Lfail_pread_start
  cmpb $0, probe_byte
  jne .Lfail_value_start

  movl device_fd, %ebx
  movl $probe_byte, %ecx
  movl $1, %edx
  movl $768, %esi
  xorl %edi, %edi
  movl $180, %eax
  int $0x80
  cmpl $1, %eax
  jne .Lfail_pread_middle
  cmpb $0, probe_byte
  jne .Lfail_value_middle

  movl device_fd, %ebx
  movl $probe_byte, %ecx
  movl $1, %edx
  movl $1023, %esi
  xorl %edi, %edi
  movl $180, %eax
  int $0x80
  cmpl $1, %eax
  jne .Lfail_pread_end
  cmpb $0, probe_byte
  jne .Lfail_value_end

  movl device_fd, %ebx
  movl $probe_byte, %ecx
  movl $1, %edx
  movl $1024, %esi
  xorl %edi, %edi
  movl $180, %eax
  int $0x80
  cmpl $1, %eax
  jne .Lfail_pread_after
  cmpb $0xA5, probe_byte
  jne .Lfail_value_after

  # BLKDISCARD is passed to the kernel unchanged. This fixture accepts the
  # kernel's documented unsupported-device result, but never treats it as
  # evidence for BLKZEROOUT (verified above by reading actual zero bytes).
  movl device_fd, %ebx
  movl $0x1277, %ecx             # BLKDISCARD [2048, 2560)
  movl $discard_range, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  je .Ldiscard_result_ok
  cmpl $-95, %eax                # -EOPNOTSUPP
  jne .Lfail_discard
.Ldiscard_result_ok:

  movl device_fd, %ebx
  movl $6, %eax                  # close
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $4, %eax                  # write success token
  movl $1, %ebx
  movl $success_message, %ecx
  movl $success_message_end-success_message, %edx
  int $0x80
  cmpl $success_message_end-success_message, %eax
  jne .Lfail_write

  movl $1, %eax                  # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_open: movl $40, %ebx; jmp .Lexit_failure
.Lfail_seed_before: movl $41, %ebx; jmp .Lexit_failure
.Lfail_seed_sector: movl $42, %ebx; jmp .Lexit_failure
.Lfail_seed_after: movl $43, %ebx; jmp .Lexit_failure
.Lfail_zeroout: movl $44, %ebx; jmp .Lexit_failure
.Lfail_pread_before: movl $45, %ebx; jmp .Lexit_failure
.Lfail_value_before: movl $46, %ebx; jmp .Lexit_failure
.Lfail_pread_start: movl $47, %ebx; jmp .Lexit_failure
.Lfail_value_start: movl $48, %ebx; jmp .Lexit_failure
.Lfail_pread_end: movl $49, %ebx; jmp .Lexit_failure
.Lfail_value_end: movl $50, %ebx; jmp .Lexit_failure
.Lfail_pread_after: movl $51, %ebx; jmp .Lexit_failure
.Lfail_value_after: movl $52, %ebx; jmp .Lexit_failure
.Lfail_discard: movl $53, %ebx; jmp .Lexit_failure
.Lfail_close: movl $54, %ebx; jmp .Lexit_failure
.Lfail_write: movl $55, %ebx; jmp .Lexit_failure
.Lfail_pread_middle: movl $56, %ebx; jmp .Lexit_failure
.Lfail_value_middle: movl $57, %ebx; jmp .Lexit_failure
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
device_path:
  .asciz "/dev/vda"
success_message:
  .ascii "BLOCK_ZEROOUT_RANGE_OK\n"
success_message_end:

.section .data
.align 8
device_fd:
  .long -1
probe_byte:
  .byte 0
.align 8
zeroout_range:
  .quad 512, 512
discard_range:
  .quad 2048, 512
seed_before:
  .fill 128, 1, 0xA5
seed_sector:
  .fill 512, 1, 0xA5
seed_after:
  .fill 128, 1, 0xA5
