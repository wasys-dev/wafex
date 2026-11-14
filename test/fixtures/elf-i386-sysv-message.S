// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none test/fixtures/elf-i386-sysv-message.S -o /tmp/elf-i386-sysv-message

.section .text
.globl _start
.type _start,@function
_start:
  // Create a private System V message queue.
  movl $399, %eax               // __NR_msgget
  xorl %ebx, %ebx               // IPC_PRIVATE
  movl $0x180, %ecx             // IPC_CREAT | 0600
  int $0x80
  testl %eax, %eax
  js .Lfail_msgget
  movl %eax, message_id

  // Exercise the legacy IPC_MSGSND multiplexor. The message ABI has a
  // four-byte signed mtype followed by payload bytes.
  movl $117, %eax               // __NR_ipc
  movl $11, %ebx                // OP_MSGSND, version 0
  movl message_id, %ecx
  movl $8, %edx                 // payload length
  movl $0x800, %esi             // IPC_NOWAIT
  movl $legacy_message, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  js .Lfail_legacy_send

  // Exercise the direct i386 msgsnd route.
  movl $400, %eax               // __NR_msgsnd
  movl message_id, %ebx
  movl $direct_message, %ecx
  movl $6, %edx
  movl $0x800, %esi             // IPC_NOWAIT
  int $0x80
  testl %eax, %eax
  js .Lfail_direct_send

  // Queue one more message for the versioned legacy receive form.
  movl $400, %eax               // __NR_msgsnd
  movl message_id, %ebx
  movl $versioned_message, %ecx
  movl $5, %edx
  movl $0x800, %esi             // IPC_NOWAIT
  int $0x80
  testl %eax, %eax
  js .Lfail_versioned_send

  // Version-zero IPC_MSGRCV reads compat_ipc_kludge {u32 msgp, s32 msgtyp}.
  // A negative type selects the lowest type not greater than its magnitude;
  // this also verifies that the 32-bit signed value is sign-extended.
  movl $117, %eax               // __NR_ipc
  movl $12, %ebx                // OP_MSGRCV, version 0
  movl message_id, %ecx
  movl $8, %edx
  movl $0x800, %esi             // IPC_NOWAIT
  movl $receive_direct, %edi
  movl $-5, %ebp
  movl %edi, kludge
  movl %ebp, kludge+4
  movl $kludge, %edi
  int $0x80
  cmpl $6, %eax
  jne .Lfail_legacy_receive
  cmpl $3, receive_direct
  jne .Lfail_legacy_type
  cmpl $0x74636564, receive_direct+4 // "dect"
  jne .Lfail_legacy_payload
  cmpw $0x216e, receive_direct+8    // "n!"
  jne .Lfail_legacy_payload

  // Direct msgrcv selects the remaining type 7 message.
  movl $401, %eax               // __NR_msgrcv
  movl message_id, %ebx
  movl $receive_legacy, %ecx
  movl $8, %edx
  movl $7, %esi
  movl $0x800, %edi             // IPC_NOWAIT
  int $0x80
  cmpl $8, %eax
  jne .Lfail_direct_receive
  cmpl $7, receive_legacy
  jne .Lfail_direct_type
  cmpl $0x62616c73, receive_legacy+4 // "slab"
  jne .Lfail_direct_payload
  cmpl $0x67656c2d, receive_legacy+8 // "-leg"
  jne .Lfail_direct_payload

  // The nonzero-version legacy form takes the message buffer directly and
  // the signed selector in the fifth argument.
  movl $117, %eax               // __NR_ipc
  movl $0x1000c, %ebx           // version 1 | OP_MSGRCV
  movl message_id, %ecx
  movl $8, %edx
  movl $0x800, %esi             // IPC_NOWAIT
  movl $receive_versioned, %edi
  movl $9, %ebp
  int $0x80
  cmpl $5, %eax
  jne .Lfail_versioned_receive
  cmpl $9, receive_versioned
  jne .Lfail_versioned_type
  cmpl $0x746e6576, receive_versioned+4 // "vent"
  jne .Lfail_versioned_payload

  // Remove the queue.
  movl $402, %eax               // __NR_msgctl
  movl message_id, %ebx
  xorl %ecx, %ecx               // IPC_RMID
  xorl %edx, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_remove
  movl $-1, message_id

  movl $4, %eax                 // write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write

  movl $1, %eax                 // exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_msgget:
  movl $11, %ebx
  jmp .Lexit_failure
.Lfail_legacy_send:
  movl $12, %ebx
  jmp .Lremove_then_fail
.Lfail_direct_send:
  movl $13, %ebx
  jmp .Lremove_then_fail
.Lfail_versioned_send:
  movl $25, %ebx
  jmp .Lremove_then_fail
.Lfail_legacy_receive:
  movl $14, %ebx
  jmp .Lremove_then_fail
.Lfail_legacy_type:
  movl $15, %ebx
  jmp .Lremove_then_fail
.Lfail_legacy_payload:
  movl $16, %ebx
  jmp .Lremove_then_fail
.Lfail_direct_receive:
  movl $17, %ebx
  jmp .Lremove_then_fail
.Lfail_direct_type:
  movl $18, %ebx
  jmp .Lremove_then_fail
.Lfail_direct_payload:
  movl $19, %ebx
  jmp .Lremove_then_fail
.Lfail_versioned_receive:
  movl $20, %ebx
  jmp .Lremove_then_fail
.Lfail_versioned_type:
  movl $21, %ebx
  jmp .Lremove_then_fail
.Lfail_versioned_payload:
  movl $22, %ebx
  jmp .Lremove_then_fail
.Lfail_remove:
  movl $23, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $24, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80
.Lremove_then_fail:
  pushl %ebx
  movl $402, %eax
  movl message_id, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  int $0x80
  popl %ebx
  jmp .Lexit_failure

.size _start, .-_start

.section .rodata
success:
  .ascii "I386_SYSV_MESSAGE_OK\n"
.set success_len, . - success

.section .data
.align 4
message_id:
  .long -1
legacy_message:
  .long 7
  .ascii "slab-leg"
direct_message:
  .long 3
  .ascii "dectn!"
versioned_message:
  .long 9
  .ascii "vent!"
receive_direct:
  .zero 16
receive_legacy:
  .zero 16
receive_versioned:
  .zero 16
kludge:
  .long 0, 0

.section .note.GNU-stack,"",@progbits
