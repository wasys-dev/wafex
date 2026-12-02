#define _GNU_SOURCE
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
  fwrite(buf, 1, (size_t)n, stdout);
  fflush(stdout);
  if (g_console_fd >= 0) {
    (void)!write(g_console_fd, buf, (size_t)n);
  }
}

static int has_x0(void) {
  struct stat st;
  return stat("/tmp/.X11-unix/X0", &st) == 0;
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
      break;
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

static void dump_tids(int elapsed, pid_t app_pid, char* main_st_out, unsigned long long* main_stime_out) {
  char tp[300];
  snprintf(tp, sizeof(tp), "/proc/%d/task", (int)app_pid);
  DIR* td = opendir(tp);
  if (!td) return;
  struct dirent* te;
  while ((te = readdir(td)) != NULL) {
    if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
    char sp[360], wp[360], cp[360], sbuf[512], wbuf[128], cbuf[64];
    snprintf(sp, sizeof(sp), "/proc/%d/task/%s/stat", (int)app_pid, te->d_name);
    snprintf(wp, sizeof(wp), "/proc/%d/task/%s/wchan", (int)app_pid, te->d_name);
    snprintf(cp, sizeof(cp), "/proc/%d/task/%s/comm", (int)app_pid, te->d_name);
    int fd = open(sp, O_RDONLY);
    if (fd < 0) continue;
    ssize_t n = read(fd, sbuf, sizeof(sbuf) - 1);
    close(fd);
    if (n <= 0) continue;
    sbuf[n] = 0;

    char state = '?';
    unsigned long long ut = 0, stime_v = 0;
    char* rp = strrchr(sbuf, ')');
    if (rp && rp[1] == ' ') {
      state = rp[2];
      char* p = rp + 4;
      int field = 4;
      while (*p && field <= 15) {
        if (field == 14) ut = strtoull(p, NULL, 10);
        if (field == 15) { stime_v = strtoull(p, NULL, 10); break; }
        while (*p && *p != ' ') ++p;
        while (*p == ' ') ++p;
        ++field;
      }
    }

    cbuf[0] = '\0';
    fd = open(cp, O_RDONLY);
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
    if (tid_num == (int)app_pid) {
      if (main_st_out) *main_st_out = state;
      if (main_stime_out) *main_stime_out = stime_v;
    }
    unsigned long long d_stime = update_tid_delta(tid_num, stime_v);
    log_line("[TID t=%ds] pid=%d tid=%s st=%c comm=%.16s utime=%llu stime=%llu d_stime=%llu wchan=%.32s",
             elapsed, (int)app_pid, te->d_name, state, cbuf[0] ? cbuf : "-", ut, stime_v, d_stime, wbuf);
  }
  closedir(td);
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

static void stream_pipe(int fd, const char* prefix, int* saw_work_area, int* saw_rpcss, int is_app) {
  char buf[4096];
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
    buf[n] = 0;
    char* line = buf;
    while (line && *line) {
      char* nl = strchr(line, '\n');
      if (nl) *nl = 0;
      if (saw_work_area && strstr(line, "get_work_area")) *saw_work_area = 1;
      if (saw_rpcss && strstr(line, "start_rpcss")) *saw_rpcss = 1;
      if (is_app) {
        g_last_app_output = time(NULL);
        if (strstr(line, "DXVK_SWAPCHAIN_CALL")) g_saw_swapchain = 1;
        if (strstr(line, "DXVK_PRESENT_FRAMES_OK")) g_saw_present_frames_ok = 1;
      }
      log_line("[%s] %s", prefix, line);
      if (!nl) break;
      line = nl + 1;
    }
  }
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

  g_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
  log_line("DXVK_RUNNER_START mode=dxvk");

  (void)!chown("/tmp", 0, 0);
  chmod("/tmp", 01777);
  (void)!chown("/tmp/wineprefix", 0, 0);

  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1);
  setenv("HOME", "/root", 1);
  setenv("WINEPREFIX", "/tmp/wineprefix", 1);
  setenv("WINEARCH", "win64", 1);
  setenv("WINE_DISABLE_BOOT", "1", 1);
  setenv("FEX_USE_WASM64_WINESERVER", "0", 1);
  setenv("FEX_WL_DEBUG", "1", 1);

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
    execl("/usr/bin/Xwayland", "Xwayland", ":0", "-ac", "-noreset", (char*)NULL);
    _exit(127);
  }
  close(xw_pipe[1]);
  log_line("DXVK_XWAYLAND_PID=%d", xw_pid);

  int xw_ready = 0;
  for (int i = 0; i < 600; ++i) {
    stream_pipe(xw_pipe[0], "XWAYLAND", NULL, NULL, 0);
    if (has_x0()) {
      xw_ready = 1;
      log_line("DXVK_XWAYLAND_READY=1 elapsed=%.2fs", i * 0.05);
      break;
    }
    usleep(50000);
  }
  if (!xw_ready) {
    kill(xw_pid, SIGTERM);
    log_line("DXVK_RUNNER_FAIL reason=xwayland-socket-timeout");
    return 125;
  }

  int exp_pipe[2];
  if (pipe2(exp_pipe, O_NONBLOCK) != 0) {
    perror("pipe2 exp");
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
    setenv("WINEDEBUG", "err+all,warn+x11drv", 1);
    execl("/usr/local/bin/wine-x11-run", "wine-x11-run",
          "C:\\windows\\system32\\explorer.exe", "/desktop", (char*)NULL);
    _exit(127);
  }
  close(exp_pipe[1]);
  log_line("DXVK_EXPLORER_PID=%d", exp_pid);

  struct timespec exp_t0, now;
  clock_gettime(CLOCK_MONOTONIC, &exp_t0);
  int saw_work_area = 0;
  int saw_rpcss = 0;
  int exp_sleep_streak = 0;
  int exp_next_proc = 30;
  for (;;) {
    stream_pipe(xw_pipe[0], "XWAYLAND", NULL, NULL, 0);
    stream_pipe(exp_pipe[0], "EXPLORER", &saw_work_area, &saw_rpcss, 0);
    clock_gettime(CLOCK_MONOTONIC, &now);
    int e = (int)(now.tv_sec - exp_t0.tv_sec);
    if (e >= exp_next_proc) {
      exp_next_proc += 30;
      dump_procs(e, 0);
    }
    if (saw_work_area) {
      if (saw_rpcss) {
        sleep(5);
        stream_pipe(xw_pipe[0], "XWAYLAND", NULL, NULL, 0);
        stream_pipe(exp_pipe[0], "EXPLORER", &saw_work_area, &saw_rpcss, 0);
        log_line("DXVK_EXPLORER_READY=1 reason=rpcss elapsed=%ds", e + 5);
        break;
      }
      if (explorer_is_sleeping()) {
        exp_sleep_streak++;
        if (exp_sleep_streak >= 10) {
          log_line("DXVK_EXPLORER_READY=1 reason=sleep10 elapsed=%ds", e);
          break;
        }
      } else {
        exp_sleep_streak = 0;
      }
    }
    if (e >= 420) {
      log_line("DXVK_EXPLORER_READY=0 timeout=%ds saw_work_area=%d", e, saw_work_area);
      break;
    }
    sleep(1);
  }

  int app_pipe[2];
  if (pipe2(app_pipe, O_NONBLOCK) != 0) {
    perror("pipe2 app");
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
    setenv("FEX_WASM_TRACE_SPIN", "1", 1);
    setenv("FEX_VK_DEBUG", "1", 1);
    setenv("DXVK_LOG_LEVEL", "debug", 1);
    setenv("DXVK_CONFIG", "dxvk.enableStateCache = False; dxvk.numCompilerThreads = 1", 1);
    setenv("DXVK_CONFIG_FILE", "/etc/dxvk.conf", 1);
    setenv("WINEDEBUG", "err+all,warn+vulkan,trace+loaddll", 1);
    execl("/usr/local/bin/wine-x11-run", "wine-x11-run",
          "C:\\windows\\system32\\dxvk_present.exe", (char*)NULL);
    _exit(127);
  }
  close(app_pipe[1]);
  g_last_app_output = time(NULL);
  log_line("DXVK_APP_PID=%d", app_pid);

  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  int next_proc = 30;
  int app_exited = 0;
  int app_status = -1;
  unsigned long long prev_main_stime = (unsigned long long)-1;
  int main_frozen_streak = 0;

  for (;;) {
    stream_pipe(xw_pipe[0], "XWAYLAND", NULL, NULL, 0);
    stream_pipe(exp_pipe[0], "EXPLORER", NULL, NULL, 0);
    stream_pipe(app_pipe[0], "APP", NULL, NULL, 1);

    clock_gettime(CLOCK_MONOTONIC, &now);
    int elapsed = (int)(now.tv_sec - t0.tv_sec);
    if (elapsed >= next_proc) {
      next_proc += 30;
      char mst = '?';
      unsigned long long mstime = 0;
      dump_tids(elapsed, app_pid, &mst, &mstime);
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
        kill(app_pid, SIGTERM);
        usleep(200000);
        stream_pipe(app_pipe[0], "APP", NULL, NULL, 0);
        log_line("DXVK_RUNNER_FAIL reason=stall");
        return 125;
      }
    }

    int st = 0;
    pid_t r = waitpid(app_pid, &st, WNOHANG);
    if (r == app_pid) {
      app_exited = 1;
      app_status = WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
      usleep(200000);
      stream_pipe(xw_pipe[0], "XWAYLAND", NULL, NULL, 0);
      stream_pipe(exp_pipe[0], "EXPLORER", NULL, NULL, 0);
      stream_pipe(app_pipe[0], "APP", NULL, NULL, 1);
      log_line("DXVK_APP_EXIT=%d elapsed=%ds", app_status, elapsed);
      break;
    }
    if (elapsed >= 960) {
      log_line("DXVK_RUNNER_TIMEOUT elapsed=%ds", elapsed);
      kill(app_pid, SIGTERM);
      usleep(200000);
      stream_pipe(app_pipe[0], "APP", NULL, NULL, 0);
      log_line("DXVK_RUNNER_FAIL reason=timeout");
      return 124;
    }
    usleep(50000);
  }

  log_line("DXVK_RUNNER_DONE app_exited=%d app_status=%d saw_present=%d",
           app_exited, app_status, g_saw_present_frames_ok);
  if (app_exited && app_status == 0 && g_saw_present_frames_ok) {
    log_line("DXVK_RUNNER_PASS");
    return 0;
  }
  log_line("DXVK_RUNNER_FAIL reason=app_exit_or_missing_marker status=%d saw_present=%d",
           app_status, g_saw_present_frames_ok);
  return (app_status != 0 ? (app_status > 0 ? app_status : 1) : 2);
}
