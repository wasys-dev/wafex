// SPDX-License-Identifier: MIT
// Build as a freestanding i386 ELF with:
//   gcc -m32 -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
//     -Wl,-e,_start -Wl,--build-id=none test/fixtures/elf-i386-sysv-direct-control.c \
//     -o /tmp/elf-i386-sysv-direct-control

#include <stddef.h>

typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;

static i32 message_id = -1;
static i32 shared_id = -1;

struct compat_ipc_perm64 {
  u32 key;
  u32 uid;
  u32 gid;
  u32 cuid;
  u32 cgid;
  u16 mode;
  u16 pad1;
  u16 sequence;
  u16 pad2;
  u32 unused[2];
};

struct compat_msqid_ds64 {
  struct compat_ipc_perm64 permission;
  u32 send_time;
  u32 send_time_high;
  u32 receive_time;
  u32 receive_time_high;
  u32 change_time;
  u32 change_time_high;
  u32 current_bytes;
  u32 message_count;
  u32 queue_bytes;
  u32 last_send_pid;
  u32 last_receive_pid;
  u32 unused[2];
};

struct compat_shmid_ds64 {
  struct compat_ipc_perm64 permission;
  u32 segment_size;
  u32 attach_time;
  u32 attach_time_high;
  u32 detach_time;
  u32 detach_time_high;
  u32 change_time;
  u32 change_time_high;
  i32 creator_pid;
  i32 last_pid;
  u32 attach_count;
  u32 unused[2];
};

typedef char assert_msqid_size[(sizeof(struct compat_msqid_ds64) == 88) ? 1 : -1];
typedef char assert_shmid_size[(sizeof(struct compat_shmid_ds64) == 84) ? 1 : -1];
typedef char assert_msqid_queue_bytes[(offsetof(struct compat_msqid_ds64, queue_bytes) == 68) ? 1 : -1];
typedef char assert_shmid_segment_size[(offsetof(struct compat_shmid_ds64, segment_size) == 36) ? 1 : -1];

static inline i32 syscall3(i32 number, i32 arg1, i32 arg2, i32 arg3) {
  i32 result;
  __asm__ volatile("int $0x80"
                   : "=a"(result)
                   : "0"(number), "b"(arg1), "c"(arg2), "d"(arg3)
                   : "memory", "cc");
  return result;
}

static inline i32 syscall1(i32 number, i32 arg1) {
  i32 result;
  __asm__ volatile("int $0x80"
                   : "=a"(result)
                   : "0"(number), "b"(arg1)
                   : "memory", "cc");
  return result;
}

static void write_text(const char* text, u32 length) {
  (void)syscall3(4, 1, (i32)text, (i32)length);
}

__attribute__((noreturn)) static void fail(u32 stage) {
  static const char message[] = "I386_SYSV_DIRECT_CONTROL_FAIL\n";
  if (message_id >= 0) {
    (void)syscall3(402, message_id, 0, 0); // IPC_RMID
  }
  if (shared_id >= 0) {
    (void)syscall3(396, shared_id, 0, 0); // IPC_RMID
  }
  write_text(message, sizeof(message) - 1);
  (void)syscall1(1, (i32)(100 + stage));
  __builtin_unreachable();
}

static void fill_bytes(void* buffer, u32 length, u32 value) {
  unsigned char* bytes = (unsigned char*)buffer;
  for (u32 i = 0; i < length; ++i) {
    bytes[i] = (unsigned char)value;
  }
}

__attribute__((noreturn)) void _start(void) {
  // msgget(IPC_PRIVATE, 0600), then exercise the direct compat msgctl entry.
  message_id = syscall3(399, 0, 0600, 0);
  if (message_id < 0) {
    fail(1);
  }

  struct compat_msqid_ds64 message_info;
  fill_bytes(&message_info, sizeof(message_info), 0xA5);
  if (syscall3(402, message_id, 2, (i32)&message_info) != 0) { // IPC_STAT
    fail(2);
  }
  if ((message_info.permission.mode & 0777) != 0600 || message_info.queue_bytes == 0 ||
      message_info.unused[0] != 0 || message_info.unused[1] != 0) {
    fail(3);
  }

  // Direct msgctl uses the modern 88-byte compat wire even when IPC_64 is not
  // present in cmd. When IPC_64 is set, compat msgctl returns the queue ID.
  message_info.queue_bytes = 2048;
  if (syscall3(402, message_id, 1, (i32)&message_info) != 0) { // IPC_SET
    fail(4);
  }
  fill_bytes(&message_info, sizeof(message_info), 0xA5);
  if (syscall3(402, message_id, 0x102, (i32)&message_info) != message_id) {
    fail(5);
  }
  if (message_info.queue_bytes != 2048) {
    fail(15);
  }
  message_info.queue_bytes = 1024;
  if (syscall3(402, message_id, 0x101, (i32)&message_info) != -22) { // IPC_SET | IPC_64
    fail(16);
  }
  fill_bytes(&message_info, sizeof(message_info), 0xA5);
  if (syscall3(402, message_id, 2, (i32)&message_info) != 0 || message_info.queue_bytes != 2048) {
    fail(17);
  }
  if (syscall3(402, message_id, 0x100, 0) != -22) { // IPC_RMID | IPC_64 must not delete.
    fail(18);
  }
  if (syscall3(402, message_id, 0x202, 0) != -22) { // Preserve unknown command bits.
    fail(6);
  }
  if (syscall3(402, message_id, 0, 0) != 0) { // IPC_RMID
    fail(7);
  }
  message_id = -1;

  // shmget(IPC_PRIVATE, 4096, 0600), then exercise direct compat shmctl.
  shared_id = syscall3(395, 0, 4096, 0600);
  if (shared_id < 0) {
    fail(8);
  }

  struct compat_shmid_ds64 shared_info;
  fill_bytes(&shared_info, sizeof(shared_info), 0xA5);
  if (syscall3(396, shared_id, 2, (i32)&shared_info) != 0) { // IPC_STAT
    fail(9);
  }
  if ((shared_info.permission.mode & 0777) != 0600 || shared_info.segment_size != 4096 ||
      shared_info.unused[0] != 0 || shared_info.unused[1] != 0) {
    fail(10);
  }

  shared_info.permission.mode = 0640;
  if (syscall3(396, shared_id, 1, (i32)&shared_info) != 0) { // IPC_SET
    fail(11);
  }
  fill_bytes(&shared_info, sizeof(shared_info), 0xA5);
  if (syscall3(396, shared_id, 2, (i32)&shared_info) != 0 ||
      (shared_info.permission.mode & 0777) != 0640 || shared_info.segment_size != 4096) {
    fail(12);
  }
  // Unlike msgctl, direct shmctl does not strip IPC_64 from its command.
  if (syscall3(396, shared_id, 0x102, 0) != -22) {
    fail(13);
  }
  if (syscall3(396, shared_id, 0, 0) != 0) { // IPC_RMID
    fail(14);
  }
  shared_id = -1;

  static const char success[] = "I386_SYSV_DIRECT_CONTROL_OK\n";
  write_text(success, sizeof(success) - 1);
  (void)syscall1(1, 7);
  __builtin_unreachable();
}
