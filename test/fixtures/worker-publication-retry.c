// SPDX-License-Identifier: MIT
extern void worker_publication_note_ctor(int Kind);
static int ConstructorCount;

__attribute__((constructor)) static void InitializeSuccessfulPublication(void) {
  ConstructorCount++;
  worker_publication_note_ctor(2);
}

int publication_retry_value(void) {
  return 73;
}

int publication_retry_ctor_count(void) {
  return ConstructorCount;
}
