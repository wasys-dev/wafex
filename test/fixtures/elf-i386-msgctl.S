# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-msgctl.S -o /tmp/elf-i386-msgctl.o
#            ld -m elf_i386 -static -e _start -o /tmp/elf-i386-msgctl /tmp/elf-i386-msgctl.o

.macro msgctl command, buffer
  movl $117, %eax               # __NR_ipc
  movl $14, %ebx                # OP_MSGCTL
  movl message_id, %ecx
  movl $\command, %edx
  xorl %esi, %esi
  movl $\buffer, %edi
  xorl %ebp, %ebp
  int $0x80
.endm

.section .text
.globl _start
.type _start,@function
_start:
  # IPC_PRIVATE queues are created without IPC_CREAT.
  movl $399, %eax               # __NR_msgget
  xorl %ebx, %ebx
  movl $0600, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_msgget
  movl %eax, message_id

  # The compat old layout is 56 bytes. Its queue limit is the u16 at offset 48.
  msgctl 2, stat32              # IPC_STAT, IPC_OLD
  testl %eax, %eax
  js .Lfail_stat32
  cmpw $0600, stat32+12
  jne .Lfail_stat32_mode
  cmpl $0, stat32+48
  jle .Lfail_stat32_qbytes
  cmpl $0, stat32+16            # unused msg_first stays zero
  jne .Lfail_stat32_reserved
  cmpl $0, stat32+36            # compat long-byte extension stays zero
  jne .Lfail_stat32_reserved

  # IPC_SET reads only ipc_perm (16B) and msg_qbytes (offset 48, u16).
  movw $0640, stat32+12
  movw $4096, stat32+48
  msgctl 1, stat32              # IPC_SET, IPC_OLD
  testl %eax, %eax
  js .Lfail_set32

  # Versioned status has 88B and split signed 64-bit timestamps.
  msgctl 0x102, stat64          # IPC_STAT | IPC_64
  testl %eax, %eax
  js .Lfail_stat64
  cmpw $0640, stat64+20
  jne .Lfail_stat64_mode
  cmpl $4096, stat64+68         # compat_ulong_t msg_qbytes
  jne .Lfail_stat64_qbytes
  cmpl $0, stat64+80            # reserved words are zeroed
  jne .Lfail_stat64_reserved
  cmpl $0, stat64+84
  jne .Lfail_stat64_reserved

  # Versioned IPC_SET reads permission (36B) then qbytes at offset 68.
  movw $0600, stat64+20
  movl $2048, stat64+68
  msgctl 0x101, stat64          # IPC_SET | IPC_64
  testl %eax, %eax
  js .Lfail_set64
  msgctl 0x102, stat64
  testl %eax, %eax
  js .Lfail_verify64
  cmpl $2048, stat64+68
  jne .Lfail_verify64_qbytes

  # IPC_INFO / MSG_INFO use the fixed 32-byte struct msginfo layout.
  msgctl 3, msg_info            # IPC_INFO, IPC_OLD
  testl %eax, %eax
  js .Lfail_info
  cmpl $0, msg_info+8           # msgmax must be positive
  jle .Lfail_info
  msgctl 0x103, msg_info        # IPC_INFO | IPC_64
  testl %eax, %eax
  js .Lfail_info64
  msgctl 12, msg_info           # MSG_INFO
  testl %eax, %eax
  js .Lfail_msg_info

  # Compat dispatch rejects negative IDs before touching the output pointer.
  movl $117, %eax
  movl $14, %ebx
  movl $-1, %ecx
  movl $2, %edx
  xorl %esi, %esi
  movl $0xfffffffc, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-22, %eax               # EINVAL
  jne .Lfail_negative_id

  # IPC_SET copies compat permission and qbytes before queue lookup.
  movl $117, %eax
  movl $14, %ebx
  movl $0x7fffffff, %ecx        # no such queue ID
  movl $1, %edx
  xorl %esi, %esi
  movl $0xfffffffc, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-14, %eax               # EFAULT precedes queue lookup
  jne .Lfail_bad_set

  # A valid status query reaches copyout and then reports EFAULT.
  msgctl 0x102, 0xfffffffc
  cmpl $-14, %eax
  jne .Lfail_bad_stat

  # Preserve unexpected command bits; remove only IPC_64 before host dispatch.
  msgctl 0x202, 0
  cmpl $-22, %eax               # EINVAL
  jne .Lfail_unknown

  # IPC_RMID never reads the supplied buffer.
  msgctl 0, 0xfffffffc
  testl %eax, %eax
  js .Lfail_remove
  movl $-1, message_id

  movl $4, %eax                 # write(1, token, token length)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write

  movl $1, %eax                 # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_msgget:              movl $11, fail_code; jmp .Lexit_failure
.Lfail_stat32:              movl $12, fail_code; jmp .Lcleanup
.Lfail_stat32_mode:         movl $13, fail_code; jmp .Lcleanup
.Lfail_stat32_qbytes:       movl $14, fail_code; jmp .Lcleanup
.Lfail_stat32_reserved:     movl $15, fail_code; jmp .Lcleanup
.Lfail_set32:               movl $16, fail_code; jmp .Lcleanup
.Lfail_stat64:              movl $17, fail_code; jmp .Lcleanup
.Lfail_stat64_mode:         movl $18, fail_code; jmp .Lcleanup
.Lfail_stat64_qbytes:       movl $19, fail_code; jmp .Lcleanup
.Lfail_stat64_reserved:     movl $20, fail_code; jmp .Lcleanup
.Lfail_set64:               movl $21, fail_code; jmp .Lcleanup
.Lfail_verify64:            movl $22, fail_code; jmp .Lcleanup
.Lfail_verify64_qbytes:     movl $23, fail_code; jmp .Lcleanup
.Lfail_info:                movl $24, fail_code; jmp .Lcleanup
.Lfail_info64:              movl $25, fail_code; jmp .Lcleanup
.Lfail_msg_info:            movl $26, fail_code; jmp .Lcleanup
.Lfail_negative_id:         movl $27, fail_code; jmp .Lcleanup
.Lfail_bad_set:             movl $28, fail_code; jmp .Lcleanup
.Lfail_bad_stat:            movl $29, fail_code; jmp .Lcleanup
.Lfail_unknown:             movl $30, fail_code; jmp .Lcleanup
.Lfail_remove:              movl $31, fail_code; jmp .Lcleanup
.Lfail_write:               movl $32, fail_code
.Lcleanup:
  movl message_id, %ebx
  cmpl $0, %ebx
  jl .Lexit_failure
  movl $117, %eax
  movl $14, %ebx
  movl message_id, %ecx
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
  .ascii "SYSV_MSGCTL32_OK\n"
.set success_len, . - success

.section .data
.align 4
message_id: .long -1
fail_code:  .long 33
stat32:     .zero 56
stat64:     .zero 88
msg_info:   .zero 32

.section .note.GNU-stack,"",@progbits
