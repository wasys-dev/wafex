#include <stddef.h>
#include <stdint.h>

#ifndef AUDIO_PROBE_HOLD_MS
#define AUDIO_PROBE_HOLD_MS 0
#endif

typedef int32_t BOOL;
typedef uint32_t UINT;
typedef uint32_t DWORD;
typedef uint32_t MMRESULT;
typedef void* HANDLE;
typedef void* HWAVEOUT;
typedef const char* LPCSTR;

typedef struct __attribute__((packed)) {
  uint16_t wFormatTag;
  uint16_t nChannels;
  uint32_t nSamplesPerSec;
  uint32_t nAvgBytesPerSec;
  uint16_t nBlockAlign;
  uint16_t wBitsPerSample;
  uint16_t cbSize;
} WAVEFORMATEX;

typedef struct WAVEHDR_tag {
  char* lpData;
  DWORD dwBufferLength;
  DWORD dwBytesRecorded;
  uintptr_t dwUser;
  DWORD dwFlags;
  DWORD dwLoops;
  struct WAVEHDR_tag* lpNext;
  uintptr_t reserved;
} WAVEHDR;

__declspec(dllimport) void ExitProcess(UINT uExitCode);
__declspec(dllimport) BOOL FlushFileBuffers(HANDLE hFile);
__declspec(dllimport) HANDLE GetCurrentProcess(void);
__declspec(dllimport) HANDLE GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) DWORD GetTickCount(void);
__declspec(dllimport) void Sleep(DWORD dwMilliseconds);
__declspec(dllimport) BOOL TerminateProcess(HANDLE hProcess, UINT uExitCode);
__declspec(dllimport) BOOL WriteFile(HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, void* lpOverlapped);

__declspec(dllimport) MMRESULT waveOutOpen(HWAVEOUT* phwo, UINT uDeviceID, const WAVEFORMATEX* pwfx, uintptr_t dwCallback, uintptr_t dwInstance, DWORD fdwOpen);
__declspec(dllimport) MMRESULT waveOutPrepareHeader(HWAVEOUT hwo, WAVEHDR* pwh, UINT cbwh);
__declspec(dllimport) MMRESULT waveOutWrite(HWAVEOUT hwo, WAVEHDR* pwh, UINT cbwh);
__declspec(dllimport) MMRESULT waveOutUnprepareHeader(HWAVEOUT hwo, WAVEHDR* pwh, UINT cbwh);
__declspec(dllimport) MMRESULT waveOutReset(HWAVEOUT hwo);
__declspec(dllimport) MMRESULT waveOutClose(HWAVEOUT hwo);

void* memset(void* dst, int c, size_t n) {
  volatile unsigned char* p = (volatile unsigned char*)dst;
  for (size_t i = 0; i < n; ++i) {
    p[i] = (unsigned char)c;
  }
  return dst;
}

static size_t cstr_len(const char* s) {
  size_t n = 0;
  while (s[n]) ++n;
  return n;
}

static void print_str(const char* s) {
  HANDLE h = GetStdHandle((DWORD)-11);
  DWORD written = 0;
  WriteFile(h, s, (DWORD)cstr_len(s), &written, NULL);
  FlushFileBuffers(h);
}

static void fail_mm(const char* stage, MMRESULT mr, UINT exit_code) {
  char buf[96];
  size_t pos = 0;
  const char* pfx = "AUDIO_PROBE_";
  for (size_t i = 0; pfx[i]; ++i) buf[pos++] = pfx[i];
  for (size_t i = 0; stage[i] && pos < 64; ++i) buf[pos++] = stage[i];
  const char* mid = "_FAIL=0x";
  for (size_t i = 0; mid[i]; ++i) buf[pos++] = mid[i];
  const char* hex = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    buf[pos++] = hex[(mr >> shift) & 0xfu];
  }
  buf[pos++] = '\n';
  buf[pos] = '\0';
  print_str(buf);
  TerminateProcess(GetCurrentProcess(), exit_code);
  ExitProcess(exit_code);
}

void mainCRTStartup(void) {
  WAVEFORMATEX wfx;
  memset(&wfx, 0, sizeof(wfx));
  wfx.wFormatTag = 1; /* WAVE_FORMAT_PCM */
  wfx.nChannels = 1;
  wfx.nSamplesPerSec = 44100;
  wfx.wBitsPerSample = 16;
  wfx.nBlockAlign = 2;
  wfx.nAvgBytesPerSec = 88200;
  wfx.cbSize = 0;

  HWAVEOUT hwo = NULL;
  MMRESULT mr = waveOutOpen(&hwo, (UINT)-1 /* WAVE_MAPPER */, &wfx, 0, 0, 0 /* CALLBACK_NULL */);
  if (mr != 0 || !hwo) {
    fail_mm("OPEN", mr, 1);
  }
  print_str("AUDIO_PROBE_OPEN_OK\n");

  /* 100ms 440Hz square/triangle PCM buffer (4410 mono 16-bit samples) */
  static int16_t pcm[4410];
  for (int i = 0; i < 4410; ++i) {
    int phase = i % 100;
    pcm[i] = (phase < 50) ? 8000 : -8000;
  }

  WAVEHDR wh;
  memset(&wh, 0, sizeof(wh));
  wh.lpData = (char*)pcm;
  wh.dwBufferLength = sizeof(pcm);

  mr = waveOutPrepareHeader(hwo, &wh, (UINT)sizeof(wh));
  if (mr != 0) {
    waveOutClose(hwo);
    fail_mm("PREPARE", mr, 2);
  }

  mr = waveOutWrite(hwo, &wh, (UINT)sizeof(wh));
  if (mr != 0) {
    waveOutUnprepareHeader(hwo, &wh, (UINT)sizeof(wh));
    waveOutClose(hwo);
    fail_mm("WRITE", mr, 3);
  }
  print_str("AUDIO_PROBE_WRITE_OK\n");

  DWORD t_start = GetTickCount();
  DWORD wait_limit_ms = ((DWORD)AUDIO_PROBE_HOLD_MS > 2000u) ? (DWORD)AUDIO_PROBE_HOLD_MS : 2000u;
  int whdr_done = 0;
  for (;;) {
    DWORD flags = *(volatile const DWORD*)&wh.dwFlags;
    if (flags & 1u /* WHDR_DONE */) {
      whdr_done = 1;
      break;
    }
    if ((GetTickCount() - t_start) >= wait_limit_ms) {
      break;
    }
    Sleep(10);
  }
  print_str(whdr_done ? "AUDIO_PROBE_WHDR_DONE=1\n" : "AUDIO_PROBE_WHDR_DONE=0\n");

#if AUDIO_PROBE_HOLD_MS > 0
  {
    DWORD elapsed = GetTickCount() - t_start;
    if (elapsed < (DWORD)AUDIO_PROBE_HOLD_MS) {
      Sleep((DWORD)AUDIO_PROBE_HOLD_MS - elapsed);
    }
  }
#endif

  if (!whdr_done) {
    waveOutReset(hwo);
  }
  mr = waveOutUnprepareHeader(hwo, &wh, (UINT)sizeof(wh));
  if (mr != 0) {
    waveOutClose(hwo);
    fail_mm("UNPREPARE", mr, 4);
  }
  mr = waveOutClose(hwo);
  if (mr != 0) {
    fail_mm("CLOSE", mr, 5);
  }
  print_str("AUDIO_PROBE_OK\n");

  TerminateProcess(GetCurrentProcess(), 0);
  ExitProcess(0);
}
