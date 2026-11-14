# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-shm-attach.S -o /tmp/elf-i386-shm-attach.o
#            ld -m elf_i386 -static -e _start -o /tmp/elf-i386-shm-attach /tmp/elf-i386-shm-attach.o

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

  # Exercise the legacy ipc(2) SHMAT operation. The 32-bit guest address is
  # returned through the third argument, while syscall return must be zero.
  movl $117, %eax
  movl $21, %ebx                 # SHMAT
  movl shm_id, %ecx              # first: shmid
  xorl %edx, %edx                 # second: shmflg
  movl $shm_address, %esi        # third: user pointer for returned address
  xorl %edi, %edi                 # ptr: requested guest address
  xorl %ebp, %ebp                 # fifth
  int $0x80
  testl %eax, %eax
  jnz .Lfail_attach

  movl shm_address, %eax
  testl %eax, %eax
  jz .Lfail_address
  cmpl $0x10000, %eax
  jb .Lfail_address
  movl %eax, %edx
  addl $4095, %edx
  jc .Lfail_address
  movl $0x5a17c0de, (%eax)
  cmpl $0x5a17c0de, (%eax)
  jne .Lfail_contents

  # Detach with the direct syscall; IPC_RMID after detach cleans the segment.
  movl $398, %eax                 # __NR_shmdt
  movl shm_address, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_detach
  movl $0, shm_address

  movl $396, %eax                 # __NR_shmctl
  movl shm_id, %ebx
  xorl %ecx, %ecx                 # IPC_RMID
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_remove
  movl $-1, shm_id

  movl $4, %eax                   # write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_shmget:
  movl $11, fail_code
  jmp .Lcleanup
.Lfail_attach:
  movl $12, fail_code
  jmp .Lcleanup
.Lfail_address:
  movl $13, fail_code
  jmp .Lcleanup
.Lfail_contents:
  movl $14, fail_code
  jmp .Lcleanup
.Lfail_detach:
  movl $15, fail_code
  jmp .Lcleanup
.Lfail_remove:
  movl $16, fail_code

.Lcleanup:
  movl shm_address, %ebx
  testl %ebx, %ebx
  jz .Lcleanup_remove
  movl $398, %eax
  int $0x80
.Lcleanup_remove:
  movl shm_id, %ebx
  cmpl $0, %ebx
  jl .Lexit_failure
  movl $396, %eax
  xorl %ecx, %ecx
  xorl %edx, %edx
  int $0x80
.Lexit_failure:
  movl fail_code, %ebx
  movl $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "SYSV_SHM_X32_OK\n"
.set success_len, . - success

.section .data
.align 4
shm_id:
  .long -1
shm_address:
  .long 0
fail_code:
  .long 17

.section .note.GNU-stack,"",@progbits
