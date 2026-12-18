// Native Bare-Init Orchestrator for iOSPort (iOS 27.3 24C69 on Xiaomi 14 houji)
// Runs directly under Linux init without Zygote or HyperOS UI.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <string>
#include <vector>

static constexpr const char* kBaseDir = "/data/ios27";
static constexpr const char* kLogsDir = "/data/ios27/logs";
static constexpr const char* kTmpDir = "/data/ios27/tmp";
static constexpr const char* kRootDir = "/data/ios27/root";
static constexpr const char* kStatusPath = "/data/ios27/status.txt";
static constexpr const char* kProgressPath = "/data/ios27/progress.txt";
static constexpr const char* kBootLogPath = "/data/ios27/logs/boot.log";
static constexpr const char* kInstalledStamp = "/data/ios27/.installed_24C69";

static constexpr const char* kFwDir = "/product/ios_fw";
static constexpr const char* kSysBin = "/system/bin";
static constexpr const char* kSysLib = "/system/ios/lib";
static constexpr const char* kSysAssets = "/system/ios/assets";

static std::deque<std::string> g_status_lines;
static std::string g_headline = "Initializing iOS 27.3 (24C69) environment...";

static void mkdir_p(const char* path, mode_t mode) {
  char tmp[512];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char* p = tmp + 1; *p; ++p) {
    if (*p == '/') {
      *p = 0;
      mkdir(tmp, mode);
      *p = '/';
    }
  }
  mkdir(tmp, mode);
}

static bool file_exists(const char* path) {
  struct stat st;
  return stat(path, &st) == 0;
}

static std::string g_fwprep_step;

static void write_progress(int pct) {
  if (pct < 0) {
    unlink(kProgressPath);
    return;
  }
  if (pct > 100) pct = 100;
  std::string tmp_path = std::string(kProgressPath) + ".tmp";
  FILE* f = fopen(tmp_path.c_str(), "wb");
  if (!f) return;
  fprintf(f, "%d\n", pct);
  fclose(f);
  chmod(tmp_path.c_str(), 0644);
  rename(tmp_path.c_str(), kProgressPath);
}

static void write_skip_setup_plist(const char* path) {
  std::string tmp = std::string(path) + ".new";
  FILE* wf = fopen(tmp.c_str(), "wb");
  if (!wf) return;
  fprintf(wf,
          "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          "<plist version=\"1.0\">\n<dict>\n"
          "\t<key>SetupDone</key>\n\t<true/>\n"
          "\t<key>SetupFinishedAllSteps</key>\n\t<true/>\n"
          "\t<key>ForceNoBuddy</key>\n\t<true/>\n"
          "\t<key>SetupState</key>\n\t<string>SetupUsingAssistant</string>\n"
          "\t<key>SetupVersion</key>\n\t<integer>11</integer>\n"
          "\t<key>setupMigratorVersion</key>\n\t<integer>13</integer>\n"
          "</dict>\n</plist>\n");
  fclose(wf);
  chmod(tmp.c_str(), 0644);
  rename(tmp.c_str(), path);
}

static void write_status() {
  std::string tmp_path = std::string(kStatusPath) + ".tmp";
  FILE* f = fopen(tmp_path.c_str(), "wb");
  if (!f) return;
  fprintf(f, "%s\n\n", g_headline.c_str());
  for (const auto& l : g_status_lines) {
    fprintf(f, "%s\n", l.c_str());
  }
  fclose(f);
  chmod(tmp_path.c_str(), 0644);
  rename(tmp_path.c_str(), kStatusPath);
}

static void set_status(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  g_headline = buf;
  g_status_lines.push_back(buf);
  while (g_status_lines.size() > 36) g_status_lines.pop_front();
  fprintf(stderr, "[iosport-boot] %s\n", buf);
  fflush(stderr);
  __android_log_print(strncmp(buf, "ERR", 3) == 0 ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO,
                      "iOSPortBoot", "%s", buf);
  FILE* bf = fopen(kBootLogPath, "a");
  if (bf) {
    fprintf(bf, "[iosport-boot] %s\n", buf);
    fclose(bf);
    chmod(kBootLogPath, 0644);
  }
  int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
  if (kfd >= 0) {
    char kline[600];
    int kn = snprintf(kline, sizeof kline, "<6>iosport-boot: %s\n", buf);
    if (kn > 0) write(kfd, kline, (size_t)std::min<int>(kn, (int)sizeof kline - 1));
    close(kfd);
  }
  write_status();
}

static void update_progress_line(const std::string& line) {
  if (line == "step system") {
    g_fwprep_step = "system";
    write_progress(2);
  } else if (line == "step cryptex") {
    g_fwprep_step = "cryptex";
    write_progress(58);
  } else if (line == "step cache") {
    g_fwprep_step = "cache";
    write_progress(80);
  } else if (line == "step registry") {
    g_fwprep_step = "registry";
    write_progress(86);
  } else if (line == "step data") {
    g_fwprep_step = "data";
    write_progress(90);
  } else if (line.rfind("progress ", 0) == 0) {
    uint64_t bytes = 0, files = 0;
    if (sscanf(line.c_str(), "progress %llu %llu",
               (unsigned long long*)&bytes, (unsigned long long*)&files) >= 1) {
      if (g_fwprep_step == "system") {
        int pct = 2 + (int)std::min<uint64_t>(56, (bytes * 56ULL) / 9797894144ULL);
        write_progress(pct);
      } else if (g_fwprep_step == "cryptex") {
        int pct = 58 + (int)std::min<uint64_t>(20, (bytes * 20ULL) / 2483027968ULL);
        write_progress(pct);
      }
    }
  }
  if (!g_status_lines.empty() && g_status_lines.back().rfind("progress ", 0) == 0 &&
      line.rfind("progress ", 0) == 0) {
    g_status_lines.back() = line;
  } else {
    g_status_lines.push_back(line);
    while (g_status_lines.size() > 36) g_status_lines.pop_front();
  }
  write_status();
}

static bool copy_file_mode(const char* src, const char* dst, mode_t mode) {
  int in = open(src, O_RDONLY);
  if (in < 0) return false;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (out < 0) {
    close(in);
    return false;
  }
  char buf[65536];
  ssize_t r;
  bool ok = true;
  while ((r = read(in, buf, sizeof buf)) > 0) {
    ssize_t off = 0;
    while (off < r) {
      ssize_t w = write(out, buf + off, (size_t)(r - off));
      if (w <= 0) {
        ok = false;
        break;
      }
      off += w;
    }
    if (!ok) break;
  }
  if (r < 0) ok = false;
  close(in);
  close(out);
  chmod(dst, mode);
  return ok;
}

static bool copy_tree(const char* src_dir, const char* dst_dir, bool all_exec = false) {
  mkdir_p(dst_dir, 0755);
  DIR* d = opendir(src_dir);
  if (!d) return false;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    std::string sp = std::string(src_dir) + "/" + ent->d_name;
    std::string dp = std::string(dst_dir) + "/" + ent->d_name;
    struct stat st;
    if (stat(sp.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      if (!copy_tree(sp.c_str(), dp.c_str(), all_exec)) {
        closedir(d);
        return false;
      }
    } else {
      mode_t m = (all_exec || strcmp(ent->d_name, "reims-graphics") == 0 ||
                  strcmp(ent->d_name, "iDroidAudio") == 0)
                     ? 0755
                     : 0644;
      if (!copy_file_mode(sp.c_str(), dp.c_str(), m)) {
        closedir(d);
        return false;
      }
    }
  }
  closedir(d);
  return true;
}

static void write_proc_str(const char* path, const char* val) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    write(fd, val, strlen(val));
    close(fd);
  }
}

static void pin_pcores_and_nice(int nice_val) {
  cpu_set_t set;
  CPU_ZERO(&set);
  for (int c = 2; c <= 7; ++c) CPU_SET(c, &set);
  sched_setaffinity(0, sizeof set, &set);
  if (nice_val != 0) setpriority(PRIO_PROCESS, 0, nice_val);
}

static void ensure_managed_bools_plist(const char* path,
                                       const std::vector<std::pair<const char*, bool>>& kvs) {
  std::string tmp = std::string(path) + ".new";
  FILE* wf = fopen(tmp.c_str(), "wb");
  if (!wf) return;
  fprintf(wf,
          "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
          "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
          "<plist version=\"1.0\">\n<dict>\n");
  for (const auto& kv : kvs) {
    fprintf(wf, "\t<key>%s</key>\n\t<%s/>\n", kv.first, kv.second ? "true" : "false");
  }
  fprintf(wf, "</dict>\n</plist>\n");
  fclose(wf);
  chmod(tmp.c_str(), 0644);
  rename(tmp.c_str(), path);
}

static int run_logged(const std::vector<std::string>& args, const char* log_path, bool stream_hud) {
  int pipefd[2] = {-1, -1};
  if (stream_hud && pipe(pipefd) != 0) return -1;

  pid_t pid = fork();
  if (pid == 0) {
    if (stream_hud) {
      close(pipefd[0]);
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
    }
    int lfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lfd >= 0) {
      if (!stream_hud) dup2(lfd, STDOUT_FILENO);
      dup2(lfd, STDERR_FILENO);
      close(lfd);
    }
    std::vector<char*> argv;
    for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    execv(argv[0], argv.data());
    _exit(127);
  }
  if (pid < 0) {
    if (stream_hud) {
      close(pipefd[0]);
      close(pipefd[1]);
    }
    return -1;
  }
  if (stream_hud) {
    close(pipefd[1]);
    FILE* lf = fopen(log_path, "a");
    FILE* pf = fdopen(pipefd[0], "r");
    char line[512];
    while (pf && fgets(line, sizeof line, pf)) {
      if (lf) fputs(line, lf);
      size_t len = strlen(line);
      while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
      if (len) update_progress_line(line);
    }
    if (pf) fclose(pf);
    if (lf) fclose(lf);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void append_log_tail(const char* title, const char* path, int max_lines) {
  FILE* f = fopen(path, "r");
  if (!f) return;
  std::deque<std::string> lines;
  char buf[512];
  while (fgets(buf, sizeof buf, f)) {
    size_t len = strlen(buf);
    while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
    if (len) {
      lines.push_back(buf);
      if ((int)lines.size() > max_lines) lines.pop_front();
    }
  }
  fclose(f);
  if (!lines.empty()) {
    g_status_lines.push_back(std::string("--- ") + title + " ---");
    for (const auto& l : lines) {
      __android_log_print(ANDROID_LOG_ERROR, "iOSPortBoot", "[%s] %s", title, l.c_str());
      g_status_lines.push_back(l);
      while (g_status_lines.size() > 36) g_status_lines.pop_front();
    }
    write_status();
  }
}

static pid_t spawn_daemon(const std::vector<std::string>& args,
                          const std::vector<std::pair<std::string, std::string>>& envs,
                          const char* log_path, bool pcores = false, int nice_val = 0) {
  pid_t pid = fork();
  if (pid == 0) {
    setsid();
    if (pcores) {
      pin_pcores_and_nice(nice_val);
    } else if (nice_val != 0) {
      setpriority(PRIO_PROCESS, 0, nice_val);
    }
    int lfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lfd >= 0) {
      dup2(lfd, STDOUT_FILENO);
      dup2(lfd, STDERR_FILENO);
      close(lfd);
    }
    for (const auto& kv : envs) setenv(kv.first.c_str(), kv.second.c_str(), 1);
    std::vector<char*> argv;
    for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    execv(argv[0], argv.data());
    _exit(127);
  }
  return pid;
}

static void set_prop(const char* k, const char* v) {
  pid_t pid = fork();
  if (pid == 0) {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) {
      dup2(nullfd, STDOUT_FILENO);
      dup2(nullfd, STDERR_FILENO);
      close(nullfd);
    }
    execl("/system/bin/setprop", "setprop", k, v, nullptr);
    _exit(127);
  }
  if (pid > 0) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  }
}

static void stop_pid(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  for (int i = 0; i < 20; ++i) {
    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == pid) return;
    usleep(100000);
  }
  kill(pid, SIGKILL);
  int st = 0;
  waitpid(pid, &st, 0);
}

static bool log_contains(const char* path, const char* needle) {
  FILE* f = fopen(path, "r");
  if (!f) return false;
  char buf[1024];
  bool found = false;
  while (fgets(buf, sizeof buf, f)) {
    if (strstr(buf, needle)) {
      found = true;
      break;
    }
  }
  fclose(f);
  return found;
}

static bool wait_gpu_listen(pid_t gpu_pid, const char* gpu_log) {
  for (int i = 0; i < 150; ++i) {
    if (log_contains(gpu_log, "listening on")) return true;
    int st = 0;
    if (waitpid(gpu_pid, &st, WNOHANG) == gpu_pid) return false;
    usleep(100000);
  }
  return false;
}

static bool ends_with_str(const std::string& s, const char* suffix) {
  size_t n = strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

static void kill_all_ios_procs() {
  DIR* d = opendir("/proc");
  if (!d) return;
  pid_t self = getpid();
  std::vector<pid_t> hosts;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    char* end = nullptr;
    long p = strtol(ent->d_name, &end, 10);
    if (!ent->d_name[0] || *end != 0 || p <= 1 || (pid_t)p == self) continue;
    pid_t pid = (pid_t)p;
    char link_path[64], exe_buf[512];
    snprintf(link_path, sizeof link_path, "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(link_path, exe_buf, sizeof exe_buf - 1);
    if (n <= 0) continue;
    exe_buf[n] = 0;
    std::string exe(exe_buf);
    const std::string del_suffix = " (deleted)";
    if (ends_with_str(exe, del_suffix.c_str())) {
      exe.resize(exe.size() - del_suffix.size());
    }
    if (ends_with_str(exe, "/ikernel") || ends_with_str(exe, "/display-relay") ||
        ends_with_str(exe, "/reims-vgpu-compile")) {
      kill(pid, SIGKILL);
    } else if (ends_with_str(exe, "/gpu-host")) {
      hosts.push_back(pid);
    }
  }
  closedir(d);

  for (pid_t hp : hosts) {
    kill(hp, SIGTERM);
  }
  for (int i = 0; i < 50; ++i) {
    bool any_alive = false;
    for (pid_t hp : hosts) {
      char proc_dir[64];
      snprintf(proc_dir, sizeof proc_dir, "/proc/%d", (int)hp);
      if (file_exists(proc_dir)) {
        any_alive = true;
        break;
      }
    }
    if (!any_alive) break;
    usleep(50000);
  }
  for (pid_t hp : hosts) {
    char proc_dir[64];
    snprintf(proc_dir, sizeof proc_dir, "/proc/%d", (int)hp);
    if (file_exists(proc_dir)) kill(hp, SIGKILL);
  }

  std::string shm_dir = std::string(kBaseDir) + "/.ikernel-shm";
  if (DIR* sd = opendir(shm_dir.c_str())) {
    struct dirent* sent;
    while ((sent = readdir(sd)) != nullptr) {
      if (!strcmp(sent->d_name, ".") || !strcmp(sent->d_name, "..")) continue;
      std::string sp = shm_dir + "/" + sent->d_name;
      unlink(sp.c_str());
    }
    closedir(sd);
  }
}

static std::vector<std::string> read_extra_args(const char* path) {
  std::vector<std::string> out;
  FILE* f = fopen(path, "r");
  if (!f) return out;
  char buf[512];
  while (fgets(buf, sizeof buf, f)) {
    std::string s(buf);
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) continue;
    size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    if (s.empty() || s[0] == '#') continue;
    out.push_back(s);
  }
  fclose(f);
  return out;
}

static void backup_prev_log(const std::string& path) {
  if (file_exists(path.c_str())) {
    copy_file_mode(path.c_str(), (path + ".prev").c_str(), 0644);
  }
}

static void chmod_logs_readable() {
  DIR* d = opendir(kLogsDir);
  if (!d) return;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    std::string p = std::string(kLogsDir) + "/" + ent->d_name;
    chmod(p.c_str(), 0644);
  }
  closedir(d);
}

static void write_str_file(const char* path, const char* s) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd >= 0) {
    write(fd, s, strlen(s));
    close(fd);
  }
}

static bool file_equals_str(const char* path, const char* expected) {
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  char buf[128] = {};
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  return strcmp(buf, expected) == 0;
}

static void purge_launchservices_caches(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    std::string p = dir + "/" + ent->d_name;
    struct stat st {};
    if (lstat(p.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      purge_launchservices_caches(p);
    } else if (S_ISREG(st.st_mode)) {
      std::string name(ent->d_name);
      if (name.rfind("com.apple.LaunchServices", 0) == 0 || ends_with_str(name, ".csstore")) {
        unlink(p.c_str());
      }
    }
  }
  closedir(d);
}

static void remove_all_tree(const std::string& path) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    if (DIR* d = opendir(path.c_str())) {
      struct dirent* ent;
      while ((ent = readdir(d)) != nullptr) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        remove_all_tree(path + "/" + ent->d_name);
      }
      closedir(d);
    }
    rmdir(path.c_str());
  } else {
    unlink(path.c_str());
  }
}

static void purge_poster_snapshot_caches(const std::string& dir) {
  DIR* d = opendir(dir.c_str());
  if (!d) return;
  struct dirent* ent;
  while ((ent = readdir(d)) != nullptr) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    std::string p = dir + "/" + ent->d_name;
    struct stat st {};
    if (lstat(p.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
    if (strcmp(ent->d_name, "SnapshotCache.cachedb") == 0) {
      remove_all_tree(p);
    } else {
      purge_poster_snapshot_caches(p);
    }
  }
  closedir(d);
}

static void ensure_mic_fifos() {
  for (const char* p : {"/data/ios27/mic-pcm.fifo", "/data/ios27/mic-demand.fifo"}) {
    struct stat st {};
    if (lstat(p, &st) == 0 && !S_ISFIFO(st.st_mode)) unlink(p);
    mkfifo(p, 0600);
    chown(p, 0, 0);
    chmod(p, 0600);
  }
}

static int read_island_offset() {
  int off = 6;
  FILE* f = fopen("/data/ios27/island_offset", "r");
  if (f) {
    int v = 6;
    if (fscanf(f, "%d", &v) == 1) off = v;
    fclose(f);
  }
  off = std::clamp(off, 0, 120);
  off = ((off + 3) / 6) * 6;
  return off;
}

int main() {
  umask(0022);
  write_proc_str("/proc/self/oom_score_adj", "-900\n");
  write_proc_str("/proc/self/timerslack_ns", "50000\n");

  mkdir_p(kBaseDir, 0775);
  mkdir_p(kLogsDir, 0775);
  chown(kBaseDir, 0, 2000);
  chmod(kBaseDir, 0775);
  chown(kLogsDir, 0, 2000);
  chmod(kLogsDir, 0775);
  chmod_logs_readable();
  mkdir_p(kTmpDir, 0777);
  mkdir_p(kRootDir, 0755);
  mkdir_p("/data/ios27/gpu/tmp", 0755);
  mkdir_p("/data/ios27/gpu/.cache/mesa", 0755);
  mkdir_p("/data/ios27/wpa_ctrl", 0775);
  chown("/data/ios27/wpa_ctrl", 1010, 1010);
  chmod("/data/ios27/wpa_ctrl", 0775);

  // Trigger init hooks for charger (batterysecret), thermal, qcom-post-boot, radio & audio HALs
  set_prop("iosport.ready", "1");

  const bool first_boot = !file_exists(kInstalledStamp);
  if (first_boot) {
    write_progress(2);
  } else {
    write_progress(-1);
  }

  // Check offline iOS 27.3 firmware assets in /product/ios_fw
  const char* req_files[] = {
      "/product/ios_fw/141-81742-101.dmg.aea",
      "/product/ios_fw/141-81742-101.dmg.aea.key",
      "/product/ios_fw/141-80755-108.dmg.aea",
      "/product/ios_fw/141-80755-108.dmg.aea.key",
      "/product/ios_fw/DeviceTree.v63ap.im4p",
  };
  for (const char* p : req_files) {
    if (!file_exists(p)) {
      set_status("ERR missing offline firmware: %s", p);
      for (;;) sleep(60);
    }
  }
  set_status("OK offline iOS 27.3 (24C69) IPSW assets verified");

  std::string fwprep = std::string(kSysBin) + "/fwprep";
  std::string ikernel = std::string(kSysBin) + "/ikernel";

  if (first_boot) {
    for (int pol : {0, 2, 5, 7}) {
      char gov[128];
      snprintf(gov, sizeof gov, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_governor", pol);
      write_proc_str(gov, "performance\n");
    }
    set_status("Preparing iOS 27.3 rootfs (first boot, UFS 4.0 turbo)...");
    std::string fw_log = std::string(kLogsDir) + "/fwprep.log";
    int rc = run_logged(
        {fwprep, "install", "-keep", "-device", "iPhone19,2", "-lockscreen",
         "-firmware", kFwDir, "-root", kRootDir, "-ikernel", ikernel},
        fw_log.c_str(), true);
    for (int pol : {0, 2, 5, 7}) {
      char gov[128];
      snprintf(gov, sizeof gov, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_governor", pol);
      write_proc_str(gov, "walt\n");
    }
    if (rc != 0) {
      set_status("ERR fwprep install failed (rc=%d)", rc);
      append_log_tail("fwprep.log", fw_log.c_str(), 12);
      for (;;) sleep(60);
    }

    write_progress(94);
    int sf = open(kInstalledStamp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sf >= 0) close(sf);
    set_status("OK iOS 27.3 rootfs ready!");
  } else {
    set_status("OK existing iOS 27.3 rootfs found");
  }

  // Always refresh reims-graphics.bundle Metal driver on every boot (preferring updated
  // /system/ios/assets/gpu/reims-graphics.bundle so product.img stays untouched)
  {
    std::string sys_bundle = std::string(kSysAssets) + "/gpu/reims-graphics.bundle";
    std::string bundle_src = file_exists((sys_bundle + "/reims-graphics").c_str())
                                 ? sys_bundle
                                 : (std::string(kFwDir) + "/reims-graphics.bundle");
    std::string bundle_dst = std::string(kRootDir) + "/System/Library/Extensions/reims-graphics.bundle";
    if (!copy_tree(bundle_src.c_str(), bundle_dst.c_str())) {
      set_status("ERR failed copying reims-graphics.bundle");
      for (;;) sleep(60);
    }
  }

  // Always install/refresh guest HAL audio driver, idroid-dns/daemons, managed prefs, Wi-Fi & jobs
  if (first_boot) write_progress(95);
  set_status("Installing guest Audio HAL & DNS/network daemons...");
  std::string aud_src = std::string(kSysAssets) + "/audio/iDroidAudio.driver";
  std::string aud_dst = std::string(kRootDir) + "/Library/Audio/Plug-Ins/HAL/iDroidAudio.driver";
  copy_tree(aud_src.c_str(), aud_dst.c_str());

  std::string daemons_src = std::string(kSysAssets) + "/daemons";
  std::string daemons_dst = std::string(kRootDir) + "/usr/libexec";
  copy_tree(daemons_src.c_str(), daemons_dst.c_str(), true);

  for (const char* user_sub : {"mobile", "root"}) {
    std::string managed_dir = std::string(kRootDir) + "/private/var/Managed Preferences/" + user_sub;
    mkdir_p(managed_dir.c_str(), 0755);
    ensure_managed_bools_plist((managed_dir + "/.GlobalPreferences.plist").c_str(),
                               {{"CAEnableDeepFramebuffer", false}, {"CADeviceUseCIF10", false}});
    ensure_managed_bools_plist((managed_dir + "/com.apple.coreanimation.plist").c_str(),
                               {{"CAEnableMedina", false}, {"CADeviceUseCIF10", false}});
    ensure_managed_bools_plist((managed_dir + "/com.apple.springboard.plist").c_str(),
                               {{"SBDisallowGlassTime", false}});
  }

  if (first_boot) write_progress(96);
  // Disable SIGILL-crashing background ad daemon (/usr/libexec/promotedcontentd)
  {
    std::string pcd = std::string(kRootDir) + "/usr/libexec/promotedcontentd";
    if (file_exists(pcd.c_str())) {
      rename(pcd.c_str(), (pcd + ".disabled").c_str());
    }
  }

  // One-time v4.0 Full-Super migration: 24C69 8-bit BGRA Turnip+GPU-bb 120Hz Liquid Glass, Wi-Fi/Dual-SIM/Camera/Audio
  static constexpr const char* kVerPath = "/data/ios27/.iosport_version";
  static constexpr const char* kCurVer = "pure-ios-27.3-v4.0\n";
  if (!file_equals_str(kVerPath, kCurVer)) {
    set_status("Applying v4.0 Full-Super 120Hz Turnip+GPU-bb Liquid Glass, Wi-Fi, Dual-SIM & Camera migration...");
    std::string mg = std::string(kRootDir) +
        "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
    unlink(mg.c_str());
    purge_poster_snapshot_caches(
        std::string(kRootDir) + "/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore");
    unlink("/data/ios27/cpu_backboardd");
    unlink("/data/ios27/use_turnip");
    unlink("/data/ios27/use_system_vulkan");
    unlink("/data/ios27/force_gpu_bb");
    unlink("/data/ios27/.auto_turnip");
    unlink("/data/ios27/.auto_cpu_bb");
    unlink("/data/ios27/gpu_verbose");
    write_str_file(kVerPath, kCurVer);
  }

  if (file_exists("/product/ios_fw/DeviceTree.v63ap.im4p")) {
    run_logged({fwprep, "registry", "-root", kRootDir, "/product/ios_fw/DeviceTree.v63ap.im4p"},
               (std::string(kLogsDir) + "/registry-prep.log").c_str(), false);
  }
  run_logged({fwprep, "wifi", "-root", kRootDir},
             (std::string(kLogsDir) + "/wifi-prep.log").c_str(), false);
  run_logged({fwprep, "job", "-root", kRootDir},
             (std::string(kLogsDir) + "/job.log").c_str(), false);

  ensure_mic_fifos();

  // Start Native Hardware Bridge Daemon (Audio/Volume, Battery/90W, Wi-Fi, Cellular 4G/5G, Torch, Mic, Location, Camera2)
  if (first_boot) write_progress(98);
  set_status("Starting iosport-hald (Audio/WiFi/4G-5G/Camera/Torch)...");
  std::string hald_bin = "/system/bin/iosport-hald";
  std::string hald_log = std::string(kLogsDir) + "/hald.log";
  pid_t hald_pid = spawn_daemon({hald_bin}, {}, hald_log.c_str(), false, 0);

  // Configure guest Camera ISP plugin + AVCaptureSession profile (matches Xiaomi 14 Camera2 NDK)
  std::string isp_src = std::string(kSysAssets) + "/camera/ISP.mediacapture";
  if (file_exists(isp_src.c_str())) {
    std::string cam_caps = "/data/ios27/camera_capabilities.json";
    std::string cam_caps_log = std::string(kLogsDir) + "/camera-caps.log";
    std::string cam_prep_log = std::string(kLogsDir) + "/camera-prep.log";
    run_logged({hald_bin, "--dump-camera-caps", cam_caps}, cam_caps_log.c_str(), false);
    run_logged({fwprep, "camera", kRootDir, isp_src, cam_caps}, cam_prep_log.c_str(), false);
    chmod((std::string(kRootDir) + "/System/Library/MediaCapture/ISP.mediacapture").c_str(), 0755);
  }

  const int island_off = read_island_offset();
  const int guest_h = 2670 + island_off;
  const std::string mode_str = "1200x" + std::to_string(guest_h);
  const std::string panel_str = mode_str + "@460";
  set_status("Panel geometry: %s (Dynamic Island crop=%d px)", panel_str.c_str(), island_off);

  std::string gpu_bin = std::string(kSysBin) + "/gpu-host";
  std::string relay_bin = std::string(kSysBin) + "/display-relay";
  std::string gpu_log = std::string(kLogsDir) + "/gpu-host.log";
  std::vector<std::pair<std::string, std::string>> gpu_envs = {
      {"HOME", "/data/ios27/gpu"},
      {"XDG_CACHE_HOME", "/data/ios27/gpu/.cache"},
      {"MESA_SHADER_CACHE_DIR", "/data/ios27/gpu/.cache/mesa"},
      {"MESA_SHADER_CACHE_MAX_SIZE", "512M"},
      {"TMPDIR", "/data/ios27/gpu/tmp"},
  };

  if (first_boot) {
    write_progress(100);
    usleep(350000);
  }
  write_progress(-1);

  for (;;) {
    if (!file_exists("/data/ios27/enable_setup")) {
      std::string pb_dir = std::string(kRootDir) + "/private/var/mobile/Library/Preferences";
      std::string pb_path = pb_dir + "/com.apple.purplebuddy.plist";
      struct stat pb_st {};
      bool force_pb = file_exists("/data/ios27/skip_setup") || stat(pb_path.c_str(), &pb_st) != 0 ||
                      pb_st.st_size < 200;
      if (force_pb) {
        mkdir_p(pb_dir.c_str(), 0755);
        write_skip_setup_plist(pb_path.c_str());
      }
    }

    std::string hr_path = std::string(kRootDir) + "/private/var/idroid/home-ready";
    unlink(hr_path.c_str());

    // Start Adreno 750 Vulkan gpu-host on P-cores (default: Turnip + Hardware GPU backboardd for instant 120Hz Liquid Glass)
    bool no_gpu = file_exists("/data/ios27/no_gpu");
    bool force_turnip = !file_exists("/data/ios27/use_system_vulkan") || file_exists("/data/ios27/.auto_turnip");
    bool gpu_verbose = file_exists("/data/ios27/gpu_verbose");
    bool cpu_bb = file_exists("/data/ios27/cpu_backboardd") || file_exists("/data/ios27/.auto_cpu_bb");
    bool has_isp = file_exists((std::string(kRootDir) + "/System/Library/MediaCapture/ISP.mediacapture").c_str());
    pid_t gpu_pid = -1;
    bool gpu_ok = false;

    if (!no_gpu) {
      set_status("Starting Adreno 750 Vulkan gpu-host (%s%s)...",
                 force_turnip ? "Turnip" : "System", cpu_bb ? "+CPU-bb" : "+GPU-bb");
      if (!force_turnip) {
        std::vector<std::string> gcmd = {gpu_bin};
        if (gpu_verbose) gcmd.push_back("-v");
        gcmd.insert(gcmd.end(), {"--display", relay_bin, "--mode", mode_str, "--surface-ram", "2048", "@iosport-gpu"});
        gpu_pid = spawn_daemon(gcmd, gpu_envs, gpu_log.c_str(), true, -10);
        gpu_ok = wait_gpu_listen(gpu_pid, gpu_log.c_str());
        if (!gpu_ok) {
          set_status("System Vulkan gpu-host failed; retrying with Turnip...");
          append_log_tail("gpu-host-sys", gpu_log.c_str(), 8);
          stop_pid(gpu_pid);
          gpu_pid = -1;
        }
      }

      if (!gpu_ok) {
        force_turnip = true;
        const char* gpu_stage_dir = "/data/ios27/gpu/bin";
        mkdir_p(gpu_stage_dir, 0755);
        std::string turnip_host = std::string(gpu_stage_dir) + "/gpu-host";
        copy_file_mode(gpu_bin.c_str(), turnip_host.c_str(), 0755);
        copy_file_mode((std::string(kSysBin) + "/reims-vgpu-compile").c_str(),
                       (std::string(gpu_stage_dir) + "/reims-vgpu-compile").c_str(), 0755);
        const char* turnip_libs[] = {
            "libidroid_vulkan.so", "libvulkan_freedreno.so", "libfile_redirect_hook.so",
            "libgsl_alloc_hook.so", "libhook_impl.so", "libmain_hook.so",
        };
        for (const char* lib : turnip_libs) {
          copy_file_mode((std::string(kSysLib) + "/" + lib).c_str(),
                         (std::string(gpu_stage_dir) + "/" + lib).c_str(), 0755);
        }
        std::vector<std::string> tcmd = {turnip_host};
        if (gpu_verbose) tcmd.push_back("-v");
        tcmd.insert(tcmd.end(), {
            "--env", "IDROID_VULKAN_DRIVER_NAME=libvulkan_freedreno.so",
            "--env", "TU_DEBUG=noubwc",
            "--driver", gpu_stage_dir,
            "--display", relay_bin,
            "--mode", mode_str,
            "--surface-ram", "2048",
            "@iosport-gpu"});
        gpu_pid = spawn_daemon(tcmd, gpu_envs, gpu_log.c_str(), true, -10);
        gpu_ok = wait_gpu_listen(gpu_pid, gpu_log.c_str());
      }
    } else {
      set_status("CPU rendering mode active (/data/ios27/no_gpu)");
    }

    std::vector<std::string> ik_args = {
        ikernel,
        "--root", kRootDir,
        "--panel", panel_str,
        "--refresh", "120",
        "--panel-port", "0",
        "--panel-socket", "/data/ios27/panel.sock",
        "--audio-socket", "/data/ios27/audio.sock",
        "--battery-socket", "/data/ios27/battery.sock",
        "--wifi-socket", "/data/ios27/wifi.sock",
        "--torch-socket", "/data/ios27/torch.sock",
    };
    write_progress(-1);
    if (gpu_ok) {
      set_status("OK gpu-host listening! Booting iOS 27.3 /sbin/launchd...");
      ik_args.insert(ik_args.end(), {"--gpu", "@iosport-gpu"});
      if (!has_isp) {
        ik_args.insert(ik_args.end(), {"--gpu-not", "cameracaptured"});
      }
      if (cpu_bb) {
        ik_args.insert(ik_args.end(), {"--gpu-not", "backboardd"});
      }
      ik_args.insert(ik_args.end(), {
          "--system-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
          "--system-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
          "--system-env", "RB_DISABLE_GPU=1",
          "--system-env", "CA_DISABLE_COMPUTE_BLUR=1",
          "--system-env", "CA_DISABLE_BACKDROP_COMPUTE=1",
          "--system-env", "CA_DISABLE_COMPUTE_COPY_BASE_MIP=1",
          "--system-env", "CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR=1",
          "--system-env", "CADeviceUseCIF10=0",
      });
    } else {
      if (!no_gpu) {
        set_status("WARN gpu-host failed; falling back to CPU rendering");
        append_log_tail("gpu-host.log", gpu_log.c_str(), 8);
      }
    }
    std::vector<std::string> extra_ik = read_extra_args("/data/ios27/ikernel_args");
    for (const auto& ea : extra_ik) ik_args.push_back(ea);
    ik_args.push_back("/sbin/launchd");

    std::string ik_log = std::string(kLogsDir) + "/ikernel.log";
    pid_t ik_pid = spawn_daemon(ik_args, {{"HOME", kBaseDir}, {"TMPDIR", kTmpDir}}, ik_log.c_str(), true, -8);

    struct timespec boot_start {};
    clock_gettime(CLOCK_MONOTONIC, &boot_start);
    bool boot_reached_home = false;

    int status = 0;
    bool restarted = false;
    const time_t gpu_timeout_sec = first_boot ? 60 : 45;
    for (;;) {
      int hst = 0;
      if (hald_pid > 0 && waitpid(hald_pid, &hst, WNOHANG) == hald_pid) {
        backup_prev_log(hald_log);
        set_status("WARN iosport-hald exited (status=%d); respawning...", hst);
        hald_pid = spawn_daemon({hald_bin}, {}, hald_log.c_str(), false, 0);
      }
      pid_t w = waitpid(ik_pid, &status, WNOHANG);
      if (w == ik_pid) break;
      if (!boot_reached_home && file_exists(hr_path.c_str())) {
        boot_reached_home = true;
        set_status("OK iOS 27.3 Home Screen ready!");
      }
      if (gpu_ok && !boot_reached_home && !cpu_bb) {
        struct timespec now {};
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - boot_start.tv_sec >= gpu_timeout_sec) {
          if (!force_turnip) {
            write_str_file("/data/ios27/.auto_turnip", "1\n");
            set_status("GPU watchdog: System+GPU-bb timed out at %lds; retrying with Turnip+GPU-bb...",
                       (long)gpu_timeout_sec);
          } else {
            write_str_file("/data/ios27/.auto_cpu_bb", "1\n");
            set_status("GPU watchdog: Turnip+GPU-bb timed out at %lds; falling back to hybrid Turnip mode...",
                       (long)gpu_timeout_sec);
          }
          backup_prev_log(ik_log);
          backup_prev_log(gpu_log);
          kill_all_ios_procs();
          stop_pid(gpu_pid);
          waitpid(ik_pid, &status, WNOHANG);
          chmod_logs_readable();
          usleep(300000);
          restarted = true;
          break;
        }
      }
      if (file_exists("/data/ios27/.restart_ios")) {
        unlink("/data/ios27/.restart_ios");
        set_status("Live restart requested via /data/ios27/.restart_ios");
        backup_prev_log(ik_log);
        backup_prev_log(gpu_log);
        kill_all_ios_procs();
        stop_pid(gpu_pid);
        waitpid(ik_pid, &status, WNOHANG);
        chmod_logs_readable();
        usleep(300000);
        restarted = true;
        break;
      }
      usleep(500000);
    }
    if (restarted) continue;

    set_status("ERR ikernel exited (status=%d)", status);
    append_log_tail("ikernel.log", ik_log.c_str(), 14);
    append_log_tail("gpu-host.log", gpu_log.c_str(), 8);
    kill_all_ios_procs();
    chmod_logs_readable();
    while (!file_exists("/data/ios27/.restart_ios")) {
      usleep(500000);
    }
    unlink("/data/ios27/.restart_ios");
    set_status("Live restart requested via /data/ios27/.restart_ios");
  }
  return 0;
}
