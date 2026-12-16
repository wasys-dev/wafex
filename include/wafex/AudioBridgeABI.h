// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FEX_AUDIO_ABI_VERSION 1u
#define FEX_AUDIO_RING_HEADER_BYTES 32u

enum FexAudioFormat {
  FEX_AUDIO_FORMAT_S16LE = 1,
  FEX_AUDIO_FORMAT_F32LE = 2,
  FEX_AUDIO_FORMAT_S32LE = 3,
};

enum FexAudioStreamFlags {
  FEX_AUDIO_FLAG_NONE = 0,
  FEX_AUDIO_FLAG_PAUSED = 1u << 0,
};

typedef struct FexAudioRingHeader {
  uint32_t write_pos;
  uint32_t read_pos;
  uint32_t capacity_bytes;
  uint32_t frame_bytes;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t format;
  uint32_t underrun_count;
} FexAudioRingHeader;

#ifdef __cplusplus
#define FEX_AUDIO_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define FEX_AUDIO_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

FEX_AUDIO_STATIC_ASSERT(sizeof(FexAudioRingHeader) == FEX_AUDIO_RING_HEADER_BYTES,
                        "FexAudioRingHeader must be 32 bytes");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, write_pos) == 0,
                        "write_pos offset must be 0");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, read_pos) == 4,
                        "read_pos offset must be 4");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, capacity_bytes) == 8,
                        "capacity_bytes offset must be 8");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, frame_bytes) == 12,
                        "frame_bytes offset must be 12");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, sample_rate) == 16,
                        "sample_rate offset must be 16");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, channels) == 20,
                        "channels offset must be 20");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, format) == 24,
                        "format offset must be 24");
FEX_AUDIO_STATIC_ASSERT(offsetof(FexAudioRingHeader, underrun_count) == 28,
                        "underrun_count offset must be 28");

#undef FEX_AUDIO_STATIC_ASSERT

#if defined(__wasm__)
#ifndef WAFEX_AUDIO_IMPORT_MODULE
#define WAFEX_AUDIO_IMPORT_MODULE "wasm_audio_v1"
#endif

__attribute__((import_module(WAFEX_AUDIO_IMPORT_MODULE), import_name("stream_open")))
int32_t fex_audio_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t format,
                              uint64_t ring_guest_ptr, uint32_t capacity_bytes);

__attribute__((import_module(WAFEX_AUDIO_IMPORT_MODULE), import_name("stream_write_notify")))
int32_t fex_audio_stream_write_notify(int32_t handle, uint32_t bytes_written);

__attribute__((import_module(WAFEX_AUDIO_IMPORT_MODULE), import_name("stream_pause")))
int32_t fex_audio_stream_pause(int32_t handle, uint32_t paused);

__attribute__((import_module(WAFEX_AUDIO_IMPORT_MODULE), import_name("stream_close")))
int32_t fex_audio_stream_close(int32_t handle);
#else
typedef struct FexAudioHostDispatch {
  int32_t (*stream_open)(uint32_t sample_rate, uint32_t channels, uint32_t format,
                         uint64_t ring_guest_ptr, uint32_t capacity_bytes, void* userdata);
  int32_t (*stream_write_notify)(int32_t handle, uint32_t bytes_written, void* userdata);
  int32_t (*stream_pause)(int32_t handle, uint32_t paused, void* userdata);
  int32_t (*stream_close)(int32_t handle, void* userdata);
  void* userdata;
} FexAudioHostDispatch;

void fex_audio_set_host_dispatch(const FexAudioHostDispatch* dispatch);
int32_t fex_audio_stream_open(uint32_t sample_rate, uint32_t channels, uint32_t format,
                              uint64_t ring_guest_ptr, uint32_t capacity_bytes);
int32_t fex_audio_stream_write_notify(int32_t handle, uint32_t bytes_written);
int32_t fex_audio_stream_pause(int32_t handle, uint32_t paused);
int32_t fex_audio_stream_close(int32_t handle);
#endif

#ifdef __cplusplus
}
#endif
