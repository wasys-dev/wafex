// SPDX-License-Identifier: MIT
extern void worker_publication_note_ctor(int Kind);

__attribute__((constructor)) static void InitializeRejectedPublication(void) {
  worker_publication_note_ctor(1);
}

int publication_failed_value(void) {
  return 13;
}
