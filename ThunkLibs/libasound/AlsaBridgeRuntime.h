// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
typedef struct _snd_pcm_sw_params snd_pcm_sw_params_t;
typedef struct _snd_pcm_info snd_pcm_info_t;
typedef struct _snd_ctl snd_ctl_t;
typedef struct _snd_pcm_format_mask snd_pcm_format_mask_t;
typedef struct _snd_seq snd_seq_t;
typedef struct _snd_seq_event snd_seq_event_t;
typedef struct _snd_seq_client_info snd_seq_client_info_t;
typedef struct _snd_seq_port_info snd_seq_port_info_t;
typedef struct _snd_seq_addr {
  unsigned char client;
  unsigned char port;
} snd_seq_addr_t;
typedef struct _snd_midi_event snd_midi_event_t;
struct pollfd;

typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;

typedef enum _snd_pcm_stream {
  SND_PCM_STREAM_PLAYBACK = 0,
  SND_PCM_STREAM_CAPTURE = 1,
} snd_pcm_stream_t;

typedef enum _snd_pcm_access {
  SND_PCM_ACCESS_MMAP_INTERLEAVED = 0,
  SND_PCM_ACCESS_MMAP_NONINTERLEAVED = 1,
  SND_PCM_ACCESS_MMAP_COMPLEX = 2,
  SND_PCM_ACCESS_RW_INTERLEAVED = 3,
  SND_PCM_ACCESS_RW_NONINTERLEAVED = 4,
} snd_pcm_access_t;

typedef enum _snd_pcm_format {
  SND_PCM_FORMAT_UNKNOWN = -1,
  SND_PCM_FORMAT_S8 = 0,
  SND_PCM_FORMAT_U8 = 1,
  SND_PCM_FORMAT_S16_LE = 2,
  SND_PCM_FORMAT_S16_BE = 3,
  SND_PCM_FORMAT_U16_LE = 4,
  SND_PCM_FORMAT_U16_BE = 5,
  SND_PCM_FORMAT_S24_LE = 6,
  SND_PCM_FORMAT_S24_BE = 7,
  SND_PCM_FORMAT_U24_LE = 8,
  SND_PCM_FORMAT_U24_BE = 9,
  SND_PCM_FORMAT_S32_LE = 10,
  SND_PCM_FORMAT_S32_BE = 11,
  SND_PCM_FORMAT_U32_LE = 12,
  SND_PCM_FORMAT_U32_BE = 13,
  SND_PCM_FORMAT_FLOAT_LE = 14,
  SND_PCM_FORMAT_FLOAT_BE = 15,
} snd_pcm_format_t;

struct _snd_pcm_hw_params {
  snd_pcm_access_t access;
  snd_pcm_format_t format;
  unsigned int channels;
  unsigned int rate;
  snd_pcm_uframes_t buffer_size;
  snd_pcm_uframes_t period_size;
};

struct _snd_pcm_sw_params {
  snd_pcm_uframes_t start_threshold;
  snd_pcm_uframes_t avail_min;
};

struct _snd_pcm_info {
  int card;
  unsigned int device;
  unsigned int subdevice;
  snd_pcm_stream_t stream;
  char name[64];
};

struct _snd_pcm_format_mask {
  uint32_t bits;
};

typedef enum _snd_pcm_state {
  SND_PCM_STATE_OPEN = 0,
  SND_PCM_STATE_SETUP = 1,
  SND_PCM_STATE_PREPARED = 2,
  SND_PCM_STATE_RUNNING = 3,
  SND_PCM_STATE_XRUN = 4,
  SND_PCM_STATE_DRAINING = 5,
  SND_PCM_STATE_PAUSED = 6,
  SND_PCM_STATE_SUSPENDED = 7,
  SND_PCM_STATE_DISCONNECTED = 8,
} snd_pcm_state_t;

typedef enum _snd_pcm_type {
  SND_PCM_TYPE_HW = 0,
} snd_pcm_type_t;

#define SND_PCM_NONBLOCK 0x00000001
#define SND_PCM_ASYNC 0x00000002

int snd_pcm_open(snd_pcm_t** pcmp, const char* name, snd_pcm_stream_t stream, int mode);
int snd_pcm_close(snd_pcm_t* pcm);
const char* snd_pcm_name(snd_pcm_t* pcm);
snd_pcm_type_t snd_pcm_type(snd_pcm_t* pcm);
snd_pcm_stream_t snd_pcm_stream(snd_pcm_t* pcm);
snd_pcm_state_t snd_pcm_state(snd_pcm_t* pcm);
int snd_pcm_prepare(snd_pcm_t* pcm);
int snd_pcm_start(snd_pcm_t* pcm);
int snd_pcm_drop(snd_pcm_t* pcm);
int snd_pcm_drain(snd_pcm_t* pcm);
int snd_pcm_pause(snd_pcm_t* pcm, int enable);
int snd_pcm_reset(snd_pcm_t* pcm);
int snd_pcm_recover(snd_pcm_t* pcm, int err, int silent);
int snd_pcm_nonblock(snd_pcm_t* pcm, int nonblock);

int snd_pcm_set_params(snd_pcm_t* pcm, snd_pcm_format_t format, snd_pcm_access_t access,
                       unsigned int channels, unsigned int rate, int soft_resample,
                       unsigned int latency);

size_t snd_pcm_hw_params_sizeof(void);
int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t** ptr);
void snd_pcm_hw_params_free(snd_pcm_hw_params_t* obj);
int snd_pcm_hw_params_any(snd_pcm_t* pcm, snd_pcm_hw_params_t* params);
int snd_pcm_hw_params_set_access(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_access_t access);
int snd_pcm_hw_params_set_format(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_format_t val);
int snd_pcm_hw_params_set_channels(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val);
int snd_pcm_hw_params_set_rate(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int val, int dir);
int snd_pcm_hw_params_set_rate_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val);
int snd_pcm_hw_params_set_period_size_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val, int* dir);
int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_set_period_time_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* val);
int snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t* params, snd_pcm_uframes_t* frames, int* dir);
int snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t* params, unsigned int* val);
int snd_pcm_hw_params_get_channels_min(const snd_pcm_hw_params_t* params, unsigned int* val);
int snd_pcm_hw_params_get_channels_max(const snd_pcm_hw_params_t* params, unsigned int* val);
int snd_pcm_hw_params_get_rate(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_get_rate_min(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_get_rate_max(const snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
int snd_pcm_hw_params_set_periods_near(snd_pcm_t* pcm, snd_pcm_hw_params_t* params, unsigned int* val, int* dir);
void snd_pcm_hw_params_get_format_mask(snd_pcm_hw_params_t* params, snd_pcm_format_mask_t* mask);
int snd_pcm_hw_params(snd_pcm_t* pcm, snd_pcm_hw_params_t* params);

size_t snd_pcm_format_mask_sizeof(void);
int snd_pcm_format_mask_test(const snd_pcm_format_mask_t* mask, snd_pcm_format_t val);
int snd_pcm_format_set_silence(snd_pcm_format_t format, void* buf, unsigned int samples);

size_t snd_pcm_sw_params_sizeof(void);
int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t** ptr);
void snd_pcm_sw_params_free(snd_pcm_sw_params_t* obj);
int snd_pcm_sw_params_current(snd_pcm_t* pcm, snd_pcm_sw_params_t* params);
int snd_pcm_sw_params_set_start_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val);
int snd_pcm_sw_params_set_stop_threshold(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val);
int snd_pcm_sw_params_set_avail_min(snd_pcm_t* pcm, snd_pcm_sw_params_t* params, snd_pcm_uframes_t val);
int snd_pcm_sw_params(snd_pcm_t* pcm, snd_pcm_sw_params_t* params);

size_t snd_pcm_info_sizeof(void);
int snd_pcm_info_malloc(snd_pcm_info_t** ptr);
void snd_pcm_info_free(snd_pcm_info_t* obj);
int snd_pcm_info(snd_pcm_t* pcm, snd_pcm_info_t* info);
void snd_pcm_info_set_device(snd_pcm_info_t* obj, unsigned int val);
void snd_pcm_info_set_subdevice(snd_pcm_info_t* obj, unsigned int val);
void snd_pcm_info_set_stream(snd_pcm_info_t* obj, snd_pcm_stream_t val);
const char* snd_pcm_info_get_name(const snd_pcm_info_t* obj);

int snd_card_next(int* card);
int snd_card_get_name(int card, char** name);
int snd_ctl_open(snd_ctl_t** ctl, const char* name, int mode);
int snd_ctl_close(snd_ctl_t* ctl);
int snd_ctl_pcm_next_device(snd_ctl_t* ctl, int* device);
int snd_ctl_pcm_info(snd_ctl_t* ctl, snd_pcm_info_t* info);

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t* pcm, const void* buffer, snd_pcm_uframes_t size);
// Private, debug-only timing hooks used by the host thunk around its guest
// buffer copy. The caller must gate these calls on FEX_ALSA_DEBUG.
void fex_alsa_debug_host_writei_begin(snd_pcm_t* pcm, uint64_t entry_ns) noexcept;
void fex_alsa_debug_host_writei_copy(snd_pcm_t* pcm, uint64_t duration_ns) noexcept;
void fex_alsa_debug_host_writei_end(snd_pcm_t* pcm, uint64_t return_ns) noexcept;
snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t* pcm, void* buffer, snd_pcm_uframes_t size);
snd_pcm_sframes_t snd_pcm_rewind(snd_pcm_t* pcm, snd_pcm_uframes_t frames);

int snd_midi_event_new(size_t bufsize, snd_midi_event_t** rdev);
void snd_midi_event_free(snd_midi_event_t* dev);
void snd_midi_event_init(snd_midi_event_t* dev);
long snd_midi_event_encode_byte(snd_midi_event_t* dev, int c, snd_seq_event_t* ev);

int snd_seq_open(snd_seq_t** handle, const char* name, int streams, int mode);
int snd_seq_close(snd_seq_t* handle);
int snd_seq_set_client_name(snd_seq_t* seq, const char* name);
int snd_seq_create_simple_port(snd_seq_t* seq, const char* name, unsigned int caps, unsigned int type);
int snd_seq_delete_simple_port(snd_seq_t* seq, int port);
int snd_seq_connect_from(snd_seq_t* seq, int my_port, int src_client, int src_port);
int snd_seq_connect_to(snd_seq_t* seq, int my_port, int dest_client, int dest_port);
int snd_seq_disconnect_from(snd_seq_t* seq, int my_port, int src_client, int src_port);
int snd_seq_event_output_direct(snd_seq_t* seq, snd_seq_event_t* ev);
int snd_seq_event_input(snd_seq_t* seq, snd_seq_event_t** ev);
int snd_seq_event_input_pending(snd_seq_t* seq, int fetch_sequencer);
int snd_seq_free_event(snd_seq_event_t* ev);
int snd_seq_poll_descriptors_count(snd_seq_t* handle, short events);
int snd_seq_poll_descriptors(snd_seq_t* handle, struct pollfd* pfds, unsigned int space, short events);
size_t snd_seq_client_info_sizeof(void);
void snd_seq_client_info_set_client(snd_seq_client_info_t* info, int client);
int snd_seq_client_info_get_client(const snd_seq_client_info_t* info);
const char* snd_seq_client_info_get_name(snd_seq_client_info_t* info);
int snd_seq_client_info_get_type(const snd_seq_client_info_t* info);
int snd_seq_query_next_client(snd_seq_t* handle, snd_seq_client_info_t* info);
size_t snd_seq_port_info_sizeof(void);
void snd_seq_port_info_set_client(snd_seq_port_info_t* info, int client);
void snd_seq_port_info_set_port(snd_seq_port_info_t* info, int port);
const snd_seq_addr_t* snd_seq_port_info_get_addr(const snd_seq_port_info_t* info);
int snd_seq_port_info_get_port(const snd_seq_port_info_t* info);
const char* snd_seq_port_info_get_name(const snd_seq_port_info_t* info);
unsigned int snd_seq_port_info_get_capability(const snd_seq_port_info_t* info);
unsigned int snd_seq_port_info_get_type(const snd_seq_port_info_t* info);
int snd_seq_query_next_port(snd_seq_t* handle, snd_seq_port_info_t* info);
snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t* pcm);
snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t* pcm);
int snd_pcm_delay(snd_pcm_t* pcm, snd_pcm_sframes_t* delayp);
int snd_pcm_wait(snd_pcm_t* pcm, int timeout);
ssize_t snd_pcm_frames_to_bytes(snd_pcm_t* pcm, snd_pcm_sframes_t frames);
snd_pcm_sframes_t snd_pcm_bytes_to_frames(snd_pcm_t* pcm, ssize_t bytes);
int snd_pcm_format_physical_width(snd_pcm_format_t format);
const char* snd_strerror(int errnum);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace fex::alsa {
void ResetBridgeStateForTesting() noexcept;
} // namespace fex::alsa
#endif
