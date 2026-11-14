#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

extern uint32_t GetDoubledValue(uint32_t input);

int main(void) {
  const uint32_t value = GetDoubledValue(21);

  if (value == 42) {
    static const char success[] = "guest thunk returned 42\n";
    if (write(STDOUT_FILENO, success, sizeof(success) - 1) != (ssize_t)(sizeof(success) - 1)) {
      exit(2);
    }
    exit(0);
  }

  static const char failure[] = "guest thunk result mismatch\n";
  if (write(STDERR_FILENO, failure, sizeof(failure) - 1) != (ssize_t)(sizeof(failure) - 1)) {
    exit(2);
  }
  exit(1);
}
