/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_TRACKED_TIDS 256

struct tid_sample {
  int tid;
  uint64_t utime;
  uint64_t stime;
};

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool parse_stat_times(const char *path, uint64_t *out_utime, uint64_t *out_stime) {
  FILE *f = fopen(path, "r");
  if (!f) {
    return false;
  }
  char buf[1024];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  if (n == 0) {
    return false;
  }
  buf[n] = '\0';
  char *rparen = strrchr(buf, ')');
  if (!rparen || rparen[1] != ' ') {
    return false;
  }
  const char *p = rparen + 2;
  int field = 3;
  uint64_t utime = 0;
  uint64_t stime = 0;
  while (*p != '\0') {
    while (*p == ' ') p++;
    if (*p == '\0') break;
    char *end = NULL;
    if (field == 14) {
      utime = strtoull(p, &end, 10);
    } else if (field == 15) {
      stime = strtoull(p, &end, 10);
      *out_utime = utime;
      *out_stime = stime;
      return true;
    } else {
      end = strchr(p, ' ');
      if (!end) break;
    }
    p = end;
    field++;
  }
  return false;
}

static void report_tid_deltas(pid_t pid, struct tid_sample *prev, size_t *prev_count) {
  char task_dir[128];
  snprintf(task_dir, sizeof(task_dir), "/proc/%ld/task", (long)pid);
  DIR *dir = opendir(task_dir);
  if (!dir) {
    return;
  }
  struct tid_sample next[MAX_TRACKED_TIDS];
  size_t next_count = 0;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL && next_count < MAX_TRACKED_TIDS) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
      continue;
    }
    int tid = atoi(ent->d_name);
    if (tid <= 0) continue;
    char stat_path[256];
    snprintf(stat_path, sizeof(stat_path), "/proc/%ld/task/%d/stat", (long)pid, tid);
    uint64_t u = 0;
    uint64_t s = 0;
    if (!parse_stat_times(stat_path, &u, &s)) {
      continue;
    }
    uint64_t prev_u = 0;
    uint64_t prev_s = 0;
    for (size_t i = 0; i < *prev_count; i++) {
      if (prev[i].tid == tid) {
        prev_u = prev[i].utime;
        prev_s = prev[i].stime;
        break;
      }
    }
    uint64_t d_u = u >= prev_u ? (u - prev_u) : 0;
    uint64_t d_s = s >= prev_s ? (s - prev_s) : 0;
    fprintf(stderr,
            "[dxvk-guest-runner] pid=%ld tid=%d d_utime=%llu d_stime=%llu\n",
            (long)pid,
            tid,
            (unsigned long long)d_u,
            (unsigned long long)d_s);
    next[next_count].tid = tid;
    next[next_count].utime = u;
    next[next_count].stime = s;
    next_count++;
  }
  closedir(dir);
  memcpy(prev, next, next_count * sizeof(struct tid_sample));
  *prev_count = next_count;
}

static void set_required_dxvk_env(const char *display_str) {
  setenv("DISPLAY", display_str, 1);
  setenv("FEX_WASM_TRACE_SPIN", "1", 1);
  setenv("FEX_VK_DEBUG", "1", 1);
  setenv("DXVK_LOG_LEVEL", "debug", 1);
  setenv("DXVK_CONFIG", "dxvk.enableStateCache = False; dxvk.numCompilerThreads = 1", 1);
  setenv("DXVK_CONFIG_FILE", "/etc/dxvk.conf", 1);
  setenv("WINEDEBUG", "err+all,warn+vulkan,trace+loaddll", 1);
}

static bool wait_for_x11_socket(const char *display_num, int timeout_ms) {
  char sock_path[128];
  snprintf(sock_path, sizeof(sock_path), "/tmp/.X11-unix/X%s", display_num);
  uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
  while (monotonic_ms() < deadline) {
    struct stat st;
    if (stat(sock_path, &st) == 0) {
      return true;
    }
    struct timespec req = {0, 50000000L};
    nanosleep(&req, NULL);
  }
  return false;
}

static void terminate_child(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  for (int i = 0; i < 20; i++) {
    int st = 0;
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) {
      return;
    }
    struct timespec req = {0, 50000000L};
    nanosleep(&req, NULL);
  }
  kill(pid, SIGKILL);
  waitpid(pid, NULL, 0);
}

static int parse_env_int(const char *name, int fallback) {
  const char *val = getenv(name);
  if (!val || !*val) return fallback;
  char *end = NULL;
  long parsed = strtol(val, &end, 10);
  if (!end || *end != '\0' || parsed <= 0 || parsed > 86400) {
    return fallback;
  }
  return (int)parsed;
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;

  const char *display_num = getenv("DXVK_DISPLAY_NUM");
  if (!display_num || !*display_num) display_num = "0";
  char display_str[32];
  snprintf(display_str, sizeof(display_str), ":%s", display_num);

  const char *xwayland_bin = getenv("DXVK_XWAYLAND_BIN");
  if (!xwayland_bin || !*xwayland_bin) xwayland_bin = "Xwayland";
  const char *wine_bin = getenv("DXVK_WINE_BIN");
  if (!wine_bin || !*wine_bin) wine_bin = "wine64";
  const char *app_path = getenv("DXVK_APP_PATH");
  if (!app_path || !*app_path) app_path = "/opt/dxvk/dxvk_present.exe";

  int timeout_sec = parse_env_int("DXVK_GUEST_TIMEOUT_SEC", 1200);
  set_required_dxvk_env(display_str);

  pid_t xw_pid = fork();
  if (xw_pid < 0) {
    fprintf(stdout, "::vm-test::fail:fork-xwayland:%s\n", strerror(errno));
    return 125;
  }
  if (xw_pid == 0) {
    execlp(xwayland_bin, xwayland_bin, display_str, "-ac", "-noreset", (char *)NULL);
    _exit(127);
  }

  if (!wait_for_x11_socket(display_num, 10000)) {
    terminate_child(xw_pid);
    fprintf(stdout, "::vm-test::fail:xwayland-socket-timeout\n");
    return 125;
  }

  pid_t explorer_pid = fork();
  if (explorer_pid < 0) {
    terminate_child(xw_pid);
    fprintf(stdout, "::vm-test::fail:fork-explorer:%s\n", strerror(errno));
    return 125;
  }
  if (explorer_pid == 0) {
    execlp(wine_bin, wine_bin, "explorer.exe", "/desktop=shell,1024x768", (char *)NULL);
    _exit(127);
  }

  int pipefd[2];
  if (pipe(pipefd) != 0) {
    terminate_child(explorer_pid);
    terminate_child(xw_pid);
    fprintf(stdout, "::vm-test::fail:pipe:%s\n", strerror(errno));
    return 125;
  }

  pid_t app_pid = fork();
  if (app_pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    terminate_child(explorer_pid);
    terminate_child(xw_pid);
    fprintf(stdout, "::vm-test::fail:fork-app:%s\n", strerror(errno));
    return 125;
  }
  if (app_pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[1]);
    execlp(wine_bin, wine_bin, app_path, (char *)NULL);
    _exit(127);
  }
  close(pipefd[1]);

  int flags = fcntl(pipefd[0], F_GETFL, 0);
  if (flags >= 0) {
    fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
  }

  bool saw_present_frames_ok = false;
  bool app_exited = false;
  int app_status = -1;
  bool timed_out = false;
  bool early_helper_exit = false;

  uint64_t start_ms = monotonic_ms();
  uint64_t deadline_ms = start_ms + (uint64_t)timeout_sec * 1000ULL;
  uint64_t last_sample_ms = start_ms;

  struct tid_sample prev_tids[MAX_TRACKED_TIDS];
  size_t prev_tid_count = 0;

  char line_buf[4096];
  size_t line_len = 0;
  bool pipe_open = true;

  while (!app_exited || pipe_open) {
    uint64_t now_ms = monotonic_ms();
    if (!app_exited && now_ms >= deadline_ms) {
      timed_out = true;
      break;
    }

    if (!app_exited && now_ms - last_sample_ms >= 30000ULL) {
      report_tid_deltas(app_pid, prev_tids, &prev_tid_count);
      last_sample_ms = now_ms;
    }

    if (pipe_open) {
      struct pollfd pfd = {pipefd[0], POLLIN, 0};
      int rc = poll(&pfd, 1, 200);
      if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
        char chunk[1024];
        ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
        if (n > 0) {
          fwrite(chunk, 1, (size_t)n, stdout);
          fflush(stdout);
          for (ssize_t i = 0; i < n; i++) {
            char ch = chunk[i];
            if (ch == '\n' || line_len + 1 >= sizeof(line_buf)) {
              line_buf[line_len] = '\0';
              if (strstr(line_buf, "DXVK_PRESENT_FRAMES_OK") != NULL) {
                saw_present_frames_ok = true;
              }
              line_len = 0;
            } else {
              line_buf[line_len++] = ch;
            }
          }
        } else if (n == 0) {
          pipe_open = false;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
          pipe_open = false;
        }
      }
    } else {
      struct timespec req = {0, 50000000L};
      nanosleep(&req, NULL);
    }

    if (!app_exited) {
      int st = 0;
      pid_t w = waitpid(app_pid, &st, WNOHANG);
      if (w == app_pid) {
        app_exited = true;
        if (WIFEXITED(st)) {
          app_status = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
          app_status = 128 + WTERMSIG(st);
        } else {
          app_status = 1;
        }
      }
      int xst = 0;
      if (waitpid(xw_pid, &xst, WNOHANG) == xw_pid) {
        xw_pid = -1;
        if (!app_exited) {
          early_helper_exit = true;
          break;
        }
      }
    }
  }

  if (line_len > 0) {
    line_buf[line_len] = '\0';
    if (strstr(line_buf, "DXVK_PRESENT_FRAMES_OK") != NULL) {
      saw_present_frames_ok = true;
    }
  }
  close(pipefd[0]);

  if (!app_exited) {
    terminate_child(app_pid);
  }
  terminate_child(explorer_pid);
  terminate_child(xw_pid);

  if (timed_out) {
    fprintf(stdout, "::vm-test::fail:timeout\n");
    fflush(stdout);
    return 124;
  }
  if (early_helper_exit) {
    fprintf(stdout, "::vm-test::fail:xwayland-early-exit\n");
    fflush(stdout);
    return 125;
  }
  if (!app_exited) {
    fprintf(stdout, "::vm-test::fail:app-not-exited\n");
    fflush(stdout);
    return 125;
  }
  if (app_status != 0) {
    fprintf(stdout, "::vm-test::fail:app-exit-%d\n", app_status);
    fflush(stdout);
    return app_status;
  }
  if (!saw_present_frames_ok) {
    fprintf(stdout, "::vm-test::fail:missing-DXVK_PRESENT_FRAMES_OK\n");
    fflush(stdout);
    return 125;
  }

  fprintf(stdout, "::vm-test::pass\n");
  fflush(stdout);
  return 0;
}
