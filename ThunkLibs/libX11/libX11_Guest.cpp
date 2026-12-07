// SPDX-License-Identifier: MIT
/*
$info$
tags: thunklibs|X11
$end_info$
*/

#include "X11BridgeRuntime.h"
#include "common/Guest.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "thunkgen_guest_libX11.inl"

LOAD_LIB(libX11)

namespace {

constexpr uint32_t kGuestDisplayMagic = 0x46584450u;
constexpr size_t kMaxGuestDisplays = 64;

struct alignas(16) GuestXScreen {
  uint8_t bytes[128];
};
static_assert(sizeof(GuestXScreen) == 128, "Screen size must match x86-64 Xlib");

struct alignas(16) GuestXVisual {
  void* ext_data;
  unsigned long visualid;
  int c_class;
  int pad0;
  unsigned long red_mask;
  unsigned long green_mask;
  unsigned long blue_mask;
  int bits_per_rgb;
  int map_entries;
};

struct alignas(16) GuestDisplayWrapper {
  uint8_t xlib_display[296];
  GuestXScreen screen;
  GuestXVisual visual;
  uint32_t magic;
  Display* host_dpy;
};
static_assert(offsetof(GuestDisplayWrapper, xlib_display) == 0,
              "xlib_display must sit at wrapper base");

GuestDisplayWrapper* g_wrappers[kMaxGuestDisplays] = {};

template <typename T>
void WriteOffset(void* base, size_t offset, T value) {
  std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(T));
}

void RegisterWrapper(GuestDisplayWrapper* wrapper) {
  for (size_t i = 0; i < kMaxGuestDisplays; ++i) {
    GuestDisplayWrapper* expected = nullptr;
    if (__atomic_compare_exchange_n(&g_wrappers[i], &expected, wrapper, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      return;
    }
  }
}

GuestDisplayWrapper* FindWrapper(Display* display) {
  if (!display) {
    return nullptr;
  }
  auto* candidate = reinterpret_cast<GuestDisplayWrapper*>(display);
  for (size_t i = 0; i < kMaxGuestDisplays; ++i) {
    if (__atomic_load_n(&g_wrappers[i], __ATOMIC_ACQUIRE) == candidate) {
      return (candidate->magic == kGuestDisplayMagic) ? candidate : nullptr;
    }
  }
  return nullptr;
}

void UnregisterWrapper(GuestDisplayWrapper* wrapper) {
  for (size_t i = 0; i < kMaxGuestDisplays; ++i) {
    GuestDisplayWrapper* expected = wrapper;
    if (__atomic_compare_exchange_n(&g_wrappers[i], &expected, nullptr, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      return;
    }
  }
}

Display* UnwrapDisplay(Display* display) {
  if (auto* wrapper = FindWrapper(display)) {
    return wrapper->host_dpy;
  }
  return display;
}

} // namespace

extern "C" {

Display* XOpenDisplay(const char* display_name) {
  Display* host_dpy = fex_XOpenDisplay(display_name);
  if (!host_dpy) {
    return nullptr;
  }
  auto* wrapper = static_cast<GuestDisplayWrapper*>(std::calloc(1, sizeof(GuestDisplayWrapper)));
  if (!wrapper) {
    return host_dpy;
  }
  wrapper->magic = kGuestDisplayMagic;
  wrapper->host_dpy = host_dpy;

  wrapper->visual.visualid = 0x21ul;
  wrapper->visual.c_class = 4;
  wrapper->visual.red_mask = 0xff0000ul;
  wrapper->visual.green_mask = 0x00ff00ul;
  wrapper->visual.blue_mask = 0x0000fful;
  wrapper->visual.bits_per_rgb = 8;
  wrapper->visual.map_entries = 256;

  // Populate x86-64 Xlib Screen fields read by guest macros (DefaultRootWindow, etc.).
  WriteOffset<Display*>(&wrapper->screen, 8, reinterpret_cast<Display*>(wrapper));
  WriteOffset<Window>(&wrapper->screen, 16, fex_XDefaultRootWindow(host_dpy));
  WriteOffset<int>(&wrapper->screen, 24, 800);
  WriteOffset<int>(&wrapper->screen, 28, 600);
  WriteOffset<int>(&wrapper->screen, 56, 24);
  WriteOffset<void*>(&wrapper->screen, 64, &wrapper->visual);
  WriteOffset<Colormap>(&wrapper->screen, 80, 1);
  WriteOffset<unsigned long>(&wrapper->screen, 88, 0x00fffffful);
  WriteOffset<unsigned long>(&wrapper->screen, 96, 0x00000000ul);

  // Populate x86-64 Xlib Display fields: default_screen (224), nscreens (228), screens (232).
  WriteOffset<int>(wrapper->xlib_display, 224, 0);
  WriteOffset<int>(wrapper->xlib_display, 228, 1);
  WriteOffset<GuestXScreen*>(wrapper->xlib_display, 232, &wrapper->screen);

  RegisterWrapper(wrapper);
  return reinterpret_cast<Display*>(wrapper);
}

int XCloseDisplay(Display* display) {
  auto* wrapper = FindWrapper(display);
  if (!wrapper) {
    return fex_XCloseDisplay(display);
  }
  Display* host_dpy = wrapper->host_dpy;
  UnregisterWrapper(wrapper);
  std::free(wrapper);
  return fex_XCloseDisplay(host_dpy);
}

int XDefaultScreen(Display* display) {
  return fex_XDefaultScreen(UnwrapDisplay(display));
}

Window XDefaultRootWindow(Display* display) {
  return fex_XDefaultRootWindow(UnwrapDisplay(display));
}

Window XRootWindow(Display* display, int screen_number) {
  return fex_XRootWindow(UnwrapDisplay(display), screen_number);
}

Window XCreateSimpleWindow(Display* display, Window parent, int x, int y,
                           unsigned int width, unsigned int height,
                           unsigned int border_width, unsigned long border,
                           unsigned long background) {
  return fex_XCreateSimpleWindow(UnwrapDisplay(display), parent, x, y, width, height,
                                 border_width, border, background);
}

int XDestroyWindow(Display* display, Window w) {
  return fex_XDestroyWindow(UnwrapDisplay(display), w);
}

int XMapWindow(Display* display, Window w) {
  return fex_XMapWindow(UnwrapDisplay(display), w);
}

int XStoreName(Display* display, Window w, const char* window_name) {
  return fex_XStoreName(UnwrapDisplay(display), w, window_name);
}

int XSelectInput(Display* display, Window w, long event_mask) {
  return fex_XSelectInput(UnwrapDisplay(display), w, event_mask);
}

GC XCreateGC(Display* display, Drawable d, unsigned long valuemask, const void* values) {
  return fex_XCreateGC(UnwrapDisplay(display), d, valuemask, values);
}

int XFreeGC(Display* display, GC gc) {
  return fex_XFreeGC(UnwrapDisplay(display), gc);
}

int XSetForeground(Display* display, GC gc, unsigned long foreground) {
  return fex_XSetForeground(UnwrapDisplay(display), gc, foreground);
}

int XFillRectangle(Display* display, Drawable d, GC gc, int x, int y,
                   unsigned int width, unsigned int height) {
  return fex_XFillRectangle(UnwrapDisplay(display), d, gc, x, y, width, height);
}

XImage* XCreateImage(Display* display, void* visual, unsigned int depth, int format,
                     int offset, char* data, unsigned int width, unsigned int height,
                     int bitmap_pad, int bytes_per_line) {
  (void)display;
  (void)visual;
  if (width == 0 || height == 0 ||
      width > static_cast<unsigned int>(std::numeric_limits<int>::max()) ||
      height > static_cast<unsigned int>(std::numeric_limits<int>::max()) ||
      (bytes_per_line <= 0 &&
       width > static_cast<unsigned int>(std::numeric_limits<int>::max()) / 4u)) {
    return nullptr;
  }
  auto* img = static_cast<XImage*>(std::calloc(1, sizeof(XImage)));
  if (!img) {
    return nullptr;
  }
  img->width = static_cast<int>(width);
  img->height = static_cast<int>(height);
  img->xoffset = offset;
  img->format = format;
  img->data = data;
  img->bitmap_unit = 32;
  img->bitmap_pad = (bitmap_pad > 0) ? bitmap_pad : 32;
  img->depth = static_cast<int>(depth);
  img->bits_per_pixel = 32;
  img->bytes_per_line = (bytes_per_line > 0) ? bytes_per_line : static_cast<int>(width * 4u);
  return img;
}

int XDestroyImage(XImage* img) {
  if (!img) {
    return 0;
  }
  std::free(img->data);
  std::free(img);
  return 1;
}

int XPutImage(Display* display, Drawable d, GC gc, XImage* image,
              int src_x, int src_y, int dest_x, int dest_y,
              unsigned int width, unsigned int height) {
  return fex_XPutImage(UnwrapDisplay(display), d, gc, image, src_x, src_y, dest_x, dest_y, width,
                       height);
}

int XFlush(Display* display) {
  return fex_XFlush(UnwrapDisplay(display));
}

int XSync(Display* display, Bool discard) {
  return fex_XSync(UnwrapDisplay(display), discard);
}

int XPending(Display* display) {
  return fex_XPending(UnwrapDisplay(display));
}

int XNextEvent(Display* display, XEvent* event_return) {
  int res = fex_XNextEvent(UnwrapDisplay(display), event_return);
  if (event_return && event_return->type != 0 && display) {
    event_return->xkey.display = display;
  }
  return res;
}

XVisualInfo* XGetVisualInfo(Display* dpy, long vinfo_mask, XVisualInfo* vinfo_template,
                            int* nitems_return) {
  (void)vinfo_mask;
  (void)vinfo_template;
  auto* info = static_cast<XVisualInfo*>(std::calloc(1, sizeof(XVisualInfo)));
  if (!info) {
    if (nitems_return) {
      *nitems_return = 0;
    }
    return nullptr;
  }
  auto* wrapper = FindWrapper(dpy);
  info->visual = wrapper ? reinterpret_cast<Visual*>(&wrapper->visual)
                         : reinterpret_cast<Visual*>(static_cast<uintptr_t>(0x21u));
  info->visualid = 0x21ul;
  info->screen = 0;
  info->depth = 24;
  info->c_class = 4;
  info->red_mask = 0xff0000ul;
  info->green_mask = 0x00ff00ul;
  info->blue_mask = 0x0000fful;
  info->colormap_size = 256;
  info->bits_per_rgb = 8;
  if (nitems_return) {
    *nitems_return = 1;
  }
  return info;
}

int XMatchVisualInfo(Display* dpy, int screen, int depth, int clazz, XVisualInfo* vinfo_return) {
  (void)screen;
  if (!vinfo_return) {
    return 0;
  }
  if ((depth != 24 && depth != 32) || clazz != 4) {
    return 0;
  }
  auto* wrapper = FindWrapper(dpy);
  std::memset(vinfo_return, 0, sizeof(*vinfo_return));
  vinfo_return->visual = wrapper ? reinterpret_cast<Visual*>(&wrapper->visual)
                                 : reinterpret_cast<Visual*>(static_cast<uintptr_t>(0x21u));
  vinfo_return->visualid = 0x21ul;
  vinfo_return->screen = 0;
  vinfo_return->depth = depth;
  vinfo_return->c_class = 4;
  vinfo_return->red_mask = 0xff0000ul;
  vinfo_return->green_mask = 0x00ff00ul;
  vinfo_return->blue_mask = 0x0000fful;
  vinfo_return->colormap_size = 256;
  vinfo_return->bits_per_rgb = 8;
  return 1;
}

VisualID XVisualIDFromVisual(Visual* visual) {
  if (!visual) {
    return 0;
  }
  if (reinterpret_cast<uintptr_t>(visual) == 0x21u) {
    return 0x21ul;
  }
  return reinterpret_cast<const GuestXVisual*>(visual)->visualid;
}

Visual* XDefaultVisual(Display* dpy, int screen_number) {
  (void)screen_number;
  if (auto* wrapper = FindWrapper(dpy)) {
    return reinterpret_cast<Visual*>(&wrapper->visual);
  }
  return reinterpret_cast<Visual*>(static_cast<uintptr_t>(0x21u));
}

char* XDisplayString(Display* dpy) {
  (void)dpy;
  return const_cast<char*>(":0");
}

int XScreenNumberOfScreen(void* screen) {
  (void)screen;
  return 0;
}

int XGetWindowAttributes(Display* dpy, Window w, void* window_attributes_return) {
  (void)w;
  if (!window_attributes_return) {
    return 0;
  }
  std::memset(window_attributes_return, 0, 136);
  auto* wrapper = FindWrapper(dpy);
  WriteOffset<int>(window_attributes_return, 8, 800);
  WriteOffset<int>(window_attributes_return, 12, 600);
  WriteOffset<int>(window_attributes_return, 20, 24);
  WriteOffset<Visual*>(window_attributes_return, 24, XDefaultVisual(dpy, 0));
  WriteOffset<Window>(window_attributes_return, 32, fex_XDefaultRootWindow(UnwrapDisplay(dpy)));
  WriteOffset<int>(window_attributes_return, 40, 1); // InputOutput
  WriteOffset<Colormap>(window_attributes_return, 80, 1);
  WriteOffset<Bool>(window_attributes_return, 88, 1);
  WriteOffset<int>(window_attributes_return, 92, 2); // IsViewable
  if (wrapper) {
    WriteOffset<GuestXScreen*>(window_attributes_return, 128, &wrapper->screen);
  }
  return 1;
}

typedef int (*GuestXErrorHandler)(Display*, void*);
typedef int (*GuestXIOErrorHandler)(Display*);
static GuestXErrorHandler g_x_error_handler = nullptr;
static GuestXIOErrorHandler g_x_io_error_handler = nullptr;

GuestXErrorHandler XSetErrorHandler(GuestXErrorHandler handler) {
  return __atomic_exchange_n(&g_x_error_handler, handler, __ATOMIC_ACQ_REL);
}

GuestXIOErrorHandler XSetIOErrorHandler(GuestXIOErrorHandler handler) {
  return __atomic_exchange_n(&g_x_io_error_handler, handler, __ATOMIC_ACQ_REL);
}

Colormap XCreateColormap(Display* dpy, Window w, Visual* visual, int alloc) {
  (void)dpy;
  (void)w;
  (void)visual;
  (void)alloc;
  return 1;
}

Window XCreateWindow(Display* dpy, Window parent, int x, int y,
                     unsigned int width, unsigned int height,
                     unsigned int border_width, int depth, unsigned int clazz,
                     Visual* visual, unsigned long valuemask,
                     XSetWindowAttributes* attributes) {
  (void)depth;
  (void)clazz;
  (void)visual;
  (void)valuemask;
  (void)attributes;
  return fex_XCreateSimpleWindow(UnwrapDisplay(dpy), parent, x, y, width, height, border_width, 0,
                                 0);
}

void XSetStandardProperties(Display* dpy, Window w, const char* window_name,
                            const char* icon_name, Pixmap icon_pixmap,
                            char** argv, int argc, XSizeHints* hints) {
  (void)icon_name;
  (void)icon_pixmap;
  (void)argv;
  (void)argc;
  (void)hints;
  if (window_name) {
    (void)fex_XStoreName(UnwrapDisplay(dpy), w, window_name);
  }
}

void XSetNormalHints(Display* dpy, Window w, XSizeHints* hints) {
  (void)dpy;
  (void)w;
  (void)hints;
}

int XFree(void* data) {
  std::free(data);
  return 1;
}

int XLookupString(XKeyEvent* event_struct, char* buffer_return, int bytes_buffer,
                  KeySym* keysym_return, void* status_in_out) {
  (void)status_in_out;
  if (keysym_return) {
    *keysym_return = 0;
  }
  if (!event_struct) {
    return 0;
  }
  if (event_struct->keycode == 27u) {
    if (buffer_return && bytes_buffer > 0) {
      buffer_return[0] = 0x1b;
    }
    if (keysym_return) {
      *keysym_return = 0xff1bul;
    }
    return 1;
  }
  if (event_struct->keycode >= 32u && event_struct->keycode <= 126u) {
    if (buffer_return && bytes_buffer > 0) {
      buffer_return[0] = static_cast<char>(event_struct->keycode);
    }
    if (keysym_return) {
      *keysym_return = static_cast<KeySym>(event_struct->keycode);
    }
    return 1;
  }
  return 0;
}

int XInitThreads(void) {
  return 1;
}

Atom XInternAtom(Display* dpy, const char* atom_name, Bool only_if_exists) {
  (void)dpy;
  (void)only_if_exists;
  if (!atom_name) {
    return 0;
  }
  if (std::strcmp(atom_name, "WM_PROTOCOLS") == 0) {
    return 1;
  }
  if (std::strcmp(atom_name, "WM_DELETE_WINDOW") == 0) {
    return 2;
  }
  Atom h = 2166136261ul;
  for (const char* p = atom_name; *p; ++p) {
    h ^= static_cast<unsigned char>(*p);
    h *= 16777619ul;
  }
  return (h == 0) ? 3ul : h;
}

int XSetWMProtocols(Display* dpy, Window w, Atom* protocols, int count) {
  (void)dpy;
  (void)w;
  (void)protocols;
  (void)count;
  return 1;
}

int XChangeProperty(Display* dpy, Window w, Atom property, Atom type, int format, int mode,
                    const unsigned char* data, int nelements) {
  (void)dpy;
  (void)w;
  (void)property;
  (void)type;
  (void)format;
  (void)mode;
  (void)data;
  (void)nelements;
  return 1;
}

int XResizeWindow(Display* dpy, Window w, unsigned int width, unsigned int height) {
  return fex_XResizeWindow(UnwrapDisplay(dpy), w, width, height);
}

KeySym XLookupKeysym(XKeyEvent* ev, int index) {
  (void)index;
  if (!ev) {
    return 0;
  }
  switch (ev->keycode) {
    case 27u:
    case 0xff1bu:
      return 0xff1bul;
    case 37u:
    case 113u:
    case 0xff51u:
      return 0xff51ul;
    case 38u:
    case 111u:
    case 0xff52u:
      return 0xff52ul;
    case 39u:
    case 114u:
    case 0xff53u:
      return 0xff53ul;
    case 40u:
    case 116u:
    case 0xff54u:
      return 0xff54ul;
    default:
      if (ev->keycode >= 32u && ev->keycode <= 126u) {
        return static_cast<KeySym>(ev->keycode);
      }
      return 0;
  }
}

int XParseGeometry(const char* parsestring, int* x_return, int* y_return,
                   unsigned int* width_return, unsigned int* height_return) {
  if (!parsestring || !*parsestring) {
    return 0;
  }
  const char* p = parsestring;
  if (*p == '=') {
    ++p;
  }
  int mask = 0;
  unsigned int w = 0;
  unsigned int h = 0;
  int x = 0;
  int y = 0;

  auto parse_uint = [](const char*& s, unsigned int& out) -> bool {
    if (*s < '0' || *s > '9') {
      return false;
    }
    unsigned int val = 0;
    while (*s >= '0' && *s <= '9') {
      val = val * 10u + static_cast<unsigned int>(*s - '0');
      ++s;
    }
    out = val;
    return true;
  };

  if (*p >= '0' && *p <= '9') {
    if (!parse_uint(p, w)) {
      return 0;
    }
    mask |= 0x0004;
  }
  if (*p == 'x' || *p == 'X') {
    ++p;
    if (!parse_uint(p, h)) {
      return 0;
    }
    mask |= 0x0008;
  }
  if (*p == '+' || *p == '-') {
    const bool neg = (*p == '-');
    ++p;
    if (*p == '-') {
      return 0;
    }
    unsigned int ux = 0;
    if (!parse_uint(p, ux) || ux > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
      return 0;
    }
    x = neg ? -static_cast<int>(ux) : static_cast<int>(ux);
    mask |= 0x0001 | (neg ? 0x0010 : 0);
  }
  if (*p == '+' || *p == '-') {
    const bool neg = (*p == '-');
    ++p;
    if (*p == '-') {
      return 0;
    }
    unsigned int uy = 0;
    if (!parse_uint(p, uy) || uy > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
      return 0;
    }
    y = neg ? -static_cast<int>(uy) : static_cast<int>(uy);
    mask |= 0x0002 | (neg ? 0x0020 : 0);
  }
  if (*p != '\0') {
    return 0;
  }
  if ((mask & 0x0004) && width_return) *width_return = w;
  if ((mask & 0x0008) && height_return) *height_return = h;
  if ((mask & 0x0001) && x_return) *x_return = x;
  if ((mask & 0x0002) && y_return) *y_return = y;
  return mask;
}

} // extern "C"
