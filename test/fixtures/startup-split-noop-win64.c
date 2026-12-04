#include <stddef.h>
#include <stdint.h>

typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef void* HANDLE;

#define STD_OUTPUT_HANDLE ((DWORD)-11)

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

static void write_marker(const char* s, DWORD len) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD written = 0;
  WriteFile(h, s, len, &written, NULL);
  FlushFileBuffers(h);
}

void mainCRTStartup(void) {
  static const char kEntry[] = "SPLIT_NOOP_ENTRY\n";
  write_marker(kEntry, (DWORD)(sizeof(kEntry) - 1));
  ExitProcess(0);
}
