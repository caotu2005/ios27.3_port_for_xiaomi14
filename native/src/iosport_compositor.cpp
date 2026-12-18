// Native Bare-Init Display & Input Compositor for iOSPort (Xiaomi 14 / houji)
// Connects directly to SurfaceFlinger via libgui/ASurfaceControl and Linux /dev/input/event*,
// bypassing Zygote and all Android UI frameworks.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/surface_control.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "apple_logo_mask.h"

static void kmsg_log(const char* level, const char* fmt, va_list ap) {
  int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  char msg[512];
  vsnprintf(msg, sizeof msg, fmt, ap);
  char line[600];
  int pri = (level && level[0]) ? 3 : 6;
  int n = snprintf(line, sizeof line, "<%d>iosport-compositor%s: %s\n", pri, level, msg);
  if (n > 0) write(fd, line, (size_t)std::min<int>(n, (int)sizeof line - 1));
  close(fd);
}

static void append_comp_log(const char* level, const char* fmt, va_list ap) {
  FILE* lf = fopen("/data/ios27/logs/compositor.log", "a");
  if (!lf) return;
  fprintf(lf, "[compositor%s] ", level);
  vfprintf(lf, fmt, ap);
  fprintf(lf, "\n");
  fclose(lf);
}

static void comp_log(const char* level, int prio, const char* fmt, ...) {
  va_list ap1, ap2, ap3, ap4;
  va_start(ap1, fmt);
  va_copy(ap2, ap1);
  va_copy(ap3, ap1);
  va_copy(ap4, ap1);
  fprintf(stderr, "[compositor%s] ", level);
  vfprintf(stderr, fmt, ap1);
  fprintf(stderr, "\n");
  fflush(stderr);
  __android_log_vprint(prio, "iOSPort", fmt, ap2);
  append_comp_log(level, fmt, ap3);
  kmsg_log(level, fmt, ap4);
  va_end(ap4);
  va_end(ap3);
  va_end(ap2);
  va_end(ap1);
}

#define LOGI(...) comp_log("", ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGE(...) comp_log(" ERR", ANDROID_LOG_ERROR, __VA_ARGS__)

// --- DisplayLink wire protocol (from iDroid kernel/display_link.h) ---
#define IDROID_DISPLAY_LINK_NAME "idroid-display"
enum {
  kDisplayBuffer = 0x46424449,    // 'IDBF'
  kDisplayFrame = 0x52464449,     // 'IDFR'
  kDisplayReleased = 0x4c524449,  // 'IDRL'
  kDisplayShowing = 0x48534449,   // 'IDSH'
  kDisplayRefresh = 0x52524449,   // 'IDRR'
};
enum {
  kDisplayAcquireFence = 1u << 0,
  kDisplayReleaseFences = 1u << 1,
  kDisplayReleaseFence = 1u << 0,
  kDisplayVersion = 1,
};
struct DisplayPacket {
  uint32_t magic;
  uint32_t a, b, c, d;
};

// --- PanelLink wire protocol (from iDroid kernel/hostlink.h) ---
static constexpr uint32_t kFrameMagic = 0x42464449;       // 'IDFB'
static constexpr uint32_t kPowerMagic = 0x57504449;       // 'IDPW'
static constexpr uint32_t kCursorImageMagic = 0x42434449; // 'IDCB'
static constexpr uint32_t kCursorPosMagic = 0x50434449;   // 'IDCP'
static constexpr uint32_t kTouchMagic = 0x43544449;       // 'IDTC'
static constexpr uint32_t kKeyMagic = 0x594b4449;         // 'IDKY'
static constexpr uint32_t kTimeMagic = 0x4d544449;        // 'IDTM'
static constexpr uint32_t kNoPicturesMagic = 0x504e4449;  // 'IDNP'
static constexpr uint32_t kSensorRateMagic = 0x52534449;  // 'IDSR'

static void send_no_pictures(uint32_t enable);

static constexpr uint32_t kPanelW = 1200;
static constexpr uint32_t kPanelH = 2670;
static constexpr const char* kProgressPath = "/data/ios27/progress.txt";
static constexpr const char* kPanelSocketPath = "/data/ios27/panel.sock";
static constexpr const char* kIslandOffsetPath = "/data/ios27/island_offset";

static int g_island_offset = 6;
static std::atomic<int> g_active_guest_h{2676};
static std::atomic<int> g_active_crop_top{6};
static std::atomic<bool> g_panel_power_on{true};
static std::atomic<uint64_t> g_last_power_off_ns{0};
static std::atomic<uint64_t> g_last_wake_pulse_ns{0};

static uint64_t mono_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static std::vector<uint8_t> g_logo_alpha;
static int g_last_drawn_quant = -999;
static float g_disp_pct = -1.0f;

static void init_apple_logo() {
  g_logo_alpha.clear();
  g_logo_alpha.reserve((size_t)kAppleLogoW * kAppleLogoH);
  for (size_t i = 0; i + 1 < kAppleLogoRleSize; i += 2) {
    uint8_t cnt = kAppleLogoRle[i];
    uint8_t val = kAppleLogoRle[i + 1];
    g_logo_alpha.insert(g_logo_alpha.end(), cnt, val);
  }
}

// --- Display power & brightness state (SurfaceComposerClient + sysfs fallback) ---
struct AndroidDisplayBrightness {
  const void* vptr;
  float sdrWhitePoint;
  float sdrWhitePointNits;
  float displayBrightness;
  float displayBrightnessNits;
};

static void* g_disp_tok_ptr = nullptr;
static void (*g_set_power_mode)(const void*, int) = nullptr;
static void (*g_set_disp_brightness)(const void*, const void*) = nullptr;
static const void* g_disp_brightness_vptr = nullptr;

// --- Sysfs backlight/OLED sleep control ---
static std::string g_bl_path;
static int g_bl_max = 255;
static int g_bl_saved = 200;
static std::mutex g_bl_lock;

static void init_island_offset() {
  FILE* f = fopen(kIslandOffsetPath, "r");
  if (f) {
    int v = 6;
    if (fscanf(f, "%d", &v) == 1) {
      g_island_offset = std::clamp(v, 0, 120);
    }
    fclose(f);
  }
  LOGI("Dynamic Island vertical crop offset: %d px", g_island_offset);
}

static int read_int_sysfs(const std::string& p, int fallback) {
  FILE* f = fopen(p.c_str(), "r");
  if (!f) return fallback;
  int v = fallback;
  if (fscanf(f, "%d", &v) != 1) v = fallback;
  fclose(f);
  return v;
}

static void write_int_sysfs(const std::string& p, int v) {
  int fd = open(p.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  char buf[32];
  int n = snprintf(buf, sizeof buf, "%d\n", v);
  if (n > 0) write(fd, buf, (size_t)n);
  close(fd);
}

static void init_backlight() {
  DIR* d = opendir("/sys/class/backlight");
  if (d) {
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
      if (ent->d_name[0] == '.') continue;
      std::string dir = std::string("/sys/class/backlight/") + ent->d_name;
      std::string bp = dir + "/brightness";
      if (access(bp.c_str(), F_OK) == 0) {
        g_bl_path = bp;
        g_bl_max = std::max(1, read_int_sysfs(dir + "/max_brightness", 255));
        int cur = read_int_sysfs(g_bl_path, g_bl_max / 2);
        g_bl_saved = cur > 0 ? cur : std::max(1, g_bl_max / 2);
        break;
      }
    }
    closedir(d);
  }
  if (g_bl_path.empty() && access("/sys/class/leds/lcd-backlight/brightness", F_OK) == 0) {
    g_bl_path = "/sys/class/leds/lcd-backlight/brightness";
    g_bl_max = std::max(1, read_int_sysfs("/sys/class/leds/lcd-backlight/max_brightness", 255));
    int cur = read_int_sysfs(g_bl_path, g_bl_max / 2);
    g_bl_saved = cur > 0 ? cur : std::max(1, g_bl_max / 2);
  }
  if (!g_bl_path.empty()) {
    LOGI("Backlight control: %s (max=%d, cur=%d)", g_bl_path.c_str(), g_bl_max, g_bl_saved);
  }
}

static ASurfaceControl* g_black_sc = nullptr;
static AHardwareBuffer* g_black_buf = nullptr;

static void set_black_blank_visible(bool visible) {
  if (!g_black_sc || !g_black_buf) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  ASurfaceTransaction_setZOrder(t, g_black_sc, 100);
  ASurfaceTransaction_setVisibility(
      t, g_black_sc,
      visible ? ASURFACE_TRANSACTION_VISIBILITY_SHOW : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

static void apply_power_brightness(uint32_t power, uint32_t bright16) {
  std::lock_guard<std::mutex> lk(g_bl_lock);
  if (power == 0) {
    g_last_power_off_ns.store(mono_ns(), std::memory_order_relaxed);
    set_black_blank_visible(true);
    if (!g_bl_path.empty()) {
      int cur = read_int_sysfs(g_bl_path, 0);
      if (cur > 0) g_bl_saved = cur;
      write_int_sysfs(g_bl_path, 0);
    }
    if (g_panel_power_on.exchange(false)) {
      if (g_set_power_mode && g_disp_tok_ptr) {
        g_set_power_mode(&g_disp_tok_ptr, 0 /* HWC_POWER_MODE_OFF */);
      }
      LOGI("Panel power OFF (AMOLED pitch-black + HWC_POWER_MODE_OFF)");
    }
  } else {
    bool was_off = !g_panel_power_on.exchange(true);
    if (was_off) {
      if (g_set_power_mode && g_disp_tok_ptr) {
        g_set_power_mode(&g_disp_tok_ptr, 2 /* HWC_POWER_MODE_NORMAL */);
      }
      LOGI("Panel power ON (HWC_POWER_MODE_NORMAL)");
    }
    set_black_blank_visible(false);
    float hw_frac;
    if (bright16 > 0) {
      float slider = std::clamp((float)(bright16 - 1) / 65536.0f, 0.0f, 1.0f);
      // Perceptual gamma 2.2 curve capped to 0.50 SDR ceiling (2048/4095 ~ 1000 nits),
      // avoiding 2049..4095 3000-nit sunlight HBM; 50% slider -> ~465/4095 (~225 nits indoor).
      hw_frac = 0.006f + 0.494f * powf(slider, 2.2f);
    } else {
      hw_frac = std::clamp((float)g_bl_saved / (float)std::max(1, g_bl_max), 0.01f, 0.50f);
    }
    if (g_set_disp_brightness && g_disp_brightness_vptr && g_disp_tok_ptr) {
      AndroidDisplayBrightness db{g_disp_brightness_vptr, hw_frac, -1.0f, hw_frac, -1.0f};
      g_set_disp_brightness(&g_disp_tok_ptr, &db);
    }
    if (!g_bl_path.empty()) {
      int val = std::max(1, (int)lroundf(hw_frac * (float)g_bl_max));
      g_bl_saved = val;
      write_int_sysfs(g_bl_path, val);
    }
  }
}

// --- ABI wrapper to create a top-level SurfaceControl via libgui.so ---
struct SpRet {
  void* ptr = nullptr;
  ~SpRet() {}  // non-trivial so ARM64 AAPCS64 passes &ret in x8
};

struct VecRet {
  uint64_t* begin = nullptr;
  uint64_t* end = nullptr;
  uint64_t* cap = nullptr;
  ~VecRet() {}
};

static void start_binder_pool() {
  void* libbinder = dlopen("/system/lib64/libbinder.so", RTLD_NOW);
  if (!libbinder) {
    LOGE("dlopen libbinder.so failed: %s", dlerror());
    return;
  }
  using SelfFn = SpRet (*)();
  auto self_fn = (SelfFn)dlsym(libbinder, "_ZN7android12ProcessState4selfEv");
  auto start_fn = (void (*)(void*))dlsym(libbinder, "_ZN7android12ProcessState15startThreadPoolEv");
  if (!self_fn || !start_fn) {
    LOGE("Missing libbinder ProcessState symbols");
    return;
  }
  SpRet ps = self_fn();
  if (ps.ptr) {
    start_fn(ps.ptr);
    // Keep ProcessState referenced for process lifetime; intentional leak avoids RefBase dtor mismatch
    ps.ptr = nullptr;
    LOGI("Started Binder ProcessState thread pool");
  }
}

static void (*g_set_buf_with_release)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int,
                                      void*, ASurfaceTransaction_OnBufferRelease) = nullptr;
static void (*g_set_frame_rate_strategy)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t) = nullptr;

static ASurfaceControl* create_root_surface_control() {
  void* libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW);
  void* libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW);
  void* libcpp = dlopen("/system/lib64/libc++.so", RTLD_NOW);
  if (!libgui || !libutils) {
    LOGE("dlopen libgui/libutils failed: %s", dlerror());
    return nullptr;
  }

  auto znwm = (void* (*)(size_t))dlsym(libcpp ? libcpp : RTLD_DEFAULT, "_Znwm");
  auto scc_ctor = (void (*)(void*))dlsym(libgui, "_ZN7android21SurfaceComposerClientC1Ev");
  auto str8_ctor = (void (*)(void*, const char*))dlsym(libutils, "_ZN7android7String8C1EPKc");
  auto str8_dtor = (void (*)(void*))dlsym(libutils, "_ZN7android7String8D1Ev");
  auto meta_ctor = (void (*)(void*))dlsym(libgui, "_ZN7android3gui13LayerMetadataC1Ev");
  auto inc_strong = (void (*)(const void*, const void*))dlsym(libutils, "_ZNK7android7RefBase9incStrongEPKv");

  using CreateSurfaceFn = SpRet (*)(void*, const void*, uint32_t, uint32_t, int32_t, uint32_t,
                                    const void*, void*, uint32_t*);
  auto create_surface = (CreateSurfaceFn)dlsym(
      libgui,
      "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEENS_3gui13LayerMetadataEPj");

  using GetDispIdsFn = VecRet (*)();
  using GetDispTokFn = SpRet (*)(uint64_t);
  using SetPowerFn = void (*)(const void*, int);
  using SetBrightFn = void (*)(const void*, const void*);
  using TxCtorFn = void (*)(void*);
  using TxSetDispLsFn = void* (*)(void*, const void*, uint32_t);
  using TxSetLsFn = void* (*)(void*, const void*, uint32_t);
  using TxSetLayerFn = void* (*)(void*, const void*, int32_t);
  using TxShowFn = void* (*)(void*, const void*);
  using TxApplyFn = int32_t (*)(void*, bool, bool);

  auto get_disp_ids = (GetDispIdsFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient21getPhysicalDisplayIdsEv");
  auto get_disp_tok = (GetDispTokFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient23getPhysicalDisplayTokenENS_17PhysicalDisplayIdE");
  auto set_power_mode = (SetPowerFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient19setDisplayPowerModeERKNS_2spINS_7IBinderEEEi");
  g_set_power_mode = set_power_mode;
  g_set_disp_brightness = (SetBrightFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient20setDisplayBrightnessERKNS_2spINS_7IBinderEEERKNS_3gui17DisplayBrightnessE");
  const void* db_vtable = dlsym(libgui, "_ZTVN7android3gui17DisplayBrightnessE");
  if (db_vtable) {
    g_disp_brightness_vptr = reinterpret_cast<const uint8_t*>(db_vtable) + 16;
  }
  LOGI("Display HAL bindings: power=%d bright=%d vptr=%d",
       g_set_power_mode != nullptr, g_set_disp_brightness != nullptr, g_disp_brightness_vptr != nullptr);
  auto tx_ctor = (TxCtorFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11TransactionC1Ev");
  auto tx_set_disp_ls = (TxSetDispLsFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11Transaction20setDisplayLayerStackERKNS_2spINS_7IBinderEEENS_2ui10LayerStackE");
  auto tx_set_ls = (TxSetLsFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11Transaction13setLayerStackERKNS_2spINS_14SurfaceControlEEENS_2ui10LayerStackE");
  auto tx_set_layer = (TxSetLayerFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi");
  auto tx_show = (TxShowFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2spINS_14SurfaceControlEEE");
  auto tx_apply = (TxApplyFn)dlsym(
      libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEbb");

  if (!znwm || !scc_ctor || !str8_ctor || !str8_dtor || !meta_ctor || !inc_strong || !create_surface) {
    LOGE("Missing libgui/libutils symbols");
    return nullptr;
  }

  // Verified from libbootanimation.so: sizeof(SurfaceComposerClient) == 0xe0 (224 bytes)
  void* scc = nullptr;
  for (int attempt = 0; attempt < 120; ++attempt) {
    void* mem = znwm(0xe0);
    memset(mem, 0, 0xe0);
    scc_ctor(mem);
    inc_strong(mem, &scc);
    scc = mem;

    alignas(16) uint8_t name_buf[64] = {};
    str8_ctor(name_buf, "iOSPort");

    alignas(16) uint8_t meta_buf[128] = {};
    meta_ctor(meta_buf);

    void* null_parent_ibinder = nullptr;
    // Try eFXSurfaceContainer (0x80000), then eFXSurfaceBufferState (0x40000), then opaque legacy (0x400)
    SpRet sc = create_surface(scc, name_buf, 0, 0, 0, 0x80000 /* eFXSurfaceContainer */,
                              &null_parent_ibinder, meta_buf, nullptr);
    if (!sc.ptr) {
      sc = create_surface(scc, name_buf, 0, 0, 0, 0x40000 /* eFXSurfaceBufferState */,
                          &null_parent_ibinder, meta_buf, nullptr);
    }
    if (!sc.ptr) {
      sc = create_surface(scc, name_buf, kPanelW, kPanelH, 4 /* RGBX_8888 */, 0x400 /* eOpaque */,
                          &null_parent_ibinder, meta_buf, nullptr);
    }
    str8_dtor(name_buf);

    if (sc.ptr) {
      // Hold an extra strong ref so root ASurfaceControl never drops
      inc_strong(sc.ptr, &scc);

      SpRet disp_tok{};
      size_t disp_count = 0;
      if (get_disp_ids && get_disp_tok) {
        VecRet ids = get_disp_ids();
        if (ids.begin && ids.end && ids.end > ids.begin) {
          disp_count = (size_t)(ids.end - ids.begin);
          disp_tok = get_disp_tok(ids.begin[0]);
          if (disp_tok.ptr) {
            // Keep strong reference alive for process lifetime (never decStrong g_disp_tok_ptr)
            inc_strong(disp_tok.ptr, &scc);
            g_disp_tok_ptr = disp_tok.ptr;
            if (set_power_mode) {
              set_power_mode(&g_disp_tok_ptr, 2 /* POWER_MODE_NORMAL */);
            }
          }
        }
      }

      int32_t tx_rc = -999;
      if (tx_ctor && tx_set_ls && tx_set_layer && tx_show && tx_apply) {
        void* tx = znwm(0x200);
        memset(tx, 0, 0x200);
        tx_ctor(tx);
        if (disp_tok.ptr && tx_set_disp_ls) {
          tx_set_disp_ls(tx, &disp_tok.ptr, 0);
        }
        tx_set_ls(tx, &sc.ptr, 0);
        tx_set_layer(tx, &sc.ptr, 0x40000000);
        tx_show(tx, &sc.ptr);
        tx_rc = tx_apply(tx, false, false);
      }

      ASurfaceControl* root = reinterpret_cast<ASurfaceControl*>(sc.ptr);
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      ASurfaceTransaction_setZOrder(t, root, 0x7ffffff0);
      ASurfaceTransaction_setVisibility(t, root, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
      if (g_set_frame_rate_strategy) {
        g_set_frame_rate_strategy(t, root, 120.0f, 1, 1);
      }
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
      LOGI("Created root SurfaceControl (%ux%u) attempt=%d displays=%zu disp_tok=%d tx_apply=%d",
           kPanelW, kPanelH, attempt + 1, disp_count, disp_tok.ptr ? 1 : 0, tx_rc);
      return root;
    }
    usleep(500000);
  }
  LOGE("Timed out creating root SurfaceControl");
  return nullptr;
}

// --- Shared surface state ---
static ASurfaceControl* g_root_sc = nullptr;
static ASurfaceControl* g_hud_sc = nullptr;
static ASurfaceControl* g_gpu_sc = nullptr;

static std::atomic<bool> g_gpu_active{false};
static std::atomic<bool> g_cpu_frame_received{false};
static std::mutex g_hud_lock;
static AHardwareBuffer* g_hud_buf = nullptr;
static AHardwareBuffer* g_hud_buf_alt = nullptr;
static int g_hud_ping = 0;
static bool g_hud_rate_applied = false;

// --- Pure Apple Boot Logo + Progress Bar rendering ---
static void fill_rect(uint32_t* px, int stride, int x0, int y0, int w, int h, uint32_t rgba) {
  int x1 = std::min((int)kPanelW, x0 + w);
  int y1 = std::min((int)kPanelH, y0 + h);
  x0 = std::max(0, x0);
  y0 = std::max(0, y0);
  for (int y = y0; y < y1; ++y) {
    uint32_t* row = px + (size_t)y * stride;
    for (int x = x0; x < x1; ++x) row[x] = rgba;
  }
}

static int read_progress_target() {
  FILE* f = fopen(kProgressPath, "rb");
  if (!f) return -1;
  int v = -1;
  if (fscanf(f, "%d", &v) != 1) v = -1;
  fclose(f);
  if (v < 0) return -1;
  return std::min(100, v);
}

static void render_apple_boot_screen() {
  if (g_gpu_active.load() || g_cpu_frame_received.load() || !g_hud_sc) return;

  int target_pct = read_progress_target();
  int draw_quant = -1;
  if (target_pct >= 0) {
    if (g_disp_pct < 0.0f) {
      g_disp_pct = (float)target_pct;
    } else {
      g_disp_pct += ((float)target_pct - g_disp_pct) * 0.25f;
      if (fabsf(g_disp_pct - (float)target_pct) < 0.4f) g_disp_pct = (float)target_pct;
    }
    draw_quant = (int)lroundf(std::clamp(g_disp_pct, 0.0f, 100.0f) * 5.0f);
  } else {
    g_disp_pct = -1.0f;
    draw_quant = -1;
  }

  if (draw_quant == g_last_drawn_quant && g_hud_buf != nullptr) return;

  std::lock_guard<std::mutex> lk(g_hud_lock);
  if (!g_hud_buf) {
    AHardwareBuffer_Desc desc = {};
    desc.width = kPanelW;
    desc.height = kPanelH;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    int ar = AHardwareBuffer_allocate(&desc, &g_hud_buf);
    if (ar != 0 || !g_hud_buf) {
      LOGE("AHardwareBuffer_allocate(%ux%u) failed: %d", kPanelW, kPanelH, ar);
      return;
    }
  }
  AHardwareBuffer_Desc desc = {};
  AHardwareBuffer_describe(g_hud_buf, &desc);
  void* bits = nullptr;
  int lr = AHardwareBuffer_lock(g_hud_buf, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &bits);
  if (lr != 0 || !bits) {
    LOGE("AHardwareBuffer_lock failed: %d", lr);
    return;
  }
  uint32_t* px = static_cast<uint32_t*>(bits);
  int stride = (int)desc.stride;

  // Pure OLED black #000000
  fill_rect(px, stride, 0, 0, kPanelW, kPanelH, 0xFF000000u);

  // Centered pure white #FFFFFF anti-aliased Apple logo
  const int lx0 = ((int)kPanelW - (int)kAppleLogoW) / 2;
  const int ly0 = ((int)kPanelH - (int)kAppleLogoH) / 2;
  if (g_logo_alpha.size() == (size_t)kAppleLogoW * kAppleLogoH) {
    for (uint32_t dy = 0; dy < kAppleLogoH; ++dy) {
      uint32_t* row = px + (size_t)(ly0 + (int)dy) * stride + lx0;
      const uint8_t* src = g_logo_alpha.data() + (size_t)dy * kAppleLogoW;
      for (uint32_t dx = 0; dx < kAppleLogoW; ++dx) {
        uint32_t a = src[dx];
        if (a) row[dx] = 0xFF000000u | (a << 16) | (a << 8) | a;
      }
    }
  }

  // Sleek Apple rounded white progress bar (shown only on first-boot setup)
  if (draw_quant >= 0) {
    const int bar_w = 540;
    const int bar_h = 10;
    const int bx0 = ((int)kPanelW - bar_w) / 2;
    const int by0 = ly0 + (int)kAppleLogoH + 170;
    const float rad = bar_h * 0.5f;
    const float fill_x = (float)bar_w * (std::clamp(g_disp_pct, 0.0f, 100.0f) / 100.0f);
    for (int dy = -1; dy <= bar_h + 1; ++dy) {
      int py = by0 + dy;
      if (py < 0 || py >= (int)kPanelH) continue;
      uint32_t* row = px + (size_t)py * stride;
      for (int dx = -1; dx <= bar_w + 1; ++dx) {
        int px_x = bx0 + dx;
        if (px_x < 0 || px_x >= (int)kPanelW) continue;
        float cx = std::min(std::max((float)dx + 0.5f, rad), (float)bar_w - rad);
        float dist = hypotf(((float)dx + 0.5f) - cx, ((float)dy + 0.5f) - rad) - rad;
        if (dist < 0.75f) {
          float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
          uint32_t val = (((float)dx + 0.5f) <= fill_x) ? 255u : 51u;
          uint32_t c = (uint32_t)lroundf((float)val * cov);
          row[px_x] = 0xFF000000u | (c << 16) | (c << 8) | c;
        }
      }
    }
  }

  AHardwareBuffer_unlock(g_hud_buf, nullptr);

  ASurfaceTransaction* t = ASurfaceTransaction_create();
  if (!g_gpu_active.load() && g_gpu_sc) {
    ASurfaceTransaction_setVisibility(t, g_gpu_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  }
  ASurfaceTransaction_setBuffer(t, g_hud_sc, g_hud_buf, -1);
  ASurfaceTransaction_setBufferTransparency(t, g_hud_sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
  ASurfaceTransaction_setBufferDataSpace(t, g_hud_sc, ADATASPACE_SRGB);
  ARect src = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
  ARect dst = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
  ASurfaceTransaction_setGeometry(t, g_hud_sc, src, dst, ANATIVEWINDOW_TRANSFORM_IDENTITY);
  ASurfaceTransaction_setZOrder(t, g_hud_sc, 1);
  ASurfaceTransaction_setVisibility(t, g_hud_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
  g_last_drawn_quant = draw_quant;
  static bool s_logged_first_apple = false;
  if (!s_logged_first_apple) {
    s_logged_first_apple = true;
    LOGI("Committed Apple boot logo frame to SurfaceFlinger (progress=%d)", target_pct);
  }
}

static void blit_cpu_frame(uint32_t w, uint32_t h, const uint8_t* rgba) {
  if (g_gpu_active.load() || !g_hud_sc || w == 0 || h == 0) return;
  if (!g_cpu_frame_received.exchange(true)) {
    LOGI("First CPU frame received from ikernel (%ux%u)", w, h);
  }
  std::lock_guard<std::mutex> lk(g_hud_lock);
  AHardwareBuffer*& cur_buf = (g_hud_ping ^= 1) ? g_hud_buf_alt : g_hud_buf;
  if (!cur_buf) {
    AHardwareBuffer_Desc desc = {};
    desc.width = kPanelW;
    desc.height = kPanelH;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    int ar = AHardwareBuffer_allocate(&desc, &cur_buf);
    if (ar != 0 || !cur_buf) {
      desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
      ar = AHardwareBuffer_allocate(&desc, &cur_buf);
    }
    if (ar != 0 || !cur_buf) {
      LOGE("AHardwareBuffer_allocate(%ux%u) failed: %d", kPanelW, kPanelH, ar);
      return;
    }
  }
  AHardwareBuffer_Desc desc = {};
  AHardwareBuffer_describe(cur_buf, &desc);
  void* bits = nullptr;
  int lr = AHardwareBuffer_lock(cur_buf, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &bits);
  if (lr != 0 || !bits) {
    LOGE("AHardwareBuffer_lock failed: %d", lr);
    return;
  }
  uint32_t* dst = static_cast<uint32_t*>(bits);
  const uint32_t* src = reinterpret_cast<const uint32_t*>(rgba);
  int stride = (int)desc.stride;
  int crop_top = (h > kPanelH) ? std::min<int>((int)h - (int)kPanelH, g_island_offset) : 0;
  g_active_guest_h.store((int)h, std::memory_order_relaxed);
  g_active_crop_top.store(crop_top, std::memory_order_relaxed);
  if (w == kPanelW && h >= kPanelH) {
    uint32_t copy_h = std::min<uint32_t>(kPanelH, h - (uint32_t)crop_top);
    for (uint32_t y = 0; y < copy_h; ++y) {
      memcpy(dst + (size_t)y * stride, src + (size_t)(y + (uint32_t)crop_top) * w, kPanelW * 4);
    }
  } else {
    for (uint32_t y = 0; y < kPanelH; ++y) {
      uint32_t sy = (uint32_t)((uint64_t)y * h / kPanelH);
      uint32_t* drow = dst + (size_t)y * stride;
      const uint32_t* srow = src + (size_t)sy * w;
      for (uint32_t x = 0; x < kPanelW; ++x) {
        uint32_t sx = (uint32_t)((uint64_t)x * w / kPanelW);
        drow[x] = srow[sx];
      }
    }
  }
  AHardwareBuffer_unlock(cur_buf, nullptr);

  ASurfaceTransaction* t = ASurfaceTransaction_create();
  if (!g_gpu_active.load() && g_gpu_sc) {
    ASurfaceTransaction_setVisibility(t, g_gpu_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  }
  ASurfaceTransaction_setBuffer(t, g_hud_sc, cur_buf, -1);
  ASurfaceTransaction_setBufferTransparency(t, g_hud_sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
  ASurfaceTransaction_setBufferDataSpace(t, g_hud_sc, ADATASPACE_SRGB);
  ARect srect = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
  ARect drect = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
  ASurfaceTransaction_setGeometry(t, g_hud_sc, srect, drect, ANATIVEWINDOW_TRANSFORM_IDENTITY);
  ASurfaceTransaction_setZOrder(t, g_hud_sc, 1);
  ASurfaceTransaction_setVisibility(t, g_hud_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
  if (!g_hud_rate_applied && g_set_frame_rate_strategy) {
    g_set_frame_rate_strategy(t, g_hud_sc, 120.0f, 1, 1);
    g_hud_rate_applied = true;
  }
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

// --- DisplayLink Server (zero-copy Adreno 750 AHardwareBuffer frames) ---
enum { kMaxGpuBuffers = 16 };
struct GpuBuffer {
  uint64_t id = 0;
  AHardwareBuffer* buf = nullptr;
  uint32_t w = 0, h = 0;
};
static GpuBuffer g_gpu_buffers[kMaxGpuBuffers];
static std::mutex g_client_lock;
static int g_gpu_client = -1;
static uint32_t g_gpu_gen = 0;

struct FrameReleaseCtx {
  uint32_t gen;
  uint32_t seq;
  bool forward_fence;
  int fence;
};

static std::atomic<uint32_t> g_logged_idrl{0};

static int send_released(int fd, uint32_t seq, int fence) {
  DisplayPacket p = {kDisplayReleased, seq, fence >= 0 ? kDisplayReleaseFence : 0u, 0, 0};
  iovec iov = {&p, sizeof p};
  msghdr msg = {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  _Alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  if (fence >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fence, sizeof fence);
  }
  ssize_t sent;
  do sent = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent < 0) return errno;
  return sent == (ssize_t)sizeof p ? 0 : EIO;
}

static int acknowledge_release(const FrameReleaseCtx* fr, int fence) {
  int err = 0;
  std::lock_guard<std::mutex> lk(g_client_lock);
  if (fr->gen == g_gpu_gen && g_gpu_client >= 0) {
    err = send_released(g_gpu_client, fr->seq, fence);
    if (err == 0) {
      uint32_t c = g_logged_idrl.fetch_add(1, std::memory_order_relaxed) + 1;
      if (c <= 3) {
        LOGI("DisplayLink sent IDRL #%u (seq=%u fence=%d)", c, fr->seq, fence);
      }
    } else if (err != EAGAIN && !(fence >= 0 && err == ETOOMANYREFS)) {
      shutdown(g_gpu_client, SHUT_RDWR);
    }
  }
  return err;
}

static void abort_release(const FrameReleaseCtx* fr) {
  std::lock_guard<std::mutex> lk(g_client_lock);
  if (fr->gen == g_gpu_gen && g_gpu_client >= 0) {
    shutdown(g_gpu_client, SHUT_RDWR);
  }
}

static void free_release(FrameReleaseCtx* fr) {
  if (fr->fence >= 0) close(fr->fence);
  delete fr;
}

static void* release_after_fence(void* context) {
  FrameReleaseCtx* fr = static_cast<FrameReleaseCtx*>(context);
  int fd = -1;
  {
    std::lock_guard<std::mutex> lk(g_client_lock);
    if (fr->gen == g_gpu_gen && g_gpu_client >= 0) {
      fd = fcntl(g_gpu_client, F_DUPFD_CLOEXEC, 0);
      if (fd < 0) shutdown(g_gpu_client, SHUT_RDWR);
    }
  }
  if (fd >= 0) {
    const short closed = POLLRDHUP | POLLHUP | POLLERR | POLLNVAL;
    pollfd p[2] = {{fd, POLLRDHUP, 0}, {fr->fence, POLLIN, 0}};
    if (fr->fence < 0) p[0].events |= POLLOUT;
    for (;;) {
      int ready;
      do ready = poll(p, 2, -1);
      while (ready < 0 && errno == EINTR);
      if (p[0].revents & closed) break;
      if (ready < 0 || (p[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
        abort_release(fr);
        break;
      }
      if (!(p[1].revents & POLLIN) && !(p[0].revents & POLLOUT)) continue;
      if (acknowledge_release(fr, -1) != EAGAIN) break;
      p[1].fd = -1;
      p[0].events |= POLLOUT;
    }
    close(fd);
  }
  free_release(fr);
  return nullptr;
}

static bool release_now(const FrameReleaseCtx* fr) {
  const int fence = fr->fence;
  if (fence >= 0 && !fr->forward_fence) return false;
  const int err = acknowledge_release(fr, fence);
  return err != EAGAIN && !(fence >= 0 && err == ETOOMANYREFS);
}

static void defer_release(FrameReleaseCtx* fr) {
  pthread_t worker;
  if (pthread_create(&worker, nullptr, release_after_fence, fr) == 0) {
    pthread_detach(worker);
    return;
  }
  abort_release(fr);
  free_release(fr);
}

static void on_gpu_buffer_release(void* ctx, int fence) {
  FrameReleaseCtx* fr = static_cast<FrameReleaseCtx*>(ctx);
  if (!fr) {
    if (fence >= 0) close(fence);
    return;
  }
  fr->fence = fence;
  if (release_now(fr)) free_release(fr);
  else defer_release(fr);
}

static void release_frame_sync_or_defer(uint32_t gen, uint32_t seq, int fence, bool forward) {
  FrameReleaseCtx req{gen, seq, forward, fence};
  if (release_now(&req)) {
    if (fence >= 0) close(fence);
    return;
  }
  auto* fr = new FrameReleaseCtx{gen, seq, forward, fence};
  defer_release(fr);
}

static void serve_display_client(int fd) {
  uint32_t cur_gen = 0;
  {
    std::lock_guard<std::mutex> lk(g_client_lock);
    g_gpu_client = fd;
    cur_gen = ++g_gpu_gen;
  }
  g_logged_idrl.store(0, std::memory_order_relaxed);
  uint32_t idfr_count = 0;
  // Send IDSH (showing=1, release_fences supported, version=1)
  DisplayPacket idsh = {kDisplayShowing, 1, g_set_buf_with_release ? 1u : 0u, kDisplayVersion, 0};
  send(fd, &idsh, sizeof idsh, MSG_NOSIGNAL);
  // Send IDRR (120 Hz -> 8,333,333 ns)
  uint64_t period_ns = 8333333ULL;
  DisplayPacket idrr = {kDisplayRefresh, (uint32_t)(period_ns & 0xffffffffu), (uint32_t)(period_ns >> 32), 0, 0};
  send(fd, &idrr, sizeof idrr, MSG_NOSIGNAL);

  LOGI("DisplayLink client connected (release_api=%d)", g_set_buf_with_release != nullptr);
  bool rate_applied = false;
  uint32_t last_seq = 0;
  bool has_on_screen = false;

  for (;;) {
    DisplayPacket p;
    _Alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    iovec iov = {&p, sizeof p};
    msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;

    int fence = -1;
    size_t descriptors = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      int cnt = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
      descriptors += (size_t)cnt;
      for (int i = 0; i < cnt; ++i) {
        int got;
        memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof got);
        if (fence < 0) fence = got;
        else close(got);
      }
    }
    if (n != (ssize_t)sizeof p || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
      if (fence >= 0) close(fence);
      break;
    }

    uint64_t id = ((uint64_t)p.b << 32) | p.a;
    if (p.magic == kDisplayBuffer) {
      if (fence >= 0) close(fence);
      AHardwareBuffer* buf = nullptr;
      if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buf) != 0 || !buf) {
        LOGE("AHardwareBuffer_recvHandleFromUnixSocket failed");
        break;
      }
      int slot = -1;
      for (int i = 0; i < kMaxGpuBuffers; ++i)
        if (g_gpu_buffers[i].buf && g_gpu_buffers[i].id == id) slot = i;
      for (int i = 0; slot < 0 && i < kMaxGpuBuffers; ++i)
        if (!g_gpu_buffers[i].buf) slot = i;
      if (slot < 0) slot = (int)(id % kMaxGpuBuffers);
      if (g_gpu_buffers[slot].buf && g_gpu_buffers[slot].id == id) {
        AHardwareBuffer_release(buf);
        g_gpu_buffers[slot].w = p.c;
        g_gpu_buffers[slot].h = p.d;
      } else {
        if (g_gpu_buffers[slot].buf) AHardwareBuffer_release(g_gpu_buffers[slot].buf);
        g_gpu_buffers[slot] = {id, buf, p.c, p.d};
      }
    } else if (p.magic == kDisplayFrame) {
      if (descriptors != ((p.d & kDisplayAcquireFence) != 0 ? 1u : 0u)) {
        if (fence >= 0) close(fence);
        break;
      }
      if (id == 0) {
        if (fence >= 0) close(fence);
        ASurfaceTransaction* t = ASurfaceTransaction_create();
        ASurfaceTransaction_setVisibility(t, g_gpu_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
        continue;
      }
      GpuBuffer* gb = nullptr;
      for (int i = 0; i < kMaxGpuBuffers; ++i) {
        if (g_gpu_buffers[i].buf && g_gpu_buffers[i].id == id) {
          gb = &g_gpu_buffers[i];
          break;
        }
      }
      if (!gb || !g_gpu_sc) {
        release_frame_sync_or_defer(cur_gen, p.c, fence, (p.d & kDisplayReleaseFences) != 0);
        continue;
      }

      ++idfr_count;
      if (idfr_count <= 3) {
        LOGI("DisplayLink IDFR #%u (%ux%u id=%llu seq=%u flags=0x%x fence=%d)",
             idfr_count, gb->w, gb->h, (unsigned long long)gb->id, p.c, p.d, fence);
      }

      ASurfaceTransaction* t = ASurfaceTransaction_create();
      if (g_set_buf_with_release) {
        auto* ctx = new FrameReleaseCtx{cur_gen, p.c, (p.d & kDisplayReleaseFences) != 0, -1};
        g_set_buf_with_release(t, g_gpu_sc, gb->buf, fence, ctx, on_gpu_buffer_release);
      } else {
        ASurfaceTransaction_setBuffer(t, g_gpu_sc, gb->buf, fence);
        if (has_on_screen) {
          release_frame_sync_or_defer(cur_gen, last_seq, -1, false);
        }
        has_on_screen = true;
        last_seq = p.c;
      }
      ASurfaceTransaction_setBufferTransparency(t, g_gpu_sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
      ASurfaceTransaction_setBufferDataSpace(t, g_gpu_sc, ADATASPACE_SRGB);
      int crop_top = ((int)gb->h > (int)kPanelH) ? std::min<int>((int)gb->h - (int)kPanelH, g_island_offset) : 0;
      int crop_h = std::min<int>((int)gb->h - crop_top, (int)kPanelH);
      g_active_guest_h.store((int)gb->h, std::memory_order_relaxed);
      g_active_crop_top.store(crop_top, std::memory_order_relaxed);
      ARect src = {0, crop_top, (int32_t)gb->w, crop_top + crop_h};
      ARect dst = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
      ASurfaceTransaction_setGeometry(t, g_gpu_sc, src, dst, ANATIVEWINDOW_TRANSFORM_IDENTITY);
      ASurfaceTransaction_setZOrder(t, g_gpu_sc, 2);
      ASurfaceTransaction_setVisibility(t, g_gpu_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
      if (!rate_applied && g_set_frame_rate_strategy) {
        g_set_frame_rate_strategy(t, g_gpu_sc, 120.0f, 1, 1);
        rate_applied = true;
      }
      bool became_active = !g_gpu_active.exchange(true);
      if (became_active) {
        LOGI("First GPU frame presented (%ux%u id=%llu)", gb->w, gb->h, (unsigned long long)gb->id);
        if (g_hud_sc) {
          ASurfaceTransaction_setVisibility(t, g_hud_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
        }
        send_no_pictures(1);
      }
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    } else {
      if (fence >= 0) close(fence);
      break;
    }
  }

  {
    std::lock_guard<std::mutex> lk(g_client_lock);
    if (g_gpu_client == fd) g_gpu_client = -1;
    ++g_gpu_gen;
    shutdown(fd, SHUT_RDWR);
  }
  bool was_gpu_active = g_gpu_active.exchange(false);
  if (was_gpu_active) {
    send_no_pictures(0);
  }
  if (g_gpu_sc || g_hud_sc) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (g_gpu_sc) {
      if (was_gpu_active && g_set_buf_with_release) {
        g_set_buf_with_release(t, g_gpu_sc, nullptr, -1, nullptr, on_gpu_buffer_release);
      }
      ASurfaceTransaction_setVisibility(t, g_gpu_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    }
    if (g_hud_sc) {
      ASurfaceTransaction_setVisibility(t, g_hud_sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    }
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  close(fd);
  for (int i = 0; i < kMaxGpuBuffers; ++i) {
    if (g_gpu_buffers[i].buf) AHardwareBuffer_release(g_gpu_buffers[i].buf);
    g_gpu_buffers[i] = {};
  }
  LOGI("DisplayLink client disconnected");
}

static void boost_realtime_thread() {
  cpu_set_t set;
  CPU_ZERO(&set);
  for (int c = 2; c <= 7; ++c) CPU_SET(c, &set);
  sched_setaffinity(0, sizeof set, &set);

  sched_param sp{};
  sp.sched_priority = 10;
  if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
    setpriority(PRIO_PROCESS, 0, -16);
  }
}

static void write_proc_str(const char* path, const char* val) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    write(fd, val, strlen(val));
    close(fd);
  }
}

static void display_link_thread() {
  boost_realtime_thread();
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0) {
    LOGE("socket AF_UNIX SEQPACKET failed: %s", strerror(errno));
    return;
  }
  sockaddr_un sa = {};
  sa.sun_family = AF_UNIX;
  size_t n = strlen(IDROID_DISPLAY_LINK_NAME);
  memcpy(sa.sun_path + 1, IDROID_DISPLAY_LINK_NAME, n);
  socklen_t len = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + n);
  if (bind(ls, (sockaddr*)&sa, len) != 0 || listen(ls, 4) != 0) {
    LOGE("bind/listen @%s failed: %s", IDROID_DISPLAY_LINK_NAME, strerror(errno));
    close(ls);
    return;
  }
  LOGI("Listening on abstract @%s", IDROID_DISPLAY_LINK_NAME);
  for (;;) {
    int c = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) {
      if (errno == EINTR) continue;
      break;
    }
    serve_display_client(c);
  }
  close(ls);
}

// --- PanelLink client (CPU fallback frames + Linux /dev/input multitouch/keys) ---
static std::mutex g_panel_tx_lock;
static int g_panel_fd = -1;

static bool write_all(int fd, const void* buf, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  while (len > 0) {
    ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    p += w;
    len -= (size_t)w;
  }
  return true;
}

static bool read_exact(int fd, void* buf, size_t len) {
  uint8_t* p = static_cast<uint8_t*>(buf);
  while (len > 0) {
    ssize_t r = recv(fd, p, len, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r;
    len -= (size_t)r;
  }
  return true;
}

static void send_no_pictures(uint32_t enable) {
  std::lock_guard<std::mutex> lk(g_panel_tx_lock);
  if (g_panel_fd < 0) return;
  uint32_t np[5] = {kNoPicturesMagic, enable, 0, 0, 0};
  if (!write_all(g_panel_fd, np, sizeof np)) {
    shutdown(g_panel_fd, SHUT_RDWR);
  }
}

static void send_touch_packet(uint32_t finger, uint32_t phase, float x, float y, uint64_t ts_ns) {
  std::lock_guard<std::mutex> lk(g_panel_tx_lock);
  if (g_panel_fd < 0) return;
  uint32_t tm[5] = {kTimeMagic, (uint32_t)(ts_ns & 0xffffffffu), (uint32_t)(ts_ns >> 32), 0, 0};
  uint32_t tc[5] = {kTouchMagic, finger, phase, 0, 0};
  memcpy(&tc[3], &x, 4);
  memcpy(&tc[4], &y, 4);
  if (!write_all(g_panel_fd, tm, sizeof tm) || !write_all(g_panel_fd, tc, sizeof tc)) {
    shutdown(g_panel_fd, SHUT_RDWR);
  }
}

static void send_key_packet(uint32_t page, uint32_t usage, uint32_t down) {
  std::lock_guard<std::mutex> lk(g_panel_tx_lock);
  if (g_panel_fd < 0) return;
  uint32_t ky[5] = {kKeyMagic, page, usage, down, 0};
  if (!write_all(g_panel_fd, ky, sizeof ky)) {
    shutdown(g_panel_fd, SHUT_RDWR);
  }
}

static void panel_rx_thread() {
  boost_realtime_thread();
  std::vector<uint8_t> frame_buf;
  for (;;) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      usleep(250000);
      continue;
    }
    int rcvbuf = 16 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, kPanelSocketPath, sizeof(sa.sun_path) - 1);
    if (connect(fd, (sockaddr*)&sa, sizeof sa) != 0) {
      close(fd);
      usleep(250000);
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(g_panel_tx_lock);
      g_panel_fd = fd;
    }
    LOGI("Connected to ikernel panel socket %s", kPanelSocketPath);
    if (!g_panel_power_on.load(std::memory_order_relaxed)) {
      apply_power_brightness(1, 0);
    }
    if (g_gpu_active.load()) {
      send_no_pictures(1);
    }

    uint32_t hdr[4];
    while (read_exact(fd, hdr, sizeof hdr)) {
      uint32_t magic = hdr[0];
      if (magic == kFrameMagic || magic == kCursorImageMagic) {
        size_t bytes = (size_t)hdr[1] * hdr[2] * 4;
        if (bytes > 64 * 1024 * 1024) break;
        frame_buf.resize(bytes);
        if (!read_exact(fd, frame_buf.data(), bytes)) break;
        if (magic == kFrameMagic) blit_cpu_frame(hdr[1], hdr[2], frame_buf.data());
      } else if (magic == kPowerMagic) {
        apply_power_brightness(hdr[1], hdr[3]);
      } else if (magic == kSensorRateMagic || magic == kCursorPosMagic) {
        // 16-byte message, no extra payload
      } else {
        LOGE("Unknown panel magic 0x%08x", magic);
        break;
      }
    }
    {
      std::lock_guard<std::mutex> lk(g_panel_tx_lock);
      if (g_panel_fd == fd) g_panel_fd = -1;
    }
    close(fd);
    usleep(250000);
  }
}

// --- Direct /dev/input/event* Multitouch & Hardware Key Reader ---
struct TouchSlot {
  int32_t tracking_id = -1;
  int32_t x = 0;
  int32_t y = 0;
  bool active = false;
  bool dirty = false;
};

struct InputDev {
  int fd = -1;
  bool is_touch = false;
  bool has_keys = false;
  int32_t min_x = 0, max_x = 1200;
  int32_t min_y = 0, max_y = 2670;
  int cur_slot = 0;
  TouchSlot slots[10];
};

static bool test_bit(const uint8_t* bits, int bit) {
  return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static void trigger_ios_wake_pulse(const char* reason) {
  uint64_t now_ns = mono_ns();
  uint64_t off_ns = g_last_power_off_ns.load(std::memory_order_relaxed);
  if (now_ns > off_ns && (now_ns - off_ns) < 450000000ULL) return;
  uint64_t prev_ns = g_last_wake_pulse_ns.load(std::memory_order_relaxed);
  if (now_ns > prev_ns && (now_ns - prev_ns) < 600000000ULL) return;
  g_last_wake_pulse_ns.store(now_ns, std::memory_order_relaxed);
  LOGI("Sending wake pulse to iOS (%s)", reason);
  std::thread([]() {
    send_key_packet(0x0C, 0x30, 1);
    usleep(35000);
    send_key_packet(0x0C, 0x30, 0);
  }).detach();
}

static void input_thread() {
  boost_realtime_thread();
  std::vector<InputDev> devs;
  for (int attempt = 0; attempt < 60; ++attempt) {
    bool have_touch = false;
    for (int idx = 0; idx < 32; ++idx) {
      char path[64];
      snprintf(path, sizeof path, "/dev/input/event%d", idx);
      int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
      if (fd < 0) continue;

      uint8_t ev_bits[(EV_MAX + 7) / 8] = {};
      ioctl(fd, EVIOCGBIT(0, sizeof ev_bits), ev_bits);

      bool keep = false;
      InputDev dev;
      dev.fd = fd;

      if (test_bit(ev_bits, EV_ABS)) {
        uint8_t abs_bits[(ABS_MAX + 7) / 8] = {};
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_bits), abs_bits);
        if (test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y)) {
          input_absinfo ax{}, ay{};
          ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
          ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
          if (ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
            dev.is_touch = true;
            dev.min_x = ax.minimum;
            dev.max_x = ax.maximum;
            dev.min_y = ay.minimum;
            dev.max_y = ay.maximum;
            keep = true;
            have_touch = true;
            LOGI("Touch device %s: X[%d..%d] Y[%d..%d]", path, dev.min_x, dev.max_x, dev.min_y, dev.max_y);
          }
        }
      }
      if (test_bit(ev_bits, EV_KEY)) {
        uint8_t key_bits[(KEY_MAX + 7) / 8] = {};
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key_bits), key_bits);
        if (test_bit(key_bits, KEY_POWER) || test_bit(key_bits, KEY_WAKEUP) ||
            test_bit(key_bits, KEY_VOLUMEUP) || test_bit(key_bits, KEY_VOLUMEDOWN)) {
          dev.has_keys = true;
          if (!keep) {
            keep = true;
            LOGI("Key device %s opened", path);
          }
        }
      }
      if (keep) devs.push_back(dev);
      else close(fd);
    }
    if (have_touch) break;
    if (attempt < 59) {
      for (const auto& d : devs) close(d.fd);
      devs.clear();
      usleep(500000);
    }
  }

  if (devs.empty()) {
    LOGE("No touchscreen or key input devices found under /dev/input/");
    return;
  }

  std::vector<pollfd> pfds(devs.size());
  for (size_t i = 0; i < devs.size(); ++i) pfds[i] = {devs[i].fd, POLLIN, 0};

  for (;;) {
    int ready = poll(pfds.data(), pfds.size(), -1);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (size_t i = 0; i < devs.size(); ++i) {
      if (!(pfds[i].revents & POLLIN)) continue;
      input_event ev;
      while (read(devs[i].fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
        if (devs[i].is_touch && (ev.type == EV_ABS || ev.type == EV_SYN)) {
          if (ev.type == EV_ABS) {
            if (ev.code == ABS_MT_SLOT && ev.value >= 0 && ev.value < 10) {
              devs[i].cur_slot = ev.value;
            } else if (ev.code == ABS_MT_TRACKING_ID) {
              auto& s = devs[i].slots[devs[i].cur_slot];
              s.tracking_id = ev.value;
              s.dirty = true;
            } else if (ev.code == ABS_MT_POSITION_X) {
              auto& s = devs[i].slots[devs[i].cur_slot];
              s.x = ev.value;
              s.dirty = true;
            } else if (ev.code == ABS_MT_POSITION_Y) {
              auto& s = devs[i].slots[devs[i].cur_slot];
              s.y = ev.value;
              s.dirty = true;
            }
          } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            uint64_t now_ns = mono_ns();
            for (int f = 0; f < 10; ++f) {
              auto& s = devs[i].slots[f];
              if (!s.dirty) continue;
              s.dirty = false;
              float nx = (float)(s.x - devs[i].min_x) / (float)(devs[i].max_x - devs[i].min_x);
              float ny = (float)(s.y - devs[i].min_y) / (float)(devs[i].max_y - devs[i].min_y);
              nx = std::max(0.0f, std::min(1.0f, nx));
              ny = std::max(0.0f, std::min(1.0f, ny));
              int gh = g_active_guest_h.load(std::memory_order_relaxed);
              int ct = g_active_crop_top.load(std::memory_order_relaxed);
              if (gh > (int)kPanelH && ct > 0) {
                float raw_py = ny * (float)kPanelH;
                float guest_py;
                // Preserve top-edge y=0..16 px system swipe zone so top-left/center Notification
                // Center and top-right Control Center pull down effortlessly despite top crop.
                constexpr float kTopRampPx = 84.0f;
                if (raw_py < kTopRampPx) {
                  guest_py = raw_py * ((kTopRampPx + (float)ct) / kTopRampPx);
                } else {
                  guest_py = raw_py + (float)ct;
                }
                ny = std::clamp(guest_py / (float)gh, 0.0f, 1.0f);
              }
              if (!g_panel_power_on.load(std::memory_order_relaxed)) {
                if (s.tracking_id < 0) {
                  s.active = false;
                } else if (!s.active) {
                  s.active = true;
                  trigger_ios_wake_pulse("Tap-to-Wake");
                }
                continue;
              }
              if (s.tracking_id < 0) {
                if (s.active) {
                  s.active = false;
                  send_touch_packet((uint32_t)f, 2 /* up */, nx, ny, now_ns);
                }
              } else if (!s.active) {
                s.active = true;
                send_touch_packet((uint32_t)f, 0 /* down */, nx, ny, now_ns);
              } else {
                send_touch_packet((uint32_t)f, 1 /* move */, nx, ny, now_ns);
              }
            }
          }
        }
        if (devs[i].has_keys && ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
          uint32_t down = (ev.value == 1) ? 1u : 0u;
          if (ev.code == KEY_POWER) {
            send_key_packet(0x0C, 0x30, down);
          } else if (ev.code == KEY_WAKEUP) {
            if (down == 1 && !g_panel_power_on.load(std::memory_order_relaxed)) {
              trigger_ios_wake_pulse("KEY_WAKEUP");
            }
          } else if (ev.code == KEY_VOLUMEUP) {
            send_key_packet(0x0C, 0xE9, down);
          } else if (ev.code == KEY_VOLUMEDOWN) {
            send_key_packet(0x0C, 0xEA, down);
          }
        }
      }
    }
  }
}

int main() {
  umask(0022);
  LOGI("Starting iosport-compositor v4.0 (Full-Super 120Hz LTPO locked, AMOLED pitch-black blank, Tap-to-Wake, 6px island crop)...");
  write_proc_str("/proc/self/oom_score_adj", "-900\n");
  write_proc_str("/proc/self/timerslack_ns", "50000\n");
  init_island_offset();
  init_apple_logo();
  init_backlight();
  start_binder_pool();
  g_set_buf_with_release = (decltype(g_set_buf_with_release))dlsym(
      RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease");
  g_set_frame_rate_strategy = (decltype(g_set_frame_rate_strategy))dlsym(
      RTLD_DEFAULT, "ASurfaceTransaction_setFrameRateWithChangeStrategy");

  g_root_sc = create_root_surface_control();
  if (!g_root_sc) return 1;

  g_hud_sc = ASurfaceControl_create(g_root_sc, "iosport-hud");
  g_gpu_sc = ASurfaceControl_create(g_root_sc, "iosport-gpu");
  g_black_sc = ASurfaceControl_create(g_root_sc, "iosport-black");
  if (!g_hud_sc || !g_gpu_sc) {
    LOGE("Failed to create child ASurfaceControls (hud=%p gpu=%p)", (void*)g_hud_sc, (void*)g_gpu_sc);
    return 1;
  }
  if (g_black_sc) {
    AHardwareBuffer_Desc bdesc = {};
    bdesc.width = 64;
    bdesc.height = 64;
    bdesc.layers = 1;
    bdesc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    bdesc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    if (AHardwareBuffer_allocate(&bdesc, &g_black_buf) == 0 && g_black_buf) {
      AHardwareBuffer_describe(g_black_buf, &bdesc);
      void* bbits = nullptr;
      if (AHardwareBuffer_lock(g_black_buf, AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY, -1, nullptr, &bbits) == 0 &&
          bbits) {
        uint32_t* bpx = static_cast<uint32_t*>(bbits);
        for (size_t i = 0; i < (size_t)bdesc.stride * 64; ++i) bpx[i] = 0xFF000000u;
        AHardwareBuffer_unlock(g_black_buf, nullptr);
      }
      ASurfaceTransaction* bt = ASurfaceTransaction_create();
      ASurfaceTransaction_setBuffer(bt, g_black_sc, g_black_buf, -1);
      ASurfaceTransaction_setBufferTransparency(bt, g_black_sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
      ASurfaceTransaction_setBufferDataSpace(bt, g_black_sc, ADATASPACE_SRGB);
      ARect bsrc = {0, 0, 64, 64};
      ARect bdst = {0, 0, (int32_t)kPanelW, (int32_t)kPanelH};
      ASurfaceTransaction_setGeometry(bt, g_black_sc, bsrc, bdst, ANATIVEWINDOW_TRANSFORM_IDENTITY);
      ASurfaceTransaction_setZOrder(bt, g_black_sc, 100);
      ASurfaceTransaction_setVisibility(bt, g_black_sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
      ASurfaceTransaction_apply(bt);
      ASurfaceTransaction_delete(bt);
    }
  }
  LOGI("Created child ASurfaceControls (hud=%p gpu=%p black=%p)",
       (void*)g_hud_sc, (void*)g_gpu_sc, (void*)g_black_sc);

  render_apple_boot_screen();
  std::thread(display_link_thread).detach();
  std::thread(panel_rx_thread).detach();
  std::thread(input_thread).detach();

  for (;;) {
    bool active = g_gpu_active.load() || g_cpu_frame_received.load();
    if (!active) render_apple_boot_screen();
    usleep(active ? 500000 : 50000);
  }
  return 0;
}
