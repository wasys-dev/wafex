/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static long raw_prctl(long option, long arg2) {
  return syscall(SYS_prctl, option, arg2, 0L, 0L, 0L);
}

static void require(int condition, int status) {
  if (!condition) {
    _exit(status);
  }
}

static const uint64_t readonly_output;

int main(void) {
  uint32_t clear_tid_word = 0x12345678;
  long tid = syscall(SYS_set_tid_address, (long)&clear_tid_word);
  require(tid > 0, 11);

  uint64_t observed = UINT64_MAX;
  errno = 0;
  long result = raw_prctl(PR_GET_TID_ADDRESS, (long)&observed);
  if (result == -1 && errno == EINVAL) {
    /* The pinned kernel gates this query on CONFIG_CHECKPOINT_RESTORE. */
    const char token[] = "TID_ADDRESS_CONFIG_DISABLED\n";
    require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 12);
    return 30;
  }
  require(result == 0 && observed == (uint64_t)(uintptr_t)&clear_tid_word, 13);

  require(syscall(SYS_set_tid_address, 0L) > 0, 14);
  observed = UINT64_MAX;
  require(raw_prctl(PR_GET_TID_ADDRESS, (long)&observed) == 0 && observed == 0, 15);

  errno = 0;
  require(raw_prctl(PR_GET_TID_ADDRESS, (long)&readonly_output) == -1 && errno == EFAULT, 16);

  const char token[] = "PR_GET_TID_ADDRESS_OK\n";
  require(write(STDOUT_FILENO, token, sizeof(token) - 1) == sizeof(token) - 1, 17);
  return 7;
}
