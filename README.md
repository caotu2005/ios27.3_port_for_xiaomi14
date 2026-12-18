# iOSPort — Pure Bare-Init iOS 27.3 (`24C69` / `iPhone19,2`) DSU on Xiaomi 14 (`houji`)

Dự án nghiên cứu / Proof-of-Concept port **iOS 27.3 (`24C69`, `iPhone19,2` / `V63AP` `VN/A`, `arm64e_x1`)** chạy trực tiếp ở chế độ **Bare-Init** qua **DSU Sideloader** trên **Xiaomi 14 (`houji`)** (HyperOS 3.0.305 TW, Linux kernel `6.1.157`, Snapdragon 8 Gen 3, Adreno 750) — **tắt hoàn toàn Zygote, SystemServer và giao diện Android**, can thiệp trong phạm vi phân vùng `super` (`system.img`, `vendor.img`, `product.img`), không flash fastboot hay đụng chạm phân vùng gốc của máy.

> **Trạng thái dự án:** Ngừng phát triển (Archived Proof-of-Concept ở phiên bản `pure-ios-27.3-v4.0`). Mã nguồn được mở theo giấy phép **GPL-3.0-or-later** (kế thừa từ thượng nguồn [tiann/iDroid](https://github.com/tiann/iDroid)) để cộng đồng tham khảo hoặc phát triển tiếp.

---

## 1. Kiến trúc hệ thống (`pure-ios-27.3-v4.0` Full-Super DSU)

```text
Linux 6.1.157 (boot.img gốc của Xiaomi 14 — không chỉnh sửa)
  └── Full-Super DSU: system.img + vendor.img + product.img (/init — tắt Zygote & bootanim)
        ├── Vendor HAL nền (servicemanager, surfaceflinger 120Hz LTPO, Adreno 750, audioserver, qcrilNrd, IWifi, cameraserver, batterysecret)
        ├── /system/bin/iosport-compositor (Apple Boot Logo + thanh tiến trình chuẩn Apple, Touch/Key evdev, OLED blank/Tap-to-Wake, 6px Dynamic Island crop, 120Hz SurfaceControl)
        ├── /system/bin/iosport-boot (Orchestrator Bare-Init, giải nén & chuẩn bị rootfs iOS 27.3 offline từ /product/ios_fw, P-core CPU 2..7, khởi chạy gpu-host & ikernel)
        ├── /system/bin/iosport-hald (AAudio + AudioSystem volume, Pin & sạc nhanh 90W HyperCharge, Wi-Fi IWifi + wpa_supplicant + DHCPv4, Dual-SIM 4G/5G qcrilNrd AIDL V2, Camera2 NDK, PMIC Torch, Mic, Location)
        └── /system/bin/ikernel -> /sbin/launchd -> SpringBoard (iOS 27.3 build 24C69)
```

---

## 2. Cấu trúc thư mục mã nguồn

- `native/src/`
  - `iosport_boot.cpp`: Trình điều phối khởi động Bare-Init (`/system/bin/iosport-boot`).
  - `iosport_compositor.cpp`: Compositor hiển thị `ASurfaceControl` 120Hz, Apple Boot Logo và đọc cảm ứng/phím cứng `/dev/input/event*`.
  - `iosport_hald.cpp`: Daemon cầu nối phần cứng gốc của Xiaomi 14 sang `ikernel` (`audio.sock`, `volume.sock`, `battery.sock`, `wifi.sock`, `torch.sock`, `camera.sock`, `network-v4`, `network-dns`).
- `src/iDroid/`: Mã nguồn `ikernel`, `fwprep` và guest plugins đã được vá cho **iOS 27.3 (`24C69`, `iPhone19,2` / `V63AP` `arm64e_x1`)** (xem bản diff tổng hợp tại `patches/idroid-ios27.3-houji.patch`).
- `native/stage/` & `native/build/`: Các thư viện/binary runtime ARM64 (`gpu-host`, `libreims_vgpu.so`, `libvulkan_freedreno.so` Turnip Adreno 750, `iDroidAudio.driver`, `ISP.mediacapture`, `idroid-dns`, `ikernel`, `fwprep`, `iosport-*`).
- `scripts/`
  - `build_native_ios27_dsu.py`: Script đóng gói EROFS `system.img`, `vendor.img`, `product.img` và tạo gói `iosport-27.3-native-dsu.zip`.
  - `adb_helper.ps1`: Công cụ PowerShell đẩy gói DSU, cấu hình nóng Wi-Fi/APN/vị trí và thu thập log chẩn đoán.

---

## 3. Những gì đã hoạt động & Giới hạn còn tồn đọng (Dành cho người phát triển tiếp)

### Đã hoạt động trên phần cứng Xiaomi 14 (`houji`)
- Boot thẳng logo Táo trên nền đen AMOLED -> vào thẳng Màn hình khóa & Màn hình chính **iOS 27.3 (`24C69`, iPhone 18 Pro `MV633VN/A`)**.
- Cảm ứng đa điểm, cử chỉ vuốt Home/Control Center, phím Nguồn tắt/bật màn hình AMOLED + Tap-to-Wake, phím Âm lượng, thanh trượt độ sáng màn hình, căn chỉnh Dynamic Island khớp mắt camera Xiaomi 14.
- Báo % pin thực, dòng/áp sạc và nhận sạc nhanh **90W HyperCharge** (`batterysecret`).
- **Wi-Fi**: Quét mạng xung quanh trong Cài đặt iOS, bắt tay `SIOCSA80211` (`IOC 20` / `IOC 24` / `IOC 25` mới của iOS 27.3) qua `wpa_supplicant` và cấp phát IP `DHCPv4` thành công.
- **4G/5G Dual-SIM (`qcrilNrd` AIDL V2)**: Tự động kích hoạt modem, kiểm tra kết nối thật bằng TLS 1.2 `ServerHello` và tự động chuyển khay SIM (failover SIM 1 -> SIM 2) khi SIM chính hết dung lượng data.
- **Âm thanh**: Xuất âm thanh loa ngoài qua `iDroidAudio.driver` -> `AAudio` kèm đồng bộ âm lượng `libaudioclient.so`.

### Các vấn đề cần xử lý tiếp nếu phát triển thêm
1. **Đồng hồ hệ thống năm `1970` chặn chứng chỉ HTTPS/TLS (`CAP_SYS_TIME`)**:
   - RTC phần cứng Qualcomm khởi tạo ở tháng `02/1970`. Trong Bare-Init cần bổ sung capability `SYS_TIME` cho `iosport-hald` (hoặc chạy `vendor.time_daemon`) và tự đồng bộ giờ thực từ header HTTP `Date:` / NTP ngay khi Wi-Fi hoặc 4G có IP để các kết nối HTTPS (Safari, Apple ID, App Store) xác thực được chứng chỉ SSL.
2. **Hiệu năng `Turnip + GPU-bb` trên `24C69`**:
   - Lần boot đầu tiên `GPU-bb` có thể chạm ngưỡng watchdog 60s và fallback về chế độ kết hợp `Turnip + CPU-bb` (ứng dụng dùng GPU Adreno 750, `backboardd` dùng CPU nên giao diện chưa đạt trọn vẹn 120Hz mượt như gốc và thiếu hiệu ứng Liquid Glass).
3. **Độ trễ Audio HAL & Camera/Torch**:
   - Dù đã gỡ cờ `deep_buffer` ở `sku_pineapple_qssi`, `AudioPolicyEngine` của ODM (`ro.vendor.audio.policy.engine.odm=true`) vẫn cấp burst `3844` frames — cần can thiệp thêm `odm.img` hoặc mở trực tiếp TinyALSA `/dev/snd/pcmC0D*p` để đạt burst `192` frames (`4 ms`).
   - Luồng `cameracaptured` / `ISP.mediacapture` trên board `V63AP` cần kiểm tra thêm log `logd` nội bộ của iOS để hoàn tất kết nối tới `camera.sock` và `torch.sock`.

---

## 4. Hướng dẫn tự đóng gói lại DSU từ mã nguồn

Yêu cầu chuẩn bị cục bộ (không đi kèm trên GitHub):
- Các ảnh gốc trích xuất từ phân vùng `super` của Xiaomi 14 HyperOS 3.0.305 TW (`system.img`, `vendor.img`, `product.img`) đặt tại `D:\MioKitchen\super\` và bộ công cụ `extract.erofs.exe` / `mkfs.erofs.exe` tại `D:\MioKitchen\bin\Windows\AMD64\`.
- File firmware gốc của Apple `iPhone19,2,iPhone19,3,iPhone19,7_27.3_24C69_Restore.ipsw` đặt tại thư mục gốc dự án (`D:\iosport\`).

Chạy đóng gói Full-Super DSU:
```powershell
python .\scripts\build_native_ios27_dsu.py
```

Đẩy gói DSU sang Xiaomi 14 và cài qua **DSU Sideloader** (đặt Userdata tối thiểu `40–50 GB`):
```powershell
.\scripts\adb_helper.ps1 -PushDsu
```

---

## Giấy phép (License)
Mã nguồn dự án được phát hành theo giấy phép **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — xem chi tiết tại file [LICENSE](./LICENSE). Không bao gồm bất kỳ tệp tin firmware/IPSW bản quyền nào của Apple hay image hệ thống HyperOS của Xiaomi.
