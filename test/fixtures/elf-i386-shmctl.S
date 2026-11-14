# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-shmctl.S -o /tmp/elf-i386-shmctl.o
#            ld -m elf_i386 -static -e _start -o /tmp/elf-i386-shmctl /tmp/elf-i386-shmctl.o

.section .text
.globl _start
.type _start,@function
_start:
  # shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600)
  movl $395, %eax
  xorl %ebx, %ebx
  movl $4096, %ecx
  movl $0x380, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_shmget
  movl %eax, shm_id

  # IPC_STAT using the old 48-byte x86 compat shmid_ds layout.
  movl $117, %eax
  movl $24, %ebx                 # OP_SHMCTL
  movl shm_id, %ecx
  movl $2, %edx                  # IPC_STAT, no IPC_64
  xorl %esi, %esi
  movl $shm_stat32, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_stat32
  cmpl $4096, shm_stat32+16
  jne .Lfail_stat32_size

  # IPC_SET reads only the leading compat ipc_perm. Change 0600 to 0640.
  movw $0x1a0, shm_stat32+12
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $1, %edx                  # IPC_SET, no IPC_64
  xorl %esi, %esi
  movl $shm_stat32, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_set32

  # IPC_STAT with IPC_64 uses the 84-byte compat layout and split time fields.
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $0x102, %edx
  xorl %esi, %esi
  movl $shm_stat64, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_stat64
  cmpl $4096, shm_stat64+36
  jne .Lfail_stat64_size
  cmpw $0x1a0, shm_stat64+20
  jne .Lfail_stat64_mode

  # Exercise IPC_64 IPC_SET too, restoring the original mode.
  movw $0x180, shm_stat64+20
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $0x101, %edx
  xorl %esi, %esi
  movl $shm_stat64, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_set64

  # Both IPC_INFO layouts and SHM_INFO use owned 32-bit wire records.
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $3, %edx                  # IPC_INFO, old 20-byte shminfo
  xorl %esi, %esi
  movl $shm_info32, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_info32

  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $0x103, %edx              # IPC_INFO | IPC_64, 36-byte shminfo
  xorl %esi, %esi
  movl $shm_info64, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_info64

  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $14, %edx                 # SHM_INFO is always the 24-byte layout
  xorl %esi, %esi
  movl $shm_usage, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_usage

  # Copyout to an invalid 32-bit guest address must fail after the real query.
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $0x102, %edx
  xorl %esi, %esi
  movl $0xfffffffc, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-14, %eax                 # EFAULT
  jne .Lfail_bad_output

  # Only IPC_64 is version metadata; preserve any other command bits so the
  # kernel rejects this unknown operation instead of turning it into IPC_STAT.
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  movl $0x202, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-22, %eax                 # EINVAL
  jne .Lfail_bad_command

  # IPC_RMID removes the now-detached test segment.
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  xorl %edx, %edx                 # IPC_RMID
  xorl %esi, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_remove
  movl $-1, shm_id

  movl $4, %eax                   # write success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_shmget:       movl $11, fail_code; jmp .Lcleanup
.Lfail_stat32:       movl $12, fail_code; jmp .Lcleanup
.Lfail_stat32_size:  movl $13, fail_code; jmp .Lcleanup
.Lfail_set32:        movl $14, fail_code; jmp .Lcleanup
.Lfail_stat64:       movl $15, fail_code; jmp .Lcleanup
.Lfail_stat64_size:  movl $16, fail_code; jmp .Lcleanup
.Lfail_stat64_mode:  movl $17, fail_code; jmp .Lcleanup
.Lfail_set64:        movl $18, fail_code; jmp .Lcleanup
.Lfail_info32:       movl $19, fail_code; jmp .Lcleanup
.Lfail_info64:       movl $20, fail_code; jmp .Lcleanup
.Lfail_usage:        movl $21, fail_code; jmp .Lcleanup
.Lfail_bad_output:   movl $22, fail_code; jmp .Lcleanup
.Lfail_bad_command:  movl $23, fail_code; jmp .Lcleanup
.Lfail_remove:       movl $24, fail_code
.Lcleanup:
  movl shm_id, %ebx
  cmpl $0, %ebx
  jl .Lexit_failure
  movl $117, %eax
  movl $24, %ebx
  movl shm_id, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
.Lexit_failure:
  movl fail_code, %ebx
  movl $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "SYSV_SHMCTL32_OK\n"
.set success_len, . - success

.section .data
.align 4
shm_id:      .long -1
fail_code:   .long 25
shm_stat32:  .zero 48
shm_stat64:  .zero 84
shm_info32:  .zero 20
shm_info64:  .zero 36
shm_usage:   .zero 24

.section .note.GNU-stack,"",@progbits
