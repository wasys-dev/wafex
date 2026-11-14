// SPDX-License-Identifier: MIT
// Build with: cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-getdents-large-count.c -o /tmp/elf-getdents-large-count
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/types.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct linux_dirent64_local {
  __u64 d_ino;
  __s64 d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

enum { BATCH_BYTES = 64 * 1024 };

static int parse_batch(const char *buffer, long bytes, unsigned *entries, int *saw_alpha, int *saw_beta) {
  long offset = 0;
  while (offset < bytes) {
    const long remaining = bytes - offset;
    const struct linux_dirent64_local *entry =
      (const struct linux_dirent64_local *)(buffer + offset);
    const size_t name_offset = offsetof(struct linux_dirent64_local, d_name);
    if (remaining < (long)name_offset + 1 || entry->d_reclen < name_offset + 1 || entry->d_reclen > remaining) {
      return -1;
    }
    const size_t name_capacity = entry->d_reclen - name_offset;
    const char *terminator = memchr(entry->d_name, '\0', name_capacity);
    if (terminator == NULL) {
      return -1;
    }
    if (strcmp(entry->d_name, "alpha") == 0) {
      *saw_alpha = 1;
    } else if (strcmp(entry->d_name, "beta") == 0) {
      *saw_beta = 1;
    }
    ++*entries;
    offset += entry->d_reclen;
  }
  return offset == bytes ? 0 : -1;
}

static int fail(const char *directory, int directory_fd, char *buffer, int result) {
  if (directory_fd >= 0) {
    (void)close(directory_fd);
  }
  if (buffer != NULL) {
    free(buffer);
  }
  if (directory != NULL) {
    char path[sizeof("/alpha") + 64];
    (void)snprintf(path, sizeof(path), "%s/alpha", directory);
    (void)unlink(path);
    (void)snprintf(path, sizeof(path), "%s/beta", directory);
    (void)unlink(path);
    (void)rmdir(directory);
  }
  return result;
}

int main(void) {
  char directory[] = "/tmp/fex-getdents-batch-XXXXXX";
  if (mkdtemp(directory) == NULL) {
    return 1;
  }

  char path[sizeof(directory) + sizeof("/alpha")];
  (void)snprintf(path, sizeof(path), "%s/alpha", directory);
  int file = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (file < 0 || close(file) != 0) {
    return fail(directory, -1, NULL, 2);
  }
  (void)snprintf(path, sizeof(path), "%s/beta", directory);
  file = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (file < 0 || close(file) != 0) {
    return fail(directory, -1, NULL, 3);
  }

  int directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory_fd < 0) {
    return fail(directory, -1, NULL, 4);
  }
  char *buffer = malloc(BATCH_BYTES);
  if (buffer == NULL) {
    return fail(directory, directory_fd, NULL, 5);
  }

  // The guest advertises INT_MAX bytes while only BATCH_BYTES are mapped.
  // getdents writes just the returned batch; a tiny directory must not force
  // an allocation proportional to the advertised count.
  errno = 0;
  long bytes = syscall(SYS_getdents64, directory_fd, buffer, INT_MAX);
  if (bytes <= 0 || bytes > BATCH_BYTES) {
    return fail(directory, directory_fd, buffer, 6);
  }

  // Linux stores the unsigned syscall count in dir_context's signed int
  // count. For a nonempty directory, oversized requests fail before any
  // userspace record write. Keep these checks on the real syscall path.
  static const unsigned int oversized_counts[] = { (unsigned int)INT_MAX + 1U, UINT_MAX };
  for (unsigned index = 0; index < sizeof(oversized_counts) / sizeof(oversized_counts[0]); ++index) {
    if (lseek(directory_fd, 0, SEEK_SET) != 0) {
      return fail(directory, directory_fd, buffer, 16);
    }
    memset(buffer, 0x5a, BATCH_BYTES);
    errno = 0;
    if (syscall(SYS_getdents64, directory_fd, buffer, oversized_counts[index]) != -1 || errno != EINVAL) {
      return fail(directory, directory_fd, buffer, 17);
    }
    if (buffer[0] != 0x5a || buffer[BATCH_BYTES - 1] != 0x5a) {
      return fail(directory, directory_fd, buffer, 20);
    }
  }

  if (lseek(directory_fd, 0, SEEK_SET) != 0) {
    return fail(directory, directory_fd, buffer, 7);
  }
  errno = 0;
  if (syscall(SYS_getdents64, directory_fd, buffer, 1) != -1 || errno != EINVAL) {
    return fail(directory, directory_fd, buffer, 8);
  }

  if (lseek(directory_fd, 0, SEEK_SET) != 0) {
    return fail(directory, directory_fd, buffer, 9);
  }
  unsigned entries = 0;
  int saw_alpha = 0;
  int saw_beta = 0;
  for (unsigned batches = 0; batches < 32; ++batches) {
    bytes = syscall(SYS_getdents64, directory_fd, buffer, 32);
    if (bytes < 0) {
      return fail(directory, directory_fd, buffer, 10);
    }
    if (bytes == 0) {
      if (entries != 4 || !saw_alpha || !saw_beta) {
        return fail(directory, directory_fd, buffer, 11);
      }
      memset(buffer, 0x5a, BATCH_BYTES);
      errno = 0;
      if (syscall(SYS_getdents64, directory_fd, buffer, UINT_MAX) != 0) {
        return fail(directory, directory_fd, buffer, 18);
      }
      if (buffer[0] != 0x5a || buffer[BATCH_BYTES - 1] != 0x5a) {
        return fail(directory, directory_fd, buffer, 21);
      }
      (void)close(directory_fd);
      errno = 0;
      if (syscall(SYS_getdents64, -1, buffer, UINT_MAX) != -1 || errno != EBADF) {
        return fail(directory, -1, buffer, 19);
      }
      if (buffer[0] != 0x5a || buffer[BATCH_BYTES - 1] != 0x5a) {
        return fail(directory, -1, buffer, 22);
      }
      free(buffer);
      (void)snprintf(path, sizeof(path), "%s/alpha", directory);
      (void)unlink(path);
      (void)snprintf(path, sizeof(path), "%s/beta", directory);
      (void)unlink(path);
      if (rmdir(directory) != 0) {
        return 12;
      }
      static const char success[] = "GETDENTS_BOUNDED_BATCH_OK\n";
      if (write(STDOUT_FILENO, success, sizeof(success) - 1) != (ssize_t)(sizeof(success) - 1)) {
        return 13;
      }
      return 7;
    }
    if (bytes > 32 || parse_batch(buffer, bytes, &entries, &saw_alpha, &saw_beta) != 0) {
      return fail(directory, directory_fd, buffer, 14);
    }
  }
  return fail(directory, directory_fd, buffer, 15);
}
