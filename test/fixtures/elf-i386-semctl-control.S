# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-semctl-control.S -o /tmp/elf-i386-semctl-control.o
#             ld -m elf_i386 -static --build-id=none /tmp/elf-i386-semctl-control.o -o /tmp/elf-i386-semctl-control
.section .text
.globl _start
.type _start,@function
_start:
  cld

  # semget(IPC_PRIVATE, 1, IPC_CREAT | 0600)
  movl $393, %eax
  xorl %ebx, %ebx
  movl $1, %ecx
  movl $0x380, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_semget
  movl %eax, semid

  # Direct semctl fourth argument is a raw word. SETVAL consumes its value.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $16, %edx                 # SETVAL
  movl $7, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_setval

  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $12, %edx                 # GETVAL
  xorl %esi, %esi
  int $0x80
  cmpl $7, %eax
  jne .Lfail_direct_getval

  # Direct GETALL/SETALL take the array address itself in the raw word.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $13, %edx                 # GETALL
  movl $values, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_getall
  cmpw $7, values
  jne .Lfail_direct_getall

  movw $9, values
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $17, %edx                 # SETALL
  movl $values, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_setall

  # Direct semctl always uses the IPC64 semid_ds wire, even without the flag.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $2, %edx                  # IPC_STAT
  movl $stat64, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_stat
  cmpl $1, stat64+52             # sem_nsems
  jne .Lfail_direct_stat

  # IPC_SET reads only the permission prefix and does not copy the struct back.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $1, %edx                  # IPC_SET
  movl $stat64, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_set

  # Direct IPC_INFO writes the 40-byte seminfo record.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $3, %edx                  # IPC_INFO
  movl $seminfo, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_info
  cmpl $0, seminfo+20            # semopm
  jle .Lfail_direct_info

  # The old multiplexor receives a pointer to a 32-bit union argument cell.
  # Without IPC_64, IPC_STAT copies the 44-byte old semid_ds wire layout.
  movl $old_stat, arg_cell
  movl $117, %eax
  movl $3, %ebx                  # SEMCTL
  movl semid, %ecx
  xorl %edx, %edx                 # semnum
  movl $2, %esi                  # IPC_STAT, IPC_OLD
  movl $arg_cell, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_legacy_old_stat
  cmpw $1, old_stat+40           # sem_nsems
  jne .Lfail_legacy_old_stat

  # With IPC_64, old semctl selects the 64-byte compat semid64_ds output.
  movl $stat64, arg_cell
  movl $117, %eax
  movl $3, %ebx                  # SEMCTL
  movl semid, %ecx
  xorl %edx, %edx
  movl $0x102, %esi              # IPC_STAT | IPC_64
  movl $arg_cell, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_legacy_ipc64_stat
  cmpl $1, stat64+52
  jne .Lfail_legacy_ipc64_stat

  # Legacy SETVAL proves the cell is dereferenced, then its value is scalar.
  movl $11, arg_cell
  movl $117, %eax
  movl $3, %ebx
  movl semid, %ecx
  xorl %edx, %edx
  movl $16, %esi                 # SETVAL
  movl $arg_cell, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_legacy_setval

  # Legacy GETALL uses the same cell but interprets its contents as array VA.
  movl $values, arg_cell
  movl $117, %eax
  movl $3, %ebx
  movl semid, %ecx
  xorl %edx, %edx
  movl $13, %esi                 # GETALL
  movl $arg_cell, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_legacy_getall
  cmpw $11, values
  jne .Lfail_legacy_getall

  # SETALL is write-authorized. The guest helper must still discover nsems
  # when IPC_STAT is denied, using IPC_INFO plus SEM_STAT_ANY slot enumeration.
  movw $0200, stat64+20          # owner write-only
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $1, %edx                  # IPC_SET
  movl $stat64, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_write_only_set

  movw $13, values
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $17, %edx                 # SETALL with no read permission
  movl $values, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_write_only_setall

  # Restore read permission through owner-authorized IPC_SET, then verify.
  movw $0600, stat64+20
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $1, %edx
  movl $stat64, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_restore_permissions

  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  movl $12, %edx                 # GETVAL
  xorl %esi, %esi
  int $0x80
  cmpl $13, %eax
  jne .Lfail_write_only_value

  # A null argument cell is rejected before semid lookup by old_semctl.
  movl $117, %eax
  movl $3, %ebx
  movl $-1, %ecx
  xorl %edx, %edx
  movl $2, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-22, %eax                 # -EINVAL, null cell precedes negative id
  jne .Lfail_legacy_null

  # Cleanup uses direct IPC_RMID with an ignored raw argument.
  movl $394, %eax
  movl semid, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_remove
  movl $-1, semid

  movl $4, %eax                   # write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write

  movl $1, %eax                   # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_semget:             movl $1, failure_code; jmp .Lfail
.Lfail_direct_setval:      movl $2, failure_code; jmp .Lfail
.Lfail_direct_getval:      movl $3, failure_code; jmp .Lfail
.Lfail_direct_getall:      movl $4, failure_code; jmp .Lfail
.Lfail_direct_setall:      movl $5, failure_code; jmp .Lfail
.Lfail_direct_stat:        movl $6, failure_code; jmp .Lfail
.Lfail_direct_set:         movl $7, failure_code; jmp .Lfail
.Lfail_direct_info:        movl $8, failure_code; jmp .Lfail
.Lfail_legacy_old_stat:    movl $9, failure_code; jmp .Lfail
.Lfail_legacy_ipc64_stat:  movl $10, failure_code; jmp .Lfail
.Lfail_legacy_setval:      movl $11, failure_code; jmp .Lfail
.Lfail_legacy_getall:      movl $12, failure_code; jmp .Lfail
.Lfail_legacy_null:        movl $13, failure_code; jmp .Lfail
.Lfail_remove:             movl $14, failure_code; jmp .Lfail
.Lfail_write:              movl $15, failure_code; jmp .Lfail
.Lfail_write_only_set:     movl $16, failure_code; jmp .Lfail
.Lfail_write_only_setall:  movl $17, failure_code; jmp .Lfail
.Lfail_restore_permissions:movl $18, failure_code; jmp .Lfail
.Lfail_write_only_value:   movl $19, failure_code; jmp .Lfail
.Lfail:
  movl semid, %ebx
  cmpl $0, %ebx
  jl .Lexit_failure
  movl $394, %eax
  xorl %ecx, %ecx
  xorl %edx, %edx
  xorl %esi, %esi
  int $0x80
.Lexit_failure:
  movl failure_code, %ebx
  movl $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
success:
  .ascii "SYSV_SEMCTL32_OK\n"
.set success_len, .-success

.section .data
.balign 4
semid:
  .long -1
failure_code:
  .long 0
arg_cell:
  .long 0
values:
  .short 0
  .short 0
old_stat:
  .zero 44
stat64:
  .zero 64
seminfo:
  .zero 40

.section .note.GNU-stack,"",@progbits
