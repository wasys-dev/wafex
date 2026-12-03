// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|asound
$end_info$
*/

#include "AlsaBridgeRuntime.h"
#include "common/Guest.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "thunkgen_guest_libasound.inl"

LOAD_LIB(libasound)

extern "C" {

const char* snd_pcm_name(snd_pcm_t* pcm) {
  (void)pcm;
  return "default";
}

size_t snd_pcm_hw_params_sizeof(void) { return sizeof(snd_pcm_hw_params_t); }
int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  auto* p = static_cast<snd_pcm_hw_params_t*>(std::calloc(1, sizeof(snd_pcm_hw_params_t)));
  if (!p) return -ENOMEM;
  *ptr = p;
  return 0;
}
void snd_pcm_hw_params_free(snd_pcm_hw_params_t* obj) { std::free(obj); }

size_t snd_pcm_sw_params_sizeof(void) { return sizeof(snd_pcm_sw_params_t); }
int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t** ptr) {
  if (!ptr) return -EINVAL;
  auto* p = static_cast<snd_pcm_sw_params_t*>(std::calloc(1, sizeof(snd_pcm_sw_params_t)));
  if (!p) return -ENOMEM;
  *ptr = p;
  return 0;
}
void snd_pcm_sw_params_free(snd_pcm_sw_params_t* obj) { std::free(obj); }

size_t snd_pcm_info_sizeof(void) { return sizeof(snd_pcm_info_t); }
int snd_pcm_info_malloc(snd_pcm_info_t** ptr) {
  if (!ptr) return -EINVAL;
  auto* p = static_cast<snd_pcm_info_t*>(std::calloc(1, sizeof(snd_pcm_info_t)));
  if (!p) return -ENOMEM;
  *ptr = p;
  return 0;
}
void snd_pcm_info_free(snd_pcm_info_t* obj) { std::free(obj); }

int snd_pcm_format_physical_width(snd_pcm_format_t format) {
  switch (format) {
    case SND_PCM_FORMAT_S8:
    case SND_PCM_FORMAT_U8:
      return 8;
    case SND_PCM_FORMAT_S16_LE:
    case SND_PCM_FORMAT_S16_BE:
    case SND_PCM_FORMAT_U16_LE:
    case SND_PCM_FORMAT_U16_BE:
      return 16;
    case SND_PCM_FORMAT_S24_LE:
    case SND_PCM_FORMAT_S24_BE:
    case SND_PCM_FORMAT_U24_LE:
    case SND_PCM_FORMAT_U24_BE:
      return 24;
    case SND_PCM_FORMAT_S32_LE:
    case SND_PCM_FORMAT_S32_BE:
    case SND_PCM_FORMAT_U32_LE:
    case SND_PCM_FORMAT_U32_BE:
    case SND_PCM_FORMAT_FLOAT_LE:
    case SND_PCM_FORMAT_FLOAT_BE:
      return 32;
    default:
      return 16;
  }
}

const char* snd_strerror(int errnum) {
  if (errnum == 0) return "Success";
  if (errnum == -EINVAL || errnum == EINVAL) return "Invalid argument";
  if (errnum == -EPIPE || errnum == EPIPE) return "Broken pipe";
  if (errnum == -EAGAIN || errnum == EAGAIN) return "Resource temporarily unavailable";
  return "ALSA error";
}

int snd_card_get_name(int card, char** name) {
  if (!name) return -EINVAL;
  if (card != 0) return -ENODEV;
  const char* label = "FEX Virtual Audio";
  const size_t len = std::strlen(label) + 1;
  char* out = static_cast<char*>(std::malloc(len));
  if (!out) return -ENOMEM;
  std::memcpy(out, label, len);
  *name = out;
  return 0;
}

const char* snd_pcm_info_get_name(const snd_pcm_info_t* obj) {
  return (obj && obj->name[0] != '\0') ? obj->name : "FEX Virtual PCM";
}

size_t snd_pcm_format_mask_sizeof(void) { return sizeof(snd_pcm_format_mask_t); }

int snd_pcm_format_mask_test(const snd_pcm_format_mask_t* mask, snd_pcm_format_t val) {
  if (!mask || static_cast<int>(val) < 0 || static_cast<int>(val) >= 32) return 0;
  uint32_t bits = 0;
  std::memcpy(&bits, mask, sizeof(bits));
  return (bits & (1u << static_cast<unsigned int>(val))) ? 1 : 0;
}

int snd_pcm_format_set_silence(snd_pcm_format_t format, void* buf, unsigned int samples) {
  if (!buf && samples > 0) return -EINVAL;
  if (samples == 0) return 0;
  int width_bytes = snd_pcm_format_physical_width(format) / 8;
  if (width_bytes < 1) width_bytes = 1;
  const uint8_t fill = (format == SND_PCM_FORMAT_U8) ? 0x80u : 0x00u;
  std::memset(buf, fill, static_cast<size_t>(samples) * static_cast<size_t>(width_bytes));
  return 0;
}

int snd_midi_event_new(size_t bufsize, snd_midi_event_t** rdev) {
  (void)bufsize;
  if (rdev) *rdev = nullptr;
  return -ENOSYS;
}
void snd_midi_event_free(snd_midi_event_t* dev) { (void)dev; }
void snd_midi_event_init(snd_midi_event_t* dev) { (void)dev; }
long snd_midi_event_encode_byte(snd_midi_event_t* dev, int c, snd_seq_event_t* ev) {
  (void)dev;
  (void)c;
  (void)ev;
  return -ENOSYS;
}

int snd_seq_open(snd_seq_t** handle, const char* name, int streams, int mode) {
  (void)name;
  (void)streams;
  (void)mode;
  if (handle) *handle = nullptr;
  return -ENOSYS;
}
int snd_seq_close(snd_seq_t* handle) { (void)handle; return 0; }
int snd_seq_set_client_name(snd_seq_t* seq, const char* name) { (void)seq; (void)name; return -ENOSYS; }
int snd_seq_create_simple_port(snd_seq_t* seq, const char* name, unsigned int caps, unsigned int type) {
  (void)seq; (void)name; (void)caps; (void)type; return -ENOSYS;
}
int snd_seq_delete_simple_port(snd_seq_t* seq, int port) { (void)seq; (void)port; return -ENOSYS; }
int snd_seq_connect_from(snd_seq_t* seq, int my_port, int src_client, int src_port) {
  (void)seq; (void)my_port; (void)src_client; (void)src_port; return -ENOSYS;
}
int snd_seq_connect_to(snd_seq_t* seq, int my_port, int dest_client, int dest_port) {
  (void)seq; (void)my_port; (void)dest_client; (void)dest_port; return -ENOSYS;
}
int snd_seq_disconnect_from(snd_seq_t* seq, int my_port, int src_client, int src_port) {
  (void)seq; (void)my_port; (void)src_client; (void)src_port; return -ENOSYS;
}
int snd_seq_event_output_direct(snd_seq_t* seq, snd_seq_event_t* ev) { (void)seq; (void)ev; return -ENOSYS; }
int snd_seq_event_input(snd_seq_t* seq, snd_seq_event_t** ev) {
  (void)seq;
  if (ev) *ev = nullptr;
  return -ENOSYS;
}
int snd_seq_event_input_pending(snd_seq_t* seq, int fetch_sequencer) { (void)seq; (void)fetch_sequencer; return 0; }
int snd_seq_free_event(snd_seq_event_t* ev) { (void)ev; return 0; }
int snd_seq_poll_descriptors_count(snd_seq_t* handle, short events) { (void)handle; (void)events; return 0; }
int snd_seq_poll_descriptors(snd_seq_t* handle, struct pollfd* pfds, unsigned int space, short events) {
  (void)handle; (void)pfds; (void)space; (void)events; return 0;
}
size_t snd_seq_client_info_sizeof(void) { return 64; }
void snd_seq_client_info_set_client(snd_seq_client_info_t* info, int client) { (void)info; (void)client; }
int snd_seq_client_info_get_client(const snd_seq_client_info_t* info) { (void)info; return -1; }
const char* snd_seq_client_info_get_name(snd_seq_client_info_t* info) { (void)info; return ""; }
int snd_seq_client_info_get_type(const snd_seq_client_info_t* info) { (void)info; return 0; }
int snd_seq_query_next_client(snd_seq_t* handle, snd_seq_client_info_t* info) { (void)handle; (void)info; return -ENOENT; }
size_t snd_seq_port_info_sizeof(void) { return 64; }
void snd_seq_port_info_set_client(snd_seq_port_info_t* info, int client) { (void)info; (void)client; }
void snd_seq_port_info_set_port(snd_seq_port_info_t* info, int port) { (void)info; (void)port; }
const snd_seq_addr_t* snd_seq_port_info_get_addr(const snd_seq_port_info_t* info) { (void)info; return nullptr; }
int snd_seq_port_info_get_port(const snd_seq_port_info_t* info) { (void)info; return -1; }
const char* snd_seq_port_info_get_name(const snd_seq_port_info_t* info) { (void)info; return ""; }
unsigned int snd_seq_port_info_get_capability(const snd_seq_port_info_t* info) { (void)info; return 0; }
unsigned int snd_seq_port_info_get_type(const snd_seq_port_info_t* info) { (void)info; return 0; }
int snd_seq_query_next_port(snd_seq_t* handle, snd_seq_port_info_t* info) { (void)handle; (void)info; return -ENOENT; }

} // extern "C"
