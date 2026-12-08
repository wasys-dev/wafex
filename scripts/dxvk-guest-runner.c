#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_console_fd = -1;
static time_t g_last_app_output = 0;
static int g_saw_swapchain = 0;
static int g_saw_present_frames_ok = 0;
static const char* g_swapchain_marker = "DXVK_SWAPCHAIN_CALL";
static const char* g_done_marker = "DXVK_PRESENT_FRAMES_OK";
static char g_app_fail_marker[64] = "";
static char g_custom_app_match[64] = {0};
static char g_custom_app_cwd[1024] = {0};
static int g_saw_split_noop_entry = 0;
static int g_saw_split_win_entry = 0;
static int g_saw_split_win_createwin = 0;
static int g_saw_split_win_first_msg = 0;

struct runner_profile {
  const char* name;
  const char* pe_path;
  const char* alt_pe_path;
  const char* swapchain_marker;
  const char* done_marker;
};

static const struct runner_profile k_profiles[] = {
  {"d3d11-probe", "C:\\windows\\system32\\dxvk_present.exe", NULL, "DXVK_SWAPCHAIN_CALL", "DXVK_PRESENT_FRAMES_OK"},
  {"d3d9-triangle", "C:\\windows\\system32\\d3d9-triangle.exe", "C:\\windows\\system32\\d3d9_triangle.exe", "DX9_FRAME0_OK", "DX9_FRAMES_OK"},
  {"d3d9-cube", "C:\\windows\\system32\\d3d9_cube.exe", "C:\\windows\\system32\\d3d9-cube.exe", "DX9_CUBE_FRAME0_OK", "DX9_CUBE_FRAMES_OK"},
  {"d3d11-triangle", "C:\\windows\\system32\\d3d11-triangle.exe", "C:\\windows\\system32\\d3d11_triangle.exe", "DX11_SWAPCHAIN_OK", "DX11_FRAMES_OK"},
  {"d3d11-cube", "C:\\windows\\system32\\d3d11_cube.exe", "C:\\windows\\system32\\d3d11-cube.exe", "DX11_CUBE_SWAPCHAIN_OK", "DX11_CUBE_FRAMES_OK"},
  {"d3d11-scene", "C:\\windows\\system32\\d3d11_scene.exe", "C:\\windows\\system32\\d3d11-scene.exe", "DX11_SCENE_SWAPCHAIN_OK", "DX11_SCENE_FRAMES_OK"},
  {"d3d11-minigame", "C:\\windows\\system32\\d3d11_minigame.exe", "C:\\windows\\system32\\d3d11-minigame.exe", "MINIGAME_READY_OK", "MINIGAME_EXIT_OK"},
  {"wow64-probe", "C:\\windows\\system32\\wow64_probe.exe", "C:\\windows\\system32\\wow64-probe.exe", "WOW64_PROBE_OK", "WOW64_PROBE_OK"},
  {"input-probe", "C:\\windows\\system32\\input_probe.exe", "C:\\windows\\system32\\input-probe.exe", "INPUT_PROBE_OK", "INPUT_PROBE_OK"},
  {"audio-probe", "C:\\windows\\system32\\audio_probe.exe", "C:\\windows\\system32\\audio-probe.exe", "AUDIO_PROBE_OK", "AUDIO_PROBE_OK"},
  {"startup-split", "C:\\windows\\system32\\pe_noop.exe", NULL, "STARTUP_SPLIT_OK", "STARTUP_SPLIT_OK"},
  {"vulkan-readback", "/usr/local/bin/vulkan-readback-guest", NULL, "VK_READBACK_COHERENT_OK", "VK_READBACK_COHERENT_OK"},
  {"custom-app", NULL, NULL, NULL, NULL},
};

static const struct runner_profile* resolve_runner_profile(void) {
  static char prof_buf[64];
  const char* name = getenv("DXVK_RUNNER_PROFILE");
  if (!name || !*name) {
    int fd = open("/etc/dxvk-runner-profile", O_RDONLY);
    if (fd >= 0) {
      ssize_t n = read(fd, prof_buf, sizeof(prof_buf) - 1);
      close(fd);
      if (n > 0) {
        prof_buf[n] = '\0';
        while (n > 0 && (prof_buf[n - 1] == '\n' || prof_buf[n - 1] == '\r' ||
                           prof_buf[n - 1] == ' ' || prof_buf[n - 1] == '\t')) {
          prof_buf[--n] = '\0';
        }
        if (prof_buf[0] != '\0') name = prof_buf;
      }
    }
  }
  if (!name || !*name) name = "d3d11-probe";
  for (size_t i = 0; i < sizeof(k_profiles) / sizeof(k_profiles[0]); ++i) {
    if (strcmp(name, k_profiles[i].name) == 0) {
      return &k_profiles[i];
    }
  }
  return NULL;
}

static int win_pe_exists(const char* prefix, const char* win_pe_path) {
  if (!win_pe_path || !*win_pe_path) return 0;
  const char* rel = ((win_pe_path[0] == 'C' || win_pe_path[0] == 'c') &&
                     win_pe_path[1] == ':' &&
                     (win_pe_path[2] == '\\' || win_pe_path[2] == '/'))
                        ? win_pe_path + 2
                        : win_pe_path;
  char unix_path[512];
  int n = snprintf(unix_path, sizeof(unix_path), "%s/drive_c%s%s", prefix,
                   (rel[0] == '\\' || rel[0] == '/') ? "" : "/", rel);
  if (n < 0 || (size_t)n >= sizeof(unix_path)) return 0;
  for (char* p = unix_path; *p; ++p) {
    if (*p == '\\') *p = '/';
  }
  struct stat st;
  return stat(unix_path, &st) == 0 && S_ISREG(st.st_mode);
}

static const char* select_existing_pe(const struct runner_profile* prof) {
  if (prof->pe_path && prof->pe_path[0] == '/') return prof->pe_path;
  const char* prefix = getenv("WINEPREFIX");
  if (!prefix || !*prefix) prefix = "/tmp/wineprefix";
  if (win_pe_exists(prefix, prof->pe_path)) {
    return prof->pe_path;
  }
  if (prof->alt_pe_path && win_pe_exists(prefix, prof->alt_pe_path)) {
    return prof->alt_pe_path;
  }
  return prof->alt_pe_path ? prof->alt_pe_path : prof->pe_path;
}

static void log_line(const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n >= (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
  if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
  buf[n] = '\0';
  if (g_console_fd >= 0) {
    (void)!write(g_console_fd, buf, (size_t)n);
  } else {
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
  }
}

static int env_flag_enabled(const char* name) {
  const char* v = getenv(name);
  return v && strcmp(v, "1") == 0;
}

static int parse_timeout_sec_from_ms_env(const char* name, int default_sec) {
  const char* v = getenv(name);
  if (!v || !*v) return default_sec;
  char* end = NULL;
  errno = 0;
  long long ms = strtoll(v, &end, 10);
  if (errno != 0 || end == v || *end != '\0' || ms <= 0) return default_sec;
  long long sec = (ms + 999LL) / 1000LL;
  if (sec < 1) sec = 1;
  if (sec > 86400) sec = 86400;
  return (int)sec;
}

static int parse_timeout_sec_from_file(const char* path, int default_sec, int max_sec) {
  FILE* fp = fopen(path, "r");
  if (!fp) return default_sec;
  char buf[64];
  size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
  fclose(fp);
  if (n == 0) return default_sec;
  buf[n] = '\0';
  char* end = NULL;
  errno = 0;
  long val = strtol(buf, &end, 10);
  if (errno != 0 || end == buf) return default_sec;
  while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
  if (*end != '\0') return default_sec;
  if (val < 60) val = 60;
  if (val > max_sec) val = max_sec;
  return (int)val;
}

static int timeout_file_max_sec_for_profile(const struct runner_profile* profile) {
  return profile && strcmp(profile->name, "custom-app") == 0 ? 86400 : 1800;
}

static void apply_dxvk_log_level_from_file(const char* path) {
  FILE* fp = fopen(path, "r");
  if (!fp) return;
  char buf[32];
  size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
  fclose(fp);
  if (n == 0) return;
  buf[n] = '\0';
  char* s = buf;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
    s[--len] = '\0';
  }
  if (len == 0) return;
  setenv("DXVK_LOG_LEVEL", s, 1);
  setenv("DXVK_LOG_PATH", "none", 1);
}

static int decode_wait_status(int st) {
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  if (WIFSIGNALED(st)) return -WTERMSIG(st);
  return -1;
}

static int remove_tree_no_follow(const char* path) {
  struct stat st;
  if (lstat(path, &st) != 0) return 0;
  if (!S_ISDIR(st.st_mode)) {
    return unlink(path) == 0 ? 1 : 0;
  }
  DIR* d = opendir(path);
  if (!d) return 0;
  int removed = 0;
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    char child[1024];
    int n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
    if (n > 0 && (size_t)n < sizeof(child)) {
      removed += remove_tree_no_follow(child);
    }
  }
  closedir(d);
  if (rmdir(path) == 0) removed++;
  return removed;
}

static void scrub_stale_tmp_sockets(void) {
  (void)umount2("/run/user/0/wine", MNT_DETACH);
  int removed = 0;
  DIR* d = opendir("/tmp");
  if (d) {
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      if (strcmp(e->d_name, "wineprefix") == 0) continue;
      int is_xlock = (strncmp(e->d_name, ".X", 2) == 0 && strstr(e->d_name, "-lock") != NULL);
      int is_wine = (strncmp(e->d_name, ".wine-", 6) == 0 || strncmp(e->d_name, "wine-", 5) == 0);
      if (is_xlock || is_wine) {
        char full[512];
        int n = snprintf(full, sizeof(full), "/tmp/%s", e->d_name);
        if (n > 0 && (size_t)n < sizeof(full)) {
          removed += remove_tree_no_follow(full);
        }
      }
    }
    closedir(d);
  }
  mkdir("/tmp/.X11-unix", 01777);
  chmod("/tmp/.X11-unix", 01777);
  DIR* xd = opendir("/tmp/.X11-unix");
  if (xd) {
    struct dirent* e;
    while ((e = readdir(xd)) != NULL) {
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      if (e->d_name[0] == 'X') {
        char full[512];
        int n = snprintf(full, sizeof(full), "/tmp/.X11-unix/%s", e->d_name);
        if (n > 0 && (size_t)n < sizeof(full)) {
          removed += remove_tree_no_follow(full);
        }
      }
    }
    closedir(xd);
  }
  log_line("DXVK_TMP_SCRUBBED removed=%d", removed);
}

static int is_wasm_binary(const char* path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return 0;
  unsigned char magic[4] = {0, 0, 0, 0};
  ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);
  return (n == 4 && magic[0] == 0x00 && magic[1] == 'a' && magic[2] == 's' && magic[3] == 'm');
}

static int file_contains_str(const char* path, const char* needle) {
  FILE* f = fopen(path, "r");
  if (!f) return 0;
  char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  return strstr(buf, needle) != NULL;
}

static void log_meminfo_line(const char* tag) {
  if (!tag) return;
  FILE* mf = fopen("/proc/meminfo", "r");
  if (!mf) return;
  char line[256];
  char mem_total[256] = "unknown";
  char mem_avail[256] = "unknown";
  int saw_total = 0;
  int saw_avail = 0;
  while (fgets(line, sizeof(line), mf)) {
    if (strncmp(line, "MemTotal:", 9) == 0) {
      const char* p = line + 9;
      while (*p == ' ' || *p == '\t') ++p;
      snprintf(mem_total, sizeof(mem_total), "%s", p);
      mem_total[strcspn(mem_total, "\r\n")] = '\0';
      saw_total = 1;
    } else if (strncmp(line, "MemAvailable:", 13) == 0) {
      const char* p = line + 13;
      while (*p == ' ' || *p == '\t') ++p;
      snprintf(mem_avail, sizeof(mem_avail), "%s", p);
      mem_avail[strcspn(mem_avail, "\r\n")] = '\0';
      saw_avail = 1;
    }
    if (saw_total && saw_avail) break;
  }
  fclose(mf);
  log_line("%s MemTotal=%s MemAvailable=%s", tag, mem_total, mem_avail);
}

static void dump_oom_diagnostics(void) {
  log_meminfo_line("DXVK_MEMINFO");

  int kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
  if (kfd >= 0) {
    int matches = 0;
    for (int i = 0; i < 2048 && matches < 10; ++i) {
      char kbuf[1024];
      ssize_t n = read(kfd, kbuf, sizeof(kbuf) - 1);
      if (n < 0) {
        if (errno == EINTR || errno == EPIPE) continue;
        break;
      }
      if (n == 0) break;
      kbuf[n] = '\0';
      kbuf[strcspn(kbuf, "\r\n")] = '\0';
      if (strstr(kbuf, "Out of memory") || strstr(kbuf, "Killed process")) {
        log_line("DXVK_KMSG_OOM %s", kbuf);
        ++matches;
      }
    }
    close(kfd);
  }
}

static int read_trimmed_file(const char* path, char* buf, size_t buf_sz) {
  if (!path || !buf || buf_sz == 0) return 0;
  int fd = open(path, O_RDONLY);
  if (fd < 0) return 0;
  ssize_t n = read(fd, buf, buf_sz - 1);
  close(fd);
  if (n <= 0) {
    buf[0] = '\0';
    return 0;
  }
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                   buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
    buf[--n] = '\0';
  }
  return buf[0] != '\0';
}

static int is_standard_locale_env_name(const char* name) {
  return strcmp(name, "LANG") == 0 || strcmp(name, "LANGUAGE") == 0 || strncmp(name, "LC_", 3) == 0;
}

static void apply_custom_env_file(const char* path, int locale_only) {
  FILE* fp = fopen(path, "r");
  if (!fp) return;
  char line[2048];
  while (fgets(line, sizeof(line), fp)) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
      line[--len] = '\0';
    }
    if (len == 0) continue;
    char* eq = strchr(line, '=');
    if (!eq || eq == line) continue;
    *eq = '\0';
    if (!locale_only || is_standard_locale_env_name(line)) {
      setenv(line, eq + 1, 1);
    }
  }
  fclose(fp);
}

static void exec_wine_pe_custom(const char* pe_path, const char* args_file, int allow_direct) {
  const char* wineprefix = getenv("WINEPREFIX");
  char ready_path[512];
  if (!wineprefix || !*wineprefix) wineprefix = "/tmp/wineprefix";
  snprintf(ready_path, sizeof(ready_path), "%s/.fex-x11-ready", wineprefix);
  const int use_direct = allow_direct &&
                         !env_flag_enabled("DXVK_KEEP_WINE_X11_RUN") &&
                         access("/usr/lib/wine/wine64", X_OK) == 0 &&
                         access(ready_path, F_OK) == 0;
  const char* bin = use_direct ? "/usr/lib/wine/wine64" : "/usr/local/bin/wine-x11-run";
  const char* argv0 = use_direct ? "wine64" : "wine-x11-run";

  enum { MAX_CUSTOM_ARGS = 64 };
  static char arg_storage[MAX_CUSTOM_ARGS][1024];
  char* argv[MAX_CUSTOM_ARGS + 3];
  int argc = 0;
  argv[argc++] = (char*)argv0;
  argv[argc++] = (char*)pe_path;

  FILE* fp = args_file ? fopen(args_file, "r") : NULL;
  if (fp) {
    while (argc < MAX_CUSTOM_ARGS + 2 && fgets(arg_storage[argc - 2], sizeof(arg_storage[0]), fp)) {
      char* s = arg_storage[argc - 2];
      size_t len = strlen(s);
      while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
      }
      if (len == 0) continue;
      argv[argc++] = s;
    }
    fclose(fp);
  }
  argv[argc] = NULL;
  execv(bin, argv);
  _exit(127);
}

static void exec_wine_pe(const char* pe_path, const char* arg1, int allow_direct) {
  const char* wineprefix = getenv("WINEPREFIX");
  char ready_path[512];
  if (!wineprefix || !*wineprefix) wineprefix = "/tmp/wineprefix";
  snprintf(ready_path, sizeof(ready_path), "%s/.fex-x11-ready", wineprefix);
  if (allow_direct &&
      !env_flag_enabled("DXVK_KEEP_WINE_X11_RUN") &&
      access("/usr/lib/wine/wine64", X_OK) == 0 &&
      access(ready_path, F_OK) == 0) {
    if (arg1) {
      execl("/usr/lib/wine/wine64", "wine64", pe_path, arg1, (char*)NULL);
    } else {
      execl("/usr/lib/wine/wine64", "wine64", pe_path, (char*)NULL);
    }
  }
  if (arg1) {
    execl("/usr/local/bin/wine-x11-run", "wine-x11-run", pe_path, arg1, (char*)NULL);
  } else {
    execl("/usr/local/bin/wine-x11-run", "wine-x11-run", pe_path, (char*)NULL);
  }
  _exit(127);
}

static void bridge_wineserver_file(const char* src, const char* dst) {
  struct stat st;
  if (stat(src, &st) != 0) return;
  (void)unlink(dst);
  if (link(src, dst) != 0) {
    (void)!symlink(src, dst);
  }
}

static void setup_wineserver_run_user_bind(const char* server_dir_name) {
  struct stat wine0_st;
  if (stat("/tmp/.wine-0", &wine0_st) != 0 || !S_ISDIR(wine0_st.st_mode)) {
    log_line("DXVK_WINESERVER_BIND_MOUNT=0 reason=no_tmp_wine0");
    return;
  }
  (void)umount2("/run/user/0/wine", MNT_DETACH);
  chmod("/tmp/.wine-0", 0700);
  mkdir("/run", 0755);
  mkdir("/run/user", 0755);
  mkdir("/run/user/0", 0700);
  (void)!chown("/run/user/0", 0, 0);
  chmod("/run/user/0", 0700);
  mkdir("/run/user/0/wine", 0700);
  (void)!chown("/run/user/0/wine", 0, 0);
  chmod("/run/user/0/wine", 0700);
  const char* srv = (server_dir_name && server_dir_name[0] != '\0') ? server_dir_name : "server-fe00-b8";
  if (mount("/tmp/.wine-0", "/run/user/0/wine", NULL, MS_BIND, NULL) == 0) {
    chmod("/run/user/0/wine", 0700);
    log_line("DXVK_WINESERVER_BIND_MOUNT=1");
  } else {
    log_line("DXVK_WINESERVER_BIND_MOUNT=0 errno=%d", errno);
    char run_srv_dir[512];
    int dn = snprintf(run_srv_dir, sizeof(run_srv_dir), "/run/user/0/wine/%s", srv);
    if (dn > 0 && (size_t)dn < sizeof(run_srv_dir)) {
      mkdir(run_srv_dir, 0700);
      (void)!chown(run_srv_dir, 0, 0);
      chmod(run_srv_dir, 0700);
      char src_sock[512], dst_sock[512], src_lock[512], dst_lock[512];
      int s1 = snprintf(src_sock, sizeof(src_sock), "/tmp/.wine-0/%s/socket", srv);
      int s2 = snprintf(dst_sock, sizeof(dst_sock), "%s/socket", run_srv_dir);
      if (s1 > 0 && (size_t)s1 < sizeof(src_sock) && s2 > 0 && (size_t)s2 < sizeof(dst_sock)) {
        bridge_wineserver_file(src_sock, dst_sock);
      }
      int l1 = snprintf(src_lock, sizeof(src_lock), "/tmp/.wine-0/%s/lock", srv);
      int l2 = snprintf(dst_lock, sizeof(dst_lock), "%s/lock", run_srv_dir);
      if (l1 > 0 && (size_t)l1 < sizeof(src_lock) && l2 > 0 && (size_t)l2 < sizeof(dst_lock)) {
        bridge_wineserver_file(src_lock, dst_lock);
      }
    }
  }
  char run_sock[512] = {0};
  int rn = snprintf(run_sock, sizeof(run_sock), "/run/user/0/wine/%s/socket", srv);
  struct stat run_st;
  if (rn > 0 && (size_t)rn < sizeof(run_sock) && stat(run_sock, &run_st) == 0 && S_ISSOCK(run_st.st_mode)) {
    log_line("DXVK_WINESERVER_RUN_SOCK_OK=1 path=%s", run_sock);
  } else {
    log_line("DXVK_WINESERVER_RUN_SOCK_OK=0 path=%s errno=%d", run_sock, errno);
  }
}

static pid_t g_ws_pid = -1;

static void cleanup_children_and_sockets(pid_t exp_pid, pid_t xw_pid) {
  int st = 0;
  int need_exp = (exp_pid > 0 && waitpid(exp_pid, &st, WNOHANG) == 0);
  int need_xw = (xw_pid > 0 && waitpid(xw_pid, &st, WNOHANG) == 0);
  int need_ws = (g_ws_pid > 0 && waitpid(g_ws_pid, &st, WNOHANG) == 0);
  if (need_exp) kill(exp_pid, SIGTERM);
  if (need_xw) kill(xw_pid, SIGTERM);
  if (need_ws) kill(g_ws_pid, SIGTERM);
  if (need_exp || need_xw || need_ws) {
    usleep(10000);
    if (need_exp && waitpid(exp_pid, &st, WNOHANG) == 0) {
      kill(exp_pid, SIGKILL);
      (void)waitpid(exp_pid, &st, WNOHANG);
    }
    if (need_xw && waitpid(xw_pid, &st, WNOHANG) == 0) {
      kill(xw_pid, SIGKILL);
      (void)waitpid(xw_pid, &st, WNOHANG);
    }
    if (need_ws && waitpid(g_ws_pid, &st, WNOHANG) == 0) {
      kill(g_ws_pid, SIGKILL);
      (void)waitpid(g_ws_pid, &st, WNOHANG);
    }
  }
  g_ws_pid = -1;
  (void)umount2("/run/user/0/wine", MNT_DETACH);
  (void)unlink("/tmp/.X0-lock");
  (void)unlink("/tmp/.X11-unix/X0");
}

static int has_x0(void) {
  struct stat st;
  return stat("/tmp/.X11-unix/X0", &st) == 0 && S_ISSOCK(st.st_mode);
}

static int is_wine_tmp_dir_name(const char* name) {
  return strncmp(name, ".wine-", 6) == 0 || strncmp(name, "wine-", 5) == 0;
}

static int has_wineserver_socket(char* sock_out, size_t sock_out_sz, char* server_dir_out, size_t server_dir_out_sz) {
  DIR* d = opendir("/tmp");
  if (!d) return 0;
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    if (!is_wine_tmp_dir_name(e->d_name)) continue;
    char wine_dir[512];
    int wn = snprintf(wine_dir, sizeof(wine_dir), "/tmp/%s", e->d_name);
    if (wn <= 0 || (size_t)wn >= sizeof(wine_dir)) continue;
    DIR* wd = opendir(wine_dir);
    if (!wd) continue;
    struct dirent* se;
    while ((se = readdir(wd)) != NULL) {
      if (strncmp(se->d_name, "server-", 7) != 0) continue;
      char sock_path[1024];
      int sn = snprintf(sock_path, sizeof(sock_path), "%s/%s/socket", wine_dir, se->d_name);
      if (sn <= 0 || (size_t)sn >= sizeof(sock_path)) continue;
      struct stat st;
      if (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        if (sock_out && sock_out_sz > 0) {
          snprintf(sock_out, sock_out_sz, "%s", sock_path);
        }
        if (server_dir_out && server_dir_out_sz > 0) {
          snprintf(server_dir_out, server_dir_out_sz, "%s", se->d_name);
        }
        closedir(wd);
        closedir(d);
        return 1;
      }
    }
    closedir(wd);
  }
  closedir(d);
  return 0;
}

static int has_wineserver_socket_fast(const char* expected_server_dir, unsigned uid, char* sock_out, size_t sock_out_sz,
                                      char* server_dir_out, size_t server_dir_out_sz) {
  if (expected_server_dir && expected_server_dir[0] != '\0') {
    char direct_sock[1024];
    int sn = snprintf(direct_sock, sizeof(direct_sock), "/tmp/.wine-%u/%s/socket", uid, expected_server_dir);
    struct stat st;
    if (sn > 0 && (size_t)sn < sizeof(direct_sock) && stat(direct_sock, &st) == 0 && S_ISSOCK(st.st_mode)) {
      if (sock_out && sock_out_sz > 0) snprintf(sock_out, sock_out_sz, "%s", direct_sock);
      if (server_dir_out && server_dir_out_sz > 0) snprintf(server_dir_out, server_dir_out_sz, "%s", expected_server_dir);
      return 1;
    }
  }
  return has_wineserver_socket(sock_out, sock_out_sz, server_dir_out, server_dir_out_sz);
}

static void dump_wineserver_dir_entries(const char* wine_dir) {
  DIR* wd = opendir(wine_dir);
  if (!wd) {
    log_line("DXVK_WINESERVER_TMP dir=%s opendir_errno=%d", wine_dir, errno);
    return;
  }
  struct dirent* se;
  int found_entry = 0;
  while ((se = readdir(wd)) != NULL) {
    if (strcmp(se->d_name, ".") == 0 || strcmp(se->d_name, "..") == 0) continue;
    found_entry = 1;
    char sock_path[1024];
    int has_sock = 0;
    int sn = snprintf(sock_path, sizeof(sock_path), "%s/%s/socket", wine_dir, se->d_name);
    if (sn > 0 && (size_t)sn < sizeof(sock_path)) {
      struct stat st;
      has_sock = (stat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode)) ? 1 : 0;
    }
    log_line("DXVK_WINESERVER_TMP dir=%s entry=%s has_socket=%d", wine_dir, se->d_name, has_sock);
  }
  if (!found_entry) {
    log_line("DXVK_WINESERVER_TMP dir=%s empty=1", wine_dir);
  }
  closedir(wd);
}

static void dump_wineserver_tmp_dirs(void) {
  DIR* d = opendir("/tmp");
  if (!d) return;
  struct dirent* e;
  int found_dir = 0;
  while ((e = readdir(d)) != NULL) {
    if (!is_wine_tmp_dir_name(e->d_name)) continue;
    found_dir = 1;
    char wine_dir[512];
    int wn = snprintf(wine_dir, sizeof(wine_dir), "/tmp/%s", e->d_name);
    if (wn <= 0 || (size_t)wn >= sizeof(wine_dir)) continue;
    dump_wineserver_dir_entries(wine_dir);
  }
  if (!found_dir) {
    log_line("DXVK_WINESERVER_TMP none=1");
  }
  closedir(d);
  struct stat run_st;
  if (stat("/run/user/0/wine", &run_st) == 0 && S_ISDIR(run_st.st_mode)) {
    dump_wineserver_dir_entries("/run/user/0/wine");
  }
}

static int explorer_is_sleeping(void) {
  DIR* d = opendir("/proc");
  if (!d) return 0;
  struct dirent* e;
  int found_sleep = 0;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char cp[300], sp[300], cmd[256], stbuf[256];
    snprintf(cp, sizeof(cp), "/proc/%s/cmdline", e->d_name);
    int fd = open(cp, O_RDONLY);
    if (fd < 0) continue;
    ssize_t cn = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (cn <= 0) continue;
    for (ssize_t i = 0; i < cn - 1; ++i) {
      if (cmd[i] == '\0') cmd[i] = ' ';
    }
    cmd[cn] = '\0';
    if (!strstr(cmd, "explorer.exe")) continue;
    snprintf(sp, sizeof(sp), "/proc/%s/stat", e->d_name);
    fd = open(sp, O_RDONLY);
    if (fd < 0) continue;
    ssize_t sn = read(fd, stbuf, sizeof(stbuf) - 1);
    close(fd);
    if (sn <= 0) continue;
    stbuf[sn] = '\0';
    char* rp = strrchr(stbuf, ')');
    if (rp && rp[1] == ' ' && rp[2] == 'S') {
      found_sleep = 1;
    } else {
      closedir(d);
      return 0;
    }
  }
  closedir(d);
  return found_sleep;
}

struct tid_prev {
  int tid;
  unsigned long long prev_stime;
};
static struct tid_prev g_tid_prev[64];
static int g_tid_prev_count = 0;

static unsigned long long update_tid_delta(int tid, unsigned long long stime_v) {
  for (int i = 0; i < g_tid_prev_count; ++i) {
    if (g_tid_prev[i].tid == tid) {
      unsigned long long d = stime_v >= g_tid_prev[i].prev_stime ? (stime_v - g_tid_prev[i].prev_stime) : 0ULL;
      g_tid_prev[i].prev_stime = stime_v;
      return d;
    }
  }
  if (g_tid_prev_count < 64) {
    g_tid_prev[g_tid_prev_count].tid = tid;
    g_tid_prev[g_tid_prev_count].prev_stime = stime_v;
    g_tid_prev_count++;
  }
  return stime_v;
}

static int read_proc_stat_fields_ex(const char* stat_path, char* st_out,
                                    int* ppid_out, char* comm_out, size_t comm_sz,
                                    unsigned long long* ut_out, unsigned long long* stime_out,
                                    char* raw_out, size_t raw_sz) {
  int fd = open(stat_path, O_RDONLY);
  if (fd < 0) return 0;
  char sbuf[512];
  ssize_t n = read(fd, sbuf, sizeof(sbuf) - 1);
  close(fd);
  if (n <= 0) return 0;
  sbuf[n] = 0;

  if (raw_out && raw_sz > 0) {
    size_t copy_len = (size_t)n;
    while (copy_len > 0 && (sbuf[copy_len - 1] == '\n' || sbuf[copy_len - 1] == '\r')) {
      --copy_len;
    }
    if (copy_len >= raw_sz) copy_len = raw_sz - 1;
    memcpy(raw_out, sbuf, copy_len);
    raw_out[copy_len] = '\0';
  }

  char state = '?';
  int ppid = 0;
  unsigned long long ut = 0, stime_v = 0;
  char* lp = strchr(sbuf, '(');
  char* rp = strrchr(sbuf, ')');
  if (comm_out && comm_sz > 0) {
    comm_out[0] = '\0';
    if (lp && rp && rp > lp + 1) {
      size_t clen = (size_t)(rp - lp - 1);
      if (clen >= comm_sz) clen = comm_sz - 1;
      memcpy(comm_out, lp + 1, clen);
      comm_out[clen] = '\0';
    }
  }
  if (rp && rp[1] == ' ') {
    state = rp[2];
    char* p = rp + 4;
    int field = 4;
    while (*p && field <= 15) {
      if (field == 4) ppid = atoi(p);
      if (field == 14) ut = strtoull(p, NULL, 10);
      if (field == 15) { stime_v = strtoull(p, NULL, 10); break; }
      while (*p && *p != ' ') ++p;
      while (*p == ' ') ++p;
      ++field;
    }
  }
  if (st_out) *st_out = state;
  if (ppid_out) *ppid_out = ppid;
  if (ut_out) *ut_out = ut;
  if (stime_out) *stime_out = stime_v;
  return 1;
}

static int read_proc_stat_fields(const char* stat_path, char* st_out,
                                 unsigned long long* ut_out, unsigned long long* stime_out,
                                 char* raw_out, size_t raw_sz) {
  return read_proc_stat_fields_ex(stat_path, st_out, NULL, NULL, 0, ut_out, stime_out, raw_out, raw_sz);
}

static void dump_tids(int elapsed, pid_t app_pid, char* main_st_out, unsigned long long* main_stime_out,
                      unsigned long long* main_d_stime_out, int* main_found_out) {
  char tp[300];
  snprintf(tp, sizeof(tp), "/proc/%d/task", (int)app_pid);
  DIR* td = opendir(tp);
  if (!td) return;
  struct dirent* te;
  while ((te = readdir(td)) != NULL) {
    if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
    char sp[360], wp[360], cp[360], wbuf[128], cbuf[64];
    snprintf(sp, sizeof(sp), "/proc/%d/task/%s/stat", (int)app_pid, te->d_name);
    snprintf(wp, sizeof(wp), "/proc/%d/task/%s/wchan", (int)app_pid, te->d_name);
    snprintf(cp, sizeof(cp), "/proc/%d/task/%s/comm", (int)app_pid, te->d_name);

    char state = '?';
    unsigned long long ut = 0, stime_v = 0;
    if (!read_proc_stat_fields(sp, &state, &ut, &stime_v, NULL, 0)) continue;

    cbuf[0] = '\0';
    int fd = open(cp, O_RDONLY);
    if (fd >= 0) {
      ssize_t cn = read(fd, cbuf, sizeof(cbuf) - 1);
      close(fd);
      if (cn > 0) {
        cbuf[cn] = 0;
        char* nl = strchr(cbuf, '\n');
        if (nl) *nl = 0;
      }
    }
    wbuf[0] = '-';
    wbuf[1] = '\0';
    fd = open(wp, O_RDONLY);
    if (fd >= 0) {
      ssize_t wn = read(fd, wbuf, sizeof(wbuf) - 1);
      close(fd);
      if (wn > 0) {
        wbuf[wn] = 0;
        char* nl = strchr(wbuf, '\n');
        if (nl) *nl = 0;
        if (wbuf[0] == '\0') { wbuf[0] = '-'; wbuf[1] = '\0'; }
      }
    }
    int tid_num = atoi(te->d_name);
    unsigned long long d_stime = update_tid_delta(tid_num, stime_v);
    if (tid_num == (int)app_pid) {
      if (main_st_out) *main_st_out = state;
      if (main_stime_out) *main_stime_out = stime_v;
      if (main_d_stime_out) *main_d_stime_out = d_stime;
      if (main_found_out) *main_found_out = 1;
    }
    log_line("[TID t=%ds] pid=%d tid=%s st=%c comm=%.16s utime=%llu stime=%llu d_stime=%llu wchan=%.32s",
             elapsed, (int)app_pid, te->d_name, state, cbuf[0] ? cbuf : "-", ut, stime_v, d_stime, wbuf);
  }
  closedir(td);
}

static void dump_single_proc_stat(int elapsed, const char* role, pid_t pid) {
  if (pid <= 0) {
    log_line("[WATCHDOG t=%ds] role=%s pid=%d st=- stime=0", elapsed, role, (int)pid);
    return;
  }
  char sp[128];
  snprintf(sp, sizeof(sp), "/proc/%d/stat", (int)pid);
  char st = '?';
  unsigned long long ut = 0, stime_v = 0;
  if (!read_proc_stat_fields(sp, &st, &ut, &stime_v, NULL, 0)) {
    log_line("[WATCHDOG t=%ds] role=%s pid=%d st=? stime=0", elapsed, role, (int)pid);
    return;
  }
  log_line("[WATCHDOG t=%ds] role=%s pid=%d st=%c utime=%llu stime=%llu",
           elapsed, role, (int)pid, st, ut, stime_v);
}

static void dump_watchdog_stall_state(int elapsed, pid_t app_pid, pid_t exp_pid, pid_t ws_pid) {
  dump_single_proc_stat(elapsed, "explorer", exp_pid);
  dump_single_proc_stat(elapsed, "wineserver", ws_pid);

  char tp[128];
  snprintf(tp, sizeof(tp), "/proc/%d/task", (int)app_pid);
  DIR* td = opendir(tp);
  if (td) {
    struct dirent* te;
    while ((te = readdir(td)) != NULL) {
      if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
      char sp[360], raw[512];
      snprintf(sp, sizeof(sp), "/proc/%d/task/%s/stat", (int)app_pid, te->d_name);
      if (!read_proc_stat_fields(sp, NULL, NULL, NULL, raw, sizeof(raw))) continue;
      log_line("[WATCHDOG-TID t=%ds] pid=%d tid=%s stat=%s", elapsed, (int)app_pid, te->d_name, raw);
    }
    closedir(td);
  }

  DIR* pd = opendir("/proc");
  if (!pd) return;
  struct dirent* pe;
  while ((pe = readdir(pd)) != NULL) {
    if (pe->d_name[0] < '0' || pe->d_name[0] > '9') continue;
    int pid = atoi(pe->d_name);
    if (pid <= 0 || pid == (int)app_pid || pid == (int)exp_pid || pid == (int)ws_pid) continue;
    char cp[300], cmd_chk[8];
    snprintf(cp, sizeof(cp), "/proc/%s/cmdline", pe->d_name);
    int cfd = open(cp, O_RDONLY);
    ssize_t cn = 0;
    if (cfd >= 0) {
      cn = read(cfd, cmd_chk, sizeof(cmd_chk));
      close(cfd);
    }
    if (cn <= 0) continue;
    char sp[300], comm[64];
    char st = '?';
    int ppid = 0;
    unsigned long long stime_v = 0;
    snprintf(sp, sizeof(sp), "/proc/%s/stat", pe->d_name);
    if (!read_proc_stat_fields_ex(sp, &st, &ppid, comm, sizeof(comm), NULL, &stime_v, NULL, 0)) continue;
    log_line("[WATCHDOG-PROC t=%ds] pid=%d ppid=%d comm=%s state=%c stime=%llu",
             elapsed, pid, ppid, comm[0] ? comm : "-", st, stime_v);
  }
  closedir(pd);
}

static int strcasestr_ascii(const char* hay, const char* needle) {
  if (!hay || !needle || !*needle) return 0;
  for (const char* p = hay; *p; ++p) {
    const char* h = p;
    const char* n = needle;
    while (*h && *n && tolower((unsigned char)*h) == tolower((unsigned char)*n)) {
      ++h;
      ++n;
    }
    if (*n == '\0') return 1;
  }
  return 0;
}

static void set_custom_app_match_from_pe(const char* pe_path) {
  g_custom_app_match[0] = '\0';
  if (!pe_path || !*pe_path) return;
  const char* base = pe_path;
  for (const char* p = pe_path; *p; ++p) {
    if (*p == '\\' || *p == '/') base = p + 1;
  }
  if (!*base) return;
  size_t i = 0;
  for (; i < sizeof(g_custom_app_match) - 1 && base[i] != '\0'; ++i) {
    g_custom_app_match[i] = base[i];
  }
  g_custom_app_match[i] = '\0';
}

static void dump_custom_app_diag_dirs(void) {
  if (g_custom_app_cwd[0] == '\0') return;
  static const char* const k_subdirs[] = {"Errors", "Logs"};
  for (size_t i = 0; i < sizeof(k_subdirs) / sizeof(k_subdirs[0]); ++i) {
    char dir_path[1100];
    snprintf(dir_path, sizeof(dir_path), "%s/%s", g_custom_app_cwd, k_subdirs[i]);
    DIR* d = opendir(dir_path);
    if (!d) continue;
    struct dirent* e;
    int count = 0;
    while ((e = readdir(d)) != NULL) {
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      log_line("[CUSTOM-DIAG-DIR] dir=%s entry=%s", k_subdirs[i], e->d_name);
      if (++count >= 16) break;
    }
    closedir(d);
  }
}

static void dump_wow64_child_tids(int elapsed, pid_t app_pid) {
  static struct {
    int pid;
    int tid;
    unsigned long long stime;
  } prev_wow64[64];
  static int prev_wow64_count = 0;

  DIR* pd = opendir("/proc");
  if (!pd) return;
  struct dirent* pe;
  while ((pe = readdir(pd)) != NULL) {
    if (pe->d_name[0] < '0' || pe->d_name[0] > '9') continue;
    int pid = atoi(pe->d_name);
    if (pid <= 0 || pid == (int)app_pid) continue;

    char comm[64];
    char st = '?';
    int ppid = 0;
    unsigned long long stime_v = 0;
    char sp[300];
    snprintf(sp, sizeof(sp), "/proc/%s/stat", pe->d_name);
    if (!read_proc_stat_fields_ex(sp, &st, &ppid, comm, sizeof(comm), NULL, &stime_v, NULL, 0)) continue;

    char cmd[512];
    memset(cmd, 0, sizeof(cmd));
    char cp[300];
    snprintf(cp, sizeof(cp), "/proc/%s/cmdline", pe->d_name);
    int cfd = open(cp, O_RDONLY);
    if (cfd >= 0) {
      ssize_t cn = read(cfd, cmd, sizeof(cmd) - 1);
      close(cfd);
      for (ssize_t i = 0; i < cn; ++i) {
        if (cmd[i] == '\0') cmd[i] = ' ';
      }
    }
    int matched = (strstr(comm, "wow64_probe") != NULL || strstr(cmd, "wow64_probe.exe") != NULL);
    if (!matched && g_custom_app_match[0] != '\0') {
      matched = (strcasestr_ascii(comm, g_custom_app_match) ||
                 strcasestr_ascii(cmd, g_custom_app_match));
    }
    if (!matched) continue;

    char tp[320];
    snprintf(tp, sizeof(tp), "/proc/%d/task", pid);
    DIR* td = opendir(tp);
    if (!td) continue;
    struct dirent* te;
    while ((te = readdir(td)) != NULL) {
      if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
      int tid = atoi(te->d_name);
      char tsp[360], tcomm[64], twp[360], twchan[64];
      char tst = '?';
      int tppid = 0;
      unsigned long long tstime = 0;
      snprintf(tsp, sizeof(tsp), "/proc/%d/task/%s/stat", pid, te->d_name);
      if (!read_proc_stat_fields_ex(tsp, &tst, &tppid, tcomm, sizeof(tcomm), NULL, &tstime, NULL, 0)) continue;

      twchan[0] = '-';
      twchan[1] = '\0';
      snprintf(twp, sizeof(twp), "/proc/%d/task/%s/wchan", pid, te->d_name);
      int wfd = open(twp, O_RDONLY);
      if (wfd >= 0) {
        ssize_t wn = read(wfd, twchan, sizeof(twchan) - 1);
        close(wfd);
        if (wn > 0) {
          twchan[wn] = '\0';
          while (wn > 0 && (twchan[wn - 1] == '\n' || twchan[wn - 1] == '\r')) twchan[--wn] = '\0';
          if (twchan[0] == '\0') {
            twchan[0] = '-';
            twchan[1] = '\0';
          }
        }
      }

      unsigned long long d_stime = 0;
      int found = 0;
      for (int i = 0; i < prev_wow64_count; ++i) {
        if (prev_wow64[i].pid == pid && prev_wow64[i].tid == tid) {
          d_stime = (tstime >= prev_wow64[i].stime) ? (tstime - prev_wow64[i].stime) : 0;
          prev_wow64[i].stime = tstime;
          found = 1;
          break;
        }
      }
      if (!found && prev_wow64_count < 64) {
        prev_wow64[prev_wow64_count].pid = pid;
        prev_wow64[prev_wow64_count].tid = tid;
        prev_wow64[prev_wow64_count].stime = tstime;
        prev_wow64_count++;
      }
      log_line("[WOW64-CHILD t=%ds] pid=%d tid=%d st=%c comm=%s stime=%llu d_stime=%llu wchan=%s",
               elapsed, pid, tid, tst, tcomm[0] ? tcomm : "-", tstime, d_stime, twchan);
    }
    closedir(td);
  }
  closedir(pd);
}

static void sample_split_proc(pid_t pid) {
  char comm[64] = "-";
  char wchan[64] = "-";
  char fd0[128] = "-";
  char path[128];

  snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
  int fd = open(path, O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, comm, sizeof(comm) - 1);
    close(fd);
    if (n > 0) {
      comm[n] = '\0';
      while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) comm[--n] = '\0';
    }
  }

  snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
  fd = open(path, O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, wchan, sizeof(wchan) - 1);
    close(fd);
    if (n > 0) {
      wchan[n] = '\0';
      while (n > 0 && (wchan[n - 1] == '\n' || wchan[n - 1] == '\r')) wchan[--n] = '\0';
    }
  }

  snprintf(path, sizeof(path), "/proc/%d/fd/0", (int)pid);
  ssize_t ln = readlink(path, fd0, sizeof(fd0) - 1);
  if (ln > 0) {
    fd0[ln] = '\0';
  }

  log_line("[SPLIT-PROC] pid=%d comm=%s wchan=%s fd0=%s", (int)pid, comm, wchan, fd0);
}

static void dump_procs(int elapsed, pid_t app_pid) {
  DIR* d = opendir("/proc");
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char sp[300], cp[300], statbuf[256], cmdbuf[256];
    snprintf(sp, sizeof(sp), "/proc/%s/stat", e->d_name);
    snprintf(cp, sizeof(cp), "/proc/%s/cmdline", e->d_name);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) continue;
    ssize_t n = read(fd, statbuf, sizeof(statbuf) - 1);
    close(fd);
    if (n <= 0) continue;
    statbuf[n] = 0;
    char state = '?';
    char* rp = strrchr(statbuf, ')');
    if (rp && rp[1] == ' ' && rp[2]) state = rp[2];

    fd = open(cp, O_RDONLY);
    ssize_t cn = 0;
    if (fd >= 0) {
      cn = read(fd, cmdbuf, sizeof(cmdbuf) - 1);
      close(fd);
    }
    if (cn <= 0) continue;
    for (ssize_t i = 0; i < cn - 1; ++i) {
      if (cmdbuf[i] == '\0') cmdbuf[i] = ' ';
    }
    cmdbuf[cn] = 0;
    if (app_pid > 0 && atoi(e->d_name) == (int)app_pid) {
      continue;
    }
    log_line("[PROC t=%ds] pid=%s st=%c cmd=%.140s", elapsed, e->d_name, state, cmdbuf);
  }
  closedir(d);
}

struct pipe_reader {
  int fd;
  char partial[2048];
  size_t partial_len;
};

static int g_saw_desktop_msg_loop = 0;
static long long g_explorer_t0_ms = -1;
static unsigned g_explorer_stage_mask = 0;

static void log_explorer_stage_once(unsigned bit, const char* stage) {
  if ((g_explorer_stage_mask & bit) != 0 || g_explorer_t0_ms < 0) return;
  if ((g_explorer_stage_mask & (1u << 4)) != 0) return;
  g_explorer_stage_mask |= bit;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  long long now_ms = (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
  log_line("EXPLORER_STAGE=%s dt_ms=%lld", stage, now_ms - g_explorer_t0_ms);
}

static void process_pipe_line(const char* line, const char* prefix, int* saw_work_area, int* saw_rpcss, int is_app) {
  const int is_explorer = (prefix && strcmp(prefix, "EXPLORER") == 0);
  const int is_trace_explorer = (is_explorer && strstr(line, "trace:explorer:") != NULL);
  const int is_trace_x11drv = (is_explorer && strstr(line, "trace:x11drv:") != NULL);
  if (is_explorer) {
    log_explorer_stage_once(1u << 6, "first_trace");
    if (is_trace_x11drv) log_explorer_stage_once(1u << 8, "x11drv_init");
  }
  if (is_trace_explorer) {
    if (strstr(line, "manage_desktop") || strstr(line, "desktop_wnd_proc")) {
      log_explorer_stage_once(1u << 7, "desktop_create");
    }
    if (strstr(line, "start_rpcss")) log_explorer_stage_once(1u << 0, "rpcss");
    if (strstr(line, "initialize_display_settings")) log_explorer_stage_once(1u << 1, "display_settings");
    if (strstr(line, "get_work_area")) log_explorer_stage_once(1u << 2, "work_area");
    if (strstr(line, "initialize_systray") || strstr(line, "systray")) {
      log_explorer_stage_once(1u << 9, "systray_init");
    }
    if (saw_work_area &&
        (strstr(line, "get_work_area") || strstr(line, "initialize_display_settings") ||
         strstr(line, "desktop message loop starting"))) *saw_work_area = 1;
    if (strstr(line, "desktop message loop starting") ||
        (saw_work_area && *saw_work_area && strstr(line, "desktop_wnd_proc"))) {
      g_saw_desktop_msg_loop = 1;
      log_explorer_stage_once(1u << 3, "desktop_loop");
    }
    if (saw_rpcss && strstr(line, "start_rpcss")) *saw_rpcss = 1;
  }
  if (is_app) {
    g_last_app_output = time(NULL);
    if (g_swapchain_marker && strstr(line, g_swapchain_marker)) g_saw_swapchain = 1;
    if (g_done_marker && strstr(line, g_done_marker)) g_saw_present_frames_ok = 1;
    if (g_done_marker && strcmp(g_done_marker, "WOW64_PROBE_OK") == 0 &&
        (strstr(line, "WOW64_GUI_PROBE_OK") || strstr(line, "WOW64_D3D9_PROBE_OK") ||
         strstr(line, "WOW64_D3D11_PROBE_OK") || strstr(line, "WOW64_D3D9_DRAW_OK") ||
         strstr(line, "WOW64_D3D11_DRAW_OK"))) {
      g_saw_swapchain = 1;
      g_saw_present_frames_ok = 1;
    }
    if (strstr(line, "SPLIT_NOOP_ENTRY")) g_saw_split_noop_entry = 1;
    if (strstr(line, "SPLIT_WIN_ENTRY")) g_saw_split_win_entry = 1;
    if (strstr(line, "SPLIT_WIN_CREATEWIN_OK")) g_saw_split_win_createwin = 1;
    if (strstr(line, "SPLIT_WIN_FIRST_MSG_OK")) g_saw_split_win_first_msg = 1;
    if (g_app_fail_marker[0] == '\0') {
      static const char* const k_fail_markers[] = {
          "SPLIT_WIN_FAIL",
          "DX11_CREATEWIN_FAIL",
          "DX11_DEVICE_FAIL",
          "DX11_SWAPCHAIN_FAIL",
          "DX11_SHADERS_FAIL",
          "DX11_FRAME0_FAIL",
          "DX11_PRESENT_FAIL",
          "DX11_CUBE_CREATEWIN_FAIL",
          "DX11_CUBE_DEVICE_FAIL",
          "DX11_CUBE_SWAPCHAIN_FAIL",
          "DX11_CUBE_RESOURCES_FAIL",
          "DX11_CUBE_SHADERS_FAIL",
          "DX11_CUBE_FRAME0_FAIL",
          "DX11_CUBE_PRESENT_FAIL",
          "DX11_SCENE_CREATEWIN_FAIL",
          "DX11_SCENE_DEVICE_FAIL",
          "DX11_SCENE_SWAPCHAIN_FAIL",
          "DX11_SCENE_RESOURCES_FAIL",
          "DX11_SCENE_SHADERS_FAIL",
          "DX11_SCENE_FRAME0_FAIL",
          "DX11_SCENE_PRESENT_FAIL",
          "DX9_DEVICE_FAIL",
          "DX9_CLEAR_FAIL",
          "DX9_BEGINSCENE_FAIL",
          "DX9_SETFVF_FAIL",
          "DX9_DRAW_FAIL",
          "DX9_ENDSCENE_FAIL",
          "DX9_PRESENT_FAIL",
          "DX9_CUBE_CREATEWIN_FAIL",
          "DX9_CUBE_CREATE9_FAIL",
          "DX9_CUBE_DEVICE_FAIL",
          "DX9_CUBE_RESOURCES_FAIL",
          "DX9_CUBE_CLEAR_FAIL",
          "DX9_CUBE_BEGINSCENE_FAIL",
          "DX9_CUBE_DRAW_FAIL",
          "DX9_CUBE_ENDSCENE_FAIL",
          "DX9_CUBE_FRAME0_FAIL",
          "DX9_CUBE_PRESENT_FAIL",
          "AUDIO_PROBE_OPEN_FAIL",
          "AUDIO_PROBE_PREPARE_FAIL",
          "AUDIO_PROBE_WRITE_FAIL",
          "AUDIO_PROBE_UNPREPARE_FAIL",
          "AUDIO_PROBE_CLOSE_FAIL",
          "WOW64_PROBE_FAIL",
          "WOW64_GUI_PROBE_FAIL",
          "WOW64_D3D9_PROBE_FAIL",
          "WOW64_D3D11_PROBE_FAIL",
          "WOW64_D3D9_DRAW_FAIL",
          "WOW64_D3D11_DRAW_FAIL",
          "MINIGAME_FAIL",
          "VK_READBACK_MISMATCH",
      };
      for (size_t i = 0; i < sizeof(k_fail_markers) / sizeof(k_fail_markers[0]); ++i) {
        if (strstr(line, k_fail_markers[i])) {
          snprintf(g_app_fail_marker, sizeof(g_app_fail_marker), "%s", k_fail_markers[i]);
          break;
        }
      }
    }
  }
  log_line("[%s] %s", prefix, line);
}

static void stream_pipe(struct pipe_reader* pr, const char* prefix, int* saw_work_area, int* saw_rpcss, int is_app) {
  if (!pr || pr->fd < 0) return;
  char buf[4096];
  ssize_t n;
  for (;;) {
    n = read(pr->fd, buf, sizeof(buf) - 1);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    buf[n] = 0;
    char* cur = buf;
    while (cur && *cur) {
      char* nl = strchr(cur, '\n');
      if (!nl) {
        size_t rem = strlen(cur);
        if (pr->partial_len + rem < sizeof(pr->partial)) {
          memcpy(pr->partial + pr->partial_len, cur, rem);
          pr->partial_len += rem;
          pr->partial[pr->partial_len] = '\0';
        } else {
          if (pr->partial_len > 0) {
            process_pipe_line(pr->partial, prefix, saw_work_area, saw_rpcss, is_app);
            pr->partial_len = 0;
            pr->partial[0] = '\0';
          }
          process_pipe_line(cur, prefix, saw_work_area, saw_rpcss, is_app);
        }
        break;
      }
      *nl = 0;
      if (pr->partial_len > 0) {
        size_t seg_len = (size_t)(nl - cur);
        if (pr->partial_len + seg_len < sizeof(pr->partial)) {
          memcpy(pr->partial + pr->partial_len, cur, seg_len);
          pr->partial_len += seg_len;
          pr->partial[pr->partial_len] = '\0';
          process_pipe_line(pr->partial, prefix, saw_work_area, saw_rpcss, is_app);
        } else {
          process_pipe_line(pr->partial, prefix, saw_work_area, saw_rpcss, is_app);
          process_pipe_line(cur, prefix, saw_work_area, saw_rpcss, is_app);
        }
        pr->partial_len = 0;
        pr->partial[0] = '\0';
      } else {
        process_pipe_line(cur, prefix, saw_work_area, saw_rpcss, is_app);
      }
      cur = nl + 1;
    }
  }
}

static void flush_pipe_reader(struct pipe_reader* pr, const char* prefix, int* saw_work_area, int* saw_rpcss, int is_app) {
  if (!pr) return;
  if (pr->fd >= 0) stream_pipe(pr, prefix, saw_work_area, saw_rpcss, is_app);
  if (pr->partial_len > 0) {
    pr->partial[pr->partial_len] = '\0';
    process_pipe_line(pr->partial, prefix, saw_work_area, saw_rpcss, is_app);
    pr->partial_len = 0;
    pr->partial[0] = '\0';
  }
}

static void close_pipe_reader(struct pipe_reader* pr) {
  if (!pr || pr->fd < 0) return;
  close(pr->fd);
  pr->fd = -1;
}

int main(void) {
  mkdir("/mnt/data/proc", 0755);
  mkdir("/mnt/data/dev", 0755);
  mkdir("/mnt/data/sys", 0755);
  (void)mount("proc", "/mnt/data/proc", "proc", 0, NULL);
  (void)mount("/dev", "/mnt/data/dev", NULL, MS_BIND, NULL);
  (void)mount("/sys", "/mnt/data/sys", NULL, MS_BIND, NULL);
  if (chroot("/mnt/data") != 0) {
    perror("chroot /mnt/data");
    return 125;
  }
  if (chdir("/") != 0) {
    perror("chdir /");
    return 125;
  }

  g_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
  const struct runner_profile* profile = resolve_runner_profile();
  if (!profile) {
    log_line("DXVK_RUNNER_FAIL reason=unknown-profile");
    return 125;
  }
  g_swapchain_marker = profile->swapchain_marker;
  g_done_marker = profile->done_marker;
  static char custom_pe_buf[1024];
  const char* target_pe = NULL;
  if (strcmp(profile->name, "custom-app") == 0) {
    if (!read_trimmed_file("/etc/dxvk-runner-custom-pe", custom_pe_buf, sizeof(custom_pe_buf))) {
      log_line("DXVK_RUNNER_FAIL reason=missing-custom-pe");
      return 125;
    }
    target_pe = custom_pe_buf;
    set_custom_app_match_from_pe(target_pe);
    (void)read_trimmed_file("/etc/dxvk-runner-custom-cwd", g_custom_app_cwd, sizeof(g_custom_app_cwd));
  } else {
    target_pe = select_existing_pe(profile);
  }
  log_line("DXVK_RUNNER_START mode=dxvk profile=%s pe=%s marker=%s",
           profile->name, target_pe, g_done_marker ? g_done_marker : "none");

  if (strcmp(profile->name, "vulkan-readback") == 0) {
    if (access(target_pe, X_OK) != 0) {
      log_line("DXVK_RUNNER_FAIL reason=missing-pe pe=%s", target_pe);
      return 2;
    }
    const int rb_timeout_sec = getenv("DXVK_GUEST_RUNNER_TIMEOUT_MS")
        ? parse_timeout_sec_from_ms_env("DXVK_GUEST_RUNNER_TIMEOUT_MS", 120)
        : parse_timeout_sec_from_file("/etc/dxvk-runner-timeout", 120, 1800);
    int rb_pipe[2];
    if (pipe2(rb_pipe, O_NONBLOCK) != 0) {
      perror("pipe2 vulkan-readback");
      log_line("DXVK_RUNNER_FAIL reason=pipe-app");
      return 125;
    }
    pid_t rb_pid = fork();
    if (rb_pid == 0) {
      dup2(rb_pipe[1], STDOUT_FILENO);
      dup2(rb_pipe[1], STDERR_FILENO);
      close(rb_pipe[0]);
      close(rb_pipe[1]);
      execl(target_pe, target_pe, (char*)NULL);
      _exit(127);
    }
    close(rb_pipe[1]);
    if (rb_pid < 0) {
      close(rb_pipe[0]);
      log_line("DXVK_RUNNER_FAIL reason=fork-app");
      return 125;
    }
    struct pipe_reader rb_reader = {rb_pipe[0], {0}, 0};
    struct timespec rb_t0, rb_now;
    clock_gettime(CLOCK_MONOTONIC, &rb_t0);
    int rb_exited = 0;
    int rb_status = -1;
    int rb_elapsed = 0;
    for (;;) {
      stream_pipe(&rb_reader, "APP", NULL, NULL, 1);
      int st = 0;
      if (waitpid(rb_pid, &st, WNOHANG) == rb_pid) {
        rb_exited = 1;
        rb_status = decode_wait_status(st);
        usleep(20000);
        flush_pipe_reader(&rb_reader, "APP", NULL, NULL, 1);
        break;
      }
      clock_gettime(CLOCK_MONOTONIC, &rb_now);
      rb_elapsed = (int)(rb_now.tv_sec - rb_t0.tv_sec);
      if (rb_elapsed >= rb_timeout_sec) {
        kill(rb_pid, SIGTERM);
        usleep(200000);
        if (waitpid(rb_pid, &st, WNOHANG) == 0) {
          kill(rb_pid, SIGKILL);
          usleep(20000);
          (void)waitpid(rb_pid, &st, WNOHANG);
        }
        flush_pipe_reader(&rb_reader, "APP", NULL, NULL, 1);
        log_line("DXVK_RUNNER_TIMEOUT elapsed=%ds timeout_s=%d", rb_elapsed, rb_timeout_sec);
        close(rb_pipe[0]);
        return 124;
      }
      usleep(20000);
    }
    close(rb_pipe[0]);
    clock_gettime(CLOCK_MONOTONIC, &rb_now);
    rb_elapsed = (int)(rb_now.tv_sec - rb_t0.tv_sec);
    log_line("DXVK_APP_EXIT=%d elapsed=%ds", rb_status, rb_elapsed);
    if (rb_exited && rb_status == 0 && g_saw_present_frames_ok) {
      goto runner_pass;
    }
    log_line("DXVK_RUNNER_FAIL reason=app-exit status=%d saw_done=%d fail_marker=%s",
             rb_status, g_saw_present_frames_ok, g_app_fail_marker[0] ? g_app_fail_marker : "none");
    if (rb_status < 0) return 128 + (-rb_status);
    return (rb_status > 0) ? rb_status : 1;
  }

  (void)!chown("/tmp", 0, 0);
  chmod("/tmp", 01777);
  (void)!chown("/tmp/wineprefix", 0, 0);
  scrub_stale_tmp_sockets();

  const int debug_mode = env_flag_enabled("DXVK_RUNNER_DEBUG") || env_flag_enabled("DXVK_GUEST_RUNNER_DEBUG");
  const int trace_spin_mode =
      (debug_mode || env_flag_enabled("FEX_WASM_TRACE_SPIN") || access("/etc/fex-trace-spin", F_OK) == 0);
  const int base_timeout_sec = parse_timeout_sec_from_ms_env("DXVK_GUEST_RUNNER_TIMEOUT_MS", 960);
  int app_timeout_sec = base_timeout_sec;
  if (!getenv("DXVK_GUEST_RUNNER_TIMEOUT_MS")) {
    if (strcmp(profile->name, "wow64-probe") == 0) {
      app_timeout_sec = 2100;
    } else if (strcmp(profile->name, "startup-split") == 0 && app_timeout_sec < 1200) {
      app_timeout_sec = 1200;
    } else if (strcmp(profile->name, "custom-app") == 0) {
      app_timeout_sec = 300;
    }
    app_timeout_sec = parse_timeout_sec_from_file(
        "/etc/dxvk-runner-timeout", app_timeout_sec, timeout_file_max_sec_for_profile(profile));
  }
  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1);
  setenv("HOME", "/root", 1);
  setenv("WINEPREFIX", "/tmp/wineprefix", 1);
  setenv("DXVK_STATE_CACHE_PATH", "/tmp/dxvk-state-cache", 0);
  setenv("WINEARCH", "win64", 1);
  setenv("WINE_DISABLE_BOOT", "1", 1);
  setenv("WINEESYNC", "0", 0);
  setenv("WINEDLLOVERRIDES",
         file_contains_str("/usr/local/bin/wine-x11-run", "conhost.exe=")
             ? "d3d8,d3d9,d3d10core,d3d11,dxgi=n;mscoree,mshtml,winebus.sys,wineusb.sys,mountmgr.sys,"
               "winedevice.exe,services.exe,plugplay.exe,rpcss.exe,svchost.exe,winemenubuilder.exe,"
               "winebrowser.exe,wineboot.exe,conhost.exe,spoolsv.exe,iexplore.exe,tabtip.exe,winedbg.exe="
             : "d3d8,d3d9,d3d10core,d3d11,dxgi=n;mscoree,mshtml,winebus.sys,wineusb.sys,mountmgr.sys,"
               "winedevice.exe,services.exe,plugplay.exe,rpcss.exe,svchost.exe,winemenubuilder.exe,"
               "winebrowser.exe,wineboot.exe,spoolsv.exe,iexplore.exe,tabtip.exe,winedbg.exe=",
         0);
  setenv("WINEDLLPATH", "/usr/lib/x86_64-linux-gnu/wine:/usr/lib/i386-linux-gnu/wine:/usr/lib/wine", 0);
  if (access("/etc/fonts/fonts.conf", R_OK) == 0) {
    setenv("FONTCONFIG_FILE", "/etc/fonts/fonts.conf", 0);
  }
  if (access("/etc/dxvk.conf", R_OK) == 0) {
    setenv("DXVK_CONFIG_FILE", "/etc/dxvk.conf", 0);
  }
  apply_dxvk_log_level_from_file("/etc/dxvk-log-level");
  setenv("LD_LIBRARY_PATH",
         "/usr/local/lib:/usr/lib/x86_64-linux-gnu:/lib/x86_64-linux-gnu:/usr/lib/wine:/usr/lib/x86_64-linux-gnu/wine/x86_64-unix",
         0);
  setenv("WINELOADER", access("/usr/lib/wine/wine64", X_OK) == 0 ? "/usr/lib/wine/wine64" : "/usr/bin/wine64", 0);
  setenv("FEX_USE_WASM64_WINESERVER", "0", 1);
  setenv("FEX_WL_DEBUG", debug_mode ? "1" : "0", 1);
  if (strcmp(profile->name, "custom-app") == 0) {
    /* Wine services and explorer need the same locale before their first launch. */
    apply_custom_env_file("/etc/dxvk-runner-custom-env", 1);
  }

  int xw_pipe[2];
  if (pipe2(xw_pipe, O_NONBLOCK) != 0) {
    perror("pipe2 xw");
    log_line("DXVK_RUNNER_FAIL reason=pipe-xwayland");
    return 125;
  }
  pid_t xw_pid = fork();
  if (xw_pid == 0) {
    dup2(xw_pipe[1], STDOUT_FILENO);
    dup2(xw_pipe[1], STDERR_FILENO);
    close(xw_pipe[0]);
    close(xw_pipe[1]);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    if (debug_mode || strcmp(profile->name, "input-probe") == 0 ||
        strcmp(profile->name, "d3d11-scene") == 0) {
      setenv("FEX_WL_DEBUG", "1", 1);
    }
    execl("/usr/bin/Xwayland", "Xwayland", ":0", "-ac", "-noreset", (char*)NULL);
    _exit(127);
  }
  close(xw_pipe[1]);
  if (xw_pid < 0) {
    close(xw_pipe[0]);
    log_line("DXVK_RUNNER_FAIL reason=fork-xwayland");
    return 125;
  }
  struct pipe_reader xw_reader = {xw_pipe[0], {0}, 0};
  log_line("DXVK_XWAYLAND_PID=%d", xw_pid);

  /* Pre-launch persistent wineserver64 in parallel with Xwayland startup */
  pid_t ws_pid = -1;
  struct timespec ws_launch_t0 = {0, 0};
  int ws_pipe[2] = {-1, -1};
  struct pipe_reader ws_reader = {-1, {0}, 0};
  const int has_local_wasm64 = (access("/usr/local/bin/wineserver-wasm64", X_OK) == 0);
  const int has_wineserver64 = (access("/usr/lib/wine/wineserver64", X_OK) == 0);
  const int wineserver64_is_wasm = (has_wineserver64 && is_wasm_binary("/usr/lib/wine/wineserver64"));
  const int has_wineserver_wasm64 = (has_local_wasm64 || wineserver64_is_wasm);
  if (has_wineserver_wasm64 || has_wineserver64) {
    log_line("DXVK_WINESERVER_WASM64=%d", has_wineserver_wasm64 ? 1 : 0);
  }
  if (!env_flag_enabled("FEX_USE_WASM64_WINESERVER") &&
      (has_local_wasm64 || has_wineserver64)) {
    if (pipe2(ws_pipe, O_NONBLOCK) == 0) {
      ws_pid = fork();
      if (ws_pid == 0) {
        dup2(ws_pipe[1], STDOUT_FILENO);
        dup2(ws_pipe[1], STDERR_FILENO);
        close(ws_pipe[0]);
        close(ws_pipe[1]);
        if (has_local_wasm64) {
          execl("/usr/local/bin/wineserver-wasm64", "wineserver-wasm64", "-f", "-p", (char*)NULL);
        }
        execl("/usr/lib/wine/wineserver64", "wineserver64", "-f", "-p", (char*)NULL);
        _exit(127);
      }
      close(ws_pipe[1]);
      ws_pipe[1] = -1;
      if (ws_pid > 0) {
        g_ws_pid = ws_pid;
        clock_gettime(CLOCK_MONOTONIC, &ws_launch_t0);
        ws_reader.fd = ws_pipe[0];
        log_line("DXVK_WINESERVER_PID=%d", ws_pid);
      } else {
        close(ws_pipe[0]);
        ws_pipe[0] = -1;
      }
    }
  }

  struct timespec xw_t0, xw_t1;
  clock_gettime(CLOCK_MONOTONIC, &xw_t0);
  int xw_ready = 0;
  double xwayland_s = 0.0;
  for (;;) {
    stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
    if (ws_reader.fd >= 0) stream_pipe(&ws_reader, "WINESERVER", NULL, NULL, 0);
    int xw_st = 0;
    if (waitpid(xw_pid, &xw_st, WNOHANG) == xw_pid) {
      flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
      if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
      cleanup_children_and_sockets(-1, xw_pid);
      close_pipe_reader(&xw_reader);
      close_pipe_reader(&ws_reader);
      log_line("DXVK_RUNNER_FAIL reason=xwayland-exited status=%d", decode_wait_status(xw_st));
      return 125;
    }
    clock_gettime(CLOCK_MONOTONIC, &xw_t1);
    xwayland_s = (double)(xw_t1.tv_sec - xw_t0.tv_sec) + (double)(xw_t1.tv_nsec - xw_t0.tv_nsec) / 1e9;
    if (has_x0()) {
      xw_ready = 1;
      log_line("DXVK_XWAYLAND_READY=1 elapsed=%.2fs", xwayland_s);
      break;
    }
    if (xwayland_s >= 30.0) {
      break;
    }
    usleep(xwayland_s < 1.0 ? 5000 : 20000);
  }
  if (!xw_ready) {
    flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
    if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
    cleanup_children_and_sockets(-1, xw_pid);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    log_line("DXVK_RUNNER_FAIL reason=xwayland-socket-timeout");
    return 125;
  }

  if (ws_pid > 0) {
    struct stat wp_st;
    char expected_server_dir[128] = {0};
    unsigned uid_val = (unsigned)getuid();
    if (stat("/tmp/wineprefix", &wp_st) == 0) {
      snprintf(expected_server_dir, sizeof(expected_server_dir), "server-%llx-%llx",
               (unsigned long long)wp_st.st_dev, (unsigned long long)wp_st.st_ino);
      log_line("DXVK_WINEPREFIX_STAT dev=%llx ino=%llx uid=%u expected=%s",
               (unsigned long long)wp_st.st_dev, (unsigned long long)wp_st.st_ino,
               uid_val, expected_server_dir);
    } else {
      log_line("DXVK_WINEPREFIX_STAT errno=%d uid=%u", errno, uid_val);
    }
    struct timespec ws_t0, ws_t1;
    clock_gettime(CLOCK_MONOTONIC, &ws_t0);
    char ws_sock_path[1024] = {0};
    char ws_server_dir[256] = {0};
    int ws_ready = has_wineserver_socket_fast(expected_server_dir, uid_val, ws_sock_path, sizeof(ws_sock_path),
                                              ws_server_dir, sizeof(ws_server_dir));
    int ws_exited = 0;
    double ws_elapsed_s = 0.0;
    while (!ws_ready) {
      stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
      if (ws_reader.fd >= 0) stream_pipe(&ws_reader, "WINESERVER", NULL, NULL, 0);
      int ws_st = 0;
      if (waitpid(ws_pid, &ws_st, WNOHANG) == ws_pid) {
        if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
        log_line("DXVK_WINESERVER_READY=0 reason=exited status=%d", decode_wait_status(ws_st));
        ws_pid = -1;
        g_ws_pid = -1;
        ws_exited = 1;
        break;
      }
      clock_gettime(CLOCK_MONOTONIC, &ws_t1);
      ws_elapsed_s = (double)(ws_t1.tv_sec - ws_t0.tv_sec) + (double)(ws_t1.tv_nsec - ws_t0.tv_nsec) / 1e9;
      if (has_wineserver_socket_fast(expected_server_dir, uid_val, ws_sock_path, sizeof(ws_sock_path),
                                     ws_server_dir, sizeof(ws_server_dir))) {
        ws_ready = 1;
        break;
      }
      if (ws_elapsed_s >= 6.0) {
        break;
      }
      usleep(ws_elapsed_s < 1.0 ? 5000 : 20000);
    }
    if (ws_ready) {
      struct timespec ws_ready_ts;
      clock_gettime(CLOCK_MONOTONIC, &ws_ready_ts);
      long long ws_total_ms = (long long)(ws_ready_ts.tv_sec - ws_launch_t0.tv_sec) * 1000LL +
                              (long long)(ws_ready_ts.tv_nsec - ws_launch_t0.tv_nsec) / 1000000LL;
      log_line("DXVK_WINESERVER_READY=1 elapsed=%.2fs", ws_elapsed_s);
      log_line("DXVK_WINESERVER_STAGE=ready dt_ms=%lld", ws_total_ms);
      log_line("DXVK_WINESERVER_SOCK=%s", ws_sock_path);
      if (expected_server_dir[0] != '\0' && ws_server_dir[0] != '\0' &&
          strcmp(ws_server_dir, expected_server_dir) != 0) {
        log_line("DXVK_WINESERVER_DIR_MISMATCH matched=%s expected=%s", ws_server_dir, expected_server_dir);
      }
      setup_wineserver_run_user_bind(expected_server_dir[0] ? expected_server_dir : ws_server_dir);
    } else {
      if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
      if (!ws_exited) {
        log_line("DXVK_WINESERVER_READY=0 reason=socket-timeout");
      }
    }
    if (!ws_ready || debug_mode) {
      dump_wineserver_tmp_dirs();
    }
  }

  int exp_pipe[2];
  if (pipe2(exp_pipe, O_NONBLOCK) != 0) {
    perror("pipe2 exp");
    cleanup_children_and_sockets(-1, xw_pid);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    log_line("DXVK_RUNNER_FAIL reason=pipe-explorer");
    return 125;
  }
  pid_t exp_pid = fork();
  if (exp_pid == 0) {
    dup2(exp_pipe[1], STDOUT_FILENO);
    dup2(exp_pipe[1], STDERR_FILENO);
    close(exp_pipe[0]);
    close(exp_pipe[1]);
    setenv("DISPLAY", ":0", 1);
    unsetenv("WAYLAND_DISPLAY");
    if (trace_spin_mode) {
      setenv("FEX_WASM_TRACE_SPIN", "1", 1);
    } else {
      setenv("FEX_WASM_TRACE_SPIN", "0", 0);
    }
    const int explorer_x11_trace =
        env_flag_enabled("DXVK_EXPLORER_X11_TRACE") || access("/etc/fex-explorer-x11-trace", F_OK) == 0;
    if (explorer_x11_trace) {
      setenv("WINEDEBUG",
             debug_mode ? "err+all,warn+x11drv,trace+explorer,trace+x11drv" : "-all,trace+explorer,trace+x11drv",
             1);
    } else {
      setenv("WINEDEBUG", debug_mode ? "err+all,warn+x11drv,trace+explorer" : "-all,trace+explorer", 1);
    }
    exec_wine_pe("C:\\windows\\system32\\explorer.exe", "/desktop", 1);
  }
  close(exp_pipe[1]);
  if (exp_pid < 0) {
    close(exp_pipe[0]);
    cleanup_children_and_sockets(-1, xw_pid);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    log_line("DXVK_RUNNER_FAIL reason=fork-explorer");
    return 125;
  }
  struct pipe_reader exp_reader = {exp_pipe[0], {0}, 0};
  log_line("DXVK_EXPLORER_PID=%d", exp_pid);

  struct timespec exp_t0, now, sleep_t0;
  clock_gettime(CLOCK_MONOTONIC, &exp_t0);
  sleep_t0 = exp_t0;
  g_explorer_t0_ms = (long long)exp_t0.tv_sec * 1000LL + (long long)exp_t0.tv_nsec / 1000000LL;
  g_explorer_stage_mask = 0;
  log_explorer_stage_once(1u << 5, "launch");
  int saw_work_area = 0;
  int saw_rpcss = 0;
  g_saw_desktop_msg_loop = 0;
  int sleep_started = 0;
  int exp_next_proc = 30;
  int explorer_ready = 0;
  const char* wait_work_area_env = getenv("DXVK_EXPLORER_WAIT_WORK_AREA");
  const int wait_work_area = wait_work_area_env
      ? env_flag_enabled("DXVK_EXPLORER_WAIT_WORK_AREA")
      : (strcmp(profile->name, "startup-split") == 0);
  for (;;) {
    stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
    if (ws_reader.fd >= 0) stream_pipe(&ws_reader, "WINESERVER", NULL, NULL, 0);
    if (ws_pid > 0) {
      int ws_st = 0;
      if (waitpid(ws_pid, &ws_st, WNOHANG) == ws_pid) {
        if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
        log_line("DXVK_WINESERVER_EXITED status=%d phase=explorer", decode_wait_status(ws_st));
        ws_pid = -1;
        g_ws_pid = -1;
      }
    }
    stream_pipe(&exp_reader, "EXPLORER", &saw_work_area, &saw_rpcss, 0);
    int exp_st = 0;
    if (waitpid(exp_pid, &exp_st, WNOHANG) == exp_pid) {
      flush_pipe_reader(&exp_reader, "EXPLORER", &saw_work_area, &saw_rpcss, 0);
      log_line("DXVK_EXPLORER_READY=0 reason=explorer-exited status=%d", decode_wait_status(exp_st));
      break;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    int e = (int)(now.tv_sec - exp_t0.tv_sec);
    if (e >= exp_next_proc) {
      exp_next_proc += 30;
      dump_procs(e, 0);
    }
    if (saw_work_area || (saw_rpcss && !wait_work_area)) {
      if (g_saw_desktop_msg_loop) {
        log_line("DXVK_EXPLORER_READY=1 reason=desktop-loop elapsed=%ds saw_rpcss=%d saw_work_area=%d saw_desktop_loop=%d",
                 e, saw_rpcss, saw_work_area, g_saw_desktop_msg_loop);
        explorer_ready = 1;
        break;
      }
      if (saw_rpcss && !wait_work_area) {
        usleep(20000);
        stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
        stream_pipe(&exp_reader, "EXPLORER", &saw_work_area, &saw_rpcss, 0);
        log_line("DXVK_EXPLORER_READY=1 reason=rpcss elapsed=%ds saw_rpcss=%d saw_work_area=%d saw_desktop_loop=%d",
                 e, saw_rpcss, saw_work_area, g_saw_desktop_msg_loop);
        explorer_ready = 1;
        break;
      }
      if (explorer_is_sleeping()) {
        if (!sleep_started) {
          sleep_started = 1;
          sleep_t0 = now;
        } else {
          long long sleep_ms = (long long)(now.tv_sec - sleep_t0.tv_sec) * 1000LL +
                               (long long)(now.tv_nsec - sleep_t0.tv_nsec) / 1000000LL;
          if (sleep_ms >= 2000) {
            log_line("DXVK_EXPLORER_READY=1 reason=sleep2 elapsed=%ds saw_rpcss=%d saw_work_area=%d saw_desktop_loop=%d",
                     e, saw_rpcss, saw_work_area, g_saw_desktop_msg_loop);
            explorer_ready = 1;
            break;
          }
        }
      } else {
        sleep_started = 0;
      }
    }
    if (e >= 720) {
      log_line("DXVK_EXPLORER_READY=0 timeout=%ds saw_work_area=%d", e, saw_work_area);
      break;
    }
    usleep(20000);
  }
  struct timespec exp_t1;
  clock_gettime(CLOCK_MONOTONIC, &exp_t1);
  if (explorer_ready) {
    log_explorer_stage_once(1u << 4, "ready");
  }
  double explorer_s = (double)(exp_t1.tv_sec - exp_t0.tv_sec) + (double)(exp_t1.tv_nsec - exp_t0.tv_nsec) / 1e9;

  /* Behavioral Wine+X11 readiness check in the same prefix and DISPLAY=:0 */
  int wine_ready = 0;
  const char* custom_probe_exe = getenv("DXVK_READY_PROBE_EXE");
  if (explorer_ready && has_x0() && custom_probe_exe && *custom_probe_exe) {
    int probe_pipe[2];
    if (pipe2(probe_pipe, O_NONBLOCK) == 0) {
      pid_t probe_pid = fork();
      if (probe_pid == 0) {
        dup2(probe_pipe[1], STDOUT_FILENO);
        dup2(probe_pipe[1], STDERR_FILENO);
        close(probe_pipe[0]);
        close(probe_pipe[1]);
        setenv("DISPLAY", ":0", 1);
        unsetenv("WAYLAND_DISPLAY");
        execl("/usr/local/bin/wine-x11-run", "wine-x11-run", custom_probe_exe, (char*)NULL);
        _exit(127);
      }
      close(probe_pipe[1]);
      if (probe_pid < 0) {
        close(probe_pipe[0]);
      } else {
        int saw_probe_ok = 0;
        int next_probe_proc = 30;
      struct timespec pt0, pnow;
      clock_gettime(CLOCK_MONOTONIC, &pt0);
      for (;;) {
        stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
        stream_pipe(&exp_reader, "EXPLORER", NULL, NULL, 0);
        char pbuf[1024];
        ssize_t pn;
        for (;;) {
          pn = read(probe_pipe[0], pbuf, sizeof(pbuf) - 1);
          if (pn < 0) {
            if (errno == EINTR) continue;
            break;
          }
          if (pn == 0) break;
          pbuf[pn] = '\0';
          if (strstr(pbuf, "WINE_READY_OK") != NULL) saw_probe_ok = 1;
          char* line = pbuf;
          while (line && *line) {
            char* nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (*line) log_line("[PROBE] %s", line);
            if (!nl) break;
            line = nl + 1;
          }
        }
        int pst = 0;
        clock_gettime(CLOCK_MONOTONIC, &pnow);
        int pelapsed = (int)(pnow.tv_sec - pt0.tv_sec);
        if (pelapsed >= next_probe_proc) {
          next_probe_proc += 30;
          dump_procs(pelapsed, 0);
        }
        if (waitpid(probe_pid, &pst, WNOHANG) == probe_pid) {
          int pexit = decode_wait_status(pst);
          log_line("WINE_READY_PROBE_DONE exit=%d saw_ok=%d elapsed=%ds", pexit, saw_probe_ok, pelapsed);
          if (WIFEXITED(pst) && WEXITSTATUS(pst) == 0 && saw_probe_ok) {
            wine_ready = 1;
          }
          break;
        }
        if (pelapsed >= 240) {
          log_line("WINE_READY_PROBE_DONE exit=timeout saw_ok=%d elapsed=%ds", saw_probe_ok, pelapsed);
          kill(probe_pid, SIGTERM);
          usleep(100000);
          if (waitpid(probe_pid, &pst, WNOHANG) == 0) {
            kill(probe_pid, SIGKILL);
            usleep(20000);
            (void)waitpid(probe_pid, &pst, WNOHANG);
          }
          break;
        }
        usleep(20000);
      }
      close(probe_pipe[0]);
      }
    }
  } else if (explorer_ready && has_x0()) {
    if (!saw_rpcss && !saw_work_area) {
      struct timespec dt0, dnow;
      clock_gettime(CLOCK_MONOTONIC, &dt0);
      while (!saw_rpcss) {
        stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
        stream_pipe(&exp_reader, "EXPLORER", NULL, &saw_rpcss, 0);
        if (saw_rpcss) break;
        clock_gettime(CLOCK_MONOTONIC, &dnow);
        if ((int)(dnow.tv_sec - dt0.tv_sec) >= 3) break;
        if (explorer_is_sleeping()) {
          usleep(20000);
          stream_pipe(&exp_reader, "EXPLORER", NULL, &saw_rpcss, 0);
          break;
        }
        usleep(20000);
      }
    }
    wine_ready = 1;
  }
  if (!wine_ready) {
    const char* allow_unready = getenv("DXVK_ALLOW_UNREADY");
    log_line("WINE_READY_FAIL saw_work_area=%d explorer_ready=%d", saw_work_area, explorer_ready);
    if (!allow_unready || strcmp(allow_unready, "1") != 0) {
      flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
      flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
      if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
      cleanup_children_and_sockets(exp_pid, xw_pid);
      close_pipe_reader(&exp_reader);
      close_pipe_reader(&xw_reader);
      close_pipe_reader(&ws_reader);
      log_line("DXVK_RUNNER_FAIL reason=wine-not-ready");
      return 125;
    }
    log_line("DXVK_RUNNER_WARN continuing_due_to=DXVK_ALLOW_UNREADY");
  } else {
    log_line("WINE_READY_OK=1 reason=%s",
             (custom_probe_exe && *custom_probe_exe) ? "custom-probe" : "explorer-desktop");
  }
  log_meminfo_line("DXVK_MEMINFO_BASELINE");

  if (strcmp(profile->name, "startup-split") == 0) {
    const char* split_prefix = getenv("WINEPREFIX");
    if (!split_prefix || !*split_prefix) split_prefix = "/tmp/wineprefix";
    if (!win_pe_exists(split_prefix, "C:\\windows\\system32\\pe_win.exe")) {
      log_line("DXVK_RUNNER_FAIL reason=missing-pe pe=C:\\windows\\system32\\pe_win.exe");
      cleanup_children_and_sockets(exp_pid, xw_pid);
      close_pipe_reader(&exp_reader);
      close_pipe_reader(&xw_reader);
      close_pipe_reader(&ws_reader);
      return 2;
    }
    struct timespec split_t0;
    clock_gettime(CLOCK_MONOTONIC, &split_t0);
    const char* split_pes[2] = {target_pe, "C:\\windows\\system32\\pe_win.exe"};
    const char* launch_tags[2] = {"SPLIT_NOOP_LAUNCH", "SPLIT_WIN_LAUNCH"};
    const char* exit_tags[2] = {"SPLIT_NOOP_EXIT", "SPLIT_WIN_EXIT"};
    long long step_ms[2] = {-1, -1};
    int split_ok = 1;
    int split_rc = 0;

    for (int step = 0; step < 2; ++step) {
      int sp_pipe[2];
      if (pipe2(sp_pipe, O_NONBLOCK) != 0) {
        perror("pipe2 split");
        split_ok = 0;
        split_rc = 125;
        break;
      }
      struct timespec st0, st1;
      clock_gettime(CLOCK_MONOTONIC, &st0);
      long long t_launch_ms = (long long)st0.tv_sec * 1000LL + (long long)st0.tv_nsec / 1000000LL;
      log_line("%s ts_ms=%lld pe=%s", launch_tags[step], t_launch_ms, split_pes[step]);

      pid_t sp_pid = fork();
      if (sp_pid == 0) {
        dup2(sp_pipe[1], STDOUT_FILENO);
        dup2(sp_pipe[1], STDERR_FILENO);
        close(sp_pipe[0]);
        close(sp_pipe[1]);
        setenv("DISPLAY", ":0", 1);
        unsetenv("WAYLAND_DISPLAY");
        if (trace_spin_mode) {
          setenv("FEX_WASM_TRACE_SPIN", "1", 1);
        } else {
          setenv("FEX_WASM_TRACE_SPIN", "0", 0);
        }
        setenv("FEX_VK_DEBUG", debug_mode ? "1" : "0", 1);
        setenv("DXVK_LOG_LEVEL", debug_mode ? "info" : "error", 0);
        setenv("WINEDEBUG", debug_mode ? "err+all,warn+vulkan" : "-all", 1);
        exec_wine_pe(split_pes[step], NULL, 1);
      }
      close(sp_pipe[1]);
      if (sp_pid < 0) {
        close(sp_pipe[0]);
        split_ok = 0;
        split_rc = 125;
        break;
      }
      struct pipe_reader sp_reader = {sp_pipe[0], {0}, 0};
      int sp_exited = 0;
      int sp_status = -1;
      long long t_first_msg_ms = -1;
      const int trace_split_verbose = trace_spin_mode;
      const int split_sample_interval = trace_split_verbose ? 30 : 45;
      int next_split_sample = split_sample_interval;
      const int trace_split_proc = (step == 1 || trace_spin_mode);

      for (;;) {
        stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
        if (ws_reader.fd >= 0) stream_pipe(&ws_reader, "WINESERVER", NULL, NULL, 0);
        if (ws_pid > 0) {
          int ws_st = 0;
          if (waitpid(ws_pid, &ws_st, WNOHANG) == ws_pid) {
            if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
            log_line("DXVK_WINESERVER_EXITED status=%d phase=app", decode_wait_status(ws_st));
            ws_pid = -1;
            g_ws_pid = -1;
          }
        }
        stream_pipe(&exp_reader, "EXPLORER", NULL, NULL, 0);
        stream_pipe(&sp_reader, "APP", NULL, NULL, 1);
        if (step == 1 && g_saw_split_win_first_msg && t_first_msg_ms < 0) {
          struct timespec fm_ts;
          clock_gettime(CLOCK_MONOTONIC, &fm_ts);
          t_first_msg_ms = (long long)fm_ts.tv_sec * 1000LL + (long long)fm_ts.tv_nsec / 1000000LL;
        }

        int st = 0;
        if (waitpid(sp_pid, &st, WNOHANG) == sp_pid) {
          sp_exited = 1;
          sp_status = decode_wait_status(st);
          usleep(10000);
          flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
          if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
          flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
          flush_pipe_reader(&sp_reader, "APP", NULL, NULL, 1);
          break;
        }
        clock_gettime(CLOCK_MONOTONIC, &st1);
        if (trace_split_proc && (int)(st1.tv_sec - st0.tv_sec) >= next_split_sample) {
          next_split_sample += split_sample_interval;
          sample_split_proc(sp_pid);
        }
        if ((int)(st1.tv_sec - st0.tv_sec) >= app_timeout_sec) {
          kill(sp_pid, SIGTERM);
          usleep(200000);
          if (waitpid(sp_pid, &st, WNOHANG) == 0) {
            kill(sp_pid, SIGKILL);
            usleep(20000);
            (void)waitpid(sp_pid, &st, WNOHANG);
          }
          flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
          if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
          flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
          flush_pipe_reader(&sp_reader, "APP", NULL, NULL, 1);
          log_line("DXVK_SPLIT_TIMEOUT step=%d pe=%s elapsed=%ds", step, split_pes[step], app_timeout_sec);
          dump_oom_diagnostics();
          split_rc = 124;
          break;
        }
        usleep(20000);
      }
      close(sp_pipe[0]);

      clock_gettime(CLOCK_MONOTONIC, &st1);
      long long t_exit_ms = (long long)st1.tv_sec * 1000LL + (long long)st1.tv_nsec / 1000000LL;
      long long dt_ms = t_exit_ms - t_launch_ms;
      step_ms[step] = dt_ms;
      log_line("%s status=%d ts_ms=%lld dt_ms=%lld", exit_tags[step], sp_status, t_exit_ms, dt_ms);
      if (step == 1 && t_first_msg_ms >= 0) {
        log_line("SPLIT_WIN_TEARDOWN_MS=%lld", t_exit_ms - t_first_msg_ms);
      }

      if (!sp_exited || sp_status != 0) {
        split_ok = 0;
        if (split_rc == 0) {
          if (sp_status < 0) {
            split_rc = 128 + (-sp_status);
          } else {
            split_rc = (sp_status > 0) ? sp_status : 2;
          }
        }
        break;
      }
    }

    if (split_ok && g_saw_split_noop_entry && g_saw_split_win_entry &&
        g_saw_split_win_createwin && g_saw_split_win_first_msg && g_app_fail_marker[0] == '\0') {
      struct timespec ts_done;
      clock_gettime(CLOCK_MONOTONIC, &ts_done);
      long long done_ms = (long long)ts_done.tv_sec * 1000LL + (long long)ts_done.tv_nsec / 1000000LL;
      double split_app_s = (double)(ts_done.tv_sec - split_t0.tv_sec) + (double)(ts_done.tv_nsec - split_t0.tv_nsec) / 1e9;
      log_line("STARTUP_SPLIT_OK=1 ts_ms=%lld noop_ms=%lld win_ms=%lld", done_ms, step_ms[0], step_ms[1]);
      log_line("DXVK_APP_EXIT=0 elapsed=%ds", (int)split_app_s);
      log_line("DXVK_TIMING xwayland_s=%.3f explorer_s=%.3f app_s=%.3f", xwayland_s, explorer_s, split_app_s);
      log_line("DXVK_RUNNER_DONE app_exited=1 app_status=0 saw_present=1 fail_marker=none");
      cleanup_children_and_sockets(exp_pid, xw_pid);
      close_pipe_reader(&exp_reader);
      close_pipe_reader(&xw_reader);
      close_pipe_reader(&ws_reader);
      goto runner_pass;
    }
    struct timespec ts_fail;
    clock_gettime(CLOCK_MONOTONIC, &ts_fail);
    long long fail_ms = (long long)ts_fail.tv_sec * 1000LL + (long long)ts_fail.tv_nsec / 1000000LL;
    log_line("STARTUP_SPLIT_OK=0 ts_ms=%lld noop_ms=%lld win_ms=%lld", fail_ms, step_ms[0], step_ms[1]);
    log_line("DXVK_RUNNER_FAIL reason=startup-split noop=%d win_entry=%d win_create=%d win_msg=%d fail_marker=%s",
             g_saw_split_noop_entry, g_saw_split_win_entry, g_saw_split_win_createwin, g_saw_split_win_first_msg,
             g_app_fail_marker[0] ? g_app_fail_marker : "none");
    cleanup_children_and_sockets(exp_pid, xw_pid);
    close_pipe_reader(&exp_reader);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    return split_rc != 0 ? split_rc : 2;
  }

  int app_pipe[2];
  if (pipe2(app_pipe, O_NONBLOCK) != 0) {
    perror("pipe2 app");
    cleanup_children_and_sockets(exp_pid, xw_pid);
    close_pipe_reader(&exp_reader);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    log_line("DXVK_RUNNER_FAIL reason=pipe-app");
    return 125;
  }
  pid_t app_pid = fork();
  if (app_pid == 0) {
    dup2(app_pipe[1], STDOUT_FILENO);
    dup2(app_pipe[1], STDERR_FILENO);
    close(app_pipe[0]);
    close(app_pipe[1]);
    setenv("DISPLAY", ":0", 1);
    unsetenv("WAYLAND_DISPLAY");
    if (trace_spin_mode) {
      setenv("FEX_WASM_TRACE_SPIN", "1", 1);
    } else {
      setenv("FEX_WASM_TRACE_SPIN", "0", 0);
    }
    setenv("FEX_VK_DEBUG", debug_mode ? "1" : "0", 1);
    if (strcmp(profile->name, "audio-probe") == 0) {
      setenv("FEX_ALSA_DEBUG", "1", 1);
    }
    setenv("DXVK_LOG_LEVEL", debug_mode ? "info" : "error", 0);
    setenv("DXVK_CONFIG", "dxvk.enableStateCache = False; dxvk.numCompilerThreads = 1", 0);
    setenv("DXVK_CONFIG_FILE", "/etc/dxvk.conf", 0);
    setenv("WINEDEBUG", debug_mode ? "err+all,warn+vulkan" : "-all", 1);
    if (strcmp(profile->name, "custom-app") == 0) {
      apply_custom_env_file("/etc/dxvk-runner-custom-env", 0);
    }
    const char* eff_winedebug = getenv("WINEDEBUG");
    const int has_eff_winedebug = (eff_winedebug && *eff_winedebug && strcmp(eff_winedebug, "-all") != 0);
    const int wow64_direct = !debug_mode &&
                             !has_eff_winedebug &&
                             !file_contains_str("/usr/local/bin/wine-x11-run", "if [ \"$WINEDEBUG\" = \"-all\" ]");
    const int allow_direct = env_flag_enabled("DXVK_DIRECT_WINE_LAUNCH") || wow64_direct;
    if (strcmp(profile->name, "custom-app") == 0) {
      char custom_cwd[1024];
      if (read_trimmed_file("/etc/dxvk-runner-custom-cwd", custom_cwd, sizeof(custom_cwd))) {
        if (chdir(custom_cwd) != 0) {
          perror("chdir custom-cwd");
          _exit(127);
        }
      }
      exec_wine_pe_custom(target_pe, "/etc/dxvk-runner-custom-args", allow_direct);
    }
    exec_wine_pe(target_pe, NULL, allow_direct);
  }
  close(app_pipe[1]);
  if (app_pid < 0) {
    close(app_pipe[0]);
    cleanup_children_and_sockets(exp_pid, xw_pid);
    close_pipe_reader(&exp_reader);
    close_pipe_reader(&xw_reader);
    close_pipe_reader(&ws_reader);
    log_line("DXVK_RUNNER_FAIL reason=fork-app");
    return 125;
  }
  struct pipe_reader app_reader = {app_pipe[0], {0}, 0};
  g_last_app_output = time(NULL);
  log_line("DXVK_APP_PID=%d", app_pid);

  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  int next_proc = 30;
  int app_exited = 0;
  int app_status = -1;
  unsigned long long prev_main_stime = (unsigned long long)-1;
  int main_frozen_streak = 0;
  int app_zero_d_stime_streak = 0;
  int app_stall_watchdog_dumped = 0;

  for (;;) {
    stream_pipe(&xw_reader, "XWAYLAND", NULL, NULL, 0);
    if (ws_reader.fd >= 0) stream_pipe(&ws_reader, "WINESERVER", NULL, NULL, 0);
    if (ws_pid > 0) {
      int ws_st = 0;
      if (waitpid(ws_pid, &ws_st, WNOHANG) == ws_pid) {
        if (ws_reader.fd >= 0) flush_pipe_reader(&ws_reader, "WINESERVER", NULL, NULL, 0);
        log_line("DXVK_WINESERVER_EXITED status=%d phase=app", decode_wait_status(ws_st));
        ws_pid = -1;
        g_ws_pid = -1;
      }
    }
    stream_pipe(&exp_reader, "EXPLORER", NULL, NULL, 0);
    stream_pipe(&app_reader, "APP", NULL, NULL, 1);

    clock_gettime(CLOCK_MONOTONIC, &now);
    int elapsed = (int)(now.tv_sec - t0.tv_sec);
    if (elapsed >= next_proc) {
      next_proc += 30;
      char mst = '?';
      unsigned long long mstime = 0;
      unsigned long long mdstime = 0;
      int main_found = 0;
      dump_tids(elapsed, app_pid, &mst, &mstime, &mdstime, &main_found);
      if (strcmp(profile->name, "wow64-probe") == 0 || strcmp(profile->name, "custom-app") == 0) {
        dump_wow64_child_tids(elapsed, app_pid);
      }
      if (strcmp(profile->name, "custom-app") == 0 && elapsed > 0 && (elapsed % 60) == 0) {
        dump_watchdog_stall_state(elapsed, app_pid, exp_pid, ws_pid);
        app_stall_watchdog_dumped = 1;
      } else if (main_found && mdstime == 0) {
        app_zero_d_stime_streak++;
        if (app_zero_d_stime_streak >= 2 && !app_stall_watchdog_dumped) {
          dump_watchdog_stall_state(elapsed, app_pid, exp_pid, ws_pid);
          app_stall_watchdog_dumped = 1;
        }
      } else {
        app_zero_d_stime_streak = 0;
        app_stall_watchdog_dumped = 0;
      }
      if (g_saw_swapchain && mst == 'S' && mstime == prev_main_stime) {
        main_frozen_streak++;
      } else {
        main_frozen_streak = 0;
      }
      prev_main_stime = mstime;

      long silent_sec = (long)(time(NULL) - g_last_app_output);
      if (g_saw_swapchain && (silent_sec >= 180 || main_frozen_streak >= 4)) {
        log_line("DXVK_RUNNER_STALL_EARLY_EXIT elapsed=%ds silent=%lds frozen=%d",
                 elapsed, silent_sec, main_frozen_streak);
        log_meminfo_line("DXVK_MEMINFO");
        kill(app_pid, SIGTERM);
        usleep(200000);
        if (waitpid(app_pid, &app_status, WNOHANG) == 0) {
          kill(app_pid, SIGKILL);
          usleep(20000);
          (void)waitpid(app_pid, &app_status, WNOHANG);
        }
        flush_pipe_reader(&app_reader, "APP", NULL, NULL, 1);
        flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
        flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
        cleanup_children_and_sockets(exp_pid, xw_pid);
        close_pipe_reader(&app_reader);
        close_pipe_reader(&exp_reader);
        close_pipe_reader(&xw_reader);
        close_pipe_reader(&ws_reader);
        clock_gettime(CLOCK_MONOTONIC, &now);
        double app_s = (double)(now.tv_sec - t0.tv_sec) + (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
        log_line("DXVK_TIMING xwayland_s=%.3f explorer_s=%.3f app_s=%.3f", xwayland_s, explorer_s, app_s);
        log_line("DXVK_RUNNER_FAIL reason=stall fail_marker=%s",
                 g_app_fail_marker[0] ? g_app_fail_marker : "none");
        return 125;
      }
    }

    int st = 0;
    pid_t r = waitpid(app_pid, &st, WNOHANG);
    if (r == app_pid) {
      app_exited = 1;
      app_status = decode_wait_status(st);
      usleep(10000);
      flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
      flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
      flush_pipe_reader(&app_reader, "APP", NULL, NULL, 1);
      if (strcmp(profile->name, "wow64-probe") == 0 || strcmp(profile->name, "custom-app") == 0) {
        dump_wow64_child_tids(elapsed, app_pid);
      }
      log_line("DXVK_APP_EXIT=%d elapsed=%ds raw_st=0x%x", app_status, elapsed, (unsigned int)st);
      if (app_status < 0) {
        dump_oom_diagnostics();
      } else if (strcmp(profile->name, "wow64-probe") == 0 ||
                 strcmp(profile->name, "d3d11-minigame") == 0 ||
                 app_status > 0) {
        log_meminfo_line("DXVK_MEMINFO");
      }
      break;
    }
    if (elapsed >= app_timeout_sec) {
      log_line("DXVK_RUNNER_TIMEOUT elapsed=%ds timeout_s=%d", elapsed, app_timeout_sec);
      dump_oom_diagnostics();
      dump_custom_app_diag_dirs();
      kill(app_pid, SIGTERM);
      usleep(200000);
      if (waitpid(app_pid, &st, WNOHANG) == 0) {
        kill(app_pid, SIGKILL);
        usleep(20000);
        (void)waitpid(app_pid, &st, WNOHANG);
      }
      flush_pipe_reader(&app_reader, "APP", NULL, NULL, 1);
      flush_pipe_reader(&exp_reader, "EXPLORER", NULL, NULL, 0);
      flush_pipe_reader(&xw_reader, "XWAYLAND", NULL, NULL, 0);
      cleanup_children_and_sockets(exp_pid, xw_pid);
      close_pipe_reader(&app_reader);
      close_pipe_reader(&exp_reader);
      close_pipe_reader(&xw_reader);
      close_pipe_reader(&ws_reader);
      clock_gettime(CLOCK_MONOTONIC, &now);
      double app_s = (double)(now.tv_sec - t0.tv_sec) + (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
      log_line("DXVK_TIMING xwayland_s=%.3f explorer_s=%.3f app_s=%.3f", xwayland_s, explorer_s, app_s);
      log_line("DXVK_RUNNER_FAIL reason=timeout fail_marker=%s",
               g_app_fail_marker[0] ? g_app_fail_marker : "none");
      return 124;
    }
    usleep(20000);
  }

  clock_gettime(CLOCK_MONOTONIC, &now);
  double app_s = (double)(now.tv_sec - t0.tv_sec) + (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
  log_line("DXVK_TIMING xwayland_s=%.3f explorer_s=%.3f app_s=%.3f", xwayland_s, explorer_s, app_s);
  log_line("DXVK_RUNNER_DONE app_exited=%d app_status=%d saw_present=%d fail_marker=%s",
           app_exited, app_status, g_saw_present_frames_ok,
           g_app_fail_marker[0] ? g_app_fail_marker : "none");
  cleanup_children_and_sockets(exp_pid, xw_pid);
  close_pipe_reader(&app_reader);
  close_pipe_reader(&exp_reader);
  close_pipe_reader(&xw_reader);
  close_pipe_reader(&ws_reader);
  if (app_exited && app_status == 0 && (g_saw_present_frames_ok || (g_done_marker == NULL && !g_app_fail_marker[0]))) {
  runner_pass:
    log_line("DXVK_RUNNER_PASS");
    fputs("DXVK_RUNNER_PASS\n", stdout);
    fflush(stdout);
    return 0;
  }
  log_line("DXVK_RUNNER_FAIL reason=%s status=%d saw_present=%d fail_marker=%s",
           g_app_fail_marker[0] ? "app_fail_marker" : "app_exit_or_missing_marker",
           app_status, g_saw_present_frames_ok,
           g_app_fail_marker[0] ? g_app_fail_marker : "none");
  if (app_status > 0) return app_status;
  if (app_status < 0) return 128 + (-app_status);
  return 2;
}
