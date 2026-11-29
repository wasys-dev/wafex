// SPDX-License-Identifier: MIT
#include <cstdint>
#include <cstdlib>

extern "C" {

struct wl_display;
struct wl_surface;
struct xdg_surface;
struct xdg_toplevel;

int wl_display_get_fd(struct wl_display* display);
int wl_display_flush(struct wl_display* display);
int wl_display_dispatch(struct wl_display* display);
int wl_display_dispatch_pending(struct wl_display* display);

struct libdecor;
struct libdecor_frame;
struct libdecor_state;
struct libdecor_configuration;

enum libdecor_window_state {
  LIBDECOR_WINDOW_STATE_NONE = 0,
  LIBDECOR_WINDOW_STATE_ACTIVE = 1 << 0,
  LIBDECOR_WINDOW_STATE_MAXIMIZED = 1 << 1,
  LIBDECOR_WINDOW_STATE_FULLSCREEN = 1 << 2,
};

struct libdecor_interface {
  void (*error)(struct libdecor* context, int error, const char* message);
  void (*reserved[10])(void);
};

struct libdecor_frame_interface {
  void (*configure)(struct libdecor_frame* frame,
                    struct libdecor_configuration* configuration,
                    void* user_data);
  void (*close)(struct libdecor_frame* frame, void* user_data);
  void (*commit)(struct libdecor_frame* frame, void* user_data);
  void (*dismiss_popup)(struct libdecor_frame* frame,
                        const char* seat_name,
                        void* user_data);
  void (*reserved[10])(void);
};

struct libdecor_state {
  int width;
  int height;
  uint32_t window_state;
};

struct libdecor_configuration {
  int width;
  int height;
  bool has_size;
  uint32_t window_state;
};

struct libdecor_frame {
  struct libdecor* context;
  struct wl_surface* surface;
  struct xdg_surface* xdg_surf;
  struct xdg_toplevel* xdg_tl;
  const struct libdecor_frame_interface* iface;
  void* user_data;
  int ref_count;
  int content_width;
  int content_height;
  int min_content_width;
  int min_content_height;
  int max_content_width;
  int max_content_height;
  uint32_t window_state;
  bool visible;
  bool floating;
  bool mapped;
  bool configure_pending;
  struct libdecor_frame* next;
};

struct libdecor {
  struct wl_display* display;
  const struct libdecor_interface* iface;
  int ref_count;
  struct libdecor_frame* frames;
};

struct libdecor* libdecor_new(struct wl_display* display,
                              const struct libdecor_interface* iface) {
  if (!display) {
    return nullptr;
  }
  auto* ctx = static_cast<struct libdecor*>(std::calloc(1, sizeof(struct libdecor)));
  if (!ctx) {
    return nullptr;
  }
  ctx->display = display;
  ctx->iface = iface;
  ctx->ref_count = 1;
  return ctx;
}

void libdecor_unref(struct libdecor* context) {
  if (!context) {
    return;
  }
  if (--context->ref_count > 0) {
    return;
  }
  while (context->frames) {
    struct libdecor_frame* f = context->frames;
    context->frames = f->next;
    std::free(f);
  }
  std::free(context);
}

int libdecor_get_fd(struct libdecor* context) {
  return context ? wl_display_get_fd(context->display) : -1;
}

struct wl_display* libdecor_get_wl_display(struct libdecor* context) {
  return context ? context->display : nullptr;
}

static void DispatchConfigureIfPending(struct libdecor_frame* frame) {
  if (!frame || !frame->configure_pending) {
    return;
  }
  frame->configure_pending = false;
  if (frame->iface && frame->iface->configure) {
    struct libdecor_configuration cfg{};
    cfg.has_size = false;
    cfg.window_state = frame->window_state;
    frame->iface->configure(frame, &cfg, frame->user_data);
  }
}

int libdecor_dispatch(struct libdecor* context, int timeout) {
  (void)timeout;
  if (!context) {
    return -1;
  }
  for (struct libdecor_frame* f = context->frames; f != nullptr; f = f->next) {
    DispatchConfigureIfPending(f);
  }
  (void)wl_display_dispatch_pending(context->display);
  (void)wl_display_flush(context->display);
  const int n = wl_display_dispatch(context->display);
  return n < 0 ? -1 : n;
}

struct libdecor_frame* libdecor_decorate(struct libdecor* context,
                                         struct wl_surface* surface,
                                         const struct libdecor_frame_interface* iface,
                                         void* user_data) {
  if (!context || !surface) {
    return nullptr;
  }
  auto* frame = static_cast<struct libdecor_frame*>(std::calloc(1, sizeof(struct libdecor_frame)));
  if (!frame) {
    return nullptr;
  }
  frame->context = context;
  frame->surface = surface;
  frame->iface = iface;
  frame->user_data = user_data;
  frame->ref_count = 1;
  frame->window_state = LIBDECOR_WINDOW_STATE_ACTIVE;
  frame->visible = true;
  frame->floating = true;
  frame->next = context->frames;
  context->frames = frame;
  return frame;
}

void libdecor_frame_ref(struct libdecor_frame* frame) {
  if (frame) {
    ++frame->ref_count;
  }
}

void libdecor_frame_unref(struct libdecor_frame* frame) {
  if (!frame) {
    return;
  }
  if (--frame->ref_count > 0) {
    return;
  }
  if (frame->context) {
    struct libdecor_frame** prev = &frame->context->frames;
    while (*prev) {
      if (*prev == frame) {
        *prev = frame->next;
        break;
      }
      prev = &(*prev)->next;
    }
  }
  std::free(frame);
}

void libdecor_frame_set_title(struct libdecor_frame* frame, const char* title) {
  (void)frame;
  (void)title;
}

void libdecor_frame_set_app_id(struct libdecor_frame* frame, const char* app_id) {
  (void)frame;
  (void)app_id;
}

void libdecor_frame_set_min_content_size(struct libdecor_frame* frame,
                                         int min_width,
                                         int min_height) {
  if (!frame) return;
  frame->min_content_width = min_width;
  frame->min_content_height = min_height;
}

void libdecor_frame_set_max_content_size(struct libdecor_frame* frame,
                                         int max_width,
                                         int max_height) {
  if (!frame) return;
  frame->max_content_width = max_width;
  frame->max_content_height = max_height;
}

void libdecor_frame_set_fullscreen(struct libdecor_frame* frame, struct wl_output* output) {
  (void)output;
  if (!frame) return;
  frame->window_state |= LIBDECOR_WINDOW_STATE_FULLSCREEN;
  frame->floating = false;
}

void libdecor_frame_unset_fullscreen(struct libdecor_frame* frame) {
  if (!frame) return;
  frame->window_state &= ~static_cast<uint32_t>(LIBDECOR_WINDOW_STATE_FULLSCREEN);
  frame->floating = (frame->window_state & LIBDECOR_WINDOW_STATE_MAXIMIZED) == 0u;
}

void libdecor_frame_set_maximized(struct libdecor_frame* frame) {
  if (!frame) return;
  frame->window_state |= LIBDECOR_WINDOW_STATE_MAXIMIZED;
  frame->floating = false;
}

void libdecor_frame_unset_maximized(struct libdecor_frame* frame) {
  if (!frame) return;
  frame->window_state &= ~static_cast<uint32_t>(LIBDECOR_WINDOW_STATE_MAXIMIZED);
  frame->floating = (frame->window_state & LIBDECOR_WINDOW_STATE_FULLSCREEN) == 0u;
}

void libdecor_frame_set_minimized(struct libdecor_frame* frame) {
  (void)frame;
}

void libdecor_frame_set_visibility(struct libdecor_frame* frame, bool visible) {
  if (frame) {
    frame->visible = visible;
  }
}

bool libdecor_frame_is_visible(struct libdecor_frame* frame) {
  return frame ? frame->visible : false;
}

bool libdecor_frame_is_floating(struct libdecor_frame* frame) {
  return frame ? frame->floating : true;
}

void libdecor_frame_map(struct libdecor_frame* frame) {
  if (!frame) {
    return;
  }
  frame->mapped = true;
  frame->configure_pending = true;
  DispatchConfigureIfPending(frame);
}

void libdecor_frame_commit(struct libdecor_frame* frame,
                           struct libdecor_state* state,
                           struct libdecor_configuration* configuration) {
  (void)configuration;
  if (!frame) {
    return;
  }
  if (state) {
    frame->content_width = state->width;
    frame->content_height = state->height;
    frame->window_state = state->window_state;
  }
  if (frame->iface && frame->iface->commit) {
    frame->iface->commit(frame, frame->user_data);
  }
}

void libdecor_frame_toplevel_commit(struct libdecor_frame* frame) {
  if (frame && frame->iface && frame->iface->commit) {
    frame->iface->commit(frame, frame->user_data);
  }
}

void libdecor_frame_close(struct libdecor_frame* frame) {
  if (frame && frame->iface && frame->iface->close) {
    frame->iface->close(frame, frame->user_data);
  }
}

int libdecor_frame_get_content_width(struct libdecor_frame* frame) {
  return frame ? frame->content_width : 0;
}

int libdecor_frame_get_content_height(struct libdecor_frame* frame) {
  return frame ? frame->content_height : 0;
}

struct wl_surface* libdecor_frame_get_wl_surface(struct libdecor_frame* frame) {
  return frame ? frame->surface : nullptr;
}

struct xdg_surface* libdecor_frame_get_xdg_surface(struct libdecor_frame* frame) {
  return frame ? frame->xdg_surf : nullptr;
}

struct xdg_toplevel* libdecor_frame_get_xdg_toplevel(struct libdecor_frame* frame) {
  return frame ? frame->xdg_tl : nullptr;
}

bool libdecor_configuration_get_content_size(struct libdecor_configuration* configuration,
                                             struct libdecor_frame* frame,
                                             int* width,
                                             int* height) {
  (void)frame;
  if (!configuration || !configuration->has_size) {
    return false;
  }
  if (width) *width = configuration->width;
  if (height) *height = configuration->height;
  return true;
}

bool libdecor_configuration_get_window_state(struct libdecor_configuration* configuration,
                                             uint32_t* window_state) {
  if (!configuration) {
    return false;
  }
  if (window_state) {
    *window_state = configuration->window_state;
  }
  return true;
}

struct libdecor_state* libdecor_state_new(int width, int height) {
  auto* s = static_cast<struct libdecor_state*>(std::calloc(1, sizeof(struct libdecor_state)));
  if (!s) {
    return nullptr;
  }
  s->width = width;
  s->height = height;
  s->window_state = LIBDECOR_WINDOW_STATE_ACTIVE;
  return s;
}

void libdecor_state_free(struct libdecor_state* state) {
  std::free(state);
}

int libdecor_state_get_content_width(struct libdecor_state* state) {
  return state ? state->width : 0;
}

int libdecor_state_get_content_height(struct libdecor_state* state) {
  return state ? state->height : 0;
}

uint32_t libdecor_state_get_window_state(struct libdecor_state* state) {
  return state ? state->window_state : 0u;
}

} // extern "C"
