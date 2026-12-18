# iOSPort — Pure Bare-Init iOS 27.3 (`24C69` / `iPhone19,2`) DSU on Xiaomi 14 (`houji`)

**[English](#english) | [Tiếng Việt](#tiếng-việt)**

---

<a id="english"></a>

## English

A proof-of-concept research project running **iOS 27.3 (`24C69`, `iPhone19,2` / `V63AP` `VN/A`, `arm64e_x1`)** directly in **Bare-Init** mode via **DSU Sideloader** on the **Xiaomi 14 (`houji`)** (HyperOS 3.0.305 TW, Linux kernel `6.1.157`, Snapdragon 8 Gen 3, Adreno 750) — **with Android Zygote, SystemServer, and Android UI completely disabled**, modifying only `super` logical partitions (`system.img`, `vendor.img`, `product.img`) with zero fastboot flashing and zero changes to stock device partitions.

> **Project Status:** Archived / Discontinued Proof-of-Concept at `pure-ios-27.3-v4.0`. Source code is released under **GPL-3.0-or-later** (inheriting from upstream [tiann/iDroid](https://github.com/tiann/iDroid)) for community reference and future contributors.

### Prebuilt Full-Super DSU Download (`v4.0`)
- **Google Drive:** [**iosport-27.3-native-dsu.zip**](https://drive.google.com/file/d/1Ka8ywIbrXvtsBSIfe-4mklJ_CVEDRNmj/view?usp=drivesdk) (`~12.58 GiB` / `13,506,781,612` bytes — multi-partition DSU containing `system.img` + `vendor.img` + `product.img` for Xiaomi 14 `houji`).

---

### 1. System Architecture (`pure-ios-27.3-v4.0` Full-Super DSU)

```text
Linux 6.1.157 (stock Xiaomi 14 boot.img — unmodified)
  └── Full-Super DSU: system.img + vendor.img + product.img (/init — Zygote & bootanim disabled)
        ├── Background Vendor HALs (servicemanager, surfaceflinger 120Hz LTPO, Adreno 750, audioserver, qcrilNrd, IWifi, cameraserver, batterysecret)
        ├── /system/bin/iosport-compositor (Apple Boot Logo + progress bar, evdev Touch/Keys, AMOLED blank/Tap-to-Wake, 6px Dynamic Island crop, 120Hz SurfaceControl)
        ├── /system/bin/iosport-boot (Bare-Init Orchestrator, offline iOS 27.3 rootfs extraction from /product/ios_fw, P-core CPU 2..7 pinning, gpu-host & ikernel launcher)
        ├── /system/bin/iosport-hald (AAudio + AudioSystem volume, Battery & 90W HyperCharge, Wi-Fi wpa_supplicant + DHCPv4, background qcrilNrd modem, Camera2 NDK, PMIC Torch, Mic, Location)
        └── /system/bin/ikernel -> /sbin/launchd -> SpringBoard (iOS 27.3 build 24C69)
```

---

### 2. Real-World Hardware Status (What Works vs. Known Limitations)

#### What Currently Works
- **Pure iOS Boot & UI**: Boots directly into a white Apple logo on pitch-black AMOLED (with the Apple progress bar on first-boot rootfs setup) -> enters the real **iOS 27.3 (`24C69`, iPhone 18 Pro `MV633VN/A`)** Lock Screen and Home Screen with no Android apps or UI.
- **Display, Touch & Hardware Buttons**: Multi-touch gestures (Home bar, Control Center, Notification Center), Power button AMOLED screen off/on + Tap-to-Wake, physical Volume Up/Down keys, Display Brightness slider, and Dynamic Island aligned with Xiaomi 14's punch-hole camera.
- **Battery & Fast Charging**: Live battery percentage/telemetry and background **90W HyperCharge** (`batterysecret`) activation.
- **Audio Output**: System audio playback over speakers (`iDroidAudio.driver` -> `AAudio`) with hardware volume sync, though noticeable buffer latency remains.

#### Unresolved Bugs & Limitations (Notes for Future Developers)
1. **Cellular / SIM / 4G-5G in the iOS UI**:
   - **Actual behavior inside iOS**: iOS **does not detect a SIM card, shows no cellular signal bars and no `4G`/`5G` status icons, and cannot toggle Cellular Data on or off** from Settings or Control Center (no voice calls or SMS either), because `CommCenter` / Apple Baseband protocols are disabled and unemulated in `ikernel`.
   - *Underneath on the Linux host*: `iosport-hald` talks directly to Qualcomm `qcrilNrd` (AIDL V2) to bring up a background `rmnet_dataX` data bearer and bridge IPv4 packets onto iOS's virtual `en0` interface, completely opaque to the iOS UI.
2. **Wi-Fi Associates & Gets DHCP, But Cannot Browse the Web + Stuck `1970` System Clock**:
   - In **Settings -> Wi-Fi**, nearby networks appear, association succeeds via `wpa_supplicant`, and a `DHCPv4` lease is obtained in the background — **however, Safari and apps still cannot access the Internet in practice**.
   - **Primary root cause**: Qualcomm's hardware PMIC RTC initializes in **February 1970**, manual date/time adjustment inside iOS does not work, and `iosport-hald` lacks `CAP_SYS_TIME` + automatic HTTP/NTP clock sync to update the Linux kernel clock to 2026 — causing all HTTPS/TLS connections to fail SSL certificate date validation.
3. **UI Fluidity / 120Hz & Liquid Glass**:
   - On boot, `Turnip + GPU-bb` still hits the 60s watchdog timeout and falls back to hybrid `Turnip + CPU-bb` (apps use Adreno 750 Turnip Vulkan, while `backboardd` composites on CPU), resulting in UI lag/stutter rather than full native 120Hz smoothness and missing full Liquid Glass effects.
4. **Camera, Flashlight (Torch) & Audio Latency**:
   - Opening the Camera app shows a black viewfinder and the Flashlight toggle does not light the LED yet (`cameracaptured` on `V63AP` does not complete stream connection to `camera.sock` / `torch.sock`).
   - Audio still exhibits latency (`burst=3844` frames) because `ro.vendor.audio.policy.engine.odm=true` prioritizes the `odm` partition's audio policy engine.

---

### 3. How to Install & Test via DSU Sideloader

> **100% Safe for Stock ROM:** Android DSU (Dynamic System Updates) runs from temporary virtual partitions allocated in free storage. It **never overwrites** your stock `boot`, `super`, or `userdata` — a normal reboot immediately returns your phone to stock HyperOS.

#### Prerequisites
1. **Xiaomi 14 (`houji`) with an Unlocked Bootloader** *(mandatory: locked bootloaders refuse to boot unsigned DSU images)*.
2. Running **HyperOS 3** firmware (tested on **HyperOS 3.0.305 TW**, Linux kernel `6.1.157`).
3. At least **65 – 70 GB** of free internal storage (`50 GB` will be allocated to DSU userdata).
4. **Developer Options** -> **USB Debugging** enabled.
5. **[DSU Sideloader](https://github.com/VegaBobo/DSU-Sideloader/releases)** installed on the phone.

#### Step-by-Step Installation
1. **Download & Copy the DSU Archive to Your Phone**:
   - Download [**iosport-27.3-native-dsu.zip (Google Drive)**](https://drive.google.com/file/d/1Ka8ywIbrXvtsBSIfe-4mklJ_CVEDRNmj/view?usp=drivesdk) into your phone's `Download` folder.
   - *(Or if built locally to `D:\iosport\iosport-27.3-native-dsu.zip`, push via USB)*:
     ```powershell
     .\scripts\adb_helper.ps1 -PushDsu
     ```
2. **Configure DSU Sideloader Operation Mode**:
   - **Root (Magisk / KernelSU / APatch)** or **Shizuku**: Grant Root or Shizuku permission inside DSU Sideloader settings.
   - **Unrooted**: Keep the default ADB mode; the app will generate a one-line `adb shell ...` command for you to run from your PC.
3. **Select File & Set Userdata Size**:
   - Open **DSU Sideloader** -> under **File Selection**, pick `iosport-27.3-native-dsu.zip` (multi-partition `system.img` + `vendor.img` + `product.img`).
   - Enable custom **Userdata size** and set it to **`50`** GB *(minimum `40` GB — never leave it at the 2 GB or 8 GB default, as extracting the iOS 27.3 rootfs and dyld shared cache requires ~30 GB)*.
4. **Start DSU Installation**:
   - Tap **Install** (and execute the generated `adb shell sh "/sdcard/..."` command on PC if unrooted).
   - Pull down the Android notification shade and wait for the **Dynamic System Updates** progress bar to finish (~3–6 minutes on UFS 4.0).
5. **Boot into iOS 27.3**:
   - Tap **Restart** on the *Dynamic System Updates* system notification.
   - **First boot (~3–5 minutes)**: After the Xiaomi bootloader splash, a **white Apple logo with a white progress bar** appears while offline rootfs extraction runs. Once the bar reaches 100%, wait ~1–2 more minutes on the Apple logo to enter the iOS 27.3 Lock Screen / Home Screen.
   - **Subsequent DSU boots**: Skips extraction and boots directly from the Apple logo into iOS.

#### Exiting DSU Back to Stock HyperOS
- Hold the **Power button for ~10 seconds** (or run `adb reboot`) to reboot — the phone boots straight back into **stock HyperOS**.
- Once in HyperOS, expand the *Dynamic System Updates* notification and tap **Discard** (or run `adb shell gsi_tool wipe`) to delete the virtual DSU partitions and reclaim your 50 GB of storage.

---

### 4. Repository Layout & Building from Source

#### Directory Structure
- `native/src/`: C++20 Bare-Init daemons (`iosport_boot.cpp`, `iosport_compositor.cpp`, `iosport_hald.cpp`).
- `src/iDroid/`: Patched `ikernel`, `fwprep`, and guest plugins for **iOS 27.3 (`24C69`, `iPhone19,2` `arm64e_x1`)** (standalone unified diff also exported at `patches/idroid-ios27.3-houji.patch`).
- `native/stage/` & `native/build/`: Prebuilt ARM64 runtime binaries & guest drivers (`gpu-host`, `libreims_vgpu.so`, `libvulkan_freedreno.so`, `iDroidAudio.driver`, `ISP.mediacapture`, `idroid-dns`, `ikernel`, `fwprep`, `iosport-*`).
- `scripts/build_native_ios27_dsu.py` & `scripts/adb_helper.ps1`: EROFS DSU builder and ADB diagnostic helper (`.\scripts\adb_helper.ps1 diag`, `.\scripts\adb_helper.ps1 -CollectLogs`).

#### Repacking from Source
1. Place stock `super` partition images from Xiaomi 14 HyperOS 3.0.305 TW (`system.img`, `vendor.img`, `product.img`) in `D:\MioKitchen\super\` and `extract.erofs.exe` / `mkfs.erofs.exe` in `D:\MioKitchen\bin\Windows\AMD64\`.
2. Place Apple's `iPhone19,2,iPhone19,3,iPhone19,7_27.3_24C69_Restore.ipsw` in the project root (`D:\iosport\`).
3. Run the Full-Super DSU packager:
   ```powershell
   python .\scripts\build_native_ios27_dsu.py
   ```

---
---

<a id="tiếng-việt"></a>

## Tiếng Việt

Dự án nghiên cứu / Proof-of-Concept port **iOS 27.3 (`24C69`, `iPhone19,2` / `V63AP` `VN/A`, `arm64e_x1`)** chạy trực tiếp ở chế độ **Bare-Init** qua **DSU Sideloader** trên **Xiaomi 14 (`houji`)** (HyperOS 3.0.305 TW, Linux kernel `6.1.157`, Snapdragon 8 Gen 3, Adreno 750) — **tắt hoàn toàn Zygote, SystemServer và giao diện Android**, chỉ can thiệp trong phạm vi phân vùng `super` (`system.img`, `vendor.img`, `product.img`), không flash fastboot và không đụng chạm phân vùng gốc của máy.

> **Trạng thái dự án:** Ngừng phát triển (Archived Proof-of-Concept ở phiên bản `pure-ios-27.3-v4.0`). Mã nguồn được mở theo giấy phép **GPL-3.0-or-later** (kế thừa từ thượng nguồn [tiann/iDroid](https://github.com/tiann/iDroid)) để cộng đồng tham khảo hoặc phát triển tiếp.

### Tải xuống bản đóng gói sẵn (Prebuilt Full-Super DSU `v4.0`)
- **Google Drive:** [**iosport-27.3-native-dsu.zip**](https://drive.google.com/file/d/1Ka8ywIbrXvtsBSIfe-4mklJ_CVEDRNmj/view?usp=drivesdk) (`~12.58 GiB` / `13,506,781,612` bytes — gồm `system.img` + `vendor.img` + `product.img` cho Xiaomi 14 `houji`).

---

### 1. Kiến trúc hệ thống (`pure-ios-27.3-v4.0` Full-Super DSU)

```text
Linux 6.1.157 (boot.img gốc của Xiaomi 14 — không chỉnh sửa)
  └── Full-Super DSU: system.img + vendor.img + product.img (/init — tắt Zygote & bootanim)
        ├── Vendor HAL nền (servicemanager, surfaceflinger 120Hz LTPO, Adreno 750, audioserver, qcrilNrd, IWifi, cameraserver, batterysecret)
        ├── /system/bin/iosport-compositor (Apple Boot Logo + thanh tiến trình chuẩn Apple, Touch/Key evdev, OLED blank/Tap-to-Wake, 6px Dynamic Island crop, 120Hz SurfaceControl)
        ├── /system/bin/iosport-boot (Orchestrator Bare-Init, giải nén & chuẩn bị rootfs iOS 27.3 offline từ /product/ios_fw, P-core CPU 2..7, khởi chạy gpu-host & ikernel)
        ├── /system/bin/iosport-hald (AAudio + AudioSystem volume, Pin & sạc nhanh 90W HyperCharge, Wi-Fi wpa_supplicant + DHCPv4, nền modem qcrilNrd, Camera2 NDK, PMIC Torch, Mic, Location)
        └── /system/bin/ikernel -> /sbin/launchd -> SpringBoard (iOS 27.3 build 24C69)
```

---

### 2. Trạng thái thực tế trên thiết bị (Minh bạch những gì chạy được & lỗi còn tồn đọng)

#### Những gì đã chạy được
- **Khởi động & Giao diện iOS thuần**: Boot thẳng logo quả táo trắng trên nền đen AMOLED (có thanh tiến trình trắng ở lần boot đầu) -> vào thẳng Màn hình khóa & Màn hình chính **iOS 27.3 (`24C69`, iPhone 18 Pro `MV633VN/A`)** không qua bất kỳ app hay màn hình Android nào.
- **Màn hình, Cảm ứng & Phím cứng**: Nhận cảm ứng đa điểm, cử chỉ vuốt Home / Control Center / Notification Center, phím Nguồn tắt/bật màn hình AMOLED + chạm để sáng màn (Tap-to-Wake), phím cứng Tăng/Giảm âm lượng, thanh trượt độ sáng màn hình, căn chỉnh Dynamic Island khớp cụm camera đục lỗ Xiaomi 14.
- **Pin & Sạc**: Hiển thị đúng % pin thực tế và kích hoạt nền sạc nhanh **90W HyperCharge** (`batterysecret`).
- **Âm thanh**: Có phát âm thanh hệ thống qua loa ngoài (`iDroidAudio.driver` -> `AAudio`) và điều chỉnh được âm lượng, nhưng vẫn còn độ trễ do ODM Audio Policy giữ buffer lớn.

#### Thực tế các lỗi & giới hạn phần cứng chưa khắc phục được (Dành cho người phát triển tiếp)
1. **Mạng di động (SIM / Sóng / 4G-5G) trên giao diện iOS**:
   - **Thực tế trong iOS**: Hoàn toàn **không hiện vạch sóng điện thoại, không hiện biểu tượng `4G`/`5G`**, không nhận thông tin SIM trong Cài đặt, **không thể bật hay tắt Dữ liệu di động** từ Cài đặt hoặc Control Center (và không nghe gọi / SMS được) do dịch vụ `CommCenter` / giao thức Apple Baseband bị vô hiệu hóa vì chưa được giả lập trong `ikernel`.
   - *Ở tầng nền Linux*: Daemon `iosport-hald` chỉ gọi thẳng modem Qualcomm (`qcrilNrd` AIDL V2) để dựng interface mạng ngầm `rmnet_dataX` rồi bắc cầu gói tin IPv4 sang cổng mạng ảo `en0` của iOS, chứ iOS không hề biết sự tồn tại của modem di động.
2. **Wi-Fi bắt được nhưng không vào mạng được & Lỗi kẹt ngày giờ hệ thống (`1970`)**:
   - Trong **Cài đặt -> Wi-Fi**, máy quét được danh sách Wi-Fi, bấm kết nối bắt được Wi-Fi và nhận IP `DHCPv4` ở tầng nền, **nhưng thực tế mở Safari/ứng dụng vẫn không truy cập Internet được**.
   - **Nguyên nhân chính**: Đồng hồ phần cứng RTC của Qualcomm khởi động ở tháng **02/1970**, trong iOS **không chỉnh tay được ngày giờ hệ thống** và `iosport-hald` chưa được cấp `CAP_SYS_TIME` để đồng bộ giờ thực (2026) xuống Linux kernel — khiến toàn bộ kết nối HTTPS/TLS bị từ chối chứng chỉ bảo mật SSL.
3. **Độ mượt giao diện / 120Hz & Liquid Glass**:
   - Khi khởi động, chế độ `Turnip + GPU-bb` vẫn chạm ngưỡng timeout watchdog 60s và tự chuyển về chế độ kết hợp `Turnip + CPU-bb` (ứng dụng có GPU Adreno 750 nhưng `backboardd` render bằng CPU), làm giao diện còn lag/khựng, chưa mượt chuẩn 120Hz thực tế và chưa lên đầy đủ hiệu ứng Liquid Glass.
4. **Camera, Đèn pin (Flashlight) & Độ trễ âm thanh**:
   - App Camera mở lên vẫn đen màn hình và nút Đèn pin chưa sáng trên thực tế (luồng `cameracaptured` trên board `V63AP` chưa mở kết nối tới `camera.sock` / `torch.sock`).
   - Âm thanh vẫn còn độ trễ (`burst=3844` frames) do `ro.vendor.audio.policy.engine.odm=true` ưu tiên cấu hình từ phân vùng `odm`.

---

### 3. Hướng dẫn cài đặt & chạy thử trên Xiaomi 14 bằng DSU Sideloader

> **An toàn 100% cho máy chính:** Cơ chế DSU (Dynamic System Updates) của Android chỉ tạo phân vùng ảo tạm thời trên bộ nhớ trống để boot thử. **Không ghi đè** `boot`, `super` hay `userdata` của HyperOS gốc — chỉ cần khởi động lại máy là quay về HyperOS bình thường.

#### Điều kiện chuẩn bị
1. **Xiaomi 14 (`houji`) đã Unlock Bootloader** *(bắt buộc: bootloader khóa sẽ từ chối boot mọi bản DSU tự đóng gói)*.
2. Đang chạy nền **HyperOS 3** (bản thử nghiệm dùng **HyperOS 3.0.305 TW**, kernel Linux `6.1.157`).
3. Bộ nhớ trong của máy còn trống tối thiểu **65 – 70 GB** (riêng phân vùng ảo Userdata cho iOS cần cấp 45–50 GB).
4. Đã bật **Tùy chọn nhà phát triển (Developer Options)** -> bật **Gỡ lỗi USB (USB Debugging)**.
5. Cài đặt ứng dụng **[DSU Sideloader](https://github.com/VegaBobo/DSU-Sideloader/releases)** trên Xiaomi 14.

#### Các bước cài đặt chi tiết
1. **Tải và chép gói ROM DSU vào điện thoại**:
   - Tải trực tiếp gói dựng sẵn [**iosport-27.3-native-dsu.zip (Google Drive)**](https://drive.google.com/file/d/1Ka8ywIbrXvtsBSIfe-4mklJ_CVEDRNmj/view?usp=drivesdk) vào thư mục `Download` trên Xiaomi 14.
   - *(Hoặc nếu tự đóng gói trên máy tính ra `D:\iosport\iosport-27.3-native-dsu.zip`, cắm cáp USB và đẩy sang máy bằng lệnh)*:
     ```powershell
     .\scripts\adb_helper.ps1 -PushDsu
     ```
2. **Thiết lập quyền cho DSU Sideloader**:
   - **Nếu máy có Root (Magisk / KernelSU / APatch)** hoặc **Shizuku**: Cấp quyền Root hoặc Shizuku trực tiếp trong phần cài đặt của DSU Sideloader.
   - **Nếu máy không Root**: Để chế độ mặc định (ADB), lát nữa app sẽ tạo sẵn 1 dòng lệnh `adb shell ...` để bạn chạy trên máy tính.
3. **Chọn file & Cấu hình dung lượng Userdata**:
   - Mở **DSU Sideloader** -> tại mục **File Selection**, bấm chọn file `iosport-27.3-native-dsu.zip` (app hỗ trợ nạp gói DSU đa phân vùng `system.img` + `vendor.img` + `product.img`).
   - Bật tùy chọn **Userdata size** (hoặc Custom Userdata) và nhập **`50`** GB *(tối thiểu `40` GB, tuyệt đối không để mặc định 2 GB hay 8 GB vì giải nén rootfs iOS 27.3 + dyld shared cache cần khoảng 30 GB)*.
4. **Tiến hành nạp DSU**:
   - Bấm **Install**.
   - *(Chỉ dành cho máy không Root/Shizuku)*: Copy lệnh `adb shell sh "/sdcard/..."` hiện trên màn hình app và chạy trên máy tính qua cáp USB.
   - Kéo thanh thông báo của HyperOS xuống, chờ thanh tiến trình **Dynamic System Updates** chạy hết (khoảng 3–6 phút tùy tốc độ thẻ nhớ UFS 4.0).
5. **Khởi động vào iOS 27.3**:
   - Khi thanh thông báo hệ thống hiện nút **Khởi động lại (Restart)**, bấm **Restart**.
   - **Lần boot đầu tiên (~3–5 phút)**: Sau logo Xiaomi, màn hình chuyển sang **quả táo trắng trên nền đen kèm thanh tiến trình trắng** để giải nén và vá rootfs iOS 27.3 offline. Khi thanh trắng chạy hết 100%, chờ thêm khoảng 1–2 phút ở logo Táo để vào thẳng Màn hình khóa / Màn hình chính iOS 27.3.
   - **Các lần boot DSU tiếp theo**: Không phải giải nén lại, chỉ hiện logo Táo rồi vào iOS.

#### Cách thoát DSU quay về HyperOS gốc
- Khi đang ở trong iOS, chỉ cần **nhấn giữ nút Nguồn ~10 giây** (hoặc chạy `adb reboot`) để khởi động lại máy — điện thoại sẽ tự động boot về lại **HyperOS gốc** ngay lập tức.
- Sau khi về HyperOS, kéo thanh thông báo xuống và bấm **Loại bỏ (Discard)** ở thông báo *Dynamic System Updates* (hoặc chạy `adb shell gsi_tool wipe` trên máy tính) để xóa hoàn toàn phân vùng ảo DSU và thu hồi lại 50 GB bộ nhớ trong.

---

### 4. Cấu trúc mã nguồn & Hướng dẫn tự đóng gói lại DSU

#### Cấu trúc thư mục
- `native/src/`: Mã nguồn C++20 Bare-Init (`iosport_boot.cpp`, `iosport_compositor.cpp`, `iosport_hald.cpp`).
- `src/iDroid/`: Mã nguồn `ikernel`, `fwprep` và guest plugins đã vá cho **iOS 27.3 (`24C69`, `iPhone19,2` `arm64e_x1`)** (kèm file patch độc lập tại `patches/idroid-ios27.3-houji.patch`).
- `native/stage/` & `native/build/`: Các thư viện/binary runtime ARM64 (`gpu-host`, `libreims_vgpu.so`, `libvulkan_freedreno.so`, `iDroidAudio.driver`, `ISP.mediacapture`, `idroid-dns`, `ikernel`, `fwprep`, `iosport-*`).
- `scripts/build_native_ios27_dsu.py` & `scripts/adb_helper.ps1`: Công cụ đóng gói EROFS DSU và chẩn đoán log qua ADB (`.\scripts\adb_helper.ps1 diag`, `.\scripts\adb_helper.ps1 -CollectLogs`).

#### Tự đóng gói lại từ mã nguồn
1. Đặt các image gốc trích xuất từ `super` của Xiaomi 14 HyperOS 3.0.305 TW (`system.img`, `vendor.img`, `product.img`) vào `D:\MioKitchen\super\` và công cụ `extract.erofs.exe` / `mkfs.erofs.exe` vào `D:\MioKitchen\bin\Windows\AMD64\`.
2. Đặt file firmware gốc Apple `iPhone19,2,iPhone19,3,iPhone19,7_27.3_24C69_Restore.ipsw` vào thư mục gốc dự án (`D:\iosport\`).
3. Chạy lệnh đóng gói ra `system.img`, `vendor.img`, `product.img` và `iosport-27.3-native-dsu.zip`:
   ```powershell
   python .\scripts\build_native_ios27_dsu.py
   ```

---

## License / Giấy phép
Source code is licensed under **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [LICENSE](./LICENSE). No proprietary Apple IPSW firmware or Xiaomi HyperOS system images are included in this repository.

Mã nguồn dự án được phát hành theo giấy phép **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — xem chi tiết tại file [LICENSE](./LICENSE). Kho mã nguồn này không chứa bất kỳ tệp tin firmware/IPSW bản quyền nào của Apple hay image hệ thống HyperOS của Xiaomi.
