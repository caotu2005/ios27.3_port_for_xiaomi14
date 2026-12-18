#!/usr/bin/env python3
r"""
Build Xiaomi 14 (houji) Boot-to-iOS DSU images from read-only super partitions.

Outputs in d:\iosport\:
  - system.img (patched HyperOS system + embedded iDroid v0.10 + iOSPortLauncher)
  - product.img (conservatively debloated HyperOS product)
  - iosport-houji-dsu.zip (ZIP_STORED DSU package containing system.img & product.img)
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

SUPER_DIR = Path(r"D:\MioKitchen\super")
TOOLS_DIR = Path(r"D:\MioKitchen\bin\Windows\AMD64")
EXTRACT_EROFS = TOOLS_DIR / "extract.erofs.exe"
MKFS_EROFS = TOOLS_DIR / "mkfs.erofs.exe"

IOSPORT_DIR = Path(r"D:\iosport")
IDROID_APK = IOSPORT_DIR / "downloads" / "iDroid-v0.10.apk"
LAUNCHER_APK = IOSPORT_DIR / "launcher" / "build" / "iOSPortLauncher.apk"
WORK_DIR = IOSPORT_DIR / "work"

SYSCONFIG_XML = """<?xml version="1.0" encoding="utf-8"?>
<config>
    <allow-in-power-save package="dev.idroid.panel" />
    <allow-in-data-usage-save package="dev.idroid.panel" />
    <app-standby-exempt package="dev.idroid.panel" />
    <allow-in-power-save package="com.iosport.launcher" />
    <app-standby-exempt package="com.iosport.launcher" />
</config>
"""

DEFAULT_PERMS_XML = """<?xml version="1.0" encoding="utf-8"?>
<exceptions>
  <exception package="dev.idroid.panel">
    <permission name="android.permission.CAMERA" fixed="false"/>
    <permission name="android.permission.RECORD_AUDIO" fixed="false"/>
    <permission name="android.permission.ACCESS_FINE_LOCATION" fixed="false"/>
    <permission name="android.permission.ACCESS_COARSE_LOCATION" fixed="false"/>
    <permission name="android.permission.POST_NOTIFICATIONS" fixed="false"/>
  </exception>
</exceptions>
"""

BUILD_PROP_MARKER = "# iOSPort DSU Configuration (Xiaomi 14 houji / iDroid v0.10)"
BUILD_PROP_ADDITIONS = f"""
{BUILD_PROP_MARKER}
persist.sys.fflag.override.settings_enable_monitor_phantom_procs=false
ro.iosport.version=0.1-dsu-ios27.2.1
ro.iosport.device=houji
"""

PRODUCT_DEBLOAT_DIRS = [
    # app/
    "app/AnalyticsCore",
    "app/MSA-Global",
    "app/MiBugReportOS3Global",
    "app/CatchLog",
    "app/DeviceStatisticsService",
    "app/PlayAutoInstallStubApp",
    "app/ThirdAppAssistantGlobal",
    "app/Chrome64",
    "app/Drive",
    "app/Gmail2",
    "app/Maps",
    "app/Meet",
    "app/Photos",
    "app/Videos",
    "app/YTMusic",
    "app/Calendar",
    "app/MIUIHealthGlobal",
    "app/MIUICloudService",
    "app/MIUIMiCloudSync",
    "app/MIUISystemAppUpdater",
    "app/Updater",
    "app/PhotoTable",
    "app/RideModeAudio",
    "app/DeviceInfoQR",
    # data-app/
    "data-app/MIMediaEditorGlobal",
    "data-app/MIUICalculatorGlobal",
    "data-app/MIUIDeskClockGlobal",
    "data-app/MIUINotes",
    "data-app/MIUIScreenRecorder",
    "data-app/MIUIWeatherGlobal",
    "data-app/MiGalleryLockScreenGlobalOs3",
    # pangu/system/priv-app/
    "pangu/system/priv-app/facebook-installer",
    "pangu/system/priv-app/facebook-services",
    # priv-app/
    "priv-app/AndroidAutoStub",
    "priv-app/FamilyLinkParentalControls",
    "priv-app/MIUICleanMasterGlobal-cleaner",
    "priv-app/MIUICloudBackupGlobal",
    "priv-app/MIUIMusicGlobal",
    "priv-app/PersonalSafety",
    "priv-app/Wellbeing",
]


def run_cmd(cmd, cwd=None):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], cwd=cwd, check=True)


def escape_fc(path: str) -> str:
    return re.sub(r"([.+*?^$()\[\]{}|\\])", r"\\\1", path)


def read_lines_lf(path: Path) -> list[str]:
    return path.read_text(encoding="utf-8").splitlines()


def write_lines_lf(path: Path, lines: list[str]) -> None:
    content = "\n".join(lines) + "\n"
    path.write_bytes(content.encode("utf-8"))


def upsert_fs_config(lines: list[str], new_entries: list[tuple[str, int, int, str]]) -> list[str]:
    existing = {}
    out = []
    for idx, line in enumerate(lines):
        if not line.strip():
            continue
        key = line.split(" ", 1)[0]
        existing[key] = idx
        out.append(line)
    for rel, uid, gid, mode in new_entries:
        formatted = f"{rel} {uid} {gid} {mode}"
        if rel in existing:
            out[existing[rel]] = formatted
        else:
            existing[rel] = len(out)
            out.append(formatted)
    return out


def upsert_file_contexts(lines: list[str], new_entries: list[tuple[str, str]]) -> list[str]:
    existing = {}
    out = []
    for idx, line in enumerate(lines):
        if not line.strip():
            continue
        key = line.split(" ", 1)[0]
        existing[key] = idx
        out.append(line)
    for raw_path, label in new_entries:
        escaped = escape_fc(raw_path)
        formatted = f"{escaped} {label}"
        if escaped in existing:
            out[existing[escaped]] = formatted
        else:
            existing[escaped] = len(out)
            out.append(formatted)
    return out


def extract_images(system_out: Path, product_out: Path) -> None:
    system_out.mkdir(parents=True, exist_ok=True)
    product_out.mkdir(parents=True, exist_ok=True)
    run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "system.img", "-x", "-f", "-T0", "-o", system_out])
    run_cmd([EXTRACT_EROFS, "-i", SUPER_DIR / "product.img", "-x", "-f", "-T0", "-o", product_out])


def patch_system(system_out: Path) -> None:
    print("[Step 4] Patching system partition...", flush=True)
    sys_root = system_out / "system" / "system"
    if not (sys_root / "build.prop").is_file():
        raise FileNotFoundError(f"Expected {sys_root / 'build.prop'} not found")

    fs_entries: list[tuple[str, int, int, str]] = []
    fc_entries: list[tuple[str, str]] = []

    def add_entry(rel_under_system_system: str, uid: int, gid: int, mode: str, label: str = "u:object_r:system_file:s0"):
        fs_key = f"system/system/{rel_under_system_system}"
        fc_key = f"/system/system/{rel_under_system_system}"
        fs_entries.append((fs_key, uid, gid, mode))
        fc_entries.append((fc_key, label))

    # 1. Embed iDroid v0.10 + extracted arm64 executable/shared native libs
    idroid_dir = sys_root / "app" / "iDroid"
    idroid_lib_dir = idroid_dir / "lib" / "arm64"
    idroid_lib_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(IDROID_APK, idroid_dir / "iDroid.apk")

    add_entry("app/iDroid", 0, 0, "0755")
    add_entry("app/iDroid/iDroid.apk", 0, 0, "0644")
    add_entry("app/iDroid/lib", 0, 0, "0755")
    add_entry("app/iDroid/lib/arm64", 0, 0, "0755")

    with zipfile.ZipFile(IDROID_APK, "r") as zf:
        so_names = sorted(
            n for n in zf.namelist()
            if n.startswith("lib/arm64-v8a/") and n.endswith(".so")
        )
        if not so_names:
            raise RuntimeError("No lib/arm64-v8a/*.so found inside iDroid APK")
        for member in so_names:
            fname = os.path.basename(member)
            (idroid_lib_dir / fname).write_bytes(zf.read(member))
            add_entry(f"app/iDroid/lib/arm64/{fname}", 0, 0, "0755")
            print(f"  + extracted {fname} (0755)")

    # 2. Embed iOSPortLauncher
    launcher_dir = sys_root / "app" / "iOSPortLauncher"
    launcher_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(LAUNCHER_APK, launcher_dir / "iOSPortLauncher.apk")
    add_entry("app/iOSPortLauncher", 0, 0, "0755")
    add_entry("app/iOSPortLauncher/iOSPortLauncher.apk", 0, 0, "0644")

    # 3. Sysconfig battery/standby exemptions
    sysconfig_file = sys_root / "etc" / "sysconfig" / "iosport-idroid.xml"
    sysconfig_file.parent.mkdir(parents=True, exist_ok=True)
    sysconfig_file.write_bytes(SYSCONFIG_XML.encode("utf-8"))
    add_entry("etc/sysconfig/iosport-idroid.xml", 0, 0, "0644")

    # 4. Default runtime permissions
    perms_file = sys_root / "etc" / "default-permissions" / "default-permissions-iosport.xml"
    perms_file.parent.mkdir(parents=True, exist_ok=True)
    perms_file.write_bytes(DEFAULT_PERMS_XML.encode("utf-8"))
    add_entry("etc/default-permissions/default-permissions-iosport.xml", 0, 0, "0644")

    # 5. Patch build.prop (preserve LF and 0600)
    build_prop = sys_root / "build.prop"
    bp_text = build_prop.read_text(encoding="utf-8")
    if BUILD_PROP_MARKER not in bp_text:
        if not bp_text.endswith("\n"):
            bp_text += "\n"
        bp_text += BUILD_PROP_ADDITIONS.lstrip("\n")
        build_prop.write_bytes(bp_text.encode("utf-8"))
        print("  + patched /system/build.prop")
    else:
        print("  = /system/build.prop already patched")

    # 6. Update system_fs_config and system_file_contexts
    cfg_dir = system_out / "config"
    fs_cfg = cfg_dir / "system_fs_config"
    fc_cfg = cfg_dir / "system_file_contexts"
    write_lines_lf(fs_cfg, upsert_fs_config(read_lines_lf(fs_cfg), fs_entries))
    write_lines_lf(fc_cfg, upsert_file_contexts(read_lines_lf(fc_cfg), fc_entries))
    print(f"  + updated system_fs_config & system_file_contexts ({len(fs_entries)} entries)")


def debloat_product(product_out: Path) -> None:
    print("[Step 5] Conservatively debloating product partition...", flush=True)
    prod_root = product_out / "product"
    removed_prefixes_fs = []
    removed_prefixes_fc = []

    for rel in PRODUCT_DEBLOAT_DIRS:
        target = prod_root / rel
        if target.exists():
            shutil.rmtree(target)
            print(f"  - removed product/{rel}")
        removed_prefixes_fs.append(f"product/{rel}")
        removed_prefixes_fc.append(f"/product/{escape_fc(rel)}")

    cfg_dir = product_out / "config"
    fs_cfg = cfg_dir / "product_fs_config"
    fc_cfg = cfg_dir / "product_file_contexts"

    def keep_fs(line: str) -> bool:
        if not line.strip():
            return False
        path = line.split(" ", 1)[0]
        return not any(path == p or path.startswith(p + "/") for p in removed_prefixes_fs)

    def keep_fc(line: str) -> bool:
        if not line.strip():
            return False
        path = line.split(" ", 1)[0]
        return not any(path == p or path.startswith(p + "/") for p in removed_prefixes_fc)

    old_fs = read_lines_lf(fs_cfg)
    new_fs = [l for l in old_fs if keep_fs(l)]
    write_lines_lf(fs_cfg, new_fs)

    old_fc = read_lines_lf(fc_cfg)
    new_fc = [l for l in old_fc if keep_fc(l)]
    write_lines_lf(fc_cfg, new_fc)
    print(f"  + pruned product_fs_config ({len(old_fs)} -> {len(new_fs)}) & product_file_contexts ({len(old_fc)} -> {len(new_fc)})")


def parse_fs_options(opts_file: Path) -> list[str]:
    text = opts_file.read_text(encoding="utf-8")
    for line in text.splitlines():
        if line.startswith("mkfs.erofs options:"):
            raw = line.split(":", 1)[1].strip()
            return raw.split()
    raise RuntimeError(f"Could not find mkfs.erofs options in {opts_file}")


def repack_erofs(out_img: Path, opts_file: Path, fs_config: Path, file_contexts: Path, src_dir: Path) -> None:
    raw_opts = parse_fs_options(opts_file)
    # Keep compression/cluster/timestamp/uuid/mount-point flags from extract.erofs,
    # replacing config paths and output/source arguments cleanly.
    flags = []
    i = 0
    while i < len(raw_opts):
        tok = raw_opts[i]
        if tok.startswith("--fs-config-file=") or tok.startswith("--file-contexts="):
            i += 1
            continue
        if tok in ("-T", "-U", "-C", "-b"):
            flags.extend([tok, raw_opts[i + 1]])
            i += 2
            continue
        if tok.startswith("-z") or tok.startswith("--mount-point="):
            flags.append(tok)
            i += 1
            continue
        i += 1

    if out_img.exists():
        out_img.unlink()

    cmd = [
        MKFS_EROFS,
        *flags,
        f"--fs-config-file={fs_config.as_posix()}",
        f"--file-contexts={file_contexts.as_posix()}",
        out_img.as_posix(),
        src_dir.as_posix(),
    ]
    run_cmd(cmd)


def create_dsu_zip(system_img: Path, product_img: Path, zip_path: Path) -> None:
    print(f"[Step 6] Creating ZIP_STORED DSU archive: {zip_path}", flush=True)
    if zip_path.exists():
        zip_path.unlink()
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
        zf.write(system_img, "system.img")
        zf.write(product_img, "product.img")
    print(f"  + created {zip_path} ({zip_path.stat().st_size:,} bytes)")


def main():
    parser = argparse.ArgumentParser(description="Build Xiaomi 14 (houji) Boot-to-iOS DSU package")
    parser.add_argument("--skip-extract", action="store_true", help="Reuse existing extracted work/ directories")
    parser.add_argument("--skip-zip", action="store_true", help="Skip creating iosport-houji-dsu.zip")
    args = parser.parse_args()

    for req in (EXTRACT_EROFS, MKFS_EROFS, IDROID_APK, LAUNCHER_APK, SUPER_DIR / "system.img", SUPER_DIR / "product.img"):
        if not req.is_file():
            raise FileNotFoundError(f"Missing required file: {req}")

    system_out = WORK_DIR / "system_out"
    product_out = WORK_DIR / "product_out"

    if not args.skip_extract:
        extract_images(system_out, product_out)
    else:
        print("Skipping extraction (reusing existing work/ directories)...", flush=True)

    patch_system(system_out)
    debloat_product(product_out)

    out_system = IOSPORT_DIR / "system.img"
    out_product = IOSPORT_DIR / "product.img"
    out_zip = IOSPORT_DIR / "iosport-houji-dsu.zip"

    print("[Step 6] Repacking EROFS images...", flush=True)
    repack_erofs(
        out_system,
        system_out / "config" / "system_fs_options",
        system_out / "config" / "system_fs_config",
        system_out / "config" / "system_file_contexts",
        system_out / "system",
    )
    repack_erofs(
        out_product,
        product_out / "config" / "product_fs_options",
        product_out / "config" / "product_fs_config",
        product_out / "config" / "product_file_contexts",
        product_out / "product",
    )

    if not args.skip_zip:
        create_dsu_zip(out_system, out_product, out_zip)

    print("Build finished successfully!", flush=True)


if __name__ == "__main__":
    main()
