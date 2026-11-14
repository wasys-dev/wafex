// SPDX-License-Identifier: MIT
/* Build with: cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-key-watch.c -o /tmp/elf-key-watch
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_add_key
#error "x86-64 add_key syscall number is required"
#endif
#ifndef SYS_keyctl
#error "x86-64 keyctl syscall number is required"
#endif

#define O_NOTIFICATION_PIPE 0x80
#define IOC_WATCH_QUEUE_SET_SIZE _IO('W', 0x60)
#define IOC_WATCH_QUEUE_SET_FILTER _IO('W', 0x61)
#define KEYCTL_UPDATE 2
#define KEYCTL_REVOKE 3
#define KEYCTL_WATCH_KEY 32
#define KEY_SPEC_PROCESS_KEYRING (-2)
#define WATCH_TYPE_META 0
#define WATCH_TYPE_KEY_NOTIFY 1
#define NOTIFY_KEY_UPDATED 1
#define WATCH_ID 7
#define PAGE_BYTES 4096

struct watch_filter_header {
  uint32_t nr_filters;
  uint32_t reserved;
};

struct watch_type_filter {
  uint32_t type;
  uint32_t info_filter;
  uint32_t info_mask;
  uint32_t subtype_filter[8];
};

struct watch_filter {
  struct watch_filter_header header;
  struct watch_type_filter filters[1];
};

struct key_notification {
  uint32_t type_subtype;
  uint32_t info;
  uint32_t key_id;
  uint32_t auxiliary;
};

_Static_assert(sizeof(struct watch_filter_header) == 8, "watch filter header ABI");
_Static_assert(sizeof(struct watch_type_filter) == 44, "watch type filter ABI");
_Static_assert(offsetof(struct watch_filter, filters) == 8, "watch filter array offset");
_Static_assert(sizeof(struct watch_filter) == 52, "single watch filter ABI");
_Static_assert(sizeof(struct key_notification) == 16, "key notification ABI");
_Static_assert(IOC_WATCH_QUEUE_SET_SIZE == 0x5760, "watch queue size ioctl ABI");
_Static_assert(IOC_WATCH_QUEUE_SET_FILTER == 0x5761, "watch queue filter ioctl ABI");

static void write_all(int fd, const void *buffer, size_t size) {
  const char *bytes = buffer;
  while (size != 0) {
    const ssize_t result = write(fd, bytes, size);
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return;
    bytes += (size_t)result;
    size -= (size_t)result;
  }
}

static void write_hex(unsigned long value) {
  static const char digits[] = "0123456789abcdef";
  char output[2 * sizeof(value)];
  for (size_t i = 0; i < sizeof(output); ++i) {
    const unsigned shift = (unsigned)((sizeof(output) - 1 - i) * 4);
    output[i] = digits[(value >> shift) & 0xf];
  }
  write_all(STDERR_FILENO, output, sizeof(output));
}

static int fail(const char *stage, unsigned long value) {
  write_all(STDERR_FILENO, "KEY_WATCH_FAIL ", 15);
  write_all(STDERR_FILENO, stage, strlen(stage));
  write_all(STDERR_FILENO, " 0x", 3);
  write_hex(value);
  write_all(STDERR_FILENO, "\n", 1);
  return 1;
}

static int set_filter(int fd, uint32_t type, uint32_t subtype_mask) {
  struct watch_filter filter = {0};
  filter.header.nr_filters = 1;
  filter.filters[0].type = type;
  filter.filters[0].subtype_filter[0] = subtype_mask;
  return ioctl(fd, IOC_WATCH_QUEUE_SET_FILTER, &filter);
}

static long update_key(long key, const char *payload) {
  return syscall(SYS_keyctl, KEYCTL_UPDATE, key, payload, strlen(payload));
}

static int expect_no_key_event(int fd) {
  char buffer[64];
  const ssize_t result = read(fd, buffer, sizeof(buffer));
  if (result == -1 && errno == EAGAIN) return 0;
  if (result == -1) return fail("read_filtered", (unsigned long)errno);
  return fail("unexpected_filtered_event", (unsigned long)result);
}

static int expect_key_update(int fd, long key) {
  struct key_notification note = {0};
  const ssize_t result = read(fd, &note, sizeof(note));
  if (result != (ssize_t)sizeof(note)) {
    return fail("read_key_update", result == -1 ? (unsigned long)errno : (unsigned long)result);
  }
  if ((note.type_subtype & 0x00ffffffu) != WATCH_TYPE_KEY_NOTIFY ||
      (note.type_subtype >> 24) != NOTIFY_KEY_UPDATED ||
      (note.info & 0x7fu) != sizeof(note) || ((note.info >> 8) & 0xffu) != WATCH_ID ||
      note.key_id != (uint32_t)key || note.auxiliary != 0) {
    return fail("notification_fields", note.info);
  }
  return 0;
}

int main(void) {
  int pipefd[2] = {-1, -1};
  const int pipe_flags = O_NOTIFICATION_PIPE | O_CLOEXEC | O_NONBLOCK;
  if (pipe2(pipefd, pipe_flags) != 0) return fail("pipe2", (unsigned long)errno);

  // The kernel receives an unsigned long ioctl argument and narrows it to its
  // unsigned-int watch_queue_set_size parameter.
  const unsigned long oversized_count = (1ul << 32) | 16ul;
  if (ioctl(pipefd[0], IOC_WATCH_QUEUE_SET_SIZE, oversized_count) != 0) {
    return fail("set_size", (unsigned long)errno);
  }

  // Install a filter that accepts metadata only. A failed guest array capture
  // must leave this filter installed.
  if (set_filter(pipefd[0], WATCH_TYPE_META, 0xffffffffu) != 0) {
    return fail("set_filter_initial", (unsigned long)errno);
  }

  void *fault_area = mmap(NULL, 2 * PAGE_BYTES, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (fault_area == MAP_FAILED) return fail("mmap_filter_probe", (unsigned long)errno);
  if (mprotect((char *)fault_area + PAGE_BYTES, PAGE_BYTES, PROT_NONE) != 0) {
    return fail("mprotect_filter_probe", (unsigned long)errno);
  }
  struct watch_filter_header *fault_header =
      (struct watch_filter_header *)((char *)fault_area + PAGE_BYTES - sizeof(*fault_header));
  fault_header->nr_filters = 1;
  fault_header->reserved = 0;
  errno = 0;
  if (ioctl(pipefd[0], IOC_WATCH_QUEUE_SET_FILTER, fault_header) != -1 || errno != EFAULT) {
    return fail("filter_array_fault", (unsigned long)errno);
  }

  const char initial_payload[] = "a";
  long key = syscall(SYS_add_key, "user", "fex-watch-queue-test", initial_payload,
                     sizeof(initial_payload) - 1, KEY_SPEC_PROCESS_KEYRING);
  if (key < 0) return fail("add_key", (unsigned long)errno);
  if (syscall(SYS_keyctl, KEYCTL_WATCH_KEY, key, pipefd[0], WATCH_ID, 0) != 0) {
    return fail("watch_key", (unsigned long)errno);
  }

  if (update_key(key, "b") != 0) return fail("update_filtered_key", (unsigned long)errno);
  if (expect_no_key_event(pipefd[0]) != 0) return 1;

  if (set_filter(pipefd[0], WATCH_TYPE_KEY_NOTIFY, 1u << NOTIFY_KEY_UPDATED) != 0) {
    return fail("set_filter_key_update", (unsigned long)errno);
  }
  if (update_key(key, "c") != 0) return fail("update_key", (unsigned long)errno);
  if (expect_key_update(pipefd[0], key) != 0) return 1;

  // NULL is the real kernel operation to remove the filter.
  if (ioctl(pipefd[0], IOC_WATCH_QUEUE_SET_FILTER, NULL) != 0) {
    return fail("remove_filter", (unsigned long)errno);
  }
  if (update_key(key, "d") != 0) return fail("update_unfiltered_key", (unsigned long)errno);
  if (expect_key_update(pipefd[0], key) != 0) return 1;

  (void)syscall(SYS_keyctl, KEYCTL_WATCH_KEY, key, pipefd[0], -1, 0);
  (void)syscall(SYS_keyctl, KEYCTL_REVOKE, key);
  (void)close(pipefd[0]);
  (void)close(pipefd[1]);
  (void)munmap(fault_area, 2 * PAGE_BYTES);
  write_all(STDOUT_FILENO, "KEY_WATCH_OK\n", 13);
  return 7;
}
