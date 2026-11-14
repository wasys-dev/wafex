// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-shm-control.S \
//   -o /tmp/elf-shm-control

.equ SYS_write, 1
.equ SYS_shmget, 29
.equ SYS_shmctl, 31
.equ SYS_exit, 60
.equ IPC_RMID, 0
.equ IPC_SET, 1
.equ IPC_STAT, 2
.equ IPC_INFO, 3
.equ IPC_CREAT, 0x200
.equ SHM_STAT, 13
.equ SHM_INFO, 14
.equ SHM_STAT_ANY, 15
.equ EFAULT, 14
.equ EINVAL, 22
.equ EACCES, 13

.section .rodata
.Lsuccess:
  .ascii "SHM_CONTROL_OK\n"
.Lsuccess_end:
.Lshmget_failure_prefix:
  .ascii "shmget raw RAX=0x"
.Lshmget_failure_prefix_end:
.Lnewline:
  .ascii "\n"

.section .data
.balign 4
.Lshmid:
  .long -1
.balign 8
.Lshmget_result:
  .quad 0

.section .bss
.balign 8
.Lshmid_ds:
  .skip 112
.Lshminfo64:
  .skip 72
.Lshm_info:
  .skip 48
.Lshmget_hex:
  .skip 16

.section .text
.global _start
.type _start,@function
_start:
  // Create a private segment owned by this process.
  mov $SYS_shmget, %eax
  xor %edi, %edi
  mov $4096, %esi
  mov $(IPC_CREAT|0600), %edx
  syscall
  test %rax, %rax
  js .Lfail_shmget
  mov %eax, .Lshmid(%rip)
  mov %eax, %r12d

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_STAT, %esi
  lea .Lshmid_ds(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_stat
  cmpq $4096, .Lshmid_ds+48(%rip)
  jne .Lfail_stat_size

  // Update only the permission mode; IPC_SET reads the full x86-64 object.
  movl $0640, .Lshmid_ds+20(%rip)
  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_SET, %esi
  lea .Lshmid_ds(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_set

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_STAT, %esi
  lea .Lshmid_ds(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_stat_after_set
  mov .Lshmid_ds+20(%rip), %eax
  and $0777, %eax
  cmp $0640, %eax
  jne .Lfail_mode

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_INFO, %esi
  lea .Lshminfo64(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_info
  cmpq $0, .Lshminfo64(%rip)
  je .Lfail_info_fields
  cmpq $0, .Lshminfo64+16(%rip)
  je .Lfail_info_fields

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $SHM_INFO, %esi
  lea .Lshm_info(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_shm_info
  cmpl $1, .Lshm_info(%rip)
  jl .Lfail_shm_info_fields

  // SHM_STAT commands take the slot index, while IPC_STAT takes the full id.
  // Linux's current IPCMNI index occupies the low 15 bits.
  mov %r12d, %edi
  and $0x7fff, %edi
  mov $SYS_shmctl, %eax
  mov $SHM_STAT, %esi
  lea .Lshmid_ds(%rip), %rdx
  syscall
  cmp %r12, %rax
  jne .Lfail_shm_stat

  mov %r12d, %edi
  and $0x7fff, %edi
  mov $SYS_shmctl, %eax
  mov $SHM_STAT_ANY, %esi
  lea .Lshmid_ds(%rip), %rdx
  syscall
  cmp %r12, %rax
  jne .Lfail_shm_stat_any

  // Linux rejects negative id/cmd before touching IPC_SET's buffer.
  mov $SYS_shmctl, %eax
  mov $-1, %edi
  mov $IPC_SET, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_negative_id_order

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_SET, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_set_fault

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_STAT, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_stat_fault

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_INFO, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_info_fault

  // Unknown nonnegative commands are kernel-validated without touching buf.
  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $0x7fffffff, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_unknown_command

  mov $SYS_shmctl, %eax
  mov %r12d, %edi
  mov $IPC_RMID, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  jne .Lfail_remove
  movl $-1, .Lshmid(%rip)

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_shmget:
  // Keep the exact signed kernel return value available in hex for target
  // diagnosis; the success path still requires shmget to succeed.
  mov %rax, .Lshmget_result(%rip)
  mov .Lshmget_result(%rip), %rax
  lea .Lshmget_hex+16(%rip), %rsi
  mov $16, %ecx
.Lformat_shmget_hex:
  mov %al, %dl
  and $0xf, %edx
  cmp $10, %edx
  jb .Lshmget_hex_digit
  add $('a' - 10), %dl
  jmp .Lstore_shmget_hex
.Lshmget_hex_digit:
  add $'0', %dl
.Lstore_shmget_hex:
  dec %rsi
  mov %dl, (%rsi)
  shr $4, %rax
  loop .Lformat_shmget_hex

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lshmget_failure_prefix(%rip), %rsi
  mov $(.Lshmget_failure_prefix_end-.Lshmget_failure_prefix), %edx
  syscall
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lshmget_hex(%rip), %rsi
  mov $16, %edx
  syscall
  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lnewline(%rip), %rsi
  mov $1, %edx
  syscall
  mov $1, %r15d
  jmp .Lcleanup
.Lfail_stat:             mov $2, %r15d; jmp .Lcleanup
.Lfail_stat_size:        mov $3, %r15d; jmp .Lcleanup
.Lfail_set:              mov $4, %r15d; jmp .Lcleanup
.Lfail_stat_after_set:   mov $5, %r15d; jmp .Lcleanup
.Lfail_mode:             mov $6, %r15d; jmp .Lcleanup
.Lfail_info:             mov $7, %r15d; jmp .Lcleanup
.Lfail_info_fields:      mov $8, %r15d; jmp .Lcleanup
.Lfail_shm_info:          mov $9, %r15d; jmp .Lcleanup
.Lfail_shm_info_fields:   mov $10, %r15d; jmp .Lcleanup
.Lfail_shm_stat:          mov $11, %r15d; jmp .Lcleanup
.Lfail_shm_stat_any:      mov $12, %r15d; jmp .Lcleanup
.Lfail_negative_id_order: mov $13, %r15d; jmp .Lcleanup
.Lfail_set_fault:         mov $14, %r15d; jmp .Lcleanup
.Lfail_stat_fault:        mov $15, %r15d; jmp .Lcleanup
.Lfail_info_fault:        mov $16, %r15d; jmp .Lcleanup
.Lfail_unknown_command:   mov $17, %r15d; jmp .Lcleanup
.Lfail_remove:            mov $18, %r15d; jmp .Lcleanup
.Lfail_write:             mov $19, %r15d
.Lcleanup:
  mov .Lshmid(%rip), %edi
  test %edi, %edi
  js .Lexit_failure
  mov $SYS_shmctl, %eax
  xor %esi, %esi
  xor %edx, %edx
  syscall
  movl $-1, .Lshmid(%rip)
.Lexit_failure:
  mov $SYS_exit, %eax
  mov %r15d, %edi
  syscall
  ud2
