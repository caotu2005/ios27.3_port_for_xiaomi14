#!/usr/bin/env python3
r"""
Build Bare-Init Native iOS 27.3 (24C69 / iPhone19,2) DSU ROM for Xiaomi 14 (houji).

Reads source images strictly read-only from D:\MioKitchen\super\ and IPSW from D:\iosport\.
Outputs:
  - D:\iosport\system.img (Bare-Init HyperOS system: Zygote disabled, native compositor + ikernel)
  - D:\iosport\vendor.img (Full-Super 120Hz LTPO locked, <20ms low-latency audio, PMIC Torch/Camera/Adreno tuning)
  - D:\iosport\product.img (Minimal product + offline iOS 27.3 firmware + pre-fetched AEA keys)
  - D:\iosport\iosport-27.3-native-dsu.zip (ZIP_STORED Full-Super DSU archive: system + vendor + product)
"""

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import zipfile
from pathlib import Path

SUPER_DIR = Path(r"D:\MioKitchen\super")
TOOLS_DIR = Path(r"D:\MioKitchen\bin\Windows\AMD64")
EXTRACT_EROFS = TOOLS_DIR / "extract.erofs.exe"
MKFS_EROFS = TOOLS_DIR / "mkfs.erofs.exe"

IOSPORT_DIR = Path(r"D:\iosport")
IPSW_PATH = IOSPORT_DIR / "iPhone19,2,iPhone19,3,iPhone19,7_27.3_24C69_Restore.ipsw"
NATIVE_BUILD = IOSPORT_DIR / "native" / "build"
NATIVE_STAGE = IOSPORT_DIR / "native" / "stage"
WORK_DIR = IOSPORT_DIR / "work"

IOSPORT_RC = """on post-fs-data
    mkdir /data/ios27 0775 root shell
    mkdir /data/ios27/logs 0775 root shell
    mkdir /data/ios27/tmp 0777 root root
    mkdir /data/ios27/root 0755 root root
    mkdir /data/ios27/gpu 0755 root root
    mkdir /data/ios27/gpu/bin 0755 root root
    mkdir /data/ios27/gpu/tmp 0755 root root
    mkdir /data/ios27/gpu/.cache 0755 root root
    mkdir /data/ios27/gpu/.cache/mesa 0755 root root
    mkdir /data/ios27/wpa_ctrl 0775 wifi wifi
    restorecon /data/ios27
    restorecon /data/ios27/logs
    restorecon /data/ios27/tmp
    restorecon /data/ios27/root
    restorecon /data/ios27/gpu
    restorecon /data/ios27/gpu/bin
    restorecon /data/ios27/gpu/tmp
    restorecon /data/ios27/gpu/.cache
    restorecon /data/ios27/gpu/.cache/mesa
    restorecon /data/ios27/wpa_ctrl
    mkdir /data/misc/adb 02750 system shell
    copy /system/etc/iosport_adb_key /data/misc/adb/adb_keys
    chown system shell /data/misc/adb/adb_keys
    chmod 0640 /data/misc/adb/adb_keys
    restorecon /data/misc/adb/adb_keys

on property:iosport.ready=1
    setprop dev.bootcomplete 1
    setprop sys.boot_completed 1
    chmod 0666 /sys/class/leds/led:torch_0/brightness
    chmod 0666 /sys/class/leds/led:torch_1/brightness
    chmod 0666 /sys/class/leds/led:torch_2/brightness
    chmod 0666 /sys/class/leds/led:torch_3/brightness
    chmod 0666 /sys/class/leds/led:switch_0/brightness
    chmod 0666 /sys/class/leds/led:switch_2/brightness
    chmod 0666 /sys/class/leds/led:switch/brightness
    chmod 0666 /sys/class/leds/flashlight/brightness
    chmod 0666 /sys/class/leds/torch-light0/brightness
    chmod 0666 /sys/class/backlight/panel0-backlight/brightness
    start batterysecret
    start mi_thermald
    start qcom-post-boot
    start vendor.qcrild
    start vendor.qcrild2
    start vendor.audio-hal
    start audioserver
    start cameraserver

on boot
    setprop service.bootanim.exit 1
    setprop sys.usb.config adb

service iosport-compositor /system/bin/iosport-compositor
    class core
    user root
    group root graphics input system readproc
    seclabel u:r:iosport:s0
    capabilities SYS_NICE SYS_ADMIN
    rlimit rtprio 10 10
    task_profiles DisplayPerformance

service iosport /system/bin/iosport-boot
    class core
    user root
    group root graphics input system readproc audio inet wifi radio net_admin net_raw wakelock
    seclabel u:r:iosport:s0
    capabilities SYS_NICE SYS_ADMIN SYS_PTRACE NET_ADMIN NET_RAW NET_BIND_SERVICE DAC_OVERRIDE SETUID SETGID BLOCK_SUSPEND
    rlimit rtprio 10 10
    task_profiles MaxPerformance
    oneshot
"""

CIL_MARKER = "; iOSPort Bare-Init Domain"
CIL_BLOCK = f"""
{CIL_MARKER}
(type iosport)
(roletype object_r iosport)
(typeattributeset domain (iosport))
(typeattributeset coredomain (iosport))
(typeattributeset netdomain (iosport))
(typeattributeset halclientdomain (iosport))
(typeattributeset hal_graphics_allocator_client (iosport))
(typeattributeset hal_graphics_composer_client (iosport))
(typeattributeset hal_telephony_client (iosport))
(typeattributeset hal_wifi_client (iosport))
(typeattributeset hal_wifi_supplicant_client (iosport))
(typeattributeset hal_audio_client (iosport))
(typeattributeset hal_health_client (iosport))
(typeattributeset hal_power_client (iosport))
(typeattributeset hal_thermal_client (iosport))
(typeattributeset hal_camera_client (iosport))
(typeattributeset hal_gnss_client (iosport))
(typepermissive iosport)
(type iosport_exec)
(roletype object_r iosport_exec)
(typeattributeset file_type (iosport_exec))
(typeattributeset exec_type (iosport_exec))
(typeattributeset system_file_type (iosport_exec))
(type iosport_data_file)
(roletype object_r iosport_data_file)
(typeattributeset file_type (iosport_data_file))
(typeattributeset data_file_type (iosport_data_file))
(typeattributeset core_data_file_type (iosport_data_file))
(allow init iosport_exec (file (read getattr map execute open)))
(allow init iosport (process (transition siginh rlimitinh)))
(allow iosport iosport_exec (file (read getattr map execute open entrypoint)))
(typetransition init iosport_exec process iosport)
(allow init iosport_data_file (dir (create getattr setattr read write open add_name remove_name search rmdir relabelfrom relabelto)))
(allow init iosport_data_file (file (create getattr setattr read write open unlink rename relabelfrom relabelto)))
(allow iosport iosport_data_file (dir (create getattr setattr read write open add_name remove_name search rmdir relabelfrom relabelto)))
(allow iosport iosport_data_file (file (create getattr setattr read write append open unlink rename link map lock execute execute_no_trans)))
(allow iosport iosport_data_file (lnk_file (create getattr setattr read unlink rename)))
(allow iosport iosport_data_file (sock_file (create getattr setattr read write open unlink)))
(allow iosport iosport_data_file (fifo_file (create getattr setattr read write open unlink)))
(allow iosport system_data_file (dir (create getattr setattr read write open add_name remove_name search rmdir relabelfrom relabelto)))
(allow iosport system_data_file (file (create getattr setattr read write append open unlink rename link map lock)))
(allow iosport system_data_file (lnk_file (create getattr setattr read unlink rename)))
(allow iosport kmsg_device (chr_file (open write getattr)))
(allow iosport gpu_device (chr_file (open read write ioctl getattr map)))
(allow shell iosport_data_file (dir (getattr read open search write add_name remove_name)))
(allow shell iosport_data_file (file (create getattr setattr read write open unlink rename)))
(allow shell iosport_data_file (sock_file (getattr)))
(allow shell iosport_data_file (fifo_file (getattr)))
(allow shell iosport_data_file (lnk_file (getattr read)))
(allow surfaceflinger iosport (binder (call transfer)))
(allow surfaceflinger iosport (fd (use)))
(allow surfaceflinger iosport (unix_stream_socket (read write)))
(allow hal_graphics_composer iosport (fd (use)))
(allow hal_graphics_allocator iosport (fd (use)))
(allow audioserver iosport (binder (call transfer)))
(allow audioserver iosport (fd (use)))
(allow hal_telephony_server iosport (binder (call transfer)))
(allow hal_telephony_server iosport (fd (use)))
(allow hal_wifi_server iosport (binder (call transfer)))
(allow hal_audio_server iosport (binder (call transfer)))
(allow servicemanager iosport (dir (search)))
(allow servicemanager iosport (file (read open)))
(allow servicemanager iosport (process (getattr)))
(allow servicemanager iosport (binder (call transfer)))
(allow cameraserver iosport (binder (call transfer)))
(allow cameraserver iosport (fd (use)))
(allow hal_camera_server iosport (binder (call transfer)))
(allow hal_camera_server iosport (fd (use)))
(allow hal_gnss_server iosport (binder (call transfer)))
(allow hal_gnss_server iosport (fd (use)))
"""

BUILD_PROP_MARKER = "# iOSPort Bare-Init Native iOS 27.3 Configuration"
BUILD_PROP_ADDITIONS = f"""
{BUILD_PROP_MARKER}
persist.sys.usb.config=adb
debug.sf.nobootanimation=1
debug.sf.latch_unsignaled=1
audio.deep_buffer.media=false
ro.audio.flinger_standbytime_ms=30000
aaudio.mmap_policy=2
aaudio.mmap_exclusive_policy=2
aaudio.hw_burst_min_usec=1000
ro.surface_flinger.game_default_frame_rate_override=120
ro.iosport.mode=pure-ios-27.3-v4.0
ro.iosport.ios_build=24C69
ro.iosport.device=houji
"""

VENDOR_RC_CONTENT = """# iOSPort Full-Super Vendor Hardware Bridge Hooks (Xiaomi 14 / houji)

on boot
    chmod 0666 /sys/class/leds/led:torch_0/brightness
    chmod 0666 /sys/class/leds/led:torch_1/brightness
    chmod 0666 /sys/class/leds/led:torch_2/brightness
    chmod 0666 /sys/class/leds/led:torch_3/brightness
    chmod 0666 /sys/class/leds/led:switch_0/brightness
    chmod 0666 /sys/class/leds/led:switch_2/brightness
    chmod 0666 /sys/class/leds/led:switch/brightness
    chmod 0666 /sys/class/leds/flashlight/brightness
    chmod 0666 /sys/class/leds/torch-light0/brightness
    chmod 0666 /sys/class/backlight/panel0-backlight/brightness

on property:iosport.ready=1
    chmod 0666 /sys/class/leds/led:torch_0/brightness
    chmod 0666 /sys/class/leds/led:torch_1/brightness
    chmod 0666 /sys/class/leds/led:torch_2/brightness
    chmod 0666 /sys/class/leds/led:torch_3/brightness
    chmod 0666 /sys/class/leds/led:switch_0/brightness
    chmod 0666 /sys/class/leds/led:switch_2/brightness
    chmod 0666 /sys/class/leds/led:switch/brightness
    chmod 0666 /sys/class/leds/flashlight/brightness
    chmod 0666 /sys/class/leds/torch-light0/brightness
    chmod 0666 /sys/class/backlight/panel0-backlight/brightness
    write /sys/class/kgsl/kgsl-3d0/force_no_nap 1
    write /sys/class/kgsl/kgsl-3d0/idle_timer 80
"""

VENDOR_PROP_MARKER = "# iOSPort Full-Super Vendor 120Hz LTPO & Low-Latency Audio Tuning"
VENDOR_PROP_ADDITIONS = f"""
{VENDOR_PROP_MARKER}
ro.surface_flinger.use_content_detection_for_refresh_rate=false
ro.surface_flinger.set_idle_timer_ms=0
ro.surface_flinger.set_touch_timer_ms=0
ro.surface_flinger.set_display_power_timer_ms=0
ro.surface_flinger.game_default_frame_rate_override=120
debug.sf.frame_rate_multiple_threshold=120
vendor.display.idle_time=0
vendor.display.idle_time_inactive=0
# end of file
"""

EMPTY_PRODUCT_OVERLAY_DIRS = [
    "app",
    "priv-app",
    "overlay",
    "lib",
    "lib64",
    "bin",
    "framework",
    "media",
    "opcust",
]


def run_cmd(cmd) -> None:
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def escape_fc(path: str) -> str:
    return re.sub(r"([.+*?^$()\[\]{}|\\])", r"\\\1", path)


def read_lines_lf(path: Path) -> list[str]:
    return path.read_text(encoding="utf-8").splitlines()


def write_lines_lf(path: Path, lines: list[str]) -> None:
    path.write_bytes(("\n".join(lines) + "\n").encode("utf-8"))


def upsert_fs_config(lines: list[str], entries: list[tuple[str, int, int, str]]) -> list[str]:
    existing = {}
    out = []
    for line in lines:
        if not line.strip():
            continue
        key = line.split(" ", 1)[0]
        existing[key] = len(out)
        out.append(line)
    for rel, uid, gid, mode in entries:
        val = f"{rel} {uid} {gid} {mode}"
        if rel in existing:
            out[existing[rel]] = val
        else:
            existing[rel] = len(out)
            out.append(val)
    return out


def upsert_file_contexts(lines: list[str], entries: list[tuple[str, str]]) -> list[str]:
    existing = {}
    out = []
    for line in lines:
        if not line.strip():
            continue
        key = line.split(" ", 1)[0]
        existing[key] = len(out)
        out.append(line)
    for raw_path, label in entries:
        esc = escape_fc(raw_path)
        val = f"{esc} {label}"
        if esc in existing:
            out[existing[esc]] = val
        else:
            existing[esc] = len(out)
            out.append(val)
    return out


def parse_fs_options(opts_file: Path) -> list[str]:
    for line in opts_file.read_text(encoding="utf-8").splitlines():
        if line.startswith("mkfs.erofs options:"):
            return line.split(":", 1)[1].strip().split()
    raise RuntimeError(f"Missing mkfs.erofs options in {opts_file}")


def extract_system(system_out: Path) -> None:
    if system_out.exists():
        shutil.rmtree(system_out)
    system_out.mkdir(parents=True, exist_ok=True)
    run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "system.img", "-x", "-f", "-T0", "-o", system_out])


def extract_vendor(vendor_out: Path) -> None:
    if vendor_out.exists():
        shutil.rmtree(vendor_out)
    vendor_out.mkdir(parents=True, exist_ok=True)
    run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "vendor.img", "-x", "-f", "-T0", "-o", vendor_out])


def prepare_product_dir(product_orig_cfg: Path, product_out: Path) -> None:
    for d in (product_orig_cfg, product_out):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "product.img", "-x", "--only-cfg", "-o", product_orig_cfg])
    for subdir in ("/etc", "/lib", "/lib64", "/bin"):
        run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "product.img", "-X", subdir, "-r", "-o", product_out])


def stage_ios27_firmware(product_out: Path) -> None:
    print("[Step 4] Staging offline iOS 27.3 (24C69) firmware into product_out...", flush=True)
    prod_root = product_out / "product"
    fw_dir = prod_root / "ios_fw"
    fw_dir.mkdir(parents=True, exist_ok=True)

    for d in EMPTY_PRODUCT_OVERLAY_DIRS:
        (prod_root / d).mkdir(parents=True, exist_ok=True)

    # Copy pre-fetched AEA keys and reims-graphics.bundle
    for key_name in ("141-81742-101.dmg.aea.key", "141-80755-108.dmg.aea.key"):
        shutil.copy2(NATIVE_STAGE / "fw" / key_name, fw_dir / key_name)
    bundle_dst = fw_dir / "reims-graphics.bundle"
    if bundle_dst.exists():
        shutil.rmtree(bundle_dst)
    shutil.copytree(NATIVE_STAGE / "fw" / "reims-graphics.bundle", bundle_dst)

    # Stream-extract AEA and DeviceTree members from IPSW in 8 MB chunks
    members = {
        "141-81742-101.dmg.aea": "141-81742-101.dmg.aea",
        "141-80755-108.dmg.aea": "141-80755-108.dmg.aea",
        "Firmware/all_flash/DeviceTree.v63ap.im4p": "DeviceTree.v63ap.im4p",
    }
    chunk_size = 8 * 1024 * 1024
    with zipfile.ZipFile(IPSW_PATH, "r") as zf:
        for src_name, dst_name in members.items():
            info = zf.getinfo(src_name)
            dst_path = fw_dir / dst_name
            print(f"  + extracting {src_name} ({info.file_size:,} bytes) -> {dst_path}", flush=True)
            copied = 0
            with zf.open(info, "r") as src_f, open(dst_path, "wb") as dst_f:
                while True:
                    buf = src_f.read(chunk_size)
                    if not buf:
                        break
                    dst_f.write(buf)
                    copied += len(buf)
            if copied != info.file_size:
                raise RuntimeError(f"Size mismatch extracting {src_name}: {copied} != {info.file_size}")


def build_product_configs(product_orig_cfg: Path, product_out: Path) -> tuple[Path, Path, Path]:
    orig_cfg = product_orig_cfg / "config"
    orig_fs = {}
    for line in read_lines_lf(orig_cfg / "product_fs_config"):
        if line.strip():
            k = line.split(" ", 1)[0]
            orig_fs[k] = line
    orig_fc = {}
    for line in read_lines_lf(orig_cfg / "product_file_contexts"):
        if line.strip():
            k = line.split(" ", 1)[0]
            orig_fc[k] = line

    prod_root = product_out / "product"
    fs_lines = []
    fc_lines = []

    for root_key in ("/", "product/", "product/lost+found"):
        if root_key in orig_fs:
            fs_lines.append(orig_fs[root_key])
    for root_fc in ("/", "/product", "/product/", r"/product/lost\+found"):
        if root_fc in orig_fc:
            fc_lines.append(orig_fc[root_fc])

    all_paths = sorted(prod_root.rglob("*"), key=lambda p: p.relative_to(prod_root).as_posix())
    for p in all_paths:
        rel = p.relative_to(prod_root).as_posix()
        fs_key = f"product/{rel}"
        fc_raw = f"/product/{rel}"
        fc_esc = escape_fc(fc_raw)

        if fs_key in orig_fs:
            fs_lines.append(orig_fs[fs_key])
        else:
            if p.is_dir() or p.name == "reims-graphics":
                fs_lines.append(f"{fs_key} 0 0 0755")
            else:
                fs_lines.append(f"{fs_key} 0 0 0644")

        if fc_esc in orig_fc:
            fc_lines.append(orig_fc[fc_esc])
        else:
            fc_lines.append(f"{fc_esc} u:object_r:system_file:s0")

    out_cfg = product_out / "config"
    out_cfg.mkdir(parents=True, exist_ok=True)
    fs_path = out_cfg / "product_fs_config"
    fc_path = out_cfg / "product_file_contexts"
    write_lines_lf(fs_path, fs_lines)
    write_lines_lf(fc_path, fc_lines)
    return orig_cfg / "product_fs_options", fs_path, fc_path


def disable_zygote_rc(path: Path, service_name: str) -> None:
    lines = read_lines_lf(path)
    out = []
    in_target = False
    has_disabled = False
    for line in lines:
        if line.startswith("service "):
            if in_target and not has_disabled:
                out.append("    disabled")
            in_target = line.startswith(f"service {service_name} ")
            has_disabled = False
            out.append(line)
        elif in_target and line.strip() == "disabled":
            has_disabled = True
            out.append(line)
        else:
            out.append(line)
    if in_target and not has_disabled:
        out.append("    disabled")
    write_lines_lf(path, out)


def patch_system(system_out: Path) -> None:
    print("[Step 5] Patching system partition for Bare-Init iOS 27.3...", flush=True)
    sys_root = system_out / "system" / "system"

    # 1. Disable Zygote
    disable_zygote_rc(sys_root / "etc" / "init" / "hw" / "init.zygote64.rc", "zygote")
    disable_zygote_rc(sys_root / "etc" / "init" / "hw" / "init.zygote64_32.rc", "zygote_secondary")

    init_rc = sys_root / "etc" / "init" / "hw" / "init.rc"
    init_lines = read_lines_lf(init_rc)
    new_init_lines = []
    for line in init_lines:
        stripped = line.strip()
        if stripped in ("start zygote", "start zygote_secondary"):
            new_init_lines.append("    # disabled by iosport: " + stripped)
        else:
            new_init_lines.append(line)
    write_lines_lf(init_rc, new_init_lines)
    bootanim_rc = sys_root / "etc" / "init" / "bootanim.rc"
    if bootanim_rc.exists():
        bootanim_rc.write_bytes(b"# disabled by iosport (pure Apple boot logo)\n")
    print("  + disabled zygote, zygote_secondary, and HyperOS bootanim in init*.rc")

    # 2. Patch SELinux CIL + plat_file_contexts + sha256
    selinux_dir = sys_root / "etc" / "selinux"
    cil_path = selinux_dir / "plat_sepolicy.cil"
    cil_text = cil_path.read_text(encoding="utf-8")
    if CIL_MARKER in cil_text:
        cil_text = cil_text[:cil_text.index(CIL_MARKER)]
    if not cil_text.endswith("\n"):
        cil_text += "\n"
    cil_text += CIL_BLOCK.lstrip("\n")
    cil_path.write_bytes(cil_text.encode("utf-8"))
    if cil_text.count("(") != cil_text.count(")"):
        raise RuntimeError("Unbalanced parentheses in plat_sepolicy.cil!")

    plat_fc = selinux_dir / "plat_file_contexts"
    plat_fc_lines = [
        line for line in read_lines_lf(plat_fc)
        if line != "/system/ios/bin/iosport-compositor u:object_r:iosport_exec:s0"
    ]
    for plat_fc_entry in (
        "/system/bin/iosport-boot u:object_r:iosport_exec:s0",
        "/system/bin/iosport-compositor u:object_r:iosport_exec:s0",
        "/system/bin/iosport-hald u:object_r:iosport_exec:s0",
        "/data/ios27(/.*)? u:object_r:iosport_data_file:s0",
    ):
        if plat_fc_entry not in plat_fc_lines:
            plat_fc_lines.append(plat_fc_entry)
    write_lines_lf(plat_fc, plat_fc_lines)

    cil_sha = hashlib.sha256(cil_path.read_bytes()).hexdigest()
    (selinux_dir / "plat_sepolicy_and_mapping.sha256").write_bytes((cil_sha + "\n").encode("utf-8"))
    print(f"  + patched plat_sepolicy.cil, plat_file_contexts, sha256={cil_sha[:16]}...")

    # 3. Install native binaries, ADB pre-auth key, and init service
    fs_entries: list[tuple[str, int, int, str]] = []
    fc_entries: list[tuple[str, str]] = []

    def add_sys(rel: str, uid: int, gid: int, mode: str, label: str = "u:object_r:system_file:s0") -> None:
        fs_entries.append((f"system/system/{rel}", uid, gid, mode))
        fc_entries.append((f"/system/system/{rel}", label))

    for sysbin_name in ("iosport-boot", "iosport-compositor", "iosport-hald"):
        shutil.copy2(NATIVE_BUILD / sysbin_name, sys_root / "bin" / sysbin_name)
        add_sys(f"bin/{sysbin_name}", 0, 0, "0755", "u:object_r:iosport_exec:s0")

    sysbin_sources = {
        "ikernel": NATIVE_BUILD / "ikernel",
        "fwprep": NATIVE_BUILD / "fwprep",
        "gpu-host": NATIVE_STAGE / "bin" / "gpu-host",
        "reims-vgpu-compile": NATIVE_STAGE / "bin" / "reims-vgpu-compile",
        "display-relay": NATIVE_STAGE / "bin" / "display-relay",
    }
    for name, src in sysbin_sources.items():
        shutil.copy2(src, sys_root / "bin" / name)
        add_sys(f"bin/{name}", 0, 0, "0755", "u:object_r:system_file:s0")

    shutil.copy2(NATIVE_STAGE / "lib" / "libreims_vgpu.so", sys_root / "lib64" / "libreims_vgpu.so")
    add_sys("lib64/libreims_vgpu.so", 0, 0, "0644", "u:object_r:system_lib_file:s0")

    adb_pub = Path(os.environ.get("USERPROFILE", "")) / ".android" / "adbkey.pub"
    if adb_pub.exists():
        shutil.copy2(adb_pub, sys_root / "etc" / "iosport_adb_key")
        add_sys("etc/iosport_adb_key", 0, 0, "0644", "u:object_r:system_file:s0")
        print(f"  + embedded pre-authorized ADB public key ({adb_pub.stat().st_size} B)")

    ios_lib_dir = sys_root / "ios" / "lib"
    ios_lib_dir.mkdir(parents=True, exist_ok=True)
    add_sys("ios", 0, 0, "0755")
    add_sys("ios/lib", 0, 0, "0755")

    turnip_libs = (
        "libidroid_vulkan.so",
        "libvulkan_freedreno.so",
        "libfile_redirect_hook.so",
        "libgsl_alloc_hook.so",
        "libhook_impl.so",
        "libmain_hook.so",
    )
    for lib_name in turnip_libs:
        shutil.copy2(NATIVE_STAGE / "lib" / lib_name, ios_lib_dir / lib_name)
        add_sys(f"ios/lib/{lib_name}", 0, 0, "0644")

    # Stage iDroidAudio.driver & guest daemons under /system/ios/assets/
    assets_root = sys_root / "ios" / "assets"
    aud_dst = assets_root / "audio" / "iDroidAudio.driver"
    daemons_dst = assets_root / "daemons"
    aud_dst.mkdir(parents=True, exist_ok=True)
    daemons_dst.mkdir(parents=True, exist_ok=True)
    add_sys("ios/assets", 0, 0, "0755")
    add_sys("ios/assets/audio", 0, 0, "0755")
    add_sys("ios/assets/audio/iDroidAudio.driver", 0, 0, "0755")
    add_sys("ios/assets/daemons", 0, 0, "0755")

    aud_src = NATIVE_STAGE / "assets" / "audio" / "iDroidAudio.driver"
    for fname, mode in (("Info.plist", "0644"), ("iDroidAudio", "0755")):
        shutil.copy2(aud_src / fname, aud_dst / fname)
        add_sys(f"ios/assets/audio/iDroidAudio.driver/{fname}", 0, 0, mode)

    daemons_src = NATIVE_STAGE / "assets" / "daemons"
    for dfile in sorted(daemons_src.iterdir()):
        if dfile.is_file():
            shutil.copy2(dfile, daemons_dst / dfile.name)
            add_sys(f"ios/assets/daemons/{dfile.name}", 0, 0, "0755")

    cam_dst = assets_root / "camera"
    cam_dst.mkdir(parents=True, exist_ok=True)
    shutil.copy2(NATIVE_STAGE / "assets" / "camera" / "ISP.mediacapture", cam_dst / "ISP.mediacapture")
    add_sys("ios/assets/camera", 0, 0, "0755")
    add_sys("ios/assets/camera/ISP.mediacapture", 0, 0, "0755")

    gpu_bundle_src = NATIVE_STAGE / "assets" / "gpu" / "reims-graphics.bundle"
    gpu_bundle_dst = assets_root / "gpu" / "reims-graphics.bundle"
    if gpu_bundle_dst.exists():
        shutil.rmtree(gpu_bundle_dst)
    (gpu_bundle_dst / "_CodeSignature").mkdir(parents=True, exist_ok=True)
    add_sys("ios/assets/gpu", 0, 0, "0755")
    add_sys("ios/assets/gpu/reims-graphics.bundle", 0, 0, "0755")
    add_sys("ios/assets/gpu/reims-graphics.bundle/_CodeSignature", 0, 0, "0755")
    for rel_name, fmode in (
        ("reims-graphics", "0755"),
        ("Info.plist", "0644"),
        ("wire-version-3", "0644"),
        ("_CodeSignature/CodeResources", "0644"),
    ):
        sfile = gpu_bundle_src / rel_name
        if sfile.exists():
            shutil.copy2(sfile, gpu_bundle_dst / rel_name)
            add_sys(f"ios/assets/gpu/reims-graphics.bundle/{rel_name}", 0, 0, fmode)

    rc_path = sys_root / "etc" / "init" / "iosport.rc"
    rc_path.write_bytes(IOSPORT_RC.encode("utf-8"))
    add_sys("etc/init/iosport.rc", 0, 0, "0644")

    # 4. Patch build.prop (preserve LF and 0600)
    bp_path = sys_root / "build.prop"
    bp_text = bp_path.read_text(encoding="utf-8")
    if BUILD_PROP_MARKER in bp_text:
        bp_text = bp_text[:bp_text.index(BUILD_PROP_MARKER)]
    if not bp_text.endswith("\n"):
        bp_text += "\n"
    bp_text += BUILD_PROP_ADDITIONS.lstrip("\n")
    bp_path.write_bytes(bp_text.encode("utf-8"))

    # 5. Update system_fs_config & system_file_contexts
    cfg_dir = system_out / "config"
    fs_cfg = cfg_dir / "system_fs_config"
    fc_cfg = cfg_dir / "system_file_contexts"
    write_lines_lf(fs_cfg, upsert_fs_config(read_lines_lf(fs_cfg), fs_entries))
    write_lines_lf(fc_cfg, upsert_file_contexts(read_lines_lf(fc_cfg), fc_entries))
    print(f"  + installed native iOS 27.3 runtime ({len(fs_entries)} EROFS entries)")


def patch_vendor(vendor_out: Path) -> None:
    print("[Step 5b] Patching vendor partition for Full-Super 120Hz LTPO, <20ms Audio & Hardware HALs...", flush=True)
    vnd_root = vendor_out / "vendor"

    # 1. Lock 120Hz LTPO floor across all thermal levels 1..10
    tfps_path = vnd_root / "etc" / "display" / "thermallevel_to_fps.xml"
    if tfps_path.exists():
        tfps_txt = tfps_path.read_text(encoding="utf-8")
        tfps_txt = tfps_txt.replace('fps="90"', 'fps="120"').replace('fps="60"', 'fps="120"')
        tfps_path.write_bytes(tfps_txt.encode("utf-8"))

    # 2. Neutralize 80ms deep_buffer DSP mixer across vendor audio policy XMLs
    for ap_xml in vnd_root.joinpath("etc").rglob("*audio_policy_configuration*.xml"):
        raw = ap_xml.read_bytes()
        if b"AUDIO_OUTPUT_FLAG_DEEP_BUFFER" in raw:
            ap_xml.write_bytes(raw.replace(b"AUDIO_OUTPUT_FLAG_DEEP_BUFFER", b"AUDIO_OUTPUT_FLAG_NONE"))

    # 3. Patch vendor/build.prop for low-latency audio & locked 120Hz refresh
    vbp_path = vnd_root / "build.prop"
    vbp_txt = vbp_path.read_text(encoding="utf-8")
    replacements = {
        "ro.audio.flinger_standbytime_ms=2000": "ro.audio.flinger_standbytime_ms=30000",
        "audio.offload.video=true": "audio.offload.video=false",
        "vendor.audio.offload.track.enable=true": "vendor.audio.offload.track.enable=false",
        "audio.deep_buffer.media=true": "audio.deep_buffer.media=false",
        "vendor.audio.hal.output.suspend.supported=true": "vendor.audio.hal.output.suspend.supported=false",
        "aaudio.hw_burst_min_usec=2000": "aaudio.hw_burst_min_usec=1000",
        "vendor.display.enable_dpps_dynamic_fps=1": "vendor.display.enable_dpps_dynamic_fps=0",
        "ro.audio.spatializer_enabled=true": "ro.audio.spatializer_enabled=false",
        "ro.audio.stereo_spatialization_enabled=true": "ro.audio.stereo_spatialization_enabled=false",
    }
    for old_kv, new_kv in replacements.items():
        vbp_txt = vbp_txt.replace(old_kv, new_kv)
    if VENDOR_PROP_MARKER in vbp_txt:
        vbp_txt = vbp_txt[:vbp_txt.index(VENDOR_PROP_MARKER)]
    elif "# end of file" in vbp_txt:
        vbp_txt = vbp_txt[:vbp_txt.rindex("# end of file")]
    if not vbp_txt.endswith("\n"):
        vbp_txt += "\n"
    vbp_txt += VENDOR_PROP_ADDITIONS.lstrip("\n")
    vbp_path.write_bytes(vbp_txt.encode("utf-8"))

    # 4. Install /vendor/etc/init/iosport_vendor.rc & update vendor EROFS configs
    vrc_path = vnd_root / "etc" / "init" / "iosport_vendor.rc"
    vrc_path.write_bytes(VENDOR_RC_CONTENT.encode("utf-8"))

    vcfg_dir = vendor_out / "config"
    vfs_cfg = vcfg_dir / "vendor_fs_config"
    vfc_cfg = vcfg_dir / "vendor_file_contexts"
    write_lines_lf(vfs_cfg, upsert_fs_config(read_lines_lf(vfs_cfg), [
        ("vendor/etc/init/iosport_vendor.rc", 0, 0, "0644"),
    ]))
    write_lines_lf(vfc_cfg, upsert_file_contexts(read_lines_lf(vfc_cfg), [
        ("/vendor/etc/init/iosport_vendor.rc", "u:object_r:vendor_configs_file:s0"),
    ]))
    print("  + patched vendor (120Hz LTPO locked, <20ms audio policy, iosport_vendor.rc)")


def repack_vendor(vendor_out: Path, out_img: Path) -> None:
    opts = parse_fs_options(vendor_out / "config" / "vendor_fs_options")
    flags = []
    i = 0
    while i < len(opts):
        tok = opts[i]
        if tok.startswith("--fs-config-file=") or tok.startswith("--file-contexts="):
            i += 1
        elif tok in ("-T", "-U", "-C", "-b"):
            flags.extend([tok, opts[i + 1]])
            i += 2
        elif tok.startswith("-z") or tok.startswith("--mount-point="):
            flags.append(tok)
            i += 1
        else:
            i += 1
    if out_img.exists():
        out_img.unlink()
    run_mkfs_logged([
        MKFS_EROFS,
        *flags,
        f"--fs-config-file={(vendor_out / 'config' / 'vendor_fs_config').as_posix()}",
        f"--file-contexts={(vendor_out / 'config' / 'vendor_file_contexts').as_posix()}",
        out_img.as_posix(),
        (vendor_out / "vendor").as_posix(),
    ], WORK_DIR / "mkfs_vendor.log")


def run_mkfs_logged(cmd, log_path: Path) -> None:
    print("+", " ".join(str(c) for c in cmd), f"(log -> {log_path})", flush=True)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with open(log_path, "wb") as lf:
        res = subprocess.run([str(c) for c in cmd], stdout=lf, stderr=subprocess.STDOUT)
    if res.returncode != 0:
        tail = "\n".join(log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-30:])
        raise RuntimeError(f"mkfs.erofs failed (rc={res.returncode}):\n{tail}")


def repack_system(system_out: Path, out_img: Path) -> None:
    opts = parse_fs_options(system_out / "config" / "system_fs_options")
    flags = []
    i = 0
    while i < len(opts):
        tok = opts[i]
        if tok.startswith("--fs-config-file=") or tok.startswith("--file-contexts="):
            i += 1
        elif tok in ("-T", "-U", "-C", "-b"):
            flags.extend([tok, opts[i + 1]])
            i += 2
        elif tok.startswith("-z") or tok.startswith("--mount-point="):
            flags.append(tok)
            i += 1
        else:
            i += 1
    if out_img.exists():
        out_img.unlink()
    run_mkfs_logged([
        MKFS_EROFS,
        *flags,
        f"--fs-config-file={(system_out / 'config' / 'system_fs_config').as_posix()}",
        f"--file-contexts={(system_out / 'config' / 'system_file_contexts').as_posix()}",
        out_img.as_posix(),
        (system_out / "system").as_posix(),
    ], WORK_DIR / "mkfs_system.log")


def repack_product_uncompressed(opts_file: Path, fs_cfg: Path, fc_cfg: Path, prod_dir: Path, out_img: Path) -> None:
    opts = parse_fs_options(opts_file)
    flags = []
    i = 0
    while i < len(opts):
        tok = opts[i]
        if tok in ("-T", "-U", "-b"):
            flags.extend([tok, opts[i + 1]])
            i += 2
        elif tok == "-C":
            i += 2
        elif tok.startswith("-z"):
            i += 1
        elif tok.startswith("--mount-point="):
            flags.append(tok)
            i += 1
        else:
            i += 1
    if out_img.exists():
        out_img.unlink()
    run_mkfs_logged([
        MKFS_EROFS,
        *flags,
        f"--fs-config-file={fs_cfg.as_posix()}",
        f"--file-contexts={fc_cfg.as_posix()}",
        out_img.as_posix(),
        prod_dir.as_posix(),
    ], WORK_DIR / "mkfs_product.log")


def create_dsu_zip(system_img: Path, vendor_img: Path, product_img: Path, zip_path: Path) -> None:
    print(f"[Step 6] Packing ZIP_STORED Full-Super DSU archive: {zip_path}", flush=True)
    if zip_path.exists():
        zip_path.unlink()
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
        zf.write(system_img, "system.img")
        zf.write(vendor_img, "vendor.img")
        zf.write(product_img, "product.img")
    print(f"  + packed {zip_path} ({zip_path.stat().st_size:,} bytes)", flush=True)


def main():
    parser = argparse.ArgumentParser(description="Build Full-Super Bare-Init Native iOS 27.3 DSU ROM")
    parser.add_argument("--skip-extract", action="store_true", help="Reuse existing extracted work directories")
    parser.add_argument("--system-only", "--keep-product", dest="system_only", action="store_true",
                        help="Rebuild system.img + vendor.img + DSU zip while keeping existing >12 GB product.img")
    args = parser.parse_args()

    out_system = IOSPORT_DIR / "system.img"
    out_vendor = IOSPORT_DIR / "vendor.img"
    out_product = IOSPORT_DIR / "product.img"
    out_zip = IOSPORT_DIR / "iosport-27.3-native-dsu.zip"

    required = [
        EXTRACT_EROFS, MKFS_EROFS,
        SUPER_DIR / "system.img", SUPER_DIR / "vendor.img",
        NATIVE_BUILD / "ikernel", NATIVE_BUILD / "fwprep",
        NATIVE_BUILD / "iosport-compositor", NATIVE_BUILD / "iosport-boot",
        NATIVE_BUILD / "iosport-hald",
        NATIVE_STAGE / "bin" / "gpu-host", NATIVE_STAGE / "bin" / "reims-vgpu-compile",
        NATIVE_STAGE / "bin" / "display-relay",
        NATIVE_STAGE / "lib" / "libreims_vgpu.so", NATIVE_STAGE / "lib" / "libidroid_vulkan.so",
        NATIVE_STAGE / "lib" / "libvulkan_freedreno.so", NATIVE_STAGE / "lib" / "libfile_redirect_hook.so",
        NATIVE_STAGE / "lib" / "libgsl_alloc_hook.so", NATIVE_STAGE / "lib" / "libhook_impl.so",
        NATIVE_STAGE / "lib" / "libmain_hook.so",
        NATIVE_STAGE / "assets" / "audio" / "iDroidAudio.driver" / "Info.plist",
        NATIVE_STAGE / "assets" / "audio" / "iDroidAudio.driver" / "iDroidAudio",
        NATIVE_STAGE / "assets" / "camera" / "ISP.mediacapture",
        NATIVE_STAGE / "assets" / "gpu" / "reims-graphics.bundle" / "reims-graphics",
        NATIVE_STAGE / "assets" / "daemons" / "idroid-dns",
    ]
    if not args.system_only:
        required.extend([
            IPSW_PATH, SUPER_DIR / "product.img",
            NATIVE_STAGE / "fw" / "141-81742-101.dmg.aea.key",
            NATIVE_STAGE / "fw" / "141-80755-108.dmg.aea.key",
        ])
    for r in required:
        if not r.exists():
            raise FileNotFoundError(f"Missing required build input: {r}")

    if args.system_only:
        if not out_product.exists() or out_product.stat().st_size < 12_000_000_000:
            raise RuntimeError(f"--system-only requested, but {out_product} is missing or <12 GB!")
    if out_zip.exists():
        print(f"[Disk] Removing old archive {out_zip} first...", flush=True)
        out_zip.unlink()

    system_out = WORK_DIR / "system_out"
    vendor_out = WORK_DIR / "vendor_out"
    product_orig_cfg = WORK_DIR / "product_orig_cfg"
    product_out = WORK_DIR / "product_out"

    if not args.skip_extract:
        extract_system(system_out)
        extract_vendor(vendor_out)
        if not args.system_only:
            prepare_product_dir(product_orig_cfg, product_out)
            stage_ios27_firmware(product_out)
    elif not (vendor_out / "vendor" / "build.prop").exists():
        extract_vendor(vendor_out)

    patch_system(system_out)
    repack_system(system_out, out_system)

    patch_vendor(vendor_out)
    repack_vendor(vendor_out, out_vendor)

    if not args.system_only:
        opts_file, prod_fs, prod_fc = build_product_configs(product_orig_cfg, product_out)
        repack_product_uncompressed(opts_file, prod_fs, prod_fc, product_out / "product", out_product)

    create_dsu_zip(out_system, out_vendor, out_product, out_zip)
    print("Full-Super Bare-Init Native iOS 27.3 DSU v4.0 build completed!", flush=True)


if __name__ == "__main__":
    main()
