// Native Hardware Bridge Daemon for Bare-Init iOS 27.3 (24C69) on Xiaomi 14 (houji)
// Provides:
//   1. BatteryLink + 90W HyperCharge sysfs monitor (battery.sock 'IDBT')
//   2. AudioLink (AAudio low-latency playback on audio.sock 'IDAU') + VolumeLink (volume.sock 'IDVL'/'IDVR')
//   3. Wi-Fi (IWifi AIDL HAL + wpa_supplicant + wpa_ctrl + RFC-2131 AF_PACKET DHCPv4 + wifi.sock 'IDWF'/'IDWS'/'IDWC')
//   4. Cellular 4G/5G SIM Data (qcrilNrd AIDL V2 IRadioModem/Sim/Network/Data)
//   5. Unified /data/ios27/network-v4 & /data/ios27/network-dns publisher for ikernel + idroid-dns

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <aaudio/AAudio.h>
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <arpa/inet.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

static constexpr const char* kBaseDir = "/data/ios27";
static constexpr const char* kLogsDir = "/data/ios27/logs";
static constexpr const char* kBatterySock = "/data/ios27/battery.sock";
static constexpr const char* kAudioSock = "/data/ios27/audio.sock";
static constexpr const char* kVolumeSock = "/data/ios27/volume.sock";
static constexpr const char* kWifiSock = "/data/ios27/wifi.sock";
static constexpr const char* kWpaCtrlDir = "/data/ios27/wpa_ctrl";
static constexpr const char* kWpaConf = "/data/ios27/wpa_supplicant.conf";
static constexpr const char* kWifiUserConf = "/data/ios27/wifi.conf";
static constexpr const char* kWifiExampleConf = "/data/ios27/wifi.conf.example";
static constexpr const char* kWifiJoinReq = "/data/ios27/wifi_join.req";
static constexpr const char* kWifiDisassocReq = "/data/ios27/wifi_disassoc.req";
static constexpr const char* kCellUserConf = "/data/ios27/cellular.conf";
static constexpr const char* kCellExampleConf = "/data/ios27/cellular.conf.example";
static constexpr const char* kNetV4Path = "/data/ios27/network-v4";
static constexpr const char* kNetDnsPath = "/data/ios27/network-dns";
static constexpr const char* kNetDnsLockPath = "/data/ios27/network-dns.lock";
static int g_dns_lock_fd = -1;
static constexpr const char* kTorchSock = "/data/ios27/torch.sock";
static constexpr const char* kMicPcmFifo = "/data/ios27/mic-pcm.fifo";
static constexpr const char* kMicDemandFifo = "/data/ios27/mic-demand.fifo";
static constexpr const char* kCamSock = "/data/ios27/camera.sock";
static constexpr const char* kLocUserConf = "/data/ios27/location.conf";

// ---------------------------------------------------------------------------
// Shared logging & sys/file helpers
// ---------------------------------------------------------------------------

class SubLogger {
 public:
  explicit SubLogger(const char* filename, const char* tag) : tag_(tag) {
    snprintf(path_, sizeof path_, "%s/%s", kLogsDir, filename);
  }

  void log(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char line[1152];
    int n = snprintf(line, sizeof line, "[%lld.%03ld] %s\n",
                     (long long)ts.tv_sec, ts.tv_nsec / 1000000L, msg);

    __android_log_print(ANDROID_LOG_INFO, tag_, "%s", msg);

    std::lock_guard<std::mutex> lk(mu_);
    FILE* f = fopen(path_, "a");
    if (f) {
      if (n > 0) fwrite(line, 1, (size_t)n, f);
      fclose(f);
    }
  }

 private:
  char path_[256]{};
  const char* tag_;
  std::mutex mu_;
};

static SubLogger g_bat_log("battery.log", "iOSPort-Bat");
static SubLogger g_aud_log("audio.log", "iOSPort-Aud");
static SubLogger g_wifi_log("wifi.log", "iOSPort-WiFi");
static SubLogger g_cell_log("cellular.log", "iOSPort-Cell");
static SubLogger g_torch_log("torch.log", "iOSPort-Torch");
static SubLogger g_mic_log("mic.log", "iOSPort-Mic");
static SubLogger g_loc_log("location.log", "iOSPort-Loc");
static SubLogger g_cam_log("camera.log", "iOSPort-Cam");
static std::atomic<bool> g_camera_streaming{false};

static bool write_text_file(const char* path, const char* content) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  size_t len = strlen(content);
  ssize_t w = write(fd, content, len);
  close(fd);
  return w == (ssize_t)len;
}

static bool write_atomic_bytes(const char* path, const void* data, size_t len) {
  std::string tmp = std::string(path) + ".tmp";
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  const uint8_t* p = static_cast<const uint8_t*>(data);
  size_t off = 0;
  bool ok = true;
  while (off < len) {
    ssize_t w = write(fd, p + off, len - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      ok = false;
      break;
    }
    off += (size_t)w;
  }
  close(fd);
  if (!ok || rename(tmp.c_str(), path) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

static bool read_file_str(const char* path, std::string* out) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[256];
  ssize_t r = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (r <= 0) return false;
  buf[r] = 0;
  while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' ')) {
    buf[--r] = 0;
  }
  *out = buf;
  return true;
}

static bool read_sysfs_i64(const char* path, int64_t* out) {
  std::string s;
  if (!read_file_str(path, &s)) return false;
  char* end = nullptr;
  long long v = strtoll(s.c_str(), &end, 10);
  if (end == s.c_str()) return false;
  *out = v;
  return true;
}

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

static std::string trim_copy(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
  return s.substr(a, b - a);
}

static void pin_ecores() {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(0, &set);
  CPU_SET(1, &set);
  sched_setaffinity(0, sizeof set, &set);
}

static void pin_pcores() {
  cpu_set_t set;
  CPU_ZERO(&set);
  for (int c = 2; c <= 7; ++c) CPU_SET(c, &set);
  sched_setaffinity(0, sizeof set, &set);
}

static int connect_unix_stream(const char* path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
  if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static bool write_all(int fd, const void* buf, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  size_t off = 0;
  while (off < len) {
    ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    off += (size_t)w;
  }
  return true;
}

static bool read_exact(int fd, void* buf, size_t len) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  size_t off = 0;
  while (off < len) {
    ssize_t r = recv(fd, p + off, len - off, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    off += (size_t)r;
  }
  return true;
}

static int run_cmd_wait(const std::vector<std::string>& args) {
  pid_t pid = fork();
  if (pid == 0) {
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd >= 0) {
      dup2(nullfd, STDOUT_FILENO);
      dup2(nullfd, STDERR_FILENO);
      close(nullfd);
    }
    std::vector<char*> argv;
    for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
    argv.push_back(nullptr);
    execv(argv[0], argv.data());
    _exit(127);
  }
  if (pid < 0) return -1;
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static uint32_t prefix_to_mask_be(int prefix) {
  if (prefix <= 0) return 0;
  if (prefix >= 32) return 0xffffffffu;
  return htonl(~((1u << (32 - prefix)) - 1u));
}

static int mask_be_to_prefix(uint32_t mask_be) {
  uint32_t m = ntohl(mask_be);
  int p = 0;
  while (m & 0x80000000u) {
    ++p;
    m <<= 1;
  }
  return p;
}

static std::string ip_be_to_str(uint32_t ip_be) {
  char buf[INET_ADDRSTRLEN] = {};
  in_addr a{ip_be};
  inet_ntop(AF_INET, &a, buf, sizeof buf);
  return std::string(buf);
}

// ---------------------------------------------------------------------------
// Dynamic NDK Binder manager / process functions from /system/lib64/libbinder_ndk.so
// ---------------------------------------------------------------------------

static AIBinder* (*g_AServiceManager_waitForService)(const char* instance) = nullptr;
static AIBinder* (*g_AServiceManager_checkService)(const char* instance) = nullptr;
static int32_t (*g_AServiceManager_addService)(AIBinder* binder, const char* instance) = nullptr;
static void (*g_AIBinder_markVintfStability)(AIBinder* binder) = nullptr;
static void (*g_AIBinder_Class_disableInterfaceTokenHeader)(AIBinder_Class* clazz) = nullptr;
static void (*g_ABinderProcess_startThreadPool)(void) = nullptr;
static bool (*g_ABinderProcess_setThreadPoolMaxThreadCount)(uint32_t numThreads) = nullptr;

static bool init_binder_runtime() {
  void* lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
  if (!lib) lib = RTLD_DEFAULT;
  g_AServiceManager_waitForService =
      reinterpret_cast<AIBinder* (*)(const char*)>(dlsym(lib, "AServiceManager_waitForService"));
  g_AServiceManager_checkService =
      reinterpret_cast<AIBinder* (*)(const char*)>(dlsym(lib, "AServiceManager_checkService"));
  g_AServiceManager_addService =
      reinterpret_cast<int32_t (*)(AIBinder*, const char*)>(dlsym(lib, "AServiceManager_addService"));
  g_AIBinder_markVintfStability =
      reinterpret_cast<void (*)(AIBinder*)>(dlsym(lib, "AIBinder_markVintfStability"));
  g_AIBinder_Class_disableInterfaceTokenHeader =
      reinterpret_cast<void (*)(AIBinder_Class*)>(dlsym(lib, "AIBinder_Class_disableInterfaceTokenHeader"));
  g_ABinderProcess_startThreadPool =
      reinterpret_cast<void (*)()>(dlsym(lib, "ABinderProcess_startThreadPool"));
  g_ABinderProcess_setThreadPoolMaxThreadCount =
      reinterpret_cast<bool (*)(uint32_t)>(dlsym(lib, "ABinderProcess_setThreadPoolMaxThreadCount"));

  if (!g_AServiceManager_waitForService || !g_ABinderProcess_startThreadPool ||
      !g_ABinderProcess_setThreadPoolMaxThreadCount) {
    g_wifi_log.log("ERR missing libbinder_ndk symbols: wait=%p start=%p max=%p",
                   (void*)g_AServiceManager_waitForService,
                   (void*)g_ABinderProcess_startThreadPool,
                   (void*)g_ABinderProcess_setThreadPoolMaxThreadCount);
    return false;
  }
  g_ABinderProcess_setThreadPoolMaxThreadCount(4);
  g_ABinderProcess_startThreadPool();
  return true;
}

static bool write_selinux_attr(const char* val) {
  for (const char* p : {"/proc/thread-self/attr/current", "/proc/self/attr/current"}) {
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ssize_t w = write(fd, val, strlen(val));
    int saved_err = errno;
    close(fd);
    if (w == (ssize_t)strlen(val)) return true;
    errno = saved_err;
  }
  return false;
}

static binder_status_t on_fwk_stub_transact(AIBinder*, transaction_code_t,
                                            const AParcel*, AParcel* out) {
  if (out) {
    for (int i = 0; i < 5; ++i) AParcel_writeInt32(out, 0);
  }
  return STATUS_OK;
}

static void spawn_framework_stub_server() {
  pid_t pid = fork();
  if (pid < 0) {
    g_aud_log.log("WARN fork framework stub server failed: %s", strerror(errno));
    return;
  }
  if (pid != 0) return;

  prctl(PR_SET_PDEATHSIG, SIGKILL);
  if (!write_selinux_attr("u:r:system_server:s0")) {
    g_aud_log.log("WARN fwktub setcon u:r:system_server:s0 failed: %s", strerror(errno));
  } else {
    g_aud_log.log("Framework stub server switched to u:r:system_server:s0");
  }

  setgid(1000);
  setuid(1000);

  if (!init_binder_runtime() || !g_AServiceManager_addService) {
    __android_log_print(ANDROID_LOG_ERROR, "iOSPortHald",
                        "fwktub missing binder runtime or addService");
    _exit(1);
  }

  static AIBinder_Class* cls = AIBinder_Class_define(
      "android.app.IActivityManager",
      [](void* arg) -> void* { return arg; },
      [](void*) {},
      on_fwk_stub_transact);
  if (g_AIBinder_Class_disableInterfaceTokenHeader) {
    g_AIBinder_Class_disableInterfaceTokenHeader(cls);
  }

  static std::vector<AIBinder*> s_kept;
  const char* services[] = {
      "activity",
      "sensor_privacy",
      "permission",
      "permission_checker",
      "appops",
      "package_native",
      "scheduling_policy",
      "batterystats",
      "power",
      "media.metrics",
  };
  for (const char* name : services) {
    if (g_AServiceManager_checkService) {
      AIBinder* existing = g_AServiceManager_checkService(name);
      if (existing) {
        AIBinder_decStrong(existing);
        continue;
      }
    }
    AIBinder* b = AIBinder_new(cls, nullptr);
    int32_t rc = g_AServiceManager_addService(b, name);
    s_kept.push_back(b);
    __android_log_print(ANDROID_LOG_INFO, "iOSPortHald",
                        "fwktub addService(%s) -> rc=%d", name, rc);
  }

  for (;;) pause();
}

// AParcel helpers for std::string and arrays
static bool parcel_read_string(const AParcel* p, std::string* out) {
  out->clear();
  auto alloc = [](void* data, int32_t length, char** buf) -> bool {
    auto* s = static_cast<std::string*>(data);
    if (length <= 0) {
      s->clear();
      if (buf) *buf = nullptr;
      return true;
    }
    if (length > 65536) return false;
    s->resize((size_t)length - 1);
    *buf = s->data();
    return true;
  };
  return AParcel_readString(p, out, alloc) == STATUS_OK;
}

static bool parcel_read_string_array(const AParcel* p, std::vector<std::string>* out) {
  out->clear();
  auto arr_alloc = [](void* data, int32_t length) -> bool {
    auto* v = static_cast<std::vector<std::string>*>(data);
    if (length <= 0) {
      v->clear();
      return true;
    }
    if (length > 256) return false;
    v->resize((size_t)length);
    return true;
  };
  auto elem_alloc = [](void* data, size_t idx, int32_t length, char** buf) -> bool {
    auto* v = static_cast<std::vector<std::string>*>(data);
    if (idx >= v->size()) return false;
    if (length <= 0) {
      (*v)[idx].clear();
      if (buf) *buf = nullptr;
      return true;
    }
    if (length > 65536) return false;
    (*v)[idx].resize((size_t)length - 1);
    *buf = (*v)[idx].data();
    return true;
  };
  return AParcel_readStringArray(p, out, arr_alloc, elem_alloc) == STATUS_OK;
}

static bool parcel_read_int32_array(const AParcel* p, std::vector<int32_t>* out) {
  out->clear();
  auto alloc = [](void* data, int32_t length, int32_t** buf) -> bool {
    auto* v = static_cast<std::vector<int32_t>*>(data);
    if (length <= 0) {
      v->clear();
      *buf = nullptr;
      return true;
    }
    if (length > 4096) return false;
    v->resize((size_t)length);
    *buf = v->data();
    return true;
  };
  return AParcel_readInt32Array(p, out, alloc) == STATUS_OK;
}

// ---------------------------------------------------------------------------
// 1. BatteryLink + 90W HyperCharge Monitor
// ---------------------------------------------------------------------------

struct BatteryPacket {
  uint32_t magic;       // 'IDBT' = 0x54424449
  int32_t percent;
  int32_t status;
  int32_t plugged;
  int32_t present;
  int32_t temperature;
  int32_t voltage;
  int32_t current;
  int32_t charge;
  int32_t cycles;
};
static_assert(sizeof(BatteryPacket) == 40);

static BatteryPacket read_battery_sysfs(double* usb_watts_out, std::string* usb_type_out, int64_t* pd_auth_out) {
  BatteryPacket p{};
  p.magic = 0x54424449u;
  p.present = 1;
  p.charge = -1;
  p.cycles = -1;

  int64_t cap = 50;
  if (read_sysfs_i64("/sys/class/power_supply/battery/capacity", &cap)) {
    p.percent = (int32_t)std::clamp<int64_t>(cap, 0, 100);
  } else {
    p.percent = 50;
  }

  std::string st = "Discharging";
  read_file_str("/sys/class/power_supply/battery/status", &st);
  if (st == "Charging") p.status = 2;
  else if (st == "Discharging") p.status = 3;
  else if (st == "Not charging") p.status = 4;
  else if (st == "Full") p.status = 5;
  else p.status = 1;

  int64_t usb_online = 0, wls_online = 0, ac_online = 0;
  read_sysfs_i64("/sys/class/power_supply/usb/online", &usb_online);
  read_sysfs_i64("/sys/class/power_supply/wireless/online", &wls_online);
  read_sysfs_i64("/sys/class/power_supply/ac/online", &ac_online);

  std::string real_type;
  if (!read_file_str("/sys/class/power_supply/usb/real_type", &real_type)) {
    read_file_str("/sys/class/power_supply/usb/type", &real_type);
  }
  *usb_type_out = real_type;

  int32_t plugged = 0;
  if (usb_online > 0) {
    bool fast_or_ac = (real_type.find("PD") != std::string::npos ||
                       real_type.find("PPS") != std::string::npos ||
                       real_type.find("DCP") != std::string::npos ||
                       real_type.find("HVDCP") != std::string::npos ||
                       real_type.find("FAST") != std::string::npos ||
                       real_type.find("MI") != std::string::npos);
    plugged |= fast_or_ac ? 1 : 2;
  }
  if (ac_online > 0) plugged |= 1;
  if (wls_online > 0) plugged |= 4;
  p.plugged = plugged;

  int64_t present = 1;
  if (read_sysfs_i64("/sys/class/power_supply/battery/present", &present)) {
    p.present = present ? 1 : 0;
  }

  int64_t temp = 250;
  if (read_sysfs_i64("/sys/class/power_supply/battery/temp", &temp)) {
    p.temperature = (int32_t)std::clamp<int64_t>(temp, -2731, 2000);
  } else {
    p.temperature = 250;
  }

  int64_t volt_uv = 3900000;
  if (read_sysfs_i64("/sys/class/power_supply/battery/voltage_now", &volt_uv)) {
    if (volt_uv > 100000) volt_uv /= 1000;
    p.voltage = (int32_t)std::clamp<int64_t>(volt_uv, 0, 100000);
  } else {
    p.voltage = 3900;
  }

  int64_t cur_ua = 0;
  if (read_sysfs_i64("/sys/class/power_supply/battery/current_now", &cur_ua)) {
    int32_t ma = (int32_t)std::clamp<int64_t>(llabs(cur_ua) / 1000, 0, 100000);
    p.current = (p.status == 2) ? ma : -ma;
  }

  int64_t cc = -1;
  if (read_sysfs_i64("/sys/class/power_supply/battery/charge_counter", &cc) && cc > 0) {
    p.charge = (int32_t)(cc / 1000);
  }

  int64_t cyc = -1;
  if (read_sysfs_i64("/sys/class/power_supply/battery/cycle_count", &cyc) && cyc >= 0) {
    p.cycles = (int32_t)cyc;
  }

  int64_t usb_v = 0, usb_i = 0;
  read_sysfs_i64("/sys/class/power_supply/usb/voltage_now", &usb_v);
  read_sysfs_i64("/sys/class/power_supply/usb/input_current_now", &usb_i);
  *usb_watts_out = (usb_v > 0 && usb_i != 0)
      ? ((double)usb_v / 1000000.0) * ((double)llabs(usb_i) / 1000000.0)
      : 0.0;
  *pd_auth_out = -1;
  read_sysfs_i64("/sys/class/qcom-battery/pd_verifed", pd_auth_out);

  return p;
}

#pragma pack(push, 1)
struct LocationWire {
  uint32_t magic;       // 'IDLC' = 0x434c4449
  double lat;
  double lon;
  float alt;
  float h_acc;
  float v_acc;
  float speed;
  float bearing;
  int64_t boottime_ns;
};
#pragma pack(pop)
static_assert(sizeof(LocationWire) == 48);

static std::mutex g_bat_sock_mu;
static int g_bat_sock_fd = -1;
static std::mutex g_loc_mu;
static LocationWire g_latest_loc{};
static bool g_have_loc = false;

static bool send_battery_link_pkt(const void* data, size_t len) {
  std::lock_guard<std::mutex> lk(g_bat_sock_mu);
  if (g_bat_sock_fd < 0) return false;
  if (!write_all(g_bat_sock_fd, data, len)) {
    close(g_bat_sock_fd);
    g_bat_sock_fd = -1;
    return false;
  }
  return true;
}

static void battery_thread_main() {
  pin_ecores();
  g_bat_log.log("BatteryLink + 90W HyperCharge monitor started");

  BatteryPacket last{};
  bool have_last = false;
  uint64_t tick = 0;

  for (;;) {
    bool connected_now = false;
    {
      std::lock_guard<std::mutex> lk(g_bat_sock_mu);
      if (g_bat_sock_fd < 0) {
        g_bat_sock_fd = connect_unix_stream(kBatterySock);
        if (g_bat_sock_fd >= 0) {
          g_bat_log.log("Connected to %s", kBatterySock);
          have_last = false;
          connected_now = true;
        }
      }
    }
    if (connected_now) {
      LocationWire replay{};
      bool has_replay = false;
      {
        std::lock_guard<std::mutex> lk(g_loc_mu);
        if (g_have_loc) {
          replay = g_latest_loc;
          has_replay = true;
        }
      }
      if (has_replay) send_battery_link_pkt(&replay, sizeof replay);
    }

    double usb_w = 0.0;
    std::string usb_type;
    int64_t pd_auth = -1;
    BatteryPacket cur = read_battery_sysfs(&usb_w, &usb_type, &pd_auth);

    bool changed = !have_last || memcmp(&cur, &last, sizeof cur) != 0;
    bool has_sock = false;
    {
      std::lock_guard<std::mutex> lk(g_bat_sock_mu);
      has_sock = (g_bat_sock_fd >= 0);
    }
    if (has_sock && changed) {
      if (send_battery_link_pkt(&cur, sizeof cur)) {
        last = cur;
        have_last = true;
      }
    }

    if (tick == 0 || (cur.status == 2 && (tick % 10) == 0) || (changed && cur.plugged != 0)) {
      g_bat_log.log("cap=%d%% status=%d plugged=%d temp=%.1fC batt=%dmV/%dmA usb=%s %.1fW pd_verified=%lld",
                    cur.percent, cur.status, cur.plugged, cur.temperature / 10.0,
                    cur.voltage, cur.current, usb_type.empty() ? "none" : usb_type.c_str(),
                    usb_w, (long long)pd_auth);
    }

    ++tick;
    usleep(500000);
  }
}

// ---------------------------------------------------------------------------
// 2. AudioLink + VolumeLink (AAudio + AudioSystem)
// ---------------------------------------------------------------------------

static std::atomic<float> g_volume{0.85f};
static std::mutex g_audsys_mu;
static void (*g_audsys_init_vol)(int, int, int) = nullptr;
static int (*g_audsys_set_idx)(int, int, bool, uint32_t) = nullptr;
static int (*g_audsys_set_master)(float) = nullptr;

static void init_audiosystem_syms() {
  std::lock_guard<std::mutex> lk(g_audsys_mu);
  static bool s_audsys_loaded = false;
  static bool s_vol_applied = false;
  if (!s_audsys_loaded) {
    void* lib = dlopen("/system/lib64/libaudioclient.so", RTLD_NOW);
    if (!lib) return;
    g_audsys_init_vol = reinterpret_cast<void (*)(int, int, int)>(
        dlsym(lib, "_ZN7android11AudioSystem16initStreamVolumeE19audio_stream_type_tii"));
    g_audsys_set_idx = reinterpret_cast<int (*)(int, int, bool, uint32_t)>(
        dlsym(lib, "_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_tib15audio_devices_t"));
    g_audsys_set_master = reinterpret_cast<int (*)(float)>(
        dlsym(lib, "_ZN7android11AudioSystem15setMasterVolumeEf"));
    s_audsys_loaded = true;
  }

  if (!s_vol_applied && g_audsys_init_vol && g_audsys_set_idx) {
    static constexpr int kStreams[] = {0, 1, 2, 3, 4, 5, 9, 10};
    for (int st : kStreams) {
      g_audsys_init_vol(st, 0, 100);
    }
    if (g_audsys_set_master) g_audsys_set_master(1.0f);
    int idx = std::clamp((int)lroundf(g_volume.load() * 100.0f), 0, 100);
    int rc = 0;
    for (int st : kStreams) {
      int r1 = g_audsys_set_idx(st, idx, false, 2u /*DEVICE_OUT_SPEAKER*/);
      g_audsys_set_idx(st, idx, false, 0x40000000u /*DEVICE_OUT_DEFAULT*/);
      if (st == 3) rc = r1;
    }
    if (rc == 0) {
      s_vol_applied = true;
      g_aud_log.log("AudioSystem mixer initialized across all streams (index=%d)", idx);
    }
  }
}

static void apply_host_volume(float vol) {
  vol = std::clamp(vol, 0.0f, 1.0f);
  g_volume.store(vol);
  init_audiosystem_syms();
  std::lock_guard<std::mutex> lk(g_audsys_mu);
  if (g_audsys_set_master) g_audsys_set_master(1.0f);
  if (g_audsys_set_idx) {
    int idx = std::clamp((int)lroundf(vol * 100.0f), 0, 100);
    static constexpr int kStreams[] = {0, 1, 2, 3, 4, 5, 9, 10};
    for (int st : kStreams) {
      g_audsys_set_idx(st, idx, false, 2u /*DEVICE_OUT_SPEAKER*/);
      g_audsys_set_idx(st, idx, false, 0x40000000u /*DEVICE_OUT_DEFAULT*/);
    }
  }
}

static void volume_thread_main() {
  pin_ecores();
  for (;;) {
    int fd = connect_unix_stream(kVolumeSock);
    if (fd < 0) {
      usleep(500000);
      continue;
    }
    g_aud_log.log("Connected to %s", kVolumeSock);
    struct {
      uint32_t magic;
      float vol;
    } pkt{0x4C564449u /*'IDVL'*/, g_volume.load()};
    write_all(fd, &pkt, sizeof pkt);

    while (read_exact(fd, &pkt, sizeof pkt)) {
      if ((pkt.magic == 0x4C564449u || pkt.magic == 0x52564449u) &&
          std::isfinite(pkt.vol) && pkt.vol >= 0.0f && pkt.vol <= 1.0f) {
        g_aud_log.log("Volume update (magic=0x%08x): %.2f", pkt.magic, pkt.vol);
        apply_host_volume(pkt.vol);
      }
    }
    close(fd);
    usleep(300000);
  }
}

static AAudioStream* open_aaudio_stream(uint32_t rate, uint32_t channels) {
  AAudioStreamBuilder* b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return nullptr;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSampleRate(b, (int32_t)rate);
  AAudioStreamBuilder_setChannelCount(b, (int32_t)channels);
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  // Request GAME + SONIFICATION so AudioPolicyManager routes directly to primary fast-mixer / MMAP
  // (192 frames = 4.0 ms burst) instead of the 80 ms deep_buffer DSP mixer.
  AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);

  AAudioStream* stream = nullptr;
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
  AAudioStreamBuilder_delete(b);
  if (r != AAUDIO_OK || !stream) {
    g_aud_log.log("AAudio open failed: %s", AAudio_convertResultToText(r));
    return nullptr;
  }

  int32_t burst = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(stream));
  int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);
  int32_t target_max = std::max<int32_t>(burst * 2, (int32_t)(rate * 12 / 1000));
  int32_t want = std::clamp<int32_t>(burst * 2, 192, target_max);
  if (cap > 0) want = std::min(want, cap);
  AAudioStream_setBufferSizeInFrames(stream, want);

  g_aud_log.log("AAudio low-latency stream opened: %u Hz ch=%u burst=%d buf=%d cap=%d perf=%d",
                rate, channels, burst, AAudioStream_getBufferSizeInFrames(stream), cap,
                (int)AAudioStream_getPerformanceMode(stream));
  return stream;
}

static void audio_thread_main() {
  pin_pcores();
  setpriority(PRIO_PROCESS, 0, -16);
  g_aud_log.log("AudioLink AAudio <20ms low-latency bridge started");

  for (;;) {
    int fd = connect_unix_stream(kAudioSock);
    if (fd < 0) {
      usleep(400000);
      continue;
    }

    init_audiosystem_syms();

    uint32_t hdr[4] = {};
    if (!read_exact(fd, hdr, sizeof hdr) || hdr[0] != 0x55414449u /*'IDAU'*/ ||
        hdr[3] != 16 || hdr[2] < 1 || hdr[2] > 2 || hdr[1] < 8000 || hdr[1] > 192000) {
      g_aud_log.log("AudioLink invalid header 0x%08x %u/%u/%u", hdr[0], hdr[1], hdr[2], hdr[3]);
      close(fd);
      usleep(500000);
      continue;
    }
    const uint32_t rate = hdr[1];
    const uint32_t channels = hdr[2];
    const size_t frame_bytes = (size_t)channels * 2;
    g_aud_log.log("Connected to %s (%u Hz, %u ch, 16-bit)", kAudioSock, rate, channels);

    // Pre-open and prime the low-latency stream immediately on connect so Qualcomm smart-amp
    // (WSA/CS35L41) is warm before the first UI tap or charger chime arrives.
    AAudioStream* stream = open_aaudio_stream(rate, channels);
    bool active = false;
    struct timespec last_audio_ts {};
    clock_gettime(CLOCK_MONOTONIC, &last_audio_ts);
    if (stream && AAudioStream_requestStart(stream) == AAUDIO_OK) {
      active = true;
      int32_t prime_frames = std::clamp<int32_t>(AAudioStream_getFramesPerBurst(stream), 96, 480);
      std::vector<int16_t> silence((size_t)prime_frames * channels, 0);
      AAudioStream_write(stream, silence.data(), prime_frames, 10000000LL);
    }

    std::vector<uint8_t> buf(std::max<size_t>(256, (rate / 125)) * frame_bytes);  // ~8 ms read slices
    size_t carry = 0;

    while (true) {
      pollfd pfd{fd, POLLIN, 0};
      int pr = poll(&pfd, 1, active ? 50 : -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0) {
        if (active && stream) {
          struct timespec now {};
          clock_gettime(CLOCK_MONOTONIC, &now);
          int64_t idle_ms = (now.tv_sec - last_audio_ts.tv_sec) * 1000LL +
                            (now.tv_nsec - last_audio_ts.tv_nsec) / 1000000LL;
          int64_t queued = AAudioStream_getFramesWritten(stream) - AAudioStream_getFramesRead(stream);
          if (queued <= 0 && idle_ms >= 30000) {
            AAudioStream_requestStop(stream);
            active = false;
          }
        }
        continue;
      }
      ssize_t r = recv(fd, buf.data() + carry, buf.size() - carry, 0);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break;

      size_t total = carry + (size_t)r;
      size_t usable = total - (total % frame_bytes);
      size_t rem = total - usable;
      if (usable > 0) {
        clock_gettime(CLOCK_MONOTONIC, &last_audio_ts);
        if (!stream) stream = open_aaudio_stream(rate, channels);
        if (stream && !active) {
          AAudioStream_requestStart(stream);
          active = true;
        }
        if (stream) {
          size_t frames = usable / frame_bytes;
          int32_t stream_burst = std::max<int32_t>(1, AAudioStream_getFramesPerBurst(stream));
          int64_t max_inflight = std::max<int64_t>((int64_t)stream_burst * 3, (int64_t)rate * 24 / 1000);
          int64_t inflight = AAudioStream_getFramesWritten(stream) - AAudioStream_getFramesRead(stream);
          if (inflight <= max_inflight) {
            int16_t* samples = reinterpret_cast<int16_t*>(buf.data());
            float vol = g_volume.load();
            if (vol < 0.999f) {
              size_t nsamples = frames * channels;
              for (size_t i = 0; i < nsamples; ++i) {
                float s = samples[i] * vol;
                if (s > 32767.0f) s = 32767.0f;
                else if (s < -32768.0f) s = -32768.0f;
                samples[i] = (int16_t)s;
              }
            }
            aaudio_result_t wr = AAudioStream_write(stream, samples, (int32_t)frames, 20000000LL);
            if (wr < 0) {
              g_aud_log.log("AAudio write error %s; reopening stream", AAudio_convertResultToText(wr));
              AAudioStream_close(stream);
              stream = nullptr;
              active = false;
            }
          }
        }
      }
      if (rem > 0) memmove(buf.data(), buf.data() + usable, rem);
      carry = rem;
    }

    if (stream) {
      if (active) AAudioStream_requestStop(stream);
      AAudioStream_close(stream);
    }
    close(fd);
    usleep(300000);
  }
}

// ---------------------------------------------------------------------------
// 3. Shared Network State & Unified Publisher -> ikernel (wifi.sock + network-v4/dns)
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct WifiReportWire {
  uint32_t magic;       // 'IDWF' = 0x46574449
  uint32_t powered;
  uint32_t associated;
  int32_t rssi;
  uint32_t frequency;
  uint32_t link_speed;
  uint32_t ipv4_addr;   // network order
  uint32_t ipv4_mask;   // network order
  uint32_t ipv4_gw;     // network order
  uint32_t ssid_len;
  uint8_t ssid[32];
  uint8_t bssid[6];
  uint8_t security;
  uint8_t reserved0;
  uint32_t reserved[2];
};
static_assert(sizeof(WifiReportWire) == 88);

struct WifiScanEntryWire {
  int32_t rssi;
  uint32_t frequency;
  uint16_t capability;
  uint8_t security;
  uint8_t ssid_len;
  uint8_t ssid[32];
  uint8_t bssid[6];
  uint16_t ie_len;
  uint8_t ies[512];
};
static_assert(sizeof(WifiScanEntryWire) == 564);

struct WifiCommandWire {
  uint32_t magic;  // 'IDWC' = 0x43574449
  uint32_t seq;
  uint32_t op;
  uint32_t arg;
};
static_assert(sizeof(WifiCommandWire) == 16);
#pragma pack(pop)

struct NetState {
  std::mutex mu;
  std::condition_variable cv;
  bool dirty = true;
  bool scans_dirty = false;

  // Wi-Fi
  bool wifi_hw_up = false;
  bool wifi_assoc = false;
  int32_t wifi_rssi = -52;
  uint32_t wifi_freq = 5180;
  uint32_t wifi_speed = 866;
  uint32_t wifi_ip_be = 0;
  uint32_t wifi_mask_be = 0;
  uint32_t wifi_gw_be = 0;
  std::string wifi_ssid;
  uint8_t wifi_bssid[6]{0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02};
  uint8_t wifi_security = 0;
  std::vector<std::string> wifi_dns;

  uint32_t scan_seq = 0;
  std::vector<WifiScanEntryWire> scans;

  // Cellular
  bool cell_up = false;
  std::string cell_ifname;
  std::string cell_carrier = "4G/5G Cellular";
  uint32_t cell_ip_be = 0;
  uint32_t cell_mask_be = 0;
  uint32_t cell_gw_be = 0;
  std::vector<std::string> cell_dns;
};

static NetState g_net;
static std::atomic<bool> g_wifi_scan_req{false};

static void acquire_dns_publisher_lock() {
  if (g_dns_lock_fd >= 0) return;
  int fd = open(kNetDnsLockPath, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) return;
  chmod(kNetDnsLockPath, 0644);
  struct flock fl {};
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = 0;
  fl.l_len = 0;
  if (fcntl(fd, F_SETLK, &fl) == 0) {
    g_dns_lock_fd = fd;
  } else {
    close(fd);
  }
}

static void publish_network_files_locked() {
  struct Rec {
    uint32_t addr, mask, gw, has_def;
  };
  std::vector<Rec> v4recs;
  std::vector<std::string> raw_dns;

  if (g_net.wifi_assoc && g_net.wifi_ip_be != 0) {
    v4recs.push_back({g_net.wifi_ip_be, g_net.wifi_mask_be, g_net.wifi_gw_be, htonl(1)});
    raw_dns.insert(raw_dns.end(), g_net.wifi_dns.begin(), g_net.wifi_dns.end());
  }
  if (g_net.cell_up && g_net.cell_ip_be != 0) {
    v4recs.push_back({g_net.cell_ip_be, g_net.cell_mask_be, g_net.cell_gw_be, htonl(1)});
    if (raw_dns.empty()) {
      raw_dns.insert(raw_dns.end(), g_net.cell_dns.begin(), g_net.cell_dns.end());
    }
  }

  std::vector<std::string> dns_list;
  auto push_clean_v4_dns = [&](const std::string& cand, size_t cap) {
    if (dns_list.size() >= cap) return;
    std::string s = trim_copy(cand);
    if (s.empty()) return;
    in_addr v4{};
    if (inet_pton(AF_INET, s.c_str(), &v4) != 1) return;
    uint32_t h = ntohl(v4.s_addr);
    if (h == 0 || (h >> 24) == 127) return;
    if (std::find(dns_list.begin(), dns_list.end(), s) == dns_list.end()) {
      dns_list.push_back(s);
    }
  };
  for (const auto& d : raw_dns) push_clean_v4_dns(d, 2);
  if (!v4recs.empty()) {
    push_clean_v4_dns("1.1.1.1", 4);
    push_clean_v4_dns("8.8.8.8", 4);
  }

  write_atomic_bytes(kNetV4Path, v4recs.data(), v4recs.size() * sizeof(Rec));

  std::string dns_txt;
  for (const auto& d : dns_list) {
    dns_txt += d;
    dns_txt += '\n';
  }
  write_atomic_bytes(kNetDnsPath, dns_txt.data(), dns_txt.size());
}

static void ensure_linux_main_routing_rule() {
  // Android netd installs `32000: from all unreachable` without `lookup main`.
  // Ensure `pref 50 lookup main` is present so guest sockets and ikernel's
  // ipv4_source(192.0.2.1) resolve wlan0 (metric 100) and rmnet_dataX (metric 200).
  while (run_cmd_wait({"/system/bin/ip", "rule", "del", "pref", "50", "lookup", "main"}) == 0) {}
  run_cmd_wait({"/system/bin/ip", "rule", "add", "pref", "50", "lookup", "main"});
}

static WifiReportWire build_wifi_report_locked() {
  WifiReportWire r{};
  r.magic = 0x46574449u;
  if (g_net.wifi_assoc && g_net.wifi_ip_be != 0) {
    r.powered = 1;
    r.associated = 1;
    r.rssi = g_net.wifi_rssi;
    r.frequency = g_net.wifi_freq;
    r.link_speed = g_net.wifi_speed;
    r.ipv4_addr = g_net.wifi_ip_be;
    r.ipv4_mask = g_net.wifi_mask_be;
    r.ipv4_gw = g_net.wifi_gw_be;
    size_t slen = std::min<size_t>(g_net.wifi_ssid.size(), 32);
    r.ssid_len = (uint32_t)slen;
    if (slen) memcpy(r.ssid, g_net.wifi_ssid.data(), slen);
    memcpy(r.bssid, g_net.wifi_bssid, 6);
    r.security = g_net.wifi_security;
  } else {
    // Report honest Wi-Fi association state so iOS Settings -> Wi-Fi never shows
    // the cellular carrier as a connected Wi-Fi router or blocks real Wi-Fi joins;
    // en0 still receives 4G/5G IPv4 + DNS automatically via network-v4 & main routing.
    r.powered = g_net.wifi_hw_up ? 1u : 0u;
    r.associated = 0;
    r.rssi = -90;
    r.frequency = 5180;
    r.link_speed = 0;
  }
  return r;
}

static void netlink_wifi_thread_main() {
  pin_ecores();
  ensure_linux_main_routing_rule();
  g_wifi_log.log("Unified WifiLink + network-v4/dns publisher started");

  int fd = -1;
  std::shared_ptr<std::atomic<bool>> stop_rx;

  for (;;) {
    WifiReportWire report{};
    bool send_rep = false;
    std::vector<uint8_t> scan_pkt;

    {
      std::unique_lock<std::mutex> lk(g_net.mu);
      g_net.cv.wait(lk, [&]() { return g_net.dirty || g_net.scans_dirty || fd < 0; });
      if (g_net.dirty || fd < 0) {
        publish_network_files_locked();
        report = build_wifi_report_locked();
        g_net.dirty = false;
        send_rep = true;
      }
      if (g_net.scans_dirty && !g_net.scans.empty()) {
        uint32_t hdr[3] = {0x53574449u /*'IDWS'*/, g_net.scan_seq, (uint32_t)g_net.scans.size()};
        scan_pkt.resize(sizeof(hdr) + g_net.scans.size() * sizeof(WifiScanEntryWire));
        memcpy(scan_pkt.data(), hdr, sizeof hdr);
        memcpy(scan_pkt.data() + sizeof hdr, g_net.scans.data(),
               g_net.scans.size() * sizeof(WifiScanEntryWire));
        g_net.scans_dirty = false;
      }
    }

    if (fd < 0) {
      fd = connect_unix_stream(kWifiSock);
      if (fd < 0) {
        usleep(400000);
        continue;
      }
      g_wifi_log.log("Connected to %s", kWifiSock);
      stop_rx = std::make_shared<std::atomic<bool>>(false);
      std::thread([fd_copy = fd, stop = stop_rx]() {
        WifiCommandWire cmd{};
        while (!stop->load() && read_exact(fd_copy, &cmd, sizeof cmd)) {
          if (cmd.magic == 0x43574449u && cmd.op == 1) {
            g_wifi_scan_req.store(true);
            g_wifi_log.log("Guest requested Wi-Fi scan (seq=%u)", cmd.seq);
          }
        }
        stop->store(true);
      }).detach();
      send_rep = true;
    }

    if (send_rep && !write_all(fd, &report, sizeof report)) {
      if (stop_rx) stop_rx->store(true);
      shutdown(fd, SHUT_RDWR);
      close(fd);
      fd = -1;
      continue;
    }
    if (!scan_pkt.empty() && !write_all(fd, scan_pkt.data(), scan_pkt.size())) {
      if (stop_rx) stop_rx->store(true);
      shutdown(fd, SHUT_RDWR);
      close(fd);
      fd = -1;
      continue;
    }
  }
}

// ---------------------------------------------------------------------------
// 4. Wi-Fi Subsystem (IWifi AIDL V1 + wpa_supplicant + wpa_ctrl + RFC-2131 DHCP)
// ---------------------------------------------------------------------------

static void keep_binder(AIBinder** slot, AIBinder* nb) {
  if (*slot) AIBinder_decStrong(*slot);
  *slot = nb;
}

static bool bring_wifi_hal_up(AIBinder** keep_wifi, AIBinder** keep_chip, AIBinder** keep_sta) {
  AIBinder* wifi = g_AServiceManager_waitForService("android.hardware.wifi.IWifi/default");
  if (!wifi) {
    g_wifi_log.log("ERR IWifi service unavailable");
    return false;
  }
  keep_binder(keep_wifi, wifi);

  // Helper to do simple AIDL call on NDK binder
  auto call_simple = [&](AIBinder* target, uint32_t code,
                         const std::function<void(AParcel*)>& write_fn,
                         const std::function<void(const AParcel*)>& read_fn) -> bool {
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(target, &in) != STATUS_OK) return false;
    if (write_fn) write_fn(in);
    binder_status_t st = AIBinder_transact(target, code, &in, &out, 0);
    if (st != STATUS_OK) {
      if (out) AParcel_delete(out);
      return false;
    }
    AStatus* status = nullptr;
    bool ok = (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status));
    if (ok && read_fn) read_fn(out);
    if (status) AStatus_delete(status);
    if (out) AParcel_delete(out);
    return ok;
  };

  // Bind proxy classes so AIBinder_prepareTransaction writes the exact AIDL interface token!
  static AIBinder_Class* cls_wifi = AIBinder_Class_define(
      "android.hardware.wifi.IWifi",
      [](void*) -> void* { return nullptr; },
      [](void*) {},
      [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t { return STATUS_UNKNOWN_TRANSACTION; });
  static AIBinder_Class* cls_chip = AIBinder_Class_define(
      "android.hardware.wifi.IWifiChip",
      [](void*) -> void* { return nullptr; },
      [](void*) {},
      [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t { return STATUS_UNKNOWN_TRANSACTION; });

  AIBinder_associateClass(wifi, cls_wifi);

  // IWifi::start() = code 5
  if (!call_simple(wifi, 5, nullptr, nullptr)) {
    g_wifi_log.log("WARN IWifi::start failed (may already be started)");
  }

  std::vector<int32_t> chip_ids;
  call_simple(wifi, 2 /*getChipIds*/, nullptr,
              [&](const AParcel* out) { parcel_read_int32_array(out, &chip_ids); });
  int32_t chip_id = chip_ids.empty() ? 0 : chip_ids[0];

  AIBinder* chip = nullptr;
  call_simple(wifi, 1 /*getChip*/,
              [&](AParcel* in) { AParcel_writeInt32(in, chip_id); },
              [&](const AParcel* out) { AParcel_readStrongBinder(out, &chip); });
  if (!chip) {
    g_wifi_log.log("ERR IWifi::getChip(%d) returned null", chip_id);
    return false;
  }
  AIBinder_associateClass(chip, cls_chip);
  keep_binder(keep_chip, chip);

  bool cfg_ok = false;
  for (int mode : {0, 1, 2}) {
    if (call_simple(chip, 1 /*configureChip*/,
                    [&](AParcel* in) { AParcel_writeInt32(in, mode); }, nullptr)) {
      g_wifi_log.log("IWifiChip::configureChip(%d) OK", mode);
      cfg_ok = true;
      break;
    }
  }
  if (!cfg_ok) g_wifi_log.log("WARN configureChip failed on modes 0..2");

  AIBinder* sta = nullptr;
  call_simple(chip, 7 /*createStaIface*/, nullptr,
              [&](const AParcel* out) { AParcel_readStrongBinder(out, &sta); });
  if (sta) keep_binder(keep_sta, sta);

  // Wait for wlan0 netdev
  for (int i = 0; i < 40; ++i) {
    if (if_nametoindex("wlan0") > 0) {
      int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
      if (s >= 0) {
        ifreq ifr{};
        snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "wlan0");
        if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
          ifr.ifr_flags |= IFF_UP;
          ioctl(s, SIOCSIFFLAGS, &ifr);
        }
        close(s);
      }
      g_wifi_log.log("wlan0 interface UP (sta=%p)", (void*)sta);
      return true;
    }
    usleep(500000);
  }
  g_wifi_log.log("ERR wlan0 did not appear after IWifi setup");
  return false;
}

static bool parse_wifi_conf_file(const char* path, std::vector<std::pair<std::string, std::string>>* nets) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) return false;
  std::string line, cur_ssid, cur_psk;
  auto flush_net = [&]() {
    if (!cur_ssid.empty()) {
      nets->push_back({cur_ssid, cur_psk});
      cur_ssid.clear();
      cur_psk.clear();
    }
  };
  while (std::getline(ifs, line)) {
    std::string t = trim_copy(line);
    if (t.empty() || t[0] == '#') continue;
    size_t eq = t.find('=');
    if (eq == std::string::npos) continue;
    std::string k = trim_copy(t.substr(0, eq));
    std::string v = trim_copy(t.substr(eq + 1));
    if (k == "SSID" || k == "ssid") {
      flush_net();
      cur_ssid = v;
    } else if (k == "PSK" || k == "psk" || k == "PASSWORD" || k == "password") {
      cur_psk = v;
    } else if (k.rfind("SSID", 0) == 0) {
      flush_net();
      cur_ssid = v;
    } else if (k.rfind("PSK", 0) == 0) {
      cur_psk = v;
    }
  }
  flush_net();
  return !nets->empty();
}

static void generate_wpa_conf() {
  struct stat wpa_st {};
  if (stat(kWpaConf, &wpa_st) == 0 && wpa_st.st_size > 0) {
    std::ifstream wifs(kWpaConf);
    std::string existing((std::istreambuf_iterator<char>(wifs)), std::istreambuf_iterator<char>());
    if (existing.find("network={") != std::string::npos) {
      struct stat usr_st {};
      if (stat(kWifiUserConf, &usr_st) != 0 || usr_st.st_mtime <= wpa_st.st_mtime) {
        if (existing.find("disable_scan_offload=1") == std::string::npos) {
          size_t net_pos = existing.find("network={");
          std::string overlay =
              "disable_scan_offload=1\np2p_disabled=1\noce=1\n"
              "bss_no_flush_when_down=1\ndriver_param=\"no_rrm=1\"\n\n";
          std::string patched = existing.substr(0, net_pos) + overlay + existing.substr(net_pos);
          write_atomic_bytes(kWpaConf, patched.data(), patched.size());
        }
        chown(kWpaConf, 1010, 1010);
        chmod(kWpaConf, 0664);
        g_wifi_log.log("Preserving existing saved networks in %s", kWpaConf);
        return;
      }
    }
  }

  std::vector<std::pair<std::string, std::string>> nets;
  parse_wifi_conf_file(kWifiUserConf, &nets);
  if (nets.empty()) parse_wifi_conf_file("/data/media/0/iosport_wifi.conf", &nets);

  std::ostringstream ss;
  ss << "ctrl_interface=" << kWpaCtrlDir << "\n"
     << "update_config=1\n"
     << "eapol_version=1\n"
     << "ap_scan=1\n"
     << "fast_reauth=1\n"
     << "pmf=1\n"
     << "sae_pwe=2\n"
     << "disable_scan_offload=1\n"
     << "p2p_disabled=1\n"
     << "oce=1\n"
     << "bss_no_flush_when_down=1\n"
     << "driver_param=\"no_rrm=1\"\n\n";
  for (const auto& kv : nets) {
    ss << "network={\n"
       << "    ssid=\"" << kv.first << "\"\n";
    if (kv.second.empty()) {
      ss << "    key_mgmt=NONE\n";
    } else {
      ss << "    psk=\"" << kv.second << "\"\n"
         << "    sae_password=\"" << kv.second << "\"\n"
         << "    key_mgmt=WPA-PSK WPA-PSK-SHA256 SAE\n"
         << "    ieee80211w=1\n";
    }
    ss << "    scan_ssid=1\n"
       << "}\n\n";
  }
  std::string out = ss.str();
  write_atomic_bytes(kWpaConf, out.data(), out.size());
  chown(kWpaConf, 1010, 1010);
  chmod(kWpaConf, 0664);
  g_wifi_log.log("Generated %s (%zu configured networks)", kWpaConf, nets.size());
}

static uint16_t ip_checksum(const void* data, size_t len) {
  const uint16_t* w = static_cast<const uint16_t*>(data);
  uint32_t sum = 0;
  while (len > 1) {
    sum += *w++;
    len -= 2;
  }
  if (len == 1) sum += *reinterpret_cast<const uint8_t*>(w);
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return static_cast<uint16_t>(~sum);
}

struct DhcpLease {
  bool ok = false;
  uint32_t ip_be = 0;
  uint32_t mask_be = 0;
  uint32_t gw_be = 0;
  uint32_t lease_sec = 3600;
  std::vector<std::string> dns;
};

#pragma pack(push, 1)
struct DhcpBootp {
  uint8_t op, htype, hlen, hops;
  uint32_t xid;
  uint16_t secs, flags;
  uint32_t ciaddr, yiaddr, siaddr, giaddr;
  uint8_t chaddr[16];
  uint8_t sname[64];
  uint8_t file[128];
  uint32_t magic;
  uint8_t options[312];
};
#pragma pack(pop)

static DhcpLease run_dhcpv4(const char* ifname) {
  DhcpLease lease;
  int ifindex = (int)if_nametoindex(ifname);
  if (ifindex <= 0) return lease;

  int iofd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (iofd < 0) return lease;
  ifreq ifr{};
  snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
  if (ioctl(iofd, SIOCGIFHWADDR, &ifr) != 0) {
    close(iofd);
    return lease;
  }
  close(iofd);
  uint8_t mac[6];
  memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);

  int raw = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_IP));
  if (raw < 0) {
    g_wifi_log.log("ERR AF_PACKET socket failed: %s", strerror(errno));
    return lease;
  }
  sockaddr_ll sll{};
  sll.sll_family = AF_PACKET;
  sll.sll_protocol = htons(ETH_P_IP);
  sll.sll_ifindex = ifindex;
  if (bind(raw, reinterpret_cast<sockaddr*>(&sll), sizeof sll) != 0) {
    close(raw);
    return lease;
  }

  uint32_t xid = ((uint32_t)mac[2] << 24) ^ ((uint32_t)mac[3] << 16) ^ ((uint32_t)time(nullptr) ^ (uint32_t)getpid());
  auto send_dhcp = [&](uint8_t msg_type, uint32_t req_ip_be, uint32_t srv_id_be) -> bool {
    uint8_t frame[sizeof(ethhdr) + sizeof(iphdr) + sizeof(udphdr) + sizeof(DhcpBootp)]{};
    auto* eth = reinterpret_cast<ethhdr*>(frame);
    auto* ip = reinterpret_cast<iphdr*>(frame + sizeof(ethhdr));
    auto* udp = reinterpret_cast<udphdr*>(frame + sizeof(ethhdr) + sizeof(iphdr));
    auto* dhcp = reinterpret_cast<DhcpBootp*>(frame + sizeof(ethhdr) + sizeof(iphdr) + sizeof(udphdr));

    memset(eth->h_dest, 0xff, 6);
    memcpy(eth->h_source, mac, 6);
    eth->h_proto = htons(ETH_P_IP);

    dhcp->op = 1;
    dhcp->htype = 1;
    dhcp->hlen = 6;
    dhcp->xid = htonl(xid);
    dhcp->flags = htons(0x8000);  // broadcast reply
    memcpy(dhcp->chaddr, mac, 6);
    dhcp->magic = htonl(0x63825363u);

    size_t o = 0;
    dhcp->options[o++] = 53; dhcp->options[o++] = 1; dhcp->options[o++] = msg_type;
    dhcp->options[o++] = 55; dhcp->options[o++] = 4;
    dhcp->options[o++] = 1; dhcp->options[o++] = 3; dhcp->options[o++] = 6; dhcp->options[o++] = 51;
    if (req_ip_be) {
      dhcp->options[o++] = 50; dhcp->options[o++] = 4;
      memcpy(&dhcp->options[o], &req_ip_be, 4); o += 4;
    }
    if (srv_id_be) {
      dhcp->options[o++] = 54; dhcp->options[o++] = 4;
      memcpy(&dhcp->options[o], &srv_id_be, 4); o += 4;
    }
    dhcp->options[o++] = 255;

    size_t dhcp_len = offsetof(DhcpBootp, options) + o;
    size_t udp_len = sizeof(udphdr) + dhcp_len;
    size_t ip_len = sizeof(iphdr) + udp_len;

    udp->source = htons(68);
    udp->dest = htons(67);
    udp->len = htons((uint16_t)udp_len);
    udp->check = 0;

    ip->ihl = 5;
    ip->version = 4;
    ip->tot_len = htons((uint16_t)ip_len);
    ip->id = htons((uint16_t)(xid & 0xffff));
    ip->ttl = 64;
    ip->protocol = IPPROTO_UDP;
    ip->saddr = 0;
    ip->daddr = 0xffffffffu;
    ip->check = ip_checksum(ip, sizeof(iphdr));

    sockaddr_ll dst{};
    dst.sll_family = AF_PACKET;
    dst.sll_protocol = htons(ETH_P_IP);
    dst.sll_ifindex = ifindex;
    dst.sll_halen = 6;
    memset(dst.sll_addr, 0xff, 6);
    ssize_t w = sendto(raw, frame, sizeof(ethhdr) + ip_len, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst);
    return w > 0;
  };

  auto recv_dhcp = [&](int timeout_ms, uint8_t want_type, uint32_t* srv_id_out) -> bool {
    struct timespec start{}, now{};
    clock_gettime(CLOCK_MONOTONIC, &start);
    uint8_t buf[2048];
    for (;;) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      int elapsed = (int)((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000);
      int rem = timeout_ms - elapsed;
      if (rem <= 0) return false;
      pollfd pfd{raw, POLLIN, 0};
      int pr = poll(&pfd, 1, rem);
      if (pr <= 0) continue;
      ssize_t n = recv(raw, buf, sizeof buf, 0);
      if (n < (ssize_t)(sizeof(ethhdr) + sizeof(iphdr) + sizeof(udphdr) + offsetof(DhcpBootp, options))) continue;
      auto* ip = reinterpret_cast<const iphdr*>(buf + sizeof(ethhdr));
      if (ip->version != 4 || ip->protocol != IPPROTO_UDP) continue;
      size_t ihl = (size_t)ip->ihl * 4;
      if (n < (ssize_t)(sizeof(ethhdr) + ihl + sizeof(udphdr) + offsetof(DhcpBootp, options))) continue;
      auto* udp = reinterpret_cast<const udphdr*>(buf + sizeof(ethhdr) + ihl);
      if (ntohs(udp->source) != 67 || ntohs(udp->dest) != 68) continue;
      auto* d = reinterpret_cast<const DhcpBootp*>(buf + sizeof(ethhdr) + ihl + sizeof(udphdr));
      if (d->op != 2 || ntohl(d->xid) != xid || ntohl(d->magic) != 0x63825363u) continue;

      size_t opt_max = (size_t)n - (sizeof(ethhdr) + ihl + sizeof(udphdr) + offsetof(DhcpBootp, options));
      uint8_t msg_type = 0;
      uint32_t mask = 0, gw = 0, srv = 0, lease_s = 3600;
      std::vector<std::string> dns;
      for (size_t i = 0; i < opt_max;) {
        uint8_t code = d->options[i++];
        if (code == 0) continue;
        if (code == 255 || i >= opt_max) break;
        uint8_t olen = d->options[i++];
        if (i + olen > opt_max) break;
        const uint8_t* val = &d->options[i];
        if (code == 53 && olen >= 1) msg_type = val[0];
        else if (code == 1 && olen == 4) memcpy(&mask, val, 4);
        else if (code == 3 && olen >= 4) memcpy(&gw, val, 4);
        else if (code == 54 && olen == 4) memcpy(&srv, val, 4);
        else if (code == 51 && olen == 4) {
          uint32_t be;
          memcpy(&be, val, 4);
          lease_s = ntohl(be);
        } else if (code == 6 && olen >= 4) {
          for (size_t k = 0; k + 4 <= olen; k += 4) {
            uint32_t dip;
            memcpy(&dip, val + k, 4);
            dns.push_back(ip_be_to_str(dip));
          }
        }
        i += olen;
      }
      if (msg_type == want_type && d->yiaddr != 0) {
        lease.ip_be = d->yiaddr;
        lease.mask_be = mask ? mask : htonl(0xffffff00u);
        lease.gw_be = gw;
        lease.lease_sec = lease_s;
        lease.dns = std::move(dns);
        if (srv_id_out) *srv_id_out = srv;
        return true;
      }
    }
  };

  for (int attempt = 0; attempt < 3 && !lease.ok; ++attempt) {
    uint32_t srv_id = 0;
    if (send_dhcp(1 /*DISCOVER*/, 0, 0) && recv_dhcp(3500, 2 /*OFFER*/, &srv_id)) {
      if (send_dhcp(3 /*REQUEST*/, lease.ip_be, srv_id) && recv_dhcp(3500, 5 /*ACK*/, &srv_id)) {
        lease.ok = true;
        break;
      }
    }
  }
  close(raw);
  return lease;
}

class WpaCtrl {
 public:
  ~WpaCtrl() { close_conn(); }

  bool open_conn(const char* sock_path) {
    close_conn();
    fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) return false;
    snprintf(local_path_, sizeof local_path_, "%s/cli_%d_%u", kWpaCtrlDir, (int)getpid(), ++seq_);
    unlink(local_path_);
    sockaddr_un loc{};
    loc.sun_family = AF_UNIX;
    snprintf(loc.sun_path, sizeof loc.sun_path, "%s", local_path_);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&loc), sizeof loc) != 0) {
      close_conn();
      return false;
    }
    // wpa_supplicant drops privileges to uid 1010 (wifi); let it send replies back to us
    chown(local_path_, 1010, 1010);
    chmod(local_path_, 0666);
    sockaddr_un dst{};
    dst.sun_family = AF_UNIX;
    snprintf(dst.sun_path, sizeof dst.sun_path, "%s", sock_path);
    if (connect(fd_, reinterpret_cast<sockaddr*>(&dst), sizeof dst) != 0) {
      close_conn();
      return false;
    }
    return true;
  }

  void close_conn() {
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
    if (local_path_[0]) {
      unlink(local_path_);
      local_path_[0] = 0;
    }
  }

  bool is_open() const { return fd_ >= 0; }

  bool cmd(const char* c, std::string* reply) {
    reply->clear();
    if (fd_ < 0) return false;
    if (send(fd_, c, strlen(c), 0) < 0) {
      close_conn();
      return false;
    }
    char buf[4096];
    for (int i = 0; i < 8; ++i) {
      pollfd pfd{fd_, POLLIN, 0};
      int pr = poll(&pfd, 1, 1500);
      if (pr <= 0) return false;
      ssize_t n = recv(fd_, buf, sizeof(buf) - 1, 0);
      if (n <= 0) return false;
      buf[n] = 0;
      if (buf[0] == '<') continue;  // skip async event lines
      *reply = buf;
      return true;
    }
    return false;
  }

 private:
  int fd_ = -1;
  char local_path_[128]{};
  uint32_t seq_ = 0;
};

static bool parse_mac_str(const std::string& s, uint8_t out[6]) {
  unsigned b[6] = {};
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
    return false;
  for (int i = 0; i < 6; ++i) out[i] = (uint8_t)b[i];
  return true;
}

static uint8_t parse_security_flags(const std::string& f) {
  if (f.find("EAP") != std::string::npos) return 5;
  // Present mixed WPA2-PSK+SAE APs as WPA2-PSK so iOS wifid sends a 32-byte PMK cleanly
  if (f.find("PSK") != std::string::npos) return 3;
  if (f.find("SAE") != std::string::npos) return 4;
  if (f.find("WPA") != std::string::npos) return 3;
  if (f.find("WEP") != std::string::npos) return 2;
  return 1;  // OPEN
}

static bool hex_decode(const std::string& hex, std::vector<uint8_t>* out) {
  out->clear();
  if ((hex.size() & 1u) != 0) return false;
  out->reserve(hex.size() / 2);
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < hex.size(); i += 2) {
    int hi = hex_val(hex[i]);
    int lo = hex_val(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out->push_back(static_cast<uint8_t>((hi << 4) | lo));
  }
  return true;
}

static void wifi_thread_main() {
  pin_ecores();
  g_wifi_log.log("Wi-Fi subsystem starting");

  AIBinder* keep_wifi = nullptr;
  AIBinder* keep_chip = nullptr;
  AIBinder* keep_sta = nullptr;
  bool hal_up = bring_wifi_hal_up(&keep_wifi, &keep_chip, &keep_sta);
  {
    std::lock_guard<std::mutex> lk(g_net.mu);
    g_net.wifi_hw_up = hal_up;
    g_net.dirty = true;
    g_net.cv.notify_all();
  }
  if (!hal_up) return;

  mkdir_p(kWpaCtrlDir, 0770);
  generate_wpa_conf();

  auto spawn_wpa = []() -> pid_t {
    chown(kWpaConf, 1010, 1010);
    chmod(kWpaConf, 0664);
    chown(kWpaCtrlDir, 1010, 1010);
    chmod(kWpaCtrlDir, 0775);
    pid_t pid = fork();
    if (pid == 0) {
      int lfd = open("/data/ios27/logs/wpa_supplicant.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if (lfd >= 0) {
        dup2(lfd, STDOUT_FILENO);
        dup2(lfd, STDERR_FILENO);
        close(lfd);
      }
      unsetenv("LD_LIBRARY_PATH");
      execl("/vendor/bin/hw/wpa_supplicant", "wpa_supplicant",
            "-iwlan0", "-Dnl80211", "-c", kWpaConf, "-O", kWpaCtrlDir, nullptr);
      _exit(127);
    }
    return pid;
  };

  pid_t wpa_pid = spawn_wpa();
  g_wifi_log.log("Spawned wpa_supplicant pid=%d", (int)wpa_pid);

  WpaCtrl ctrl;
  struct timespec last_scan{};
  struct timespec last_scan_results{};
  bool first_scan_done = false;
  std::string last_scan_raw;
  time_t last_conf_mtime = 0;
  struct stat st {};
  if (stat(kWifiUserConf, &st) == 0) last_conf_mtime = st.st_mtime;

  std::string leased_bssid;
  uint32_t leased_ip = 0, leased_mask = 0, leased_gw = 0;
  std::vector<std::string> leased_dns;

  for (;;) {
    int wst = 0;
    if (wpa_pid > 0 && waitpid(wpa_pid, &wst, WNOHANG) == wpa_pid) {
      g_wifi_log.log("WARN wpa_supplicant exited (%d), restarting...", wst);
      wpa_pid = spawn_wpa();
      ctrl.close_conn();
      usleep(500000);
    }

    if (!ctrl.is_open()) {
      std::string sock = std::string(kWpaCtrlDir) + "/wlan0";
      if (!ctrl.open_conn(sock.c_str())) {
        usleep(500000);
        continue;
      }
      g_wifi_log.log("Connected to wpa_ctrl %s", sock.c_str());
    }

    // Reload wifi.conf live if modified
    if (stat(kWifiUserConf, &st) == 0 && st.st_mtime != last_conf_mtime) {
      last_conf_mtime = st.st_mtime;
      generate_wpa_conf();
      std::string rep;
      ctrl.cmd("RECONFIGURE", &rep);
      ctrl.cmd("RECONNECT", &rep);
      leased_bssid.clear();
      leased_ip = 0;
    }

    // Handle in-iOS Wi-Fi DISASSOCIATE request from ikernel
    if (access(kWifiDisassocReq, F_OK) == 0) {
      unlink(kWifiDisassocReq);
      std::string rep;
      ctrl.cmd("DISCONNECT", &rep);
      leased_bssid.clear();
      if (leased_ip != 0) {
        leased_ip = 0;
        run_cmd_wait({"/system/bin/ip", "addr", "flush", "dev", "wlan0"});
      }
      {
        std::lock_guard<std::mutex> lk(g_net.mu);
        g_net.wifi_assoc = false;
        g_net.wifi_ip_be = 0;
        g_net.wifi_mask_be = 0;
        g_net.wifi_gw_be = 0;
        g_net.wifi_dns.clear();
        g_net.dirty = true;
        g_net.cv.notify_all();
      }
      g_wifi_log.log("In-iOS Wi-Fi disconnect processed");
    }

    // Handle in-iOS Wi-Fi ASSOCIATE request (iOS Setup or iOS Settings -> Wi-Fi)
    if (access(kWifiJoinReq, F_OK) == 0) {
      std::ifstream jifs(kWifiJoinReq);
      std::string jline, ssid_hex, key_hex;
      uint32_t auth_upper = 0, key_cipher = 0, key_len = 0, is_pmk = 0;
      while (std::getline(jifs, jline)) {
        jline = trim_copy(jline);
        size_t eq = jline.find('=');
        if (eq == std::string::npos) continue;
        std::string k = jline.substr(0, eq), v = jline.substr(eq + 1);
        if (k == "ssid_hex") ssid_hex = v;
        else if (k == "auth_upper") auth_upper = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        else if (k == "key_cipher") key_cipher = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        else if (k == "key_len") key_len = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        else if (k == "is_pmk") is_pmk = (uint32_t)strtoul(v.c_str(), nullptr, 10);
        else if (k == "key_hex") key_hex = v;
      }
      jifs.close();
      unlink(kWifiJoinReq);

      std::vector<uint8_t> ssid_bytes;
      if (!ssid_hex.empty() && ssid_hex.size() <= 64 && hex_decode(ssid_hex, &ssid_bytes) &&
          !ssid_bytes.empty()) {
        std::string clean_rep;
        ctrl.cmd("REMOVE_NETWORK all", &clean_rep);
        std::string net_id_rep;
        if (ctrl.cmd("ADD_NETWORK", &net_id_rep)) {
          std::string id_str = trim_copy(net_id_rep);
          bool is_num = !id_str.empty() &&
                        std::all_of(id_str.begin(), id_str.end(), [](unsigned char c) { return isdigit(c) != 0; });
          if (is_num) {
            std::string rep;
            ctrl.cmd(("SET_NETWORK " + id_str + " ssid " + ssid_hex).c_str(), &rep);

            std::vector<uint8_t> key_bytes;
            bool key_ok = !key_hex.empty() && hex_decode(key_hex, &key_bytes);
            if (key_len == 0 || !key_ok || key_bytes.empty()) {
              ctrl.cmd(("SET_NETWORK " + id_str + " key_mgmt NONE").c_str(), &rep);
            } else {
              bool all_printable = true;
              for (uint8_t b : key_bytes) {
                if (b < 0x20 || b > 0x7E) {
                  all_printable = false;
                  break;
                }
              }
              auto escape_wpa_quoted = [](const std::vector<uint8_t>& raw) -> std::string {
                std::string out;
                out.reserve(raw.size() + 4);
                for (uint8_t b : raw) {
                  if (b == '"' || b == '\\') out.push_back('\\');
                  out.push_back(static_cast<char>(b));
                }
                return out;
              };
              const bool treat_as_pmk =
                  (is_pmk != 0 && key_bytes.size() == 32) ||
                  (key_bytes.size() == 32 && key_cipher != 10 && !(auth_upper == 64 && all_printable));
              if (treat_as_pmk) {
                ctrl.cmd(("SET_NETWORK " + id_str + " psk " + key_hex).c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " key_mgmt WPA-PSK WPA-PSK-SHA256").c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " ieee80211w 1").c_str(), &rep);
              } else if ((key_cipher == 10 || (key_bytes.size() >= 8 && key_bytes.size() <= 63)) && all_printable) {
                std::string pass = escape_wpa_quoted(key_bytes);
                if (key_bytes.size() >= 8 && key_bytes.size() <= 63) {
                  ctrl.cmd(("SET_NETWORK " + id_str + " psk \"" + pass + "\"").c_str(), &rep);
                }
                ctrl.cmd(("SET_NETWORK " + id_str + " sae_password \"" + pass + "\"").c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " key_mgmt WPA-PSK WPA-PSK-SHA256 SAE").c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " ieee80211w 1").c_str(), &rep);
              } else if (key_bytes.size() == 5 || key_bytes.size() == 13) {
                ctrl.cmd(("SET_NETWORK " + id_str + " key_mgmt NONE").c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " wep_key0 " + key_hex).c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " wep_tx_keyidx 0").c_str(), &rep);
              } else {
                ctrl.cmd(("SET_NETWORK " + id_str + " psk " + key_hex).c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " key_mgmt WPA-PSK WPA-PSK-SHA256").c_str(), &rep);
                ctrl.cmd(("SET_NETWORK " + id_str + " ieee80211w 1").c_str(), &rep);
              }
            }

            ctrl.cmd(("SET_NETWORK " + id_str + " scan_ssid 1").c_str(), &rep);
            ctrl.cmd(("ENABLE_NETWORK " + id_str).c_str(), &rep);
            ctrl.cmd(("SELECT_NETWORK " + id_str).c_str(), &rep);
            ctrl.cmd("SAVE_CONFIG", &rep);
            ctrl.cmd("REASSOCIATE", &rep);
            leased_bssid.clear();
            leased_ip = 0;
            g_wifi_log.log("In-iOS Wi-Fi join: net_id=%s ssid_len=%zu auth_up=%u key_len=%u cipher=%u pmk=%u",
                           id_str.c_str(), ssid_bytes.size(), auth_upper, key_len, key_cipher, is_pmk);
          } else {
            g_wifi_log.log("ERR ADD_NETWORK failed: %s", id_str.c_str());
          }
        }
      }
    }

    std::string status_rep;
    if (!ctrl.cmd("STATUS", &status_rep)) {
      usleep(1000000);
      continue;
    }

    std::string wpa_state, ssid, bssid, key_mgmt;
    uint32_t freq = 5180;
    {
      std::istringstream ss(status_rep);
      std::string l;
      while (std::getline(ss, l)) {
        l = trim_copy(l);
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "wpa_state") wpa_state = v;
        else if (k == "ssid") ssid = v;
        else if (k == "bssid") bssid = v;
        else if (k == "key_mgmt") key_mgmt = v;
        else if (k == "freq") freq = (uint32_t)atoi(v.c_str());
      }
    }

    bool associated = (wpa_state == "COMPLETED" && !bssid.empty());
    int32_t rssi = -55;
    uint32_t speed = 866;

    if (associated) {
      std::string sig_rep;
      if (ctrl.cmd("SIGNAL_POLL", &sig_rep)) {
        std::istringstream ss(sig_rep);
        std::string l;
        while (std::getline(ss, l)) {
          l = trim_copy(l);
          size_t eq = l.find('=');
          if (eq == std::string::npos) continue;
          std::string k = l.substr(0, eq), v = l.substr(eq + 1);
          if (k == "RSSI") rssi = atoi(v.c_str());
          else if (k == "LINKSPEED") speed = (uint32_t)std::max(1, atoi(v.c_str()));
          else if (k == "FREQUENCY") freq = (uint32_t)atoi(v.c_str());
        }
      }

      if (leased_ip == 0 || bssid != leased_bssid) {
        g_wifi_log.log("Wi-Fi associated to '%s' (%s), requesting DHCPv4...", ssid.c_str(), bssid.c_str());
        DhcpLease dl = run_dhcpv4("wlan0");
        if (dl.ok) {
          leased_bssid = bssid;
          leased_ip = dl.ip_be;
          leased_mask = dl.mask_be;
          leased_gw = dl.gw_be;
          leased_dns = dl.dns;
          int pfx = mask_be_to_prefix(leased_mask);
          std::string cidr = ip_be_to_str(leased_ip) + "/" + std::to_string(pfx);
          std::string gw_str = ip_be_to_str(leased_gw);
          run_cmd_wait({"/system/bin/ip", "addr", "flush", "dev", "wlan0"});
          run_cmd_wait({"/system/bin/ip", "addr", "add", cidr, "dev", "wlan0"});
          ensure_linux_main_routing_rule();
          if (leased_gw) {
            if (run_cmd_wait({"/system/bin/ip", "route", "replace", "default", "via", gw_str, "dev", "wlan0", "onlink", "metric", "100"}) != 0) {
              run_cmd_wait({"/system/bin/ip", "route", "replace", "default", "via", gw_str, "dev", "wlan0", "metric", "100"});
            }
          }
          g_wifi_log.log("DHCPv4 OK: ip=%s gw=%s", cidr.c_str(), gw_str.c_str());
        }
      }
    } else if (leased_ip != 0) {
      leased_ip = 0;
      leased_bssid.clear();
      run_cmd_wait({"/system/bin/ip", "addr", "flush", "dev", "wlan0"});
    }

    {
      std::lock_guard<std::mutex> lk(g_net.mu);
      uint8_t bssid_bytes[6]{};
      parse_mac_str(bssid, bssid_bytes);
      bool changed = (g_net.wifi_assoc != (associated && leased_ip != 0)) ||
                     (g_net.wifi_ip_be != leased_ip) ||
                     (g_net.wifi_ssid != ssid) ||
                     (abs(g_net.wifi_rssi - rssi) >= 4);
      g_net.wifi_assoc = associated && leased_ip != 0;
      g_net.wifi_ip_be = leased_ip;
      g_net.wifi_mask_be = leased_mask;
      g_net.wifi_gw_be = leased_gw;
      g_net.wifi_dns = leased_dns;
      g_net.wifi_ssid = ssid;
      if (associated) memcpy(g_net.wifi_bssid, bssid_bytes, 6);
      g_net.wifi_rssi = rssi;
      g_net.wifi_freq = freq;
      g_net.wifi_speed = speed;
      g_net.wifi_security = parse_security_flags(key_mgmt);
      if (changed) {
        g_net.dirty = true;
        g_net.cv.notify_all();
      }
    }

    // Periodic / on-demand Wi-Fi scan & continuous SCAN_RESULTS polling every 2s
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    bool want_rescan = !first_scan_done || g_wifi_scan_req.exchange(false) || (now.tv_sec - last_scan.tv_sec >= 20);
    if (want_rescan) {
      first_scan_done = true;
      last_scan = now;
      std::string dummy;
      ctrl.cmd("SCAN", &dummy);
    }
    if (want_rescan || now.tv_sec - last_scan_results.tv_sec >= 2) {
      last_scan_results = now;
      std::string sr;
      if (ctrl.cmd("SCAN_RESULTS", &sr)) {
        std::vector<WifiScanEntryWire> entries;
        std::istringstream ss(sr);
        std::string line;
        bool first_line = true;
        while (std::getline(ss, line) && entries.size() < 64) {
          if (first_line) {
            first_line = false;
            continue;
          }
          std::vector<std::string> cols;
          size_t start = 0;
          for (int c = 0; c < 4; ++c) {
            size_t tab = line.find('\t', start);
            if (tab == std::string::npos) break;
            cols.push_back(line.substr(start, tab - start));
            start = tab + 1;
          }
          if (cols.size() < 4 || start >= line.size()) continue;
          std::string essid = trim_copy(line.substr(start));
          if (essid.empty() || essid.size() > 32) continue;

          WifiScanEntryWire e{};
          e.rssi = atoi(cols[2].c_str());
          e.frequency = (uint32_t)atoi(cols[1].c_str());
          e.security = parse_security_flags(cols[3]);
          e.ssid_len = (uint8_t)essid.size();
          memcpy(e.ssid, essid.data(), e.ssid_len);
          parse_mac_str(cols[0], e.bssid);
          entries.push_back(e);
        }
        if (!entries.empty() && (want_rescan || sr != last_scan_raw)) {
          last_scan_raw = sr;
          uint32_t seq = 0;
          std::string top_ssid(reinterpret_cast<const char*>(entries[0].ssid), entries[0].ssid_len);
          int32_t top_rssi = entries[0].rssi;
          size_t count = entries.size();
          {
            std::lock_guard<std::mutex> lk(g_net.mu);
            seq = ++g_net.scan_seq;
            g_net.scans = std::move(entries);
            g_net.scans_dirty = true;
            g_net.cv.notify_all();
          }
          if (seq == 1 || (seq % 15) == 0) {
            g_wifi_log.log("Wi-Fi scan found %zu networks (top: '%s' %d dBm)",
                           count, top_ssid.c_str(), top_rssi);
          }
        }
      }
    }

    usleep(500000);
  }
}

// ---------------------------------------------------------------------------
// 5. Cellular 4G/5G SIM Data Subsystem (qcrilNrd AIDL V2)
// ---------------------------------------------------------------------------

struct DataCallInfo {
  int32_t cause = 0;
  int32_t cid = -1;
  int32_t active = 0;
  std::string ifname;
  std::string addr_cidr;
  std::string gw;
  std::vector<std::string> dns;
  bool is_ims = false;
  int32_t mtu_v4 = 1500;
};

struct CellCallbackState {
  std::mutex mu;
  std::condition_variable cv;
  int32_t last_serial = 0;
  int32_t last_error = -1;
  bool got_response = false;
  std::vector<DataCallInfo> calls;
  AIBinder* data_binder = nullptr;
  AIBinder* modem_binder = nullptr;
  AIBinder* sim_binder = nullptr;
  AIBinder* net_binder = nullptr;
  AIBinder* cfg_binder = nullptr;
};

static CellCallbackState g_cell_cb;

static bool reply_binder_meta_if_needed(transaction_code_t code, AParcel* out, binder_status_t* rc_out) {
  if (code == 0x00ffffffu /* getInterfaceVersion */) {
    if (out) {
      AParcel_writeInt32(out, 0);  // EX_NONE status OK
      AParcel_writeInt32(out, 2);  // radio V2
    }
    *rc_out = STATUS_OK;
    return true;
  }
  if (code == 0x00fffffeu /* getInterfaceHash */) {
    if (out) {
      AParcel_writeInt32(out, 0);
      AParcel_writeString(out, "notfrozen", 9);
    }
    *rc_out = STATUS_OK;
    return true;
  }
  return false;
}

static bool read_radio_response_info(const AParcel* in, int32_t* type, int32_t* serial, int32_t* err) {
  int32_t null_flag = 0;
  if (AParcel_readInt32(in, &null_flag) != STATUS_OK || null_flag == 0) return false;
  int32_t start = AParcel_getDataPosition(in);
  int32_t psize = 0;
  if (AParcel_readInt32(in, &psize) != STATUS_OK || psize < 4) return false;
  AParcel_readInt32(in, type);
  AParcel_readInt32(in, serial);
  AParcel_readInt32(in, err);
  AParcel_setDataPosition(in, start + psize);
  return true;
}

static bool read_link_address(const AParcel* in, std::string* cidr_out) {
  int32_t start = AParcel_getDataPosition(in);
  int32_t psize = 0;
  if (AParcel_readInt32(in, &psize) != STATUS_OK || psize < 4) return false;
  parcel_read_string(in, cidr_out);
  AParcel_setDataPosition(in, start + psize);
  return true;
}

static bool read_setup_data_call_result(const AParcel* in, DataCallInfo* dc) {
  int32_t start = AParcel_getDataPosition(in);
  int32_t psize = 0;
  if (AParcel_readInt32(in, &psize) != STATUS_OK || psize < 4) return false;

  int64_t retry = 0;
  int32_t proto = 0;
  AParcel_readInt32(in, &dc->cause);
  AParcel_readInt64(in, &retry);
  AParcel_readInt32(in, &dc->cid);
  AParcel_readInt32(in, &dc->active);
  AParcel_readInt32(in, &proto);
  parcel_read_string(in, &dc->ifname);

  std::vector<std::string> addrs;
  auto arr_alloc = [](void* data, int32_t len) -> bool {
    auto* v = static_cast<std::vector<std::string>*>(data);
    v->clear();
    if (len > 256) return false;
    if (len > 0) v->resize((size_t)len);
    return true;
  };
  auto arr_read = [](const AParcel* p, void* data, size_t idx) -> binder_status_t {
    auto* v = static_cast<std::vector<std::string>*>(data);
    int32_t nf = 0;
    if (AParcel_readInt32(p, &nf) == STATUS_OK && nf != 0) {
      read_link_address(p, &(*v)[idx]);
    }
    return STATUS_OK;
  };
  AParcel_readParcelableArray(in, &addrs, arr_alloc, arr_read);
  for (const auto& a : addrs) {
    if (a.find('.') != std::string::npos) {
      dc->addr_cidr = a;
      break;
    }
  }
  if (dc->addr_cidr.empty() && !addrs.empty()) dc->addr_cidr = addrs[0];

  parcel_read_string_array(in, &dc->dns);
  std::vector<std::string> gws, pcscf;
  parcel_read_string_array(in, &gws);
  parcel_read_string_array(in, &pcscf);
  dc->is_ims = !pcscf.empty();
  for (const auto& g : gws) {
    if (g.find('.') != std::string::npos) {
      dc->gw = g;
      break;
    }
  }
  if (dc->gw.empty() && !gws.empty()) dc->gw = gws[0];

  AParcel_readInt32(in, &dc->mtu_v4);
  if (dc->mtu_v4 <= 0 || dc->mtu_v4 > 9000) dc->mtu_v4 = 1500;
  AParcel_setDataPosition(in, start + psize);
  return true;
}

static void send_oneway_ack(AIBinder* target, transaction_code_t ack_code) {
  if (!target) return;
  AParcel* in = nullptr;
  AParcel* out = nullptr;
  if (AIBinder_prepareTransaction(target, &in) == STATUS_OK) {
    AIBinder_transact(target, ack_code, &in, &out, FLAG_ONEWAY);
    if (out) AParcel_delete(out);
  }
}

static binder_status_t on_data_response_transact(AIBinder*, transaction_code_t code,
                                                 const AParcel* in, AParcel* out) {
  binder_status_t meta_rc = STATUS_OK;
  if (reply_binder_meta_if_needed(code, out, &meta_rc)) return meta_rc;

  int32_t rtype = 0, serial = 0, err = 0;
  if (!read_radio_response_info(in, &rtype, &serial, &err)) return STATUS_OK;
  if (rtype == 1 /*SOLICITED_ACK_EXP*/ && g_cell_cb.data_binder) {
    send_oneway_ack(g_cell_cb.data_binder, 0x07);
  }

  std::vector<DataCallInfo> calls;
  if (code == 0x0c /*setupDataCallResponse*/) {
    int32_t nf = 0;
    if (AParcel_readInt32(in, &nf) == STATUS_OK && nf != 0) {
      DataCallInfo dc{};
      if (read_setup_data_call_result(in, &dc)) calls.push_back(dc);
    }
    g_cell_log.log("setupDataCallResponse serial=%d err=%d cause=%d active=%d if=%s ip=%s",
                   serial, err, calls.empty() ? -1 : calls[0].cause, calls.empty() ? -1 : calls[0].active,
                   calls.empty() ? "" : calls[0].ifname.c_str(),
                   calls.empty() ? "" : calls[0].addr_cidr.c_str());
  } else if (code == 0x05 /*getDataCallListResponse*/) {
    auto alloc = [](void* data, int32_t len) -> bool {
      auto* v = static_cast<std::vector<DataCallInfo>*>(data);
      v->clear();
      if (len > 0) v->resize((size_t)len);
      return true;
    };
    auto read_el = [](const AParcel* p, void* data, size_t idx) -> binder_status_t {
      auto* v = static_cast<std::vector<DataCallInfo>*>(data);
      int32_t nf = 0;
      if (AParcel_readInt32(p, &nf) == STATUS_OK && nf != 0) {
        read_setup_data_call_result(p, &(*v)[idx]);
      }
      return STATUS_OK;
    };
    AParcel_readParcelableArray(in, &calls, alloc, read_el);
  }

  {
    std::lock_guard<std::mutex> lk(g_cell_cb.mu);
    g_cell_cb.last_serial = serial;
    g_cell_cb.last_error = err;
    g_cell_cb.got_response = true;
    if (code == 0x05 /*getDataCallListResponse*/ || !calls.empty()) {
      g_cell_cb.calls = std::move(calls);
    }
    g_cell_cb.cv.notify_all();
  }
  return STATUS_OK;
}

static binder_status_t on_data_indication_transact(AIBinder*, transaction_code_t code,
                                                   const AParcel* in, AParcel* out) {
  binder_status_t meta_rc = STATUS_OK;
  if (reply_binder_meta_if_needed(code, out, &meta_rc)) return meta_rc;

  int32_t ind_type = 0;
  AParcel_readInt32(in, &ind_type);
  if (ind_type == 1 && g_cell_cb.data_binder) send_oneway_ack(g_cell_cb.data_binder, 0x07);

  if (code == 0x01 /*dataCallListChanged*/) {
    std::vector<DataCallInfo> calls;
    auto alloc = [](void* data, int32_t len) -> bool {
      auto* v = static_cast<std::vector<DataCallInfo>*>(data);
      v->clear();
      if (len > 0) v->resize((size_t)len);
      return true;
    };
    auto read_el = [](const AParcel* p, void* data, size_t idx) -> binder_status_t {
      auto* v = static_cast<std::vector<DataCallInfo>*>(data);
      int32_t nf = 0;
      if (AParcel_readInt32(p, &nf) == STATUS_OK && nf != 0) {
        read_setup_data_call_result(p, &(*v)[idx]);
      }
      return STATUS_OK;
    };
    AParcel_readParcelableArray(in, &calls, alloc, read_el);
    std::lock_guard<std::mutex> lk(g_cell_cb.mu);
    g_cell_cb.calls = std::move(calls);
    g_cell_cb.cv.notify_all();
  }
  return STATUS_OK;
}

static binder_status_t on_generic_resp_transact(AIBinder* b, transaction_code_t code,
                                                const AParcel* in, AParcel* out) {
  binder_status_t meta_rc = STATUS_OK;
  if (reply_binder_meta_if_needed(code, out, &meta_rc)) return meta_rc;

  int32_t rtype = 0, serial = 0, err = 0;
  read_radio_response_info(in, &rtype, &serial, &err);
  if (rtype == 1) {
    uintptr_t tag = reinterpret_cast<uintptr_t>(AIBinder_getUserData(b));
    if (tag == 1) send_oneway_ack(g_cell_cb.modem_binder, 0x0d);
    else if (tag == 2) send_oneway_ack(g_cell_cb.sim_binder, 0x14);
    else if (tag == 3) send_oneway_ack(g_cell_cb.net_binder, 0x10);
  }
  return STATUS_OK;
}

static binder_status_t on_generic_ind_transact(AIBinder*, transaction_code_t code,
                                               const AParcel*, AParcel* out) {
  binder_status_t meta_rc = STATUS_OK;
  if (reply_binder_meta_if_needed(code, out, &meta_rc)) return meta_rc;
  return STATUS_OK;
}

static void write_data_profile(AParcel* in, const std::string& apn, const std::string& user,
                               const std::string& pass, int32_t proto) {
  int32_t start = AParcel_getDataPosition(in);
  AParcel_writeInt32(in, 0);  // placeholder parcelable size
  AParcel_writeInt32(in, 0);  // profileId
  AParcel_writeString(in, apn.c_str(), (int32_t)apn.size());
  AParcel_writeInt32(in, proto);  // protocol
  AParcel_writeInt32(in, proto);  // roamingProtocol
  AParcel_writeInt32(in, user.empty() ? 0 : 3);  // authType: 0=NONE, 3=PAP_OR_CHAP
  AParcel_writeString(in, user.c_str(), (int32_t)user.size());
  AParcel_writeString(in, pass.c_str(), (int32_t)pass.size());
  AParcel_writeInt32(in, 1);  // type: TYPE_3GPP
  AParcel_writeInt32(in, 0);  // maxConnsTime
  AParcel_writeInt32(in, 0);  // maxConns
  AParcel_writeInt32(in, 0);  // waitTime
  AParcel_writeBool(in, true);   // enabled
  AParcel_writeInt32(in, 17);    // supportedApnTypesBitmask = TYPE_DEFAULT (17)
  AParcel_writeInt32(in, 0);     // bearerBitmask = all
  AParcel_writeInt32(in, 1500);  // mtuV4
  AParcel_writeInt32(in, 1500);  // mtuV6
  AParcel_writeBool(in, true);   // preferred
  AParcel_writeBool(in, false);  // persistent
  AParcel_writeBool(in, false);  // alwaysOn
  // non-null TrafficDescriptor (mandatory in android.hardware.radio.data-V2-ndk!)
  AParcel_writeInt32(in, 1);
  int32_t td_start = AParcel_getDataPosition(in);
  AParcel_writeInt32(in, 0);              // placeholder parcelable size
  AParcel_writeString(in, nullptr, -1);   // nullopt dnn
  AParcel_writeInt32(in, 0);              // nullopt osAppId
  int32_t td_end = AParcel_getDataPosition(in);
  AParcel_setDataPosition(in, td_start);
  AParcel_writeInt32(in, td_end - td_start);
  AParcel_setDataPosition(in, td_end);

  int32_t end = AParcel_getDataPosition(in);
  AParcel_setDataPosition(in, start);
  AParcel_writeInt32(in, end - start);
  AParcel_setDataPosition(in, end);
}

static std::string carrier_label_for_mccmnc(const char* mccmnc) {
  if (!mccmnc || !mccmnc[0]) return "4G/5G Cellular";
  if (strstr(mccmnc, "45204")) return "Viettel";
  if (strstr(mccmnc, "45202")) return "VinaPhone";
  if (strstr(mccmnc, "45201")) return "MobiFone";
  if (strstr(mccmnc, "45205")) return "Vietnamobile";
  return "4G/5G Cellular";
}

static void read_slot_mccmnc(int slot, char* out, size_t out_sz) {
  out[0] = 0;
  char slot_prop[PROP_VALUE_MAX] = {};
  if (__system_property_get(slot == 1 ? "ril.mcc.mnc0" : "ril.mcc.mnc1", slot_prop) > 0 && slot_prop[0]) {
    snprintf(out, out_sz, "%s", slot_prop);
    return;
  }
  for (const char* prop : {"gsm.sim.operator.numeric", "gsm.operator.numeric"}) {
    char raw[PROP_VALUE_MAX] = {};
    __system_property_get(prop, raw);
    if (!raw[0]) continue;
    std::string s(raw);
    size_t comma = s.find(',');
    std::string picked = (comma == std::string::npos)
        ? s
        : (slot == 1 ? s.substr(0, comma) : s.substr(comma + 1));
    picked = trim_copy(picked);
    if (!picked.empty()) {
      snprintf(out, out_sz, "%s", picked.c_str());
      return;
    }
  }
}

static bool apply_active_cellular_call(const DataCallInfo& dc, const std::string& carrier) {
  if (dc.active < 1 || dc.ifname.empty() || dc.addr_cidr.empty()) return false;
  size_t slash = dc.addr_cidr.find('/');
  std::string ip_str = (slash == std::string::npos) ? dc.addr_cidr : dc.addr_cidr.substr(0, slash);
  int prefix = (slash == std::string::npos) ? 32 : atoi(dc.addr_cidr.substr(slash + 1).c_str());

  in_addr addr{};
  if (inet_pton(AF_INET, ip_str.c_str(), &addr) != 1) return false;
  uint32_t ip_be = addr.s_addr;
  uint32_t mask_be = prefix_to_mask_be(prefix);
  uint32_t gw_be = 0;
  if (!dc.gw.empty()) {
    in_addr g{};
    if (inet_pton(AF_INET, dc.gw.c_str(), &g) == 1) gw_be = g.s_addr;
  }

  run_cmd_wait({"/system/bin/ip", "link", "set", dc.ifname, "mtu", std::to_string(dc.mtu_v4), "up"});
  run_cmd_wait({"/system/bin/ip", "addr", "replace", dc.addr_cidr, "dev", dc.ifname});
  ensure_linux_main_routing_rule();
  if (!dc.gw.empty() && dc.gw.find('.') != std::string::npos) {
    if (run_cmd_wait({"/system/bin/ip", "route", "replace", "default", "via", dc.gw, "dev", dc.ifname, "onlink", "metric", "200"}) != 0) {
      run_cmd_wait({"/system/bin/ip", "route", "replace", "default", "dev", dc.ifname, "metric", "200"});
    }
  } else {
    run_cmd_wait({"/system/bin/ip", "route", "replace", "default", "dev", dc.ifname, "metric", "200"});
  }

  g_cell_log.log("Cellular 4G/5G UP (%s) on %s: %s gw=%s mtu=%d",
                 carrier.c_str(), dc.ifname.c_str(), dc.addr_cidr.c_str(), dc.gw.c_str(), dc.mtu_v4);

  std::lock_guard<std::mutex> lk(g_net.mu);
  g_net.cell_up = true;
  g_net.cell_ifname = dc.ifname;
  g_net.cell_carrier = carrier;
  g_net.cell_ip_be = ip_be;
  g_net.cell_mask_be = mask_be;
  g_net.cell_gw_be = gw_be;
  g_net.cell_dns = dc.dns;
  g_net.dirty = true;
  g_net.cv.notify_all();
  return true;
}

static int connect_tcp_bound_if(const std::string& ifname, const char* ipv4, uint16_t port, int timeout_ms) {
  int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (s < 0) return -1;
  if (!ifname.empty()) {
    setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, ifname.c_str(), (socklen_t)(ifname.size() + 1));
  }
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  inet_pton(AF_INET, ipv4, &sa.sin_addr);
  int r = connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
  if (r == 0) return s;
  if (errno != EINPROGRESS) {
    close(s);
    return -1;
  }
  pollfd pfd{s, POLLOUT, 0};
  int pr = poll(&pfd, 1, timeout_ms);
  if (pr <= 0 || !(pfd.revents & POLLOUT)) {
    close(s);
    return -1;
  }
  int so_err = 0;
  socklen_t slen = sizeof so_err;
  if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
    close(s);
    return -1;
  }
  return s;
}

static bool probe_cellular_internet_usable(const std::string& ifname) {
  if (ifname.empty()) return false;
  // 1. Check HTTP :80 for carrier out-of-data walled-garden interception (e.g. Ericsson Web Redirect -> data.viettel.vn)
  int s80 = connect_tcp_bound_if(ifname, "1.1.1.1", 80, 2200);
  if (s80 >= 0) {
    const char* req = "HEAD / HTTP/1.1\r\nHost: captive.apple.com\r\nConnection: close\r\n\r\n";
    send(s80, req, strlen(req), MSG_NOSIGNAL);
    pollfd pfd{s80, POLLIN, 0};
    char resp[640] = {};
    if (poll(&pfd, 1, 1600) > 0 && (pfd.revents & POLLIN)) {
      ssize_t n = recv(s80, resp, sizeof(resp) - 1, 0);
      if (n > 0) resp[n] = 0;
    }
    close(s80);
    if (strstr(resp, "data.viettel.vn") || strstr(resp, "Ericsson Web Redirect") ||
        strstr(resp, "naptien") || strstr(resp, "vascloud")) {
      g_cell_log.log("Carrier walled-garden redirect detected on %s (SIM out of 4G data credit)", ifname.c_str());
      return false;
    }
  }
  // 2. Verify real external TLS 1.2 ServerHello on HTTPS :443 (defeats carrier DPI SYN-ACK spoofing on zero-balance SIMs)
  static const uint8_t kTls12ClientHello[186] = {
      0x16, 0x03, 0x01, 0x00, 0xb5, 0x01, 0x00, 0x00, 0xb1, 0x03, 0x03, 0x84, 0xbb, 0x33, 0xd5, 0x1c,
      0xd5, 0xd7, 0xe4, 0xbc, 0x75, 0x25, 0x18, 0x37, 0x55, 0x9a, 0xeb, 0xf8, 0x83, 0x97, 0xa6, 0xc6,
      0x8f, 0x77, 0x76, 0x96, 0x46, 0x92, 0xd8, 0x74, 0xe2, 0x1a, 0x86, 0x00, 0x00, 0x1e, 0xc0, 0x2c,
      0xc0, 0x30, 0xc0, 0x2b, 0xc0, 0x2f, 0xcc, 0xa9, 0xcc, 0xa8, 0xc0, 0x24, 0xc0, 0x28, 0xc0, 0x23,
      0xc0, 0x27, 0x00, 0x9f, 0x00, 0x9e, 0x00, 0x6b, 0x00, 0x67, 0x00, 0xff, 0x01, 0x00, 0x00, 0x6a,
      0x00, 0x00, 0x00, 0x14, 0x00, 0x12, 0x00, 0x00, 0x0f, 0x6f, 0x6e, 0x65, 0x2e, 0x6f, 0x6e, 0x65,
      0x2e, 0x6f, 0x6e, 0x65, 0x2e, 0x6f, 0x6e, 0x65, 0x00, 0x0b, 0x00, 0x04, 0x03, 0x00, 0x01, 0x02,
      0x00, 0x0a, 0x00, 0x0c, 0x00, 0x0a, 0x00, 0x1d, 0x00, 0x17, 0x00, 0x1e, 0x00, 0x19, 0x00, 0x18,
      0x00, 0x23, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x2a,
      0x00, 0x28, 0x04, 0x03, 0x05, 0x03, 0x06, 0x03, 0x08, 0x07, 0x08, 0x08, 0x08, 0x09, 0x08, 0x0a,
      0x08, 0x0b, 0x08, 0x04, 0x08, 0x05, 0x08, 0x06, 0x04, 0x01, 0x05, 0x01, 0x06, 0x01, 0x03, 0x03,
      0x03, 0x01, 0x03, 0x02, 0x04, 0x02, 0x05, 0x02, 0x06, 0x02,
  };
  for (const char* target : {"1.1.1.1", "8.8.8.8"}) {
    int s443 = connect_tcp_bound_if(ifname, target, 443, 2200);
    if (s443 >= 0) {
      bool tls_ok = false;
      if (send(s443, kTls12ClientHello, sizeof kTls12ClientHello, MSG_NOSIGNAL) ==
          (ssize_t)sizeof kTls12ClientHello) {
        uint8_t tls_hdr[16] = {};
        size_t got = 0;
        struct timespec t0 {}, tnow {};
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (got < 6) {
          clock_gettime(CLOCK_MONOTONIC, &tnow);
          int elapsed = (int)((tnow.tv_sec - t0.tv_sec) * 1000 +
                              (tnow.tv_nsec - t0.tv_nsec) / 1000000);
          int rem = 3200 - elapsed;
          if (rem <= 0) break;
          pollfd pfd{s443, POLLIN, 0};
          if (poll(&pfd, 1, rem) <= 0 || !(pfd.revents & POLLIN)) break;
          ssize_t r = recv(s443, tls_hdr + got, sizeof(tls_hdr) - got, 0);
          if (r <= 0) break;
          got += (size_t)r;
        }
        // TLS RecordType 0x16 (Handshake), Version 0x03 0x03, HandshakeType 0x02 (ServerHello)
        if (got >= 6 && tls_hdr[0] == 0x16 && tls_hdr[1] == 0x03 && tls_hdr[5] == 0x02) {
          tls_ok = true;
        }
      }
      close(s443);
      if (tls_ok) {
        g_cell_log.log("Verified external TLS 1.2 ServerHello on %s (%s:443 OK)", ifname.c_str(), target);
        return true;
      }
    }
  }
  g_cell_log.log("WARN %s failed external TLS 1.2 ServerHello check (1.1.1.1:443 & 8.8.8.8:443)", ifname.c_str());
  return false;
}

static bool try_slot_cellular(int slot, const std::string& custom_apn,
                              const std::string& custom_user, const std::string& custom_pass) {
  {
    std::lock_guard<std::mutex> lk(g_cell_cb.mu);
    g_cell_cb.calls.clear();
    g_cell_cb.got_response = false;
  }
  std::string suf = "/slot" + std::to_string(slot);
  AIBinder* modem = g_AServiceManager_waitForService(("android.hardware.radio.modem.IRadioModem" + suf).c_str());
  AIBinder* data = g_AServiceManager_waitForService(("android.hardware.radio.data.IRadioData" + suf).c_str());
  AIBinder* sim = g_AServiceManager_waitForService(("android.hardware.radio.sim.IRadioSim" + suf).c_str());
  AIBinder* net = g_AServiceManager_waitForService(("android.hardware.radio.network.IRadioNetwork" + suf).c_str());

  if (!modem || !data || !sim || !net) {
    g_cell_log.log("WARN missing IRadio AIDL services for slot%d", slot);
    return false;
  }
  g_cell_cb.modem_binder = modem;
  g_cell_cb.data_binder = data;
  g_cell_cb.sim_binder = sim;
  g_cell_cb.net_binder = net;

  auto noop_create = [](void* arg) -> void* { return arg; };
  auto noop_destroy = [](void*) {};
  auto noop_transact = [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t {
    return STATUS_UNKNOWN_TRANSACTION;
  };

  static AIBinder_Class* cls_modem = AIBinder_Class_define("android.hardware.radio.modem.IRadioModem", noop_create, noop_destroy, noop_transact);
  static AIBinder_Class* cls_data = AIBinder_Class_define("android.hardware.radio.data.IRadioData", noop_create, noop_destroy, noop_transact);
  static AIBinder_Class* cls_sim = AIBinder_Class_define("android.hardware.radio.sim.IRadioSim", noop_create, noop_destroy, noop_transact);
  static AIBinder_Class* cls_net = AIBinder_Class_define("android.hardware.radio.network.IRadioNetwork", noop_create, noop_destroy, noop_transact);

  static AIBinder_Class* cls_modem_resp = AIBinder_Class_define("android.hardware.radio.modem.IRadioModemResponse", noop_create, noop_destroy, on_generic_resp_transact);
  static AIBinder_Class* cls_modem_ind = AIBinder_Class_define("android.hardware.radio.modem.IRadioModemIndication", noop_create, noop_destroy, on_generic_ind_transact);
  static AIBinder_Class* cls_data_resp = AIBinder_Class_define("android.hardware.radio.data.IRadioDataResponse", noop_create, noop_destroy, on_data_response_transact);
  static AIBinder_Class* cls_data_ind = AIBinder_Class_define("android.hardware.radio.data.IRadioDataIndication", noop_create, noop_destroy, on_data_indication_transact);
  static AIBinder_Class* cls_sim_resp = AIBinder_Class_define("android.hardware.radio.sim.IRadioSimResponse", noop_create, noop_destroy, on_generic_resp_transact);
  static AIBinder_Class* cls_sim_ind = AIBinder_Class_define("android.hardware.radio.sim.IRadioSimIndication", noop_create, noop_destroy, on_generic_ind_transact);
  static AIBinder_Class* cls_net_resp = AIBinder_Class_define("android.hardware.radio.network.IRadioNetworkResponse", noop_create, noop_destroy, on_generic_resp_transact);
  static AIBinder_Class* cls_net_ind = AIBinder_Class_define("android.hardware.radio.network.IRadioNetworkIndication", noop_create, noop_destroy, on_generic_ind_transact);

  AIBinder_associateClass(modem, cls_modem);
  AIBinder_associateClass(data, cls_data);
  AIBinder_associateClass(sim, cls_sim);
  AIBinder_associateClass(net, cls_net);

  AIBinder* mr = AIBinder_new(cls_modem_resp, reinterpret_cast<void*>(1));
  AIBinder* mi = AIBinder_new(cls_modem_ind, nullptr);
  AIBinder* dr = AIBinder_new(cls_data_resp, nullptr);
  AIBinder* di = AIBinder_new(cls_data_ind, nullptr);
  AIBinder* sr = AIBinder_new(cls_sim_resp, reinterpret_cast<void*>(2));
  AIBinder* si = AIBinder_new(cls_sim_ind, nullptr);
  AIBinder* nr = AIBinder_new(cls_net_resp, reinterpret_cast<void*>(3));
  AIBinder* ni = AIBinder_new(cls_net_ind, nullptr);
  if (g_AIBinder_markVintfStability) {
    for (AIBinder* cb : {mr, mi, dr, di, sr, si, nr, ni}) {
      if (cb) g_AIBinder_markVintfStability(cb);
    }
  }

  auto set_resp = [&](AIBinder* target, transaction_code_t code, AIBinder* r, AIBinder* ind) {
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(target, &in) == STATUS_OK) {
      AParcel_writeStrongBinder(in, r);
      AParcel_writeStrongBinder(in, ind);
      AIBinder_transact(target, code, &in, &out, FLAG_ONEWAY);
      if (out) AParcel_delete(out);
    }
  };

  set_resp(modem, 0x11, mr, mi);
  set_resp(data, 0x0c, dr, di);
  set_resp(sim, 0x1c, sr, si);
  set_resp(net, 0x1c, nr, ni);

  // Release ALLOW_DATA on the non-target SIM slot first so Qualcomm DSDS qcrilNrd accepts DDS switch cleanly
  if (g_AServiceManager_checkService) {
    const int other_slot = (slot == 1) ? 2 : 1;
    std::string other_name = "android.hardware.radio.data.IRadioData/slot" + std::to_string(other_slot);
    AIBinder* other_data = g_AServiceManager_checkService(other_name.c_str());
    if (other_data) {
      AIBinder_associateClass(other_data, cls_data);
      AParcel* in = nullptr;
      AParcel* out = nullptr;
      if (AIBinder_prepareTransaction(other_data, &in) == STATUS_OK) {
        AParcel_writeInt32(in, 98);
        AParcel_writeBool(in, false);
        AIBinder_transact(other_data, 0x08 /*setDataAllowed*/, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
      }
      AIBinder_decStrong(other_data);
      usleep(300000);
    }
  }

  // Set Default Data Subscription (DDS) via IRadioConfig for Dual-SIM Qualcomm modems
  if (g_AServiceManager_checkService) {
    AIBinder* cfg = g_AServiceManager_checkService("android.hardware.radio.config.IRadioConfig/default");
    if (cfg) {
      g_cell_cb.cfg_binder = cfg;
      static AIBinder_Class* cls_cfg = AIBinder_Class_define("android.hardware.radio.config.IRadioConfig", noop_create, noop_destroy, noop_transact);
      static AIBinder_Class* cls_cfg_resp = AIBinder_Class_define("android.hardware.radio.config.IRadioConfigResponse", noop_create, noop_destroy, on_generic_resp_transact);
      static AIBinder_Class* cls_cfg_ind = AIBinder_Class_define("android.hardware.radio.config.IRadioConfigIndication", noop_create, noop_destroy, on_generic_ind_transact);
      AIBinder_associateClass(cfg, cls_cfg);
      AIBinder* cr = AIBinder_new(cls_cfg_resp, reinterpret_cast<void*>(4));
      AIBinder* ci = AIBinder_new(cls_cfg_ind, nullptr);
      if (g_AIBinder_markVintfStability) {
        if (cr) g_AIBinder_markVintfStability(cr);
        if (ci) g_AIBinder_markVintfStability(ci);
      }
      set_resp(cfg, 0x07 /*setResponseFunctions*/, cr, ci);
      AParcel* in = nullptr;
      AParcel* out = nullptr;
      if (AIBinder_prepareTransaction(cfg, &in) == STATUS_OK) {
        AParcel_writeInt32(in, 99);
        AParcel_writeByte(in, static_cast<int8_t>(slot - 1));
        AIBinder_transact(cfg, 0x06 /*setPreferredDataModem*/, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
      }
      usleep(500000);
    }
  }

  int32_t serial = 100;
  {
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(modem, &in) == STATUS_OK) {
      AParcel_writeInt32(in, serial++);
      AParcel_writeBool(in, true);
      AParcel_writeBool(in, false);
      AParcel_writeBool(in, false);
      AIBinder_transact(modem, 0x10 /*setRadioPower*/, &in, &out, FLAG_ONEWAY);
      if (out) AParcel_delete(out);
    }
  }
  {
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(data, &in) == STATUS_OK) {
      AParcel_writeInt32(in, serial++);
      AParcel_writeBool(in, true);
      AIBinder_transact(data, 0x08 /*setDataAllowed*/, &in, &out, FLAG_ONEWAY);
      if (out) AParcel_delete(out);
    }
  }

  g_cell_log.log("slot%d modem powered ON, waiting for registration...", slot);
  sleep(3);

  char mccmnc[PROP_VALUE_MAX] = {};
  read_slot_mccmnc(slot, mccmnc, sizeof mccmnc);
  for (int wait_i = 0; wait_i < 14 && mccmnc[0] == '\0'; ++wait_i) {
    usleep(500000);
    read_slot_mccmnc(slot, mccmnc, sizeof mccmnc);
  }
  std::string carrier = carrier_label_for_mccmnc(mccmnc);

  int32_t last_ril_err = -1;
  bool any_ril_resp = false;

  // Check if modem already has an active data call before invoking setupDataCall
  {
    int32_t list_serial = serial++;
    {
      std::lock_guard<std::mutex> lk(g_cell_cb.mu);
      g_cell_cb.got_response = false;
    }
    AParcel* in = nullptr;
    AParcel* out = nullptr;
    if (AIBinder_prepareTransaction(data, &in) == STATUS_OK) {
      AParcel_writeInt32(in, list_serial);
      AIBinder_transact(data, 0x04 /*getDataCallList*/, &in, &out, FLAG_ONEWAY);
      if (out) AParcel_delete(out);
    }
    std::unique_lock<std::mutex> lk(g_cell_cb.mu);
    if (g_cell_cb.cv.wait_for(lk, std::chrono::seconds(2), [&]() {
          return g_cell_cb.got_response && g_cell_cb.last_serial == list_serial;
        })) {
      any_ril_resp = true;
      last_ril_err = g_cell_cb.last_error;
    }
    DataCallInfo matched{};
    bool found = false;
    for (const auto& dc : g_cell_cb.calls) {
      // Skip auto-attached IMS/VoLTE bearers (which carry P-CSCF and lack internet routing, e.g. 11.x.x.x)
      if (dc.active >= 1 && !dc.ifname.empty() && !dc.addr_cidr.empty() &&
          dc.addr_cidr.find('.') != std::string::npos && !dc.is_ims) {
        matched = dc;
        found = true;
        break;
      }
    }
    lk.unlock();
    if (found && apply_active_cellular_call(matched, carrier)) return true;
  }

  std::vector<std::string> apns;
  if (!custom_apn.empty()) apns.push_back(custom_apn);
  if (strstr(mccmnc, "45204")) apns.push_back("v-internet");
  else if (strstr(mccmnc, "45201")) apns.push_back("m-wap");
  else if (strstr(mccmnc, "45202")) apns.push_back("m3-world");
  else if (strstr(mccmnc, "45205")) apns.push_back("internet");
  for (const char* def_apn : {"internet", "v-internet", "m3-world", "m-wap", ""}) {
    if (std::find(apns.begin(), apns.end(), def_apn) == apns.end()) apns.push_back(def_apn);
  }

  for (const auto& apn : apns) {
    for (int32_t ran : {3 /*EUTRAN*/, 6 /*NGRAN*/}) {
      for (int32_t proto : {2 /*IPV4V6*/, 0 /*IP*/}) {
        // Attach APN
        {
          AParcel* in = nullptr;
          AParcel* out = nullptr;
          if (AIBinder_prepareTransaction(data, &in) == STATUS_OK) {
            AParcel_writeInt32(in, serial++);
            AParcel_writeInt32(in, 1);  // non-null DataProfileInfo
            write_data_profile(in, apn, custom_user, custom_pass, proto);
            AIBinder_transact(data, 0x0b /*setInitialAttachApn*/, &in, &out, FLAG_ONEWAY);
            if (out) AParcel_delete(out);
          }
        }
        // Setup Data Call
        int32_t req_serial = serial++;
        {
          std::lock_guard<std::mutex> lk(g_cell_cb.mu);
          g_cell_cb.got_response = false;
        }
        {
          AParcel* in = nullptr;
          AParcel* out = nullptr;
          if (AIBinder_prepareTransaction(data, &in) == STATUS_OK) {
            AParcel_writeInt32(in, req_serial);
            AParcel_writeInt32(in, ran);
            AParcel_writeInt32(in, 1);  // non-null DataProfileInfo
            write_data_profile(in, apn, custom_user, custom_pass, proto);
            AParcel_writeBool(in, true);   // roamingAllowed
            AParcel_writeInt32(in, 1);     // DataRequestReason::NORMAL
            AParcel_writeParcelableArray(in, nullptr, 0, nullptr);
            AParcel_writeStringArray(in, nullptr, 0, nullptr);
            AParcel_writeInt32(in, 0);     // pduSessionId
            AParcel_writeInt32(in, 0);     // SliceInfo nullopt
            AParcel_writeBool(in, true);   // matchAllRuleAllowed
            AIBinder_transact(data, 0x0d /*setupDataCall*/, &in, &out, FLAG_ONEWAY);
            if (out) AParcel_delete(out);
          }
        }

        std::unique_lock<std::mutex> lk(g_cell_cb.mu);
        bool signaled = g_cell_cb.cv.wait_for(lk, std::chrono::seconds(5), [&]() {
          return g_cell_cb.got_response && g_cell_cb.last_serial == req_serial;
        });
        if (signaled) {
          any_ril_resp = true;
          last_ril_err = g_cell_cb.last_error;
        }
        DataCallInfo matched{};
        bool found = false;
        for (const auto& dc : g_cell_cb.calls) {
          if (dc.active >= 1 && !dc.ifname.empty() && !dc.addr_cidr.empty() &&
              dc.addr_cidr.find('.') != std::string::npos && !dc.is_ims) {
            matched = dc;
            found = true;
            break;
          }
        }
        lk.unlock();
        if (found && apply_active_cellular_call(matched, carrier)) return true;
      }
    }
  }
  g_cell_log.log("slot%d could not establish active cellular data call (mccmnc=%s resp=%d ril_err=%d)",
                 slot, mccmnc, any_ril_resp ? 1 : 0, last_ril_err);
  return false;
}

static void cellular_thread_main() {
  pin_ecores();
  g_cell_log.log("Cellular 4G/5G SIM Data manager started");

  if (access(kCellExampleConf, F_OK) != 0) {
    write_text_file(kCellExampleConf,
                    "# Rename to /data/ios27/cellular.conf if manual APN needed\n"
                    "APN=v-internet\n"
                    "USER=\n"
                    "PASS=\n"
                    "SLOT=1\n");
  }

  for (;;) {
    std::string apn, user, pass;
    int pref_slot = 0;
    std::ifstream ifs(kCellUserConf);
    if (ifs.is_open()) {
      std::string line;
      while (std::getline(ifs, line)) {
        line = trim_copy(line);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq)), v = trim_copy(line.substr(eq + 1));
        if (k == "APN") apn = v;
        else if (k == "USER") user = v;
        else if (k == "PASS") pass = v;
        else if (k == "SLOT") pref_slot = atoi(v.c_str());
      }
    }

    std::vector<int> slots = (pref_slot == 2) ? std::vector<int>{2, 1} : std::vector<int>{1, 2};
    bool active = false;
    int first_up_slot = 0;
    int chosen_slot = 0;
    int last_tried_slot = 0;
    for (size_t si = 0; si < slots.size(); ++si) {
      int sl = slots[si];
      last_tried_slot = sl;
      if (try_slot_cellular(sl, apn, user, pass)) {
        active = true;
        chosen_slot = sl;
        if (first_up_slot == 0) first_up_slot = sl;
        std::string cur_if;
        {
          std::lock_guard<std::mutex> lk(g_net.mu);
          cur_if = g_net.cell_ifname;
        }
        if (pref_slot != 0 || si + 1 >= slots.size() || probe_cellular_internet_usable(cur_if)) {
          break;
        }
        g_cell_log.log("slot%d (%s) is in walled garden / has no internet; failing over to slot%d...",
                       sl, cur_if.c_str(), slots[si + 1]);
      }
    }
    if (active && chosen_slot != last_tried_slot && first_up_slot != 0) {
      g_cell_log.log("slot%d could not attach; restoring DDS to slot%d", last_tried_slot, first_up_slot);
      try_slot_cellular(first_up_slot, apn, user, pass);
    }

    if (!active) {
      sleep(15);
      continue;
    }

    // Monitor link every 30s
    for (;;) {
      sleep(30);
      if (!g_cell_cb.data_binder) break;
      AParcel* in = nullptr;
      AParcel* out = nullptr;
      if (AIBinder_prepareTransaction(g_cell_cb.data_binder, &in) == STATUS_OK) {
        AParcel_writeInt32(in, 999);
        AIBinder_transact(g_cell_cb.data_binder, 0x04 /*getDataCallList*/, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
      }
      sleep(2);
      bool still_up = false;
      DataCallInfo active_dc{};
      {
        std::lock_guard<std::mutex> lk(g_cell_cb.mu);
        for (const auto& dc : g_cell_cb.calls) {
          if (dc.active >= 1 && !dc.ifname.empty() && !dc.addr_cidr.empty() &&
              dc.addr_cidr.find('.') != std::string::npos && !dc.is_ims) {
            still_up = true;
            active_dc = dc;
            break;
          }
        }
      }
      if (still_up) {
        // Re-assert main table lookup rule and default route in case netd touched them
        std::string cur_carrier;
        {
          std::lock_guard<std::mutex> lk(g_net.mu);
          cur_carrier = g_net.cell_carrier;
        }
        apply_active_cellular_call(active_dc, cur_carrier);
      } else {
        g_cell_log.log("Cellular data call dropped, reconnecting...");
        std::lock_guard<std::mutex> lk(g_net.mu);
        g_net.cell_up = false;
        g_net.cell_ip_be = 0;
        g_net.dirty = true;
        g_net.cv.notify_all();
        break;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 6. Flashlight / Torch Subsystem (Xiaomi 14 PMIC LED sysfs <-> torch.sock)
// ---------------------------------------------------------------------------

#pragma pack(push, 1)
struct TorchRequestWire {
  uint32_t magic;  // 'IDTR' = 0x52544449
  uint32_t on;     // 0=off, 1=on, 2=release
  float level;
};
struct TorchStatusWire {
  uint32_t magic;  // 'IDTS' = 0x53544449
  uint32_t flags;  // bit0=AVAILABLE, bit1=ON, bit2=HAS_FLASH, bit3=KNOWN
  uint32_t max_strength;
  float level;
};
#pragma pack(pop)
static_assert(sizeof(TorchRequestWire) == 12);
static_assert(sizeof(TorchStatusWire) == 16);

static bool g_torch_leds_probed = false;
static int g_torch_safe_max = 100;
static std::vector<std::string> g_torch_nodes;
static std::vector<std::string> g_torch_switch_nodes;
static bool g_torch_hw_available = false;
static float g_torch_cur_level = 0.0f;
static std::mutex g_torch_cam_mu;
static ACameraManager* g_torch_cam_mgr = nullptr;
static std::string g_torch_back_cam_id;
static bool g_torch_cam_active = false;
using SetTorchModeFn = camera_status_t (*)(ACameraManager*, const char*, bool);
static SetTorchModeFn g_set_torch_mode_fn = nullptr;

static void probe_torch_camera_hal_locked() {
  if (!g_set_torch_mode_fn) {
    g_set_torch_mode_fn = reinterpret_cast<SetTorchModeFn>(
        dlsym(RTLD_DEFAULT, "ACameraManager_setTorchMode"));
  }
  if (!g_set_torch_mode_fn) return;
  if (!g_torch_cam_mgr) g_torch_cam_mgr = ACameraManager_create();
  if (!g_torch_cam_mgr || !g_torch_back_cam_id.empty()) return;

  ACameraIdList* ids = nullptr;
  if (ACameraManager_getCameraIdList(g_torch_cam_mgr, &ids) == ACAMERA_OK && ids) {
    for (int i = 0; i < ids->numCameras; ++i) {
      ACameraMetadata* meta = nullptr;
      if (ACameraManager_getCameraCharacteristics(g_torch_cam_mgr, ids->cameraIds[i], &meta) != ACAMERA_OK || !meta)
        continue;
      bool is_back = false, has_flash = false;
      ACameraMetadata_const_entry e{};
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_FACING, &e) == ACAMERA_OK && e.count > 0)
        is_back = (e.data.u8[0] == ACAMERA_LENS_FACING_BACK);
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_FLASH_INFO_AVAILABLE, &e) == ACAMERA_OK && e.count > 0)
        has_flash = (e.data.u8[0] != 0);
      ACameraMetadata_free(meta);
      if (is_back && has_flash) {
        g_torch_back_cam_id = ids->cameraIds[i];
        break;
      }
    }
    ACameraManager_deleteCameraIdList(ids);
  }
}

static bool set_camera_hal_torch(bool enable) {
  std::lock_guard<std::mutex> lk(g_torch_cam_mu);
  probe_torch_camera_hal_locked();
  if (!g_set_torch_mode_fn || !g_torch_cam_mgr || g_torch_back_cam_id.empty()) return false;
  if (!enable && !g_torch_cam_active) return true;
  camera_status_t st = g_set_torch_mode_fn(g_torch_cam_mgr, g_torch_back_cam_id.c_str(), enable);
  if (st == ACAMERA_OK) {
    g_torch_cam_active = enable;
    return true;
  }
  return false;
}

static void probe_torch_sysfs() {
  if (g_torch_leds_probed) return;
  g_torch_leds_probed = true;

  for (const char* p : {"/sys/class/leds/led:torch_0", "/sys/class/leds/led:torch_1",
                        "/sys/class/leds/led:torch_2", "/sys/class/leds/led:torch_3",
                        "/sys/class/leds/flashlight", "/sys/class/leds/torch-light0"}) {
    std::string bp = std::string(p) + "/brightness";
    if (access(bp.c_str(), W_OK) == 0 || access(bp.c_str(), F_OK) == 0) {
      g_torch_nodes.push_back(bp);
      int64_t mb = 0;
      if (read_sysfs_i64((std::string(p) + "/max_brightness").c_str(), &mb) && mb > 0) {
        g_torch_safe_max = std::clamp((int)mb, 1, 200);
      }
    }
  }
  for (const char* sp : {"/sys/class/leds/led:switch_0/brightness",
                         "/sys/class/leds/led:switch_2/brightness",
                         "/sys/class/leds/led:switch/brightness"}) {
    if (access(sp, W_OK) == 0 || access(sp, F_OK) == 0) {
      g_torch_switch_nodes.push_back(sp);
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_torch_cam_mu);
    probe_torch_camera_hal_locked();
  }
  g_torch_hw_available = !g_torch_nodes.empty() || !g_torch_back_cam_id.empty();
  g_torch_log.log("Torch probed: avail=%d sysfs_nodes=%zu switches=%zu cam_id=%s safe_max=%d",
                  g_torch_hw_available ? 1 : 0, g_torch_nodes.size(),
                  g_torch_switch_nodes.size(),
                  g_torch_back_cam_id.empty() ? "none" : g_torch_back_cam_id.c_str(),
                  g_torch_safe_max);
}

static bool set_hw_torch(float level) {
  probe_torch_sysfs();
  if (!g_torch_hw_available) return false;

  if (level <= 0.0f) {
    set_camera_hal_torch(false);
    for (const auto& sw : g_torch_switch_nodes) write_text_file(sw.c_str(), "0\n");
    for (const auto& n : g_torch_nodes) write_text_file(n.c_str(), "0\n");
    g_torch_cur_level = 0.0f;
    return true;
  }

  float clamped = std::clamp(level, 0.01f, 1.0f);
  int val = std::clamp((int)lroundf(clamped * (float)g_torch_safe_max), 1, g_torch_safe_max);
  char val_buf[32];
  snprintf(val_buf, sizeof val_buf, "%d\n", val);

  // Power on PM8550 flash regulator via CameraService first, then modulate exact brightness via sysfs
  bool cam_ok = !g_camera_streaming.load() && set_camera_hal_torch(true);
  if (!g_torch_nodes.empty()) {
    if (!cam_ok) {
      for (const auto& sw : g_torch_switch_nodes) write_text_file(sw.c_str(), "0\n");
    }
    for (const auto& n : g_torch_nodes) write_text_file(n.c_str(), val_buf);
    usleep(2000);
    for (const auto& sw : g_torch_switch_nodes) write_text_file(sw.c_str(), "1\n");
  }
  g_torch_cur_level = clamped;
  return true;
}

static void torch_thread_main() {
  pin_ecores();
  probe_torch_sysfs();
  g_torch_log.log("Torch bridge started");

  auto build_status = [&](float level, bool on) -> TorchStatusWire {
    TorchStatusWire st{};
    st.magic = 0x53544449u;  // 'IDTS'
    bool avail = g_torch_hw_available && !g_camera_streaming.load();
    st.flags = (avail ? 1u : 0u) | (on ? 2u : 0u) | (g_torch_hw_available ? 4u : 0u) | 8u;
    st.max_strength = 100u;
    st.level = on ? level : 0.0f;
    return st;
  };

  for (;;) {
    int fd = connect_unix_stream(kTorchSock);
    if (fd < 0) {
      usleep(400000);
      continue;
    }
    g_torch_log.log("Connected to %s", kTorchSock);

    TorchStatusWire init_st = build_status(0.0f, false);
    if (!write_all(fd, &init_st, sizeof init_st)) {
      close(fd);
      usleep(300000);
      continue;
    }

    TorchRequestWire req{};
    while (read_exact(fd, &req, sizeof req)) {
      if (req.magic != 0x52544449u) continue;
      bool want_on = (req.on == 1u) && std::isfinite(req.level) && req.level > 0.0f &&
                     !g_camera_streaming.load();
      float lv = want_on ? std::clamp(req.level, 0.01f, 1.0f) : 0.0f;
      set_hw_torch(lv);
      g_torch_log.log("Torch req: op=%u req_lv=%.2f applied=%.2f", req.on, req.level, g_torch_cur_level);
      TorchStatusWire rep = build_status(g_torch_cur_level, want_on && g_torch_cur_level > 0.0f);
      if (!write_all(fd, &rep, sizeof rep)) break;
    }

    set_hw_torch(0.0f);
    close(fd);
    usleep(300000);
  }
}

// ---------------------------------------------------------------------------
// 7. Microphone Input Bridge (AAudio INPUT <-> mic-pcm.fifo & mic-demand.fifo)
// ---------------------------------------------------------------------------

static void ensure_mic_fifos() {
  for (const char* p : {kMicPcmFifo, kMicDemandFifo}) {
    struct stat st {};
    if (lstat(p, &st) == 0 && !S_ISFIFO(st.st_mode)) unlink(p);
    mkfifo(p, 0600);
    chown(p, 0, 0);
    chmod(p, 0600);
  }
}

static void mic_thread_main() {
  pin_ecores();
  ensure_mic_fifos();
  g_mic_log.log("Microphone AAudio input bridge started");

  for (;;) {
    int demand_fd = open(kMicDemandFifo, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (demand_fd < 0) {
      g_mic_log.log("WARN cannot open %s: %s", kMicDemandFifo, strerror(errno));
      sleep(2);
      continue;
    }

    uint8_t drain_buf[4096];
    while (read(demand_fd, drain_buf, sizeof drain_buf) > 0) {}

    int pcm_fd = -1;
    AAudioStream* in_stream = nullptr;
    int64_t last_demand_ms = 0;
    int fade = 0;
    constexpr int kChunkFrames = 480;
    std::vector<int16_t> mono(kChunkFrames);
    std::vector<uint8_t> out_bytes((size_t)kChunkFrames * 4 * 5);  // up to 4x lead + chunk

    auto now_ms = []() -> int64_t {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    };

    auto stop_rec = [&]() {
      if (in_stream) {
        AAudioStream_requestStop(in_stream);
        AAudioStream_close(in_stream);
        in_stream = nullptr;
      }
      if (pcm_fd >= 0) {
        close(pcm_fd);
        pcm_fd = -1;
      }
      last_demand_ms = 0;
    };

    for (;;) {
      if (last_demand_ms == 0) {
        pollfd pfd{demand_fd, POLLIN, 0};
        int pr = poll(&pfd, 1, -1);
        if (pr < 0) {
          if (errno == EINTR) continue;
          break;
        }
      }

      ssize_t dr = 0;
      bool got_dem = false;
      while ((dr = read(demand_fd, drain_buf, sizeof drain_buf)) > 0) got_dem = true;
      int64_t cur_ms = now_ms();
      if (got_dem) last_demand_ms = cur_ms;

      if (last_demand_ms == 0 || cur_ms - last_demand_ms > 200) {
        if (in_stream) {
          stop_rec();
          g_mic_log.log("Microphone capture idle -> stopped");
        }
        continue;
      }

      if (!in_stream) {
        pcm_fd = open(kMicPcmFifo, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (pcm_fd < 0) {
          g_mic_log.log("ERR cannot open %s: %s", kMicPcmFifo, strerror(errno));
          last_demand_ms = 0;
          sleep(1);
          continue;
        }
        while (read(pcm_fd, drain_buf, sizeof drain_buf) > 0) {}
        fade = 0;

        AAudioStreamBuilder* b = nullptr;
        if (AAudio_createStreamBuilder(&b) == AAUDIO_OK && b) {
          AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
          AAudioStreamBuilder_setSampleRate(b, 48000);
          AAudioStreamBuilder_setChannelCount(b, 1);
          AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
          AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
          AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
          aaudio_result_t ar = AAudioStreamBuilder_openStream(b, &in_stream);
          AAudioStreamBuilder_delete(b);
          if (ar != AAUDIO_OK || !in_stream ||
              AAudioStream_requestStart(in_stream) != AAUDIO_OK) {
            g_mic_log.log("ERR AAudio input start failed (%s)", AAudio_convertResultToText(ar));
            if (in_stream) {
              AAudioStream_close(in_stream);
              in_stream = nullptr;
            }
            close(pcm_fd);
            pcm_fd = -1;
            last_demand_ms = 0;
            usleep(250000);
            continue;
          }
          g_mic_log.log("Microphone capture started (48000 Hz mono -> stereo PCM)");
        }
      }

      aaudio_result_t n = AAudioStream_read(in_stream, mono.data(), kChunkFrames, 10000000LL);
      if (n < 0) {
        g_mic_log.log("WARN AAudio input read failed: %s", AAudio_convertResultToText(n));
        stop_rec();
        usleep(200000);
        continue;
      }
      if (n == 0) {
        usleep(5000);
        continue;
      }

      const size_t lead_bytes = (fade == 0) ? ((size_t)kChunkFrames * 4 * 4) : 0;
      if (lead_bytes) memset(out_bytes.data(), 0, lead_bytes);
      for (int i = 0; i < n; ++i) {
        int v = mono[(size_t)i] / 8;
        if (fade + i < 48) v = v * (fade + i) / 48;
        size_t off = lead_bytes + (size_t)i * 4;
        out_bytes[off] = out_bytes[off + 2] = (uint8_t)(v & 0xff);
        out_bytes[off + 1] = out_bytes[off + 3] = (uint8_t)((v >> 8) & 0xff);
      }
      ssize_t w = write(pcm_fd, out_bytes.data(), lead_bytes + (size_t)n * 4);
      if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        stop_rec();
      } else {
        fade = std::min(48, fade + n);
      }
    }
    stop_rec();
    close(demand_fd);
    sleep(1);
  }
}

// ---------------------------------------------------------------------------
// 8. Location Services Bridge (location.conf + IP geolocation -> 'IDLC' over battery.sock)
// ---------------------------------------------------------------------------

static bool fetch_ip_geolocation(double* lat_out, double* lon_out) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo("ip-api.com", "80", &hints, &res) != 0 || !res) return false;

  int fd = socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    return false;
  }
  timeval tv{4, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

  bool ok = false;
  if (connect(fd, res->ai_addr, res->ai_addrlen) == 0) {
    const char req[] =
        "GET /csv/?fields=status,lat,lon HTTP/1.0\r\nHost: ip-api.com\r\nConnection: close\r\n\r\n";
    if (write_all(fd, req, sizeof(req) - 1)) {
      char buf[2048];
      ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_WAITALL);
      if (n <= 0) n = recv(fd, buf, sizeof(buf) - 1, 0);
      if (n > 0) {
        buf[n] = 0;
        const char* body = strstr(buf, "\r\n\r\n");
        body = body ? (body + 4) : buf;
        double la = 0.0, lo = 0.0;
        if (sscanf(body, "success,%lf,%lf", &la, &lo) == 2 &&
            std::isfinite(la) && std::isfinite(lo)) {
          *lat_out = la;
          *lon_out = lo;
          ok = true;
        }
      }
    }
  }
  close(fd);
  freeaddrinfo(res);
  return ok;
}

static void location_thread_main() {
  pin_ecores();
  g_loc_log.log("Location Services publisher started");

  int64_t last_ip_fetch_sec = -1000;
  for (;;) {
    LocationWire pkt{};
    pkt.magic = 0x434c4449u;  // 'IDLC'
    pkt.alt = NAN;
    pkt.h_acc = 65.0f;
    pkt.v_acc = -1.0f;
    pkt.speed = -1.0f;
    pkt.bearing = -1.0f;
    bool valid = false;

    // 1. Check /data/ios27/location.conf override first
    if (access(kLocUserConf, R_OK) == 0) {
      std::ifstream ifs(kLocUserConf);
      std::string line;
      double lat = 0.0, lon = 0.0;
      bool has_lat = false, has_lon = false;
      while (std::getline(ifs, line)) {
        line = trim_copy(line);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "LAT") { lat = atof(v.c_str()); has_lat = true; }
        else if (k == "LON") { lon = atof(v.c_str()); has_lon = true; }
        else if (k == "ALT") { pkt.alt = (float)atof(v.c_str()); }
        else if (k == "ACC") { pkt.h_acc = std::max(5.0f, (float)atof(v.c_str())); }
      }
      if (has_lat && has_lon) {
        pkt.lat = lat;
        pkt.lon = lon;
        valid = true;
      }
    }

    // 2. Otherwise query IP geolocation whenever Wi-Fi or Cellular is connected
    timespec now_mono{};
    clock_gettime(CLOCK_MONOTONIC, &now_mono);
    if (!valid && (now_mono.tv_sec - last_ip_fetch_sec >= 300 || !g_have_loc)) {
      bool net_online = false;
      {
        std::lock_guard<std::mutex> lk(g_net.mu);
        net_online = (g_net.wifi_assoc && g_net.wifi_ip_be != 0) || (g_net.cell_up && g_net.cell_ip_be != 0);
      }
      if (net_online) {
        last_ip_fetch_sec = now_mono.tv_sec;
        double la = 0.0, lo = 0.0;
        if (fetch_ip_geolocation(&la, &lo)) {
          pkt.lat = la;
          pkt.lon = lo;
          pkt.h_acc = 250.0f;
          valid = true;
          g_loc_log.log("Network geolocation fix acquired (acc=250m)");
        }
      }
    }

    if (valid) {
      timespec bt{};
      clock_gettime(CLOCK_BOOTTIME, &bt);
      pkt.boottime_ns = (int64_t)bt.tv_sec * 1000000000LL + bt.tv_nsec;
      {
        std::lock_guard<std::mutex> lk(g_loc_mu);
        g_latest_loc = pkt;
        g_have_loc = true;
      }
      send_battery_link_pkt(&pkt, sizeof pkt);
    }

    sleep(5);
  }
}

// ---------------------------------------------------------------------------
// 9. Native Camera2 NDK Bridge (Back, Ultrawide, Front <-> camera.sock)
// ---------------------------------------------------------------------------

struct CamSize {
  int w = 0;
  int h = 0;
};

static CamSize select_best_yuv_size(const ACameraMetadata* meta, int max_long, int max_short) {
  ACameraMetadata_const_entry entry{};
  if (ACameraMetadata_getConstEntry(meta, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &entry) != ACAMERA_OK) {
    return {};
  }
  CamSize best{};
  int64_t best_usable = 0;
  int64_t best_area = INT64_MAX;
  for (uint32_t i = 0; i + 3 < entry.count; i += 4) {
    int32_t fmt = entry.data.i32[i];
    int32_t w = entry.data.i32[i + 1];
    int32_t h = entry.data.i32[i + 2];
    int32_t is_input = entry.data.i32[i + 3];
    if (is_input != 0 || fmt != AIMAGE_FORMAT_YUV_420_888) continue;
    if (((w | h) & 1) != 0) continue;
    int64_t long_s = std::max(w, h);
    int64_t short_s = std::min(w, h);
    if (long_s > max_long || short_s > max_short) continue;
    int64_t area = (int64_t)w * h;
    int64_t usable = std::min(long_s, short_s * 4 / 3) * std::min(short_s, long_s * 3 / 4);
    if (usable > best_usable || (usable == best_usable && area < best_area)) {
      best = {w, h};
      best_usable = usable;
      best_area = area;
    }
  }
  return best;
}

static int dump_camera_capabilities(const char* out_path) {
  ACameraManager* mgr = ACameraManager_create();
  ACameraIdList* ids = nullptr;
  for (int i = 0; i < 25 && mgr; ++i) {
    if (ACameraManager_getCameraIdList(mgr, &ids) == ACAMERA_OK && ids && ids->numCameras > 0) {
      break;
    }
    if (ids) {
      ACameraManager_deleteCameraIdList(ids);
      ids = nullptr;
    }
    usleep(200000);
  }

  std::ostringstream js;
  js << "{\n";
  bool wrote_back = false, wrote_front = false, first_obj = true;

  auto emit_lens = [&](const char* key, int w, int h, float focal, float fnum,
                       double px_sz, bool has_af, bool has_focal, bool has_fnum, bool has_px) {
    if (!first_obj) js << ",\n";
    first_obj = false;
    js << "  \"" << key << "\": {\"width\":" << w << ",\"height\":" << h;
    if (has_focal) js << ",\"FocalLength\":" << focal;
    if (has_fnum) js << ",\"LensFNumber\":" << fnum;
    if (has_px) js << ",\"PixelSize\":" << px_sz;
    js << ",\"hasAutoFocus\":" << (has_af ? "true" : "false") << "}";
  };

  if (mgr && ids && ids->numCameras > 0) {
    for (int i = 0; i < ids->numCameras; ++i) {
      const char* id = ids->cameraIds[i];
      ACameraMetadata* meta = nullptr;
      if (ACameraManager_getCameraCharacteristics(mgr, id, &meta) != ACAMERA_OK || !meta) continue;
      ACameraMetadata_const_entry e{};
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_FACING, &e) != ACAMERA_OK || e.count < 1) {
        ACameraMetadata_free(meta);
        continue;
      }
      uint8_t facing = e.data.u8[0];
      if ((facing != ACAMERA_LENS_FACING_BACK && facing != ACAMERA_LENS_FACING_FRONT) ||
          (facing == ACAMERA_LENS_FACING_BACK && wrote_back) ||
          (facing == ACAMERA_LENS_FACING_FRONT && wrote_front)) {
        ACameraMetadata_free(meta);
        continue;
      }
      CamSize sz = select_best_yuv_size(meta, 1920, 1440);
      if (sz.w <= 0 || sz.h <= 0) sz = select_best_yuv_size(meta, 1920, 1080);
      if (sz.w <= 0 || sz.h <= 0) {
        ACameraMetadata_free(meta);
        continue;
      }

      float focal = 0.0f, fnum = 0.0f;
      double px_sz = 0.0;
      bool has_focal = false, has_fnum = false, has_px = false, has_af = false;
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &e) == ACAMERA_OK && e.count > 0) {
        focal = e.data.f[0];
        has_focal = true;
      }
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_INFO_AVAILABLE_APERTURES, &e) == ACAMERA_OK && e.count > 0) {
        fnum = e.data.f[0];
        has_fnum = true;
      }
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &e) == ACAMERA_OK && e.count > 0) {
        has_af = (e.data.f[0] > 0.0f);
      }
      ACameraMetadata_const_entry phys{}, pix{};
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, &phys) == ACAMERA_OK &&
          ACameraMetadata_getConstEntry(meta, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, &pix) == ACAMERA_OK &&
          phys.count > 0 && pix.count > 0 && pix.data.i32[0] > 0) {
        px_sz = 1000.0 * (double)phys.data.f[0] / (double)pix.data.i32[0];
        has_px = true;
      }

      if (facing == ACAMERA_LENS_FACING_BACK) {
        wrote_back = true;
        emit_lens("Back Camera", sz.w, sz.h, focal, fnum, px_sz, has_af, has_focal, has_fnum, has_px);
        if (ACameraMetadata_getConstEntry(meta, ACAMERA_CONTROL_ZOOM_RATIO_RANGE, &e) == ACAMERA_OK &&
            e.count >= 2 && e.data.f[0] > 0.0f && e.data.f[0] < 0.95f) {
          emit_lens("Back Ultra Wide Camera", sz.w, sz.h, has_focal ? (focal * e.data.f[0]) : 1.9f,
                    2.2f, px_sz, false, true, true, has_px);
        }
      } else {
        wrote_front = true;
        emit_lens("Front Camera", sz.w, sz.h, focal, fnum, px_sz, has_af, has_focal, has_fnum, has_px);
      }
      ACameraMetadata_free(meta);
    }
  }
  if (ids) ACameraManager_deleteCameraIdList(ids);
  if (mgr) ACameraManager_delete(mgr);

  if (first_obj) {
    // Safe fallback if cameraserver is still starting up
    emit_lens("Back Camera", 1440, 1080, 6.8f, 1.6f, 0.0, true, true, true, false);
    emit_lens("Back Ultra Wide Camera", 1440, 1080, 1.9f, 2.2f, 0.0, false, true, true, false);
    emit_lens("Front Camera", 1440, 1080, 3.5f, 2.0f, 0.0, false, true, true, false);
  }
  js << "\n}\n";
  std::string out = js.str();
  write_atomic_bytes(out_path, out.data(), out.size());
  chmod(out_path, 0644);
  g_cam_log.log("Wrote camera capabilities JSON to %s (%zu bytes)", out_path, out.size());
  return 0;
}

static void pack_yuv420_to_nv12(const uint8_t* y_ptr, int32_t y_row, int32_t y_pix,
                                 const uint8_t* u_ptr, int32_t u_row, int32_t u_pix,
                                 const uint8_t* v_ptr, int32_t v_row, int32_t v_pix,
                                 int w, int h, int rot, uint8_t* dst) {
  int out_w = (rot == 90 || rot == 270) ? h : w;
  int out_h = (rot == 90 || rot == 270) ? w : h;

  // Plane Y
  if (rot == 0 && y_pix == 1) {
    if (y_row == w) {
      memcpy(dst, y_ptr, (size_t)w * h);
    } else {
      for (int y = 0; y < h; ++y) memcpy(dst + (size_t)y * out_w, y_ptr + (size_t)y * y_row, (size_t)w);
    }
  } else {
    for (int sy = 0; sy < h; ++sy) {
      for (int sx = 0; sx < w; ++sx) {
        int dx = sx, dy = sy;
        if (rot == 90) { dx = h - 1 - sy; dy = sx; }
        else if (rot == 180) { dx = w - 1 - sx; dy = h - 1 - sy; }
        else if (rot == 270) { dx = sy; dy = w - 1 - sx; }
        dst[(size_t)dy * out_w + dx] = y_ptr[(size_t)sy * y_row + (size_t)sx * y_pix];
      }
    }
  }

  // Interleaved UV (NV12)
  uint8_t* uv = dst + (size_t)out_w * out_h;
  int hw = w / 2, hh = h / 2;
  int out_hw = out_w / 2;
  for (int sy = 0; sy < hh; ++sy) {
    for (int sx = 0; sx < hw; ++sx) {
      int dx = sx, dy = sy;
      if (rot == 90) { dx = hh - 1 - sy; dy = sx; }
      else if (rot == 180) { dx = hw - 1 - sx; dy = hh - 1 - sy; }
      else if (rot == 270) { dx = sy; dy = hw - 1 - sx; }
      uint8_t uval = u_ptr[(size_t)sy * u_row + (size_t)sx * u_pix];
      uint8_t vval = v_ptr[(size_t)sy * v_row + (size_t)sx * v_pix];
      size_t off = ((size_t)dy * out_hw + dx) * 2;
      uv[off] = uval;
      uv[off + 1] = vval;
    }
  }
}

struct ActiveCameraStream {
  int fd = -1;
  int width = 0;
  int height = 0;
  int rot = 0;
  int out_w = 0;
  int out_h = 0;
  std::atomic<bool> dead{false};
  std::atomic<bool> sending{false};
  std::atomic<int> pending_stills{0};
  std::mutex send_mu;
  std::vector<uint8_t> pkt;
};

static void on_cam_image_avail(void* ctx, AImageReader* reader) {
  auto* st = static_cast<ActiveCameraStream*>(ctx);
  if (!st || st->dead.load()) return;

  AImage* img = nullptr;
  if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;
  if (st->sending.exchange(true)) {
    AImage_delete(img);
    return;
  }

  int64_t ts_ns = 0;
  AImage_getTimestamp(img, &ts_ns);
  uint8_t *y_p = nullptr, *u_p = nullptr, *v_p = nullptr;
  int y_len = 0, u_len = 0, v_len = 0;
  int32_t y_row = 0, u_row = 0, v_row = 0;
  int32_t y_pix = 1, u_pix = 1, v_pix = 1;

  bool planes_ok =
      (AImage_getPlaneData(img, 0, &y_p, &y_len) == AMEDIA_OK) &&
      (AImage_getPlaneData(img, 1, &u_p, &u_len) == AMEDIA_OK) &&
      (AImage_getPlaneData(img, 2, &v_p, &v_len) == AMEDIA_OK) &&
      (AImage_getPlaneRowStride(img, 0, &y_row) == AMEDIA_OK) &&
      (AImage_getPlaneRowStride(img, 1, &u_row) == AMEDIA_OK) &&
      (AImage_getPlaneRowStride(img, 2, &v_row) == AMEDIA_OK) &&
      (AImage_getPlanePixelStride(img, 0, &y_pix) == AMEDIA_OK) &&
      (AImage_getPlanePixelStride(img, 1, &u_pix) == AMEDIA_OK) &&
      (AImage_getPlanePixelStride(img, 2, &v_pix) == AMEDIA_OK);

  if (planes_ok) {
    uint8_t tag = 0;
    int old = st->pending_stills.load();
    while (old > 0 && !st->pending_stills.compare_exchange_weak(old, old - 1)) {}
    if (old > 0) tag = 1;

    std::lock_guard<std::mutex> lk(st->send_mu);
    st->pkt[0] = tag;
    memcpy(&st->pkt[1], &ts_ns, 8);
    pack_yuv420_to_nv12(y_p, y_row, y_pix, u_p, u_row, u_pix, v_p, v_row, v_pix,
                        st->width, st->height, st->rot, st->pkt.data() + 9);
    AImage_delete(img);
    if (!write_all(st->fd, st->pkt.data(), st->pkt.size())) {
      st->dead.store(true);
    }
  } else {
    AImage_delete(img);
  }
  st->sending.store(false);
}

static void handle_camera_client(int cfd) {
  uint8_t mode = 0;
  timeval tv{5, 0};
  setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (recv(cfd, &mode, 1, MSG_WAITALL) != 1 || (mode != 5 && mode != 6 && mode != 7)) {
    close(cfd);
    return;
  }
  timeval tv_none{0, 0};
  setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv_none, sizeof tv_none);

  bool want_front = (mode == 7);
  bool want_wide = (mode == 6);
  g_camera_streaming.store(true);
  set_hw_torch(0.0f);
  g_cam_log.log("Guest opened camera stream mode=%d", (int)mode);

  ACameraManager* mgr = ACameraManager_create();
  ACameraIdList* ids = nullptr;
  std::string chosen_id;
  CamSize chosen_sz{};
  int rot = 0;
  float min_zoom = 1.0f;

  if (mgr && ACameraManager_getCameraIdList(mgr, &ids) == ACAMERA_OK && ids) {
    for (int i = 0; i < ids->numCameras; ++i) {
      ACameraMetadata* meta = nullptr;
      if (ACameraManager_getCameraCharacteristics(mgr, ids->cameraIds[i], &meta) != ACAMERA_OK || !meta) continue;
      ACameraMetadata_const_entry e{};
      if (ACameraMetadata_getConstEntry(meta, ACAMERA_LENS_FACING, &e) == ACAMERA_OK && e.count > 0) {
        bool is_front = (e.data.u8[0] == ACAMERA_LENS_FACING_FRONT);
        if (is_front == want_front) {
          CamSize sz = select_best_yuv_size(meta, 1920, 1440);
          if (sz.w <= 0) sz = select_best_yuv_size(meta, 1920, 1080);
          if (sz.w > 0 && sz.h > 0) {
            if (want_wide) {
              ACameraMetadata_const_entry ze{};
              if (ACameraMetadata_getConstEntry(meta, ACAMERA_CONTROL_ZOOM_RATIO_RANGE, &ze) == ACAMERA_OK &&
                  ze.count >= 2 && ze.data.f[0] > 0.0f && ze.data.f[0] < 0.95f) {
                min_zoom = ze.data.f[0];
              } else {
                ACameraMetadata_free(meta);
                continue;
              }
            }
            chosen_id = ids->cameraIds[i];
            chosen_sz = sz;
            ACameraMetadata_const_entry oe{};
            if (ACameraMetadata_getConstEntry(meta, ACAMERA_SENSOR_ORIENTATION, &oe) == ACAMERA_OK && oe.count > 0) {
              rot = (oe.data.i32[0] + 270) % 360;
            }
            ACameraMetadata_free(meta);
            break;
          }
        }
      }
      ACameraMetadata_free(meta);
    }
  }
  if (ids) ACameraManager_deleteCameraIdList(ids);

  if (chosen_id.empty()) {
    g_cam_log.log("ERR no matching NDK Camera2 device for mode=%d", (int)mode);
    if (mgr) ACameraManager_delete(mgr);
    close(cfd);
    g_camera_streaming.store(false);
    return;
  }

  ActiveCameraStream st;
  st.fd = cfd;
  st.width = chosen_sz.w;
  st.height = chosen_sz.h;
  st.rot = rot;
  bool swap = (rot == 90 || rot == 270);
  st.out_w = swap ? chosen_sz.h : chosen_sz.w;
  st.out_h = swap ? chosen_sz.w : chosen_sz.h;
  st.pkt.resize(9 + (size_t)st.out_w * st.out_h * 3 / 2);

  AImageReader* reader = nullptr;
  ANativeWindow* win = nullptr;
  ACameraDevice* dev = nullptr;
  ACaptureSessionOutputContainer* outputs = nullptr;
  ACaptureSessionOutput* out = nullptr;
  ACameraCaptureSession* session = nullptr;
  ACaptureRequest* req = nullptr;
  ACameraOutputTarget* target = nullptr;

  if (AImageReader_new(chosen_sz.w, chosen_sz.h, AIMAGE_FORMAT_YUV_420_888, 4, &reader) == AMEDIA_OK &&
      reader && AImageReader_getWindow(reader, &win) == AMEDIA_OK && win) {
    AImageReader_ImageListener il{&st, on_cam_image_avail};
    AImageReader_setImageListener(reader, &il);

    ACameraDevice_StateCallbacks dev_cb{
        &st,
        [](void* c, ACameraDevice*) { static_cast<ActiveCameraStream*>(c)->dead.store(true); },
        [](void* c, ACameraDevice*, int err) {
          g_cam_log.log("WARN ACameraDevice error %d", err);
          static_cast<ActiveCameraStream*>(c)->dead.store(true);
        },
    };
    if (ACameraManager_openCamera(mgr, chosen_id.c_str(), &dev_cb, &dev) == ACAMERA_OK && dev) {
      if (ACaptureSessionOutputContainer_create(&outputs) == ACAMERA_OK &&
          ACaptureSessionOutput_create(win, &out) == ACAMERA_OK &&
          ACaptureSessionOutputContainer_add(outputs, out) == ACAMERA_OK) {
        ACameraCaptureSession_stateCallbacks sess_cb{
            &st,
            [](void* c, ACameraCaptureSession*) { static_cast<ActiveCameraStream*>(c)->dead.store(true); },
            [](void*, ACameraCaptureSession*) {},
            [](void*, ACameraCaptureSession*) {},
        };
        if (ACameraDevice_createCaptureSession(dev, outputs, &sess_cb, &session) == ACAMERA_OK && session &&
            ACameraDevice_createCaptureRequest(dev, TEMPLATE_PREVIEW, &req) == ACAMERA_OK && req) {
          if (want_wide && min_zoom < 0.95f) {
            ACaptureRequest_setEntry_float(req, ACAMERA_CONTROL_ZOOM_RATIO, 1, &min_zoom);
          }
          if (ACameraOutputTarget_create(win, &target) == ACAMERA_OK && target &&
              ACaptureRequest_addTarget(req, target) == ACAMERA_OK) {
            int32_t dim_hdr[4] = {st.out_w, st.out_h, st.out_w, st.out_h};
            if (write_all(cfd, dim_hdr, sizeof dim_hdr)) {
              int seq_id = 0;
              if (ACameraCaptureSession_setRepeatingRequest(session, nullptr, 1, &req, &seq_id) == ACAMERA_OK) {
                g_cam_log.log("Camera2 %s streaming %dx%d (out %dx%d rot=%d zoom=%.2f)",
                              chosen_id.c_str(), chosen_sz.w, chosen_sz.h, st.out_w, st.out_h, rot, min_zoom);
                while (!st.dead.load()) {
                  pollfd pfd{cfd, POLLIN, 0};
                  int pr = poll(&pfd, 1, 200);
                  if (pr > 0) {
                    uint8_t cmd_b = 0;
                    ssize_t r = recv(cfd, &cmd_b, 1, MSG_DONTWAIT);
                    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                      st.dead.store(true);
                      break;
                    }
                    if (r == 1 && cmd_b == 1) {
                      st.pending_stills.fetch_add(1);
                    }
                  } else if (pr < 0 && errno != EINTR) {
                    break;
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  st.dead.store(true);
  if (session) {
    ACameraCaptureSession_stopRepeating(session);
    ACameraCaptureSession_close(session);
  }
  if (target) ACameraOutputTarget_free(target);
  if (req) ACaptureRequest_free(req);
  if (out) ACaptureSessionOutput_free(out);
  if (outputs) ACaptureSessionOutputContainer_free(outputs);
  if (dev) ACameraDevice_close(dev);
  if (reader) AImageReader_delete(reader);
  if (mgr) ACameraManager_delete(mgr);
  close(cfd);
  g_camera_streaming.store(false);
  g_cam_log.log("Camera stream closed (mode=%d)", (int)mode);
}

static void camera_thread_main() {
  pin_pcores();
  unlink(kCamSock);
  int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (ls < 0) {
    g_cam_log.log("ERR camera socket failed: %s", strerror(errno));
    return;
  }
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", kCamSock);
  if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 4) != 0) {
    g_cam_log.log("ERR bind/listen %s failed: %s", kCamSock, strerror(errno));
    close(ls);
    return;
  }
  chown(kCamSock, 0, 0);
  chmod(kCamSock, 0600);
  g_cam_log.log("Camera2 NDK server listening on %s", kCamSock);

  for (;;) {
    int c = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) {
      if (errno == EINTR) continue;
      break;
    }
    std::thread([c]() { handle_camera_client(c); }).detach();
  }
  close(ls);
}

// ---------------------------------------------------------------------------
// Entry Point
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
  if (argc >= 3 && strcmp(argv[1], "--dump-camera-caps") == 0) {
    return dump_camera_capabilities(argv[2]);
  }

  umask(0022);
  mkdir_p(kBaseDir, 0775);
  mkdir_p(kLogsDir, 0755);
  mkdir_p(kWpaCtrlDir, 0777);
  chown(kWpaCtrlDir, 1010, 1010);
  chmod(kWpaCtrlDir, 0777);
  ensure_mic_fifos();
  acquire_dns_publisher_lock();

  write_text_file("/proc/self/oom_score_adj", "-900\n");
  write_text_file("/proc/self/timerslack_ns", "50000\n");

  spawn_framework_stub_server();
  init_binder_runtime();

  std::thread(battery_thread_main).detach();
  std::thread(volume_thread_main).detach();
  std::thread(audio_thread_main).detach();
  std::thread(netlink_wifi_thread_main).detach();
  std::thread(wifi_thread_main).detach();
  std::thread(cellular_thread_main).detach();
  std::thread(torch_thread_main).detach();
  std::thread(mic_thread_main).detach();
  std::thread(location_thread_main).detach();
  std::thread(camera_thread_main).detach();

  for (;;) pause();
  return 0;
}
