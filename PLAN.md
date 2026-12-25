# USB DisplayLink (`DL-165` / `udl`) Gadget — Implementation Plan

## 1. Objective
Turn the **Amazon Fire HD 10 (2017 / `suez`)** into a **true plug-and-play USB 2.0 display adapter** by emulating a legacy **DisplayLink DL-165 (`udl`)** USB graphics device via Linux USB **FunctionFS** + a native Android fullscreen renderer.

### Current Progress (2026-12-18)
- **Phase 0 (Portable OCI Containers) — DONE:**
  - Built `localhost/dl165-core:latest` (C11, CMake, Ninja, SDL2, `libusb1`, `libaio`) and `localhost/dl165-android:latest` (OpenJDK 17, Android 11 API 30 SDK, NDK `25.2`, Emulator 37, pre-configured `suez_api30` AVD at `1920×1200` / `2048 MB` RAM) on Podman with zero dev packages installed onto Fedora 45.
- **Phase 1 (Host Virtual USB Loopback) — DONE:**
  - Implemented richly-commented C11 core (`core/edid.c`, `core/framebuffer.c`, `core/dl165_proto.c`), unit tests (`tests/test_dl165_proto.c` — 100% passing), FunctionFS gadget daemon (`daemon/dl165d.c` with `FUNCTIONFS_ALL_CTRL_RECIP` + `--tcp-port` raw stream bridge), SDL2 live preview (`host-preview/main.c`), and `libusb` DisplayLink host simulator (`tools/dl165_host_sim.c`).
  - Verified against Fedora's real `udl.ko`: `17e9:02ee` enumerated, channel `0x12` succeeded, 128-byte EDID parsed cleanly (`card2-VGA-1: connected`, modes `1280x800`, `1920x1080`, `1024x768`).
  - **Key Phase 1 findings:**
    - Linux's `dummy_hcd` simulator lacks `EP 1 OUT` (`ep1in-bulk`, `ep2out-bulk`), whereas `udl.ko` hardcodes `EP 1 OUT` (real Fire HD 10 `suez` hardware **does** have `EP 1 OUT`, verified via `lsusb -v`). Solved in emulation via `dl165-host-sim` (`1d6b:0165`) auto-detecting `EP 2 OUT`.
    - Fedora 45's `mutter 51.1` has an upstream `SIGSEGV` in `meta_crtc_kms_assign_extra` when dynamically hotplugging a 3rd DRM GPU (`udl`) alongside `nvidia-drm` + `i915`. Using test VID:PID `1d6b:0165` keeps the host GNOME session completely safe during emulation.
- **Phase 2 (Android 11 NDK Receiver — Emulator + Real Fire HD 10 Preview) — DONE:**
  - Built zero-Gradle `73 KB` dual-ABI (`x86_64` + `arm64-v8a`) APK (`android-app/build/dl165-display.apk`) linking our exact `core/` C11 decoder natively via JNI and rendering directly into `ANativeWindow` (`WINDOW_FORMAT_RGB_565`, hardware-scaled by SurfaceFlinger).
  - Verified live streaming in `suez_api30` Android 11 KVM emulator (`-gpu host`, `QT_X11_NO_MITSHM=1`, live XWayland auth cookie) at `23.1 MB` PSS.
  - **Verified on real Fire HD 10 (`suez`) hardware** via `adb reverse tcp:5565 tcp:5565`:
    - **27 fps** live (`1280×800` → `1920×1200`), **10.3% of 1 core** (~2.6% total CPU, 79% system idle), **26.8 MB total PSS**, **CPU 36.4°C / battery 28.0°C**, zero graphics HAL crashes.
- **Next Up:** **Phase 4 (`suez` 3.18 kernel inspection & FunctionFS USB gadget bring-up)** (with Phase 3 Windows 11 Huffman support optional before or after).

- **Target Host OSes (zero host configuration):**
  - **Linux (Fedora, Ubuntu, Arch, etc.):** Plug-and-play via mainline kernel driver `drivers/gpu/drm/udl/` (already built into Fedora 45 as `udl.ko.xz`).
  - **Windows 11 (Phase 3):** Native driver via Windows Update (DisplayLink legacy DL-1x5 core driver).
  - **macOS 13+ (Phase 7):** Open-source, zero-dependency userspace DisplayLink DL-1x5 host app ([`macos-dl165-host/`](macos-dl165-host/README.md), `DL165Display.app`) using `IOKit` + `CGVirtualDisplay` + `ScreenCaptureKit`.
- **Design Principle:** Build and validate everything in **emulation first** (Fedora kernel `dummy_hcd` USB loopback + Android 11 AVD emulator) before compiling a custom kernel or touching real `suez` hardware.

---

## 2. Host Environment & Portable Container Strategy (Verified)
- **Host OS:** Fedora 45 (`7.3.8-300.fc45.x86_64`, GNOME Wayland)
- **Zero host package installs needed:** All compilers, SDKs, NDK, SDL2, Android Emulator, and kernel cross-toolchains live inside a portable multi-stage OCI **`Dockerfile`** (runs natively on Fedora's pre-installed **Podman** or on **Docker** anywhere else).
- **Already present on Fedora host:**
  - `podman` (OCI/Docker runtime) & `/dev/kvm` (`0666` — hardware-accelerated Android AVD inside the container!)
  - `dummy_hcd.ko.xz` — Virtual USB Host + Device Controller (UDC) loopback emulator
  - `udl.ko.xz` — Mainline Linux DisplayLink DL-1x5 KMS/DRM driver
  - `gud.ko.xz` — Mainline Linux Generic USB Display driver (optional future protocol backend)
  - `adb`, `fastboot`
- **Container Stages (`Dockerfile`):**
  - `core-dev` (~200 MB): `gcc`, `clang`, `cmake`, `ninja`, `SDL2-devel`, `libaio-devel` — fast build for **Phase 1**.
  - `android-dev`: Adds OpenJDK 17, Android CLI SDK/NDK (API 30), Emulator, and pre-configured `suez_api30` AVD (`1920×1200`, `2048 MB` RAM) — for **Phase 2**.
  - `kernel-dev`: Adds `gcc-aarch64-linux-gnu`, `bc`, `bison`, `flex`, `openssl-devel`, `mkbootimg` — for **Phase 4** (`suez` 3.18 kernel).
- **Host-side boundary:** The only host-side action is loading Fedora's already-installed kernel modules (`sudo modprobe dummy_hcd` and `sudo modprobe udl`) and bind-mounting `/sys/kernel/config`, `/dev/usb-ffs/dl165`, `/dev/kvm`, and the Wayland/X11 socket into the container when running live tests.

---

## 3. System Architecture

The codebase is split into four cleanly decoupled modules so the exact same protocol core runs on **x86_64 Linux (`dummy_hcd`)**, **Android 11 Emulator**, and **ARM64 `suez` hardware**:

```text
usb-display-gadget/
├── PLAN.md                     # This implementation plan
├── README.md                   # Quickstart & architecture summary
├── core/                       # Portable C11 library (Linux x86_64 + Android ARM64)
│   ├── edid.c / edid.h         # Dynamic 128-byte EDID generator (1280x800, 1920x1200)
│   ├── dl165_proto.c / .h      # DL-165 EP0 control + EP1 0xAF command stream parser
│   ├── dl165_huffman.c / .h    # Phase 3: DL-1x5 Huffman decoder (Windows 11 support)
│   └── framebuffer.c / .h      # RGB565 framebuffer + dirty-rect tracker
├── daemon/                     # Native daemon (`dl165d`)
│   ├── transport_ffs.c         # Linux FunctionFS transport (/dev/usb-ffs/dl165/ep0,ep1)
│   ├── transport_tcp.c         # Emulation bridge transport (streams frames over TCP/ADB)
│   ├── ipc_shm.c               # Shared-memory (memfd/ashmem) + Unix socket frame publisher
│   └── main.c
├── host-preview/               # Phase 1: Lightweight SDL2 viewer for Fedora dummy_hcd testing
├── android-app/                # Phase 2+: Minimal Android 11 receiver app (Kotlin + NDK GLES2)
├── scripts/
│   ├── setup_dummy_gadget.sh   # Mounts configfs + FunctionFS on dummy_udc.0
│   └── teardown_dummy_gadget.sh
└── kernel-suez/                # Phase 4: suez 3.18 kernel patches, defconfig diff & build scripts
```

### Protocol Summary: DisplayLink DL-165 (`udl`)
Reference source: Linux kernel `drivers/gpu/drm/udl/` (`udl_drv.c`, `udl_main.c`, `udl_modeset.c`, `udl_transfer.c`).

1. **USB Descriptors (High Speed, 480 Mbps):**
   - `idVendor`: `0x17e9` (DisplayLink)
   - `idProduct`: `0x02ee` (Plugable UGA-165 / DL-165 class; matched by `udl.ko`)
   - Interface 0: Vendor-specific (`0xFF / 0x00 / 0x00`), 1 Bulk OUT endpoint (`EP 1 OUT`, `wMaxPacketSize = 512`)
   - *(During hardware bring-up on `suez`, expose a **composite gadget**: Interface 0 = DL-165 + Interface 1 = ADB so debugging is never lost.)*
2. **EP0 Vendor Control Transfers:**
   - `bRequest = 0x02` (IN): Read EDID bytes (128-byte EDID block advertising `1280×800@60` preferred + `1920×1200@30/60` optional)
   - `bRequest = 0x06` (IN): Read chip status / SKU / descriptor length (returns DL-165 chip ID and memory size)
   - `bRequest = 0x12` (OUT): Encryption/channel null-key handshake (acknowledge with zero-length status)
   - `bRequest = 0x03` / `0x04`: Register reads/writes if queried
3. **EP1 Bulk OUT Command Stream (`0xAF` command prefix):**
   - `0xAF 0x20 <reg> <val>` — Mode & display registers (active H/V resolution, pixel clock/timing, base address `0x20..0x22`, color depth, blanking `0x1F`)
   - `0xAF 0x60 <addr24> <count> <rgb565_be...>` — Raw 16-bit RGB565 pixel span copy
   - `0xAF 0x61 <addr24> <count> <rle_pairs...>` — RLE-compressed 16-bit RGB565 span copy
   - `0xAF 0x68` / `0xAF 0x69` — Optional 8-bit RGB888 low-bit plane (ignored safely in RGB565 mode)
   - `0xAF 0x70` / `0xAF 0x78` — Huffman-compressed 16-bit/8-bit spans (Phase 3 for Windows 11)
   - `0xAF 0xA0` — Frame/command sync

### Bandwidth Budget (USB 2.0 High Speed, ~35 MB/s practical)
| Mode | Uncompressed Frame (RGB565) | Typical RLE/Dirty-Rect Desktop FPS | Notes |
| --- | --- | --- | --- |
| `1280×800` (16:10 native aspect) | 2.05 MB | **30–60 fps** | Recommended default EDID mode — crisp 16:10 integer-friendly scaling on 1920×1200 panel |
| `1920×1200` (full native) | 4.61 MB | **10–20 fps** (fullscreen) / **30–60 fps** (partial updates) | Great for static docs/code/terminals; slower on fullscreen video |

---

## 4. Phased Implementation Plan

### Phase 0 — Portable Container Environment & Sanity Checks
**Goal:** Build the portable OCI container (`Podman` / `Docker`) without installing dev packages onto Fedora, and verify virtual USB + KVM emulation work.

1. Build Stage 1 container (`core-dev`, fast ~30s build):
   - `podman build --target core-dev -t dl165-core .`
2. Verify Fedora's built-in kernel modules load cleanly (zero host installs):
   - `sudo modprobe dummy_hcd` (confirm `/sys/class/udc/dummy_udc.0` appears)
   - `sudo modprobe udl`
3. When ready for Phase 2, build Stage 2 container (`android-dev` with pre-configured `suez_api30` AVD: `1920×1200`, `2048 MB` RAM, GApps-free Android 11):
   - `podman build --target android-dev -t dl165-android .`
   - Run with `--device /dev/kvm` and Wayland/X11 socket forwarded for native-speed KVM emulation.

**Exit Criteria:** `dl165-core` builds cleanly, `dummy_udc.0` exists, `udl` loads, and (for Phase 2) `suez_api30` boots inside `dl165-android` with KVM acceleration.

---

### Phase 1 — Virtual USB DisplayLink Gadget on Fedora (`dummy_hcd` + Real `udl.ko`)
**Goal:** Prove full DisplayLink DL-165 USB protocol compatibility against the **real Linux `udl` kernel driver** before touching Android.

1. **EDID Generator (`core/edid.c`):**
   - Generate valid VESA 1.3 128-byte EDID blocks with accurate checksums for `1280×800@60` (default) and `1920×1200@60`.
2. **FunctionFS Gadget Setup (`scripts/setup_dummy_gadget.sh`):**
   - Mount `configfs` gadget at `/sys/kernel/config/usb_gadget/dl165`:
     - `idVendor = 0x17e9`, `idProduct = 0x02ee`, strings (`DisplayLink` / `FireHD10-DL165`).
     - Add `functions/ffs.dl165`, mount `functionfs` at `/dev/usb-ffs/dl165`.
3. **DL-165 Daemon (`daemon/dl165d` + `core/dl165_proto.c`):**
   - Write FunctionFS v2 descriptors (`EP 1 OUT` bulk 512B) to `/dev/usb-ffs/dl165/ep0`.
   - Bind gadget to `dummy_udc.0`.
   - Handle EP0 setup events in an event loop (null-key handshake `0x12`, EDID reads `0x02`, chip info `0x06`, register reads/writes).
   - Handle EP1 bulk OUT stream using async I/O (`io_submit`/ring of 64 KB buffers to keep USB 2.0 pipe saturated).
   - Decode `0xAF 0x20`, `0xAF 0x60`, `0xAF 0x61`, `0xAF 0xA0` into the RGB565 framebuffer (converting BE16 → LE16 if needed by `udl`, verified against kernel `udl_transfer.c`).
4. **Host Preview Renderer (`host-preview/`):**
   - Simple SDL2 window attached to `dl165d`'s shared-memory framebuffer displaying live frames + FPS/bandwidth stats.

**Exit Criteria:**
- `dmesg` shows `udl` cleanly binding to the emulated USB device with zero USB stalls/timeouts.
- A new monitor (`1280×800`) appears automatically in **Fedora GNOME Settings → Displays**.
- Dragging a terminal/browser onto the virtual monitor renders accurately and smoothly inside the SDL2 window.
- Unbinding/rebinding cleanly tears down and restores the virtual monitor without kernel warnings.

---

### Phase 2 — Emulated Android 11 Device End-to-End Integration
**Goal:** Build and validate the complete **Android Display App + IPC pipeline** on the emulated Android 11 (API 30) tablet before flashing anything to real hardware.

> **Why a bridge transport in Phase 2?** Standard Android AVD (QEMU Goldfish) does not expose a host-facing USB Device Controller (UDC) to Fedora. By having `dl165d` on Fedora stream raw/dirty-rect RGB565 frames (or raw EP1 command packets!) over `adb reverse` TCP into the exact same `dl165` decoder/renderer inside the Android 11 emulator, we test **100% of the Android decoding, shared-memory IPC, GLES2 rendering, UI lifecycle, and memory footprint** on an emulated Android 11 device.

1. **Android Display App (`android-app/`):**
   - Minimal single-activity Kotlin + NDK C++ app (`minSdk 26`, `targetSdk 30`, zero Play Services).
   - Fullscreen immersive mode, landscape lock, `FLAG_KEEP_SCREEN_ON`.
   - **NDK OpenGL ES 2.0 Renderer (`renderer_gles.cpp`):**
     - Uploads only dirty rectangles via `glTexSubImage2D(..., GL_RGB, GL_UNSIGNED_SHORT_5_6_5, ...)` — handles byte-swap / scaling (`1280×800` → `1920×1200` with linear or nearest filtering) on the GPU with minimal CPU load.
   - Optional translucent debug overlay (resolution, FPS, USB throughput, connection state) toggled by triple-tap.
2. **Cross-Compile Core & Daemon for Android:**
   - Build `libdl165_core.a` and `dl165d` for `x86_64-linux-android` (AVD) and `aarch64-linux-android` (`suez`) via Android NDK CMake toolchain.
3. **End-to-End Emulator Test:**
   - Run `dummy_hcd` + `dl165d --bridge-tcp` on Fedora; tunnel to the Android 11 AVD via `adb reverse`.
   - Extend the Fedora GNOME desktop onto the `udl` virtual monitor and watch it render live inside the Android 11 emulator!
   - Stress-test: mode switching (`1280×800` ↔ `1920×1200`), disconnect/reconnect, screen off/on, and measure memory (`dumpsys meminfo`, target < 40 MB RSS).

**Exit Criteria:**
- Android 11 emulator displays the live extended Fedora GNOME desktop smoothly via GLES2 RGB565 dirty-rect upload.
- App stays under 40 MB RAM, handles disconnects cleanly, and works cleanly under `ro.config.low_ram=true`.

---

### Phase 3 — Windows 11 Compatibility (Optional Before or After Phase 4)
**Goal:** Extend the DL-165 protocol decoder so Windows 11 machines also recognize the device natively via Windows Update DisplayLink drivers.

1. Inspect Windows DisplayLink DL-165 initialization sequence (using a Windows 11 QEMU/KVM VM or USB/IP forwarding of our `dummy_hcd` gadget + Wireshark `usbmon`).
2. Implement any additional EP0 control requests queried by the Windows driver (serial descriptor, channel descriptors, status registers).
3. Implement `core/dl165_huffman.c` (standard DL-1x5 Huffman tree for `0xAF 0x70` / `0xAF 0x78` compressed pixel packets).
4. Verify plug-and-play extended desktop in Windows 11.

**Exit Criteria:** Plugging the emulated gadget into Windows 11 auto-installs the legacy DisplayLink driver and renders an extended desktop cleanly.

---

### Phase 4 — Real Fire HD 10 (`suez`) Kernel & Hardware Bring-Up
**Goal:** Enable FunctionFS USB gadget support in `suez`'s Linux 3.18 kernel and deploy the ARM64 daemon + APK to the physical Fire HD 10.

1. **Kernel Investigation & Backup (Zero-Brick Safeguards):**
   - Pull current working kernel config (`adb shell zcat /proc/config.gz > kernel-suez/suez_current.config`).
   - Back up current working `boot_x` (`mmcblk0p11`) in TWRP to `kernel-suez/boot_backup.img`.
   - Clone the exact `suez` `3.18.140+` kernel source (from the LineageOS 18.1 `suez` tree on GitHub).
   - Check `drivers/usb/gadget/android.c` vs `CONFIG_USB_CONFIGFS`:
     - **Option A (Lowest Risk):** Keep `android_usb` and register a second `ffs` instance (`ffs.dl165`) + composite USB mode `dl165,adb` (or standalone `dl165` with `idVendor=0x17e9`, `idProduct=0x02ee`).
     - **Option B (Cleaner / Standard):** Enable `CONFIG_USB_CONFIGFS=y` + `CONFIG_USB_CONFIGFS_F_FS=y` and migrate `init.mt8173.usb.rc` to `configfs` (allows dynamic VID/PID switching between normal `adb` mode and `17e9:02ee` DL-165 mode without rebooting!).
2. **Build & Test Boot Image Safely:**
   - Cross-compile `Image.gz-dtb` with `aarch64` GCC/Clang toolchain matching `3.18.140+`, repack `boot.img` using the existing ramdisk.
   - Flash **ONLY via TWRP** to `/dev/block/platform/mtk-msdc.0/by-name/boot` (`mmcblk0p11`) — never touch `p12` (TWRP) or `p16`/`p17` (`amonet`).
   - Verify normal Android boot, Wi-Fi, Bluetooth, ZRAM, and ADB still work identically before activating DL-165 mode.
3. **Deploy & Hardware Validation:**
   - Install `android-app` APK (`arm64-v8a`) and `dl165d` (`aarch64`) to `/vendor/bin/dl165d` (or `/data/local/tmp/` during testing).
   - Add a quick toggle (in the Android app via root or Quick Settings tile) to switch USB gadget mode between **Normal (ADB/MTP)** and **USB Monitor (DL-165)**.
   - Plug physical Fire HD 10 into Fedora 45 via USB cable → confirm Fedora `udl.ko` auto-detects it and extends GNOME desktop natively with **zero host software**!
   - Benchmark real USB 2.0 throughput, FPS, PowerVR GLES2 upload speed, and CPU thermals.

**Exit Criteria:** Plugging the Fire HD 10 into any stock Linux laptop (with USB Monitor mode toggled on) immediately brings up a native extended monitor in Display Settings with zero host-side setup.

---

## 5. Key Risks & Mitigations

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Losing ADB access while switching USB VID/PID to `17e9:02ee` | Hard to debug daemon on real hardware | Use Wi-Fi ADB (`adb tcpip 5555`) and/or a composite `dl165+adb` config during development; keep a hardware/app timeout that reverts USB back to `adb` if untouched. |
| `suez` 3.18 kernel fails to boot after `configfs` migration | Bootloop on `boot_x` | Keep `boot_backup.img` + untouched TWRP 3.6.1 on `mmcblk0p12` — 10-second restore via TWRP. Prefer minimal `android_usb` / `ffs` patch first if `configfs` conflicts with MTK UDC (`musb_hdrc`). |
| `udl.ko` strict descriptor/register expectations | Host driver fails `probe()` with `-EINVAL`/`-EPIPE` | Solve 100% against the exact Fedora `udl.ko` driver in Phase 1 using `dummy_hcd` + kernel source `drivers/gpu/drm/udl/` before touching Android. |
| PowerVR GX6250 `GL_RGB565` texture upload quirk or slowness | Low FPS or color glitches | Benchmark `glTexSubImage2D(GL_RGB565)` vs `ANativeWindow_lock` RGB565 blit in Phase 2/4; keep byte-swap in NEON SIMD if `udl` sends big-endian RGB565. |
| USB 2.0 35 MB/s bandwidth cap at `1920×1200` | Sluggish fullscreen updates | Default EDID preferred mode to `1280×800@60` (2.05 MB/frame) with `1920×1200` available as a selectable mode in host Display Settings. |

---

## 6. Code Style & Readability Standards
- **Plain, idiomatic C11:** Prefer clear, explicit code over terse pointer tricks or macro magic. Always use fixed-width integer types (`uint8_t`, `uint16_t`, `uint32_t`, `size_t`) and descriptive names.
- **Educational comments:** Every source file begins with a short overview of its role; every USB descriptor, EP0 request, and `0xAF` command handler includes plain-English comments (and byte-layout diagrams where helpful) explaining *what* the host driver expects and *why*.
- **Small, single-purpose functions & explicit error handling:** Check every syscall/USB return value with readable log messages so failures are immediately understandable.

## 7. Completed Milestone — Phase 4 Hardware Bring-Up (`suez` 3.18.140+)
**Status: COMPLETE & VERIFIED ON REAL PHYSICAL FIRE HD 10 (2017 / `suez`)!**

### Key Hardware & Kernel Discoveries Solved
1. **Legacy FunctionFS V1 (`android_usb`):** Added V2+`ALL_CTRL_RECIP` → V2 FS+HS → legacy V1 (`FUNCTIONFS_DESCRIPTORS_MAGIC = 1`) auto-fallback in `daemon/dl165d.c`.
2. **MediaTek MT8173 `musb-mtu3d` QMU 16-bit RX GPD Overflow:** Using a 64 KB (`65536 = 0x10000`) EP1 bulk buffer overflowed the hardware 16-bit GPD length register to `0` (`[MU3D][Q]RX EP1 Recv Length error`). Switching to **16 KB (`16384` bytes)** fixed it completely with 0 DMA errors.
3. **EP0 Vendor Request Forwarding & MU3D Deferred-OUT Race (`kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch`):**
   - `drivers/usb/gadget/composite.c` + `drivers/usb/gadget/f_fs.c`: forward `USB_RECIP_DEVICE` (`0x40 0x12`, `0xC0 0x02` EDID preserving `wIndex=0x00A1`, and `0x80 0x06 0x5F00` vendor descriptor) strictly for the `"dl165"` FunctionFS instance (leaving `"adb"` untouched).
   - `drivers/misc/mediatek/ssusb/mu3d/musb_gadget_ep0.c`: stopped `ep0_rxstate()` from sending `EP0_SENDSTALL` when a FunctionFS EP0 OUT packet arrives before userspace queues its read buffer; `musb_g_ep0_queue()` now drains the waiting EP0 RX FIFO immediately.
4. **Toolchain Requirement:** Compiling `suez` `3.18.140+` with GCC 7.5 failed early boot before `ramoops`; compiling with **Linaro GCC 6.3.1** inside `dl165-kernel` (`rockchip-android/gcc-linaro-6.3.1-2017.05-x86_64_aarch64-linux-gnu`) produced a clean `7,291,742`-byte `Image.gz-dtb` (+236 bytes over stock, identical 3 appended DTBs) that booted on the first try.
5. **Tear-Free Rendering & Standalone In-App Toggle:**
   - Added `poll()` frame coalescing in `android-app/jni/jni_bridge.c` (eliminated mid-frame green-band tearing) and skipped redundant pixel decoding in `dl165d` on Android (`3.3%` CPU, `3.6 MB` RAM).
   - Installed `/vendor/bin/dl165d`, `/vendor/bin/dl165_ctl_srv` (loopback `127.0.0.1:5566`, 0% idle CPU), `/vendor/bin/dl165_ctl.sh`, and `/vendor/etc/init/dl165.rc` persistently on the tablet, wired to one-tap **USB Display (`17e9:02ee`)**, **Test Mode (`1d6b:0165`)**, and **USB ADB (`1949:0288`)** buttons in `MainActivity.java`.
   - Kept `kernel-suez/boot_backup.img`, `kernel-suez/boot_fastboot.py` (`FACTFACT` MT8173 preloader handshake), and TWRP 3.6.1 on `recovery_x` (`mmcblk0p12`) with `persist.sys.recovery_update=false`.

## 8. Completed Milestone — Phase 5: Universal Rooted Android Support
**Status: COMPLETE (ConfigFS + `android_usb` auto-detect, Magisk/KernelSU module, `armeabi-v7a`, resolution picker, and `scripts/build-release.sh` built & verified).**
**Goal:** Package `usb-display-gadget` so it runs cleanly across other rooted Android phones and tablets without device-specific `/vendor` edits or kernel builds where unnecessary.

### Target Device Tiers
- **Modern rooted Android (Linux `4.14+` / `5.x` / `6.x`, ~2018+):** **Zero kernel patching required.** ConfigFS USB gadget (`CONFIG_USB_CONFIGFS_F_FS=y`), `FUNCTIONFS_ALL_CTRL_RECIP`, and standard DWC3/ChipIdea UDCs are already built in (and `dl165d` already requests `FUNCTIONFS_ALL_CTRL_RECIP` first). Only verify per device that binding `ffs.dl165` as the sole USB function assigns Bulk OUT **`EP 1 OUT` (`0x01`)**, which Linux `udl.ko` hardcodes.
- **Legacy rooted Android (Linux `3.18` / `4.4` using `android_usb`):** Requires applying the equivalent ~35-line `composite.c` + `f_fs.c` EP0 forwarding patch from `kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch` (plus any UDC-specific EP0/QMU fixes).

### Planned Tasks
1. **ConfigFS vs legacy `android_usb` auto-detection in `scripts/tablet/dl165_ctl.sh`:** Detect `/config/usb_gadget/g1` + `/sys/class/udc/*` first, falling back to `/sys/class/android_usb/android0` on legacy kernels.
2. **Flashable Magisk / KernelSU module zip:** Bundle `dl165d`, `dl165_ctl_srv`, `dl165_ctl.sh`, a `service.sh` boot script, and a `sepolicy.rule` (for **SELinux Enforcing** ROMs) so installation requires no manual `/vendor` remount.
3. **32-bit `armeabi-v7a` ABI support:** Add `armeabi-v7a` builds to `scripts/build-android-daemon.sh` and `android-app/build-apk.sh` for older 32-bit tablets.
4. **In-app resolution / aspect-ratio picker:** Add a selector (`1280×800`, `1600×900`, `1920×1080`, `1920×1200`) in `MainActivity.java` passed to `dl165d` via `--width`/`--height` so 16:9 phones and 4:3/3:2 tablets advertise a matching native EDID.

### Additional Future Work
- **Dynamic resolution switching:** Test `1920×1200@30` alongside `1280×800@60` on Linux (`udl.ko`) and Windows 11.

### Completed Milestone — Phase 3: Windows 11 Native DisplayLink (`11.5.6380.0`)
**Status: COMPLETE & VERIFIED ON REAL FIRE HD 10 (`suez`) VIA WINDOWS 11 KVM VM!**

What was added so the official Synaptics DisplayLink Windows 11 driver (`11.5.6380.0`) detects, extends, and mirrors cleanly with zero host-side configuration:
1. **Complete Windows EP0 control surface (`core/dl165_proto.{h,c}`):**
   - Upgraded `0x5F` vendor firmware descriptor to 26 bytes (`MaxArea`, `MaxWidth`, `MaxHeight`) and implemented **`0xC0 0x05`** CRC checksum verification (polynomial `0x101E`).
   - Added **`0xC0 0x06`** device status/capabilities (`0xF0005000` + live blanking bits from `regs[0x1F]`).
   - Added multi-byte **`0xC0 0x02`** EDID reads (`wIndex = 0x10A1`, big-endian offset) with out-of-range NACK (`0x01`).
   - Backed the 4 KiB **`0xC000..0xCFFF`** RAM window (`0x40 0x03` / `0xC0 0x04`, mirroring registers at `0xC300..0xC3FF`) and accepted `0x40 0x14`.
2. **Huffman decompression (`0xAF 0xE0` / `0x78`) & 8-bit plane sync:**
   - Implemented the 9-byte binary Huffman table loader (`0xAF 0xE0`, 512 entries) and LSB-first delta RGB565 decoder (`0xAF 0x78`).
   - Consumed 8-bit plane commands (`0x60..0x63`, `0x70`) and `0xAF 0x00` trailing pad bytes cleanly so 24-bit mode streams stay synchronized.
3. **16 MiB virtual VRAM & atomic double-buffered page-flipping:**
   - Windows DisplayLink double-buffers between `base16 = 0x306000` and `0xB06000` (`stride16 = 2560`, `depth = 0x01`). Backing `dl165_proto_t` with a 16 MiB virtual VRAM shadow (with cross-buffer `COPY16` and atomic flush on `BASE16_ADDR0` `0x22` / `VIDREG_LOCK` `0xFF` / unblank) fixed the black screen and delivered smooth, tear-free double-buffered rendering (and eliminated tearing spikes on Linux too).
4. **Daemon & VM debug helpers:**
   - `daemon/dl165d.c`: caches the latest `0xAF 0xE0` Huffman table and replays it to reconnecting Android clients, plus adds `--verbose` EP0/EP1 diagnostics.
   - `scripts/win11-vm.sh` & `scripts/98-dl165-win11-vm.rules`: portable Podman `dockurr/windows` KVM debug VM helper with `attach`/`detach` USB passthrough via QEMU `hostdevice`.
   - Verified live on real Fire HD 10 (`suez`) with Windows 11 DisplayLink `11.5.6380.0`: `huff=512`, `unk=0`, `62.1M+` pixels decoded, native Extend & Mirror working.

---

## 9. Phase 6: GUD (Generic USB Display) Support & Open-Source Release
**Status: COMPLETE & VERIFIED ON REAL FIRE HD 10 (`suez`) + MAINLINE LINUX 7.0 `gud.ko` (LZ4 compression live, zero errors)!**

**Goal:** Add full device-side **GUD (Generic USB Display, `1d50:614d`)** support with **raw LZ4 block decompression** alongside the existing DisplayLink DL-165 (`udl`) backend, then add an MIT `LICENSE`, polish `README.md`, and publish the repository publicly.

### Why GUD Complements DisplayLink DL-165 (`udl`)
- **Zero kernel patches on modern Android (`4.14+`):** All GUD EP0 control requests use standard `USB_RECIP_INTERFACE` instead of `USB_RECIP_DEVICE`, so no `composite.c` / `f_fs.c` forwarding patch is needed.
- **Dynamic Bulk OUT endpoint discovery:** Unlike `udl.ko` (which hardcodes `EP 1 OUT`), Linux `drm_gud` discovers the Bulk OUT endpoint dynamically — so GUD works even on `dummy_hcd` (`EP 2 OUT`) or composite USB configs alongside ADB.
- **Native LZ4 compression:** Linux `5.13+` (`drivers/gpu/drm/gud/`) compresses dirty rectangles using `LZ4_compress_default()` (pure raw LZ4 block format, no frame header).
- **Atomic dirty-rectangle transfers:** `GUD_REQ_SET_BUFFER` sends exact rectangle bounds and byte length before each bulk transfer, enabling tear-free immediate presentation on the Android Surface.
- **Compatible with `suez`'s existing patched kernel:** Verified in `drivers/misc/mediatek/ssusb/mu3d/musb_gadget_ep0.c` — zero-length `ACKWAIT` requests (e.g., `SET_STATE_COMMIT`, `SET_CONNECTOR_FORCE_DETECT`) and deferred `MUSB_EP0_STAGE_RX` OUT packets are already handled properly.
- **Tradeoff:** GUD is Linux-only (`5.13+`); DisplayLink DL-165 (`udl`) remains useful for older Linux hosts and potential future Windows/macOS compatibility.

### Planned Modules & Wire Layout
All new C code stays plain, idiomatic, heavily commented C11 (`-Wall -Wextra -Wpedantic`), with explicit little-endian serialization (no Linux `5.13+` kernel header dependency so Android NDK builds cleanly) and built inside the existing Podman containers (`dl165-core`, `dl165-android`).

1. **`core/lz4_block.h` & `core/lz4_block.c`**
   - Self-contained, zero-dependency, bounds-checked raw LZ4 block decompressor matching Linux `LZ4_compress_default()`.
   - Returns exact decompressed byte count (`>= 0`) or `-1` on truncation, invalid offset (`offset == 0` or `offset > dst_pos`), integer overflow, or output overflow.
   - Copies matches byte-by-byte when `offset < match_len` to handle overlapping RLE patterns (e.g., repeating a 2-byte RGB565 pixel with `offset == 2`).

2. **`core/usbdisp_ipc.h`**
   - Compact **28-byte** little-endian framed IPC header sent over `127.0.0.1:5565` in GUD mode (`magic = 0x31445547` / ASCII `"GUD1"`, `type: u16`, `flags: u16`, `x: u32`, `y: u32`, `width: u32`, `height: u32`, `payload_len: u32`).
   - Packet types: `USBDISP_IPC_MODE (1)`, `USBDISP_IPC_RECT (2)`, `USBDISP_IPC_BLANK (3)`.
   - Provides explicit LE `usbdisp_ipc_pack()` / `usbdisp_ipc_unpack()` helpers so `jni_bridge.c` auto-detects `"GUD1"` (framed GUD) vs raw `0xAF` (DL-165) from the first 4 bytes.

3. **`core/gud_proto.h` & `core/gud_proto.c`**
   - Exact byte-for-byte implementation of `include/drm/gud.h` control requests:
     - **EP0 IN (`gud_proto_handle_ep0_in`):**
       - `GUD_REQ_GET_STATUS (0x00)`: 1 byte (`proto->last_status`)
       - `GUD_REQ_GET_DESCRIPTOR (0x01)`: **30 bytes** (`magic=0x1d50614d`, `version=1`, `flags=GUD_DISPLAY_FLAG_STATUS_ON_SET`, `compression=GUD_COMPRESSION_LZ4`, `max_buffer_size=4 MiB`, `320..2048 × 200..1280`)
       - `GUD_REQ_GET_FORMATS (0x40)`: 1 byte (`GUD_PIXEL_FORMAT_RGB565 = 0x40`)
       - `GUD_REQ_GET_PROPERTIES (0x41)`: 0 bytes (valid ZLP)
       - `GUD_REQ_GET_CONNECTORS (0x50)`: **5 bytes** (`GUD_CONNECTOR_TYPE_PANEL = 0`, `flags = 0`)
       - `GUD_REQ_GET_CONNECTOR_PROPERTIES (0x51)`: 0 bytes (`wValue == 0`)
       - `GUD_REQ_GET_CONNECTOR_STATUS (0x54)`: 1 byte (`GUD_CONNECTOR_STATUS_CONNECTED = 0x01`)
       - `GUD_REQ_GET_CONNECTOR_MODES (0x55)`: `num_modes × 24` bytes (preferred CVT-RB mode + secondary `1920×1200@60` or `1280×800@60`)
       - `GUD_REQ_GET_CONNECTOR_EDID (0x56)`: 128-byte EDID generated via `dl165_edid_generate()`
     - **EP0 OUT (`gud_proto_handle_ep0_out`):**
       - `GUD_REQ_SET_CONNECTOR_FORCE_DETECT (0x53)`: 0 bytes
       - `GUD_REQ_SET_BUFFER (0x60)`: **25 bytes** (`x, y, width, height, length, compression, compressed_length`) — bounds-checked against active framebuffer and `4 MiB` max; arms upcoming bulk transfer (`GUD_EVT_BUFFER_ARMED`)
       - `GUD_REQ_SET_STATE_CHECK (0x61)`: **26+ bytes** (`mode:24, format:1, connector:1`, optional `N × 10` property bytes) — validates RGB565, connector 0, and dimensions
       - `GUD_REQ_SET_STATE_COMMIT (0x62)`: 0 bytes — resizes `dl165_fb_t` (`GUD_EVT_MODE_CHANGED`)
       - `GUD_REQ_SET_CONTROLLER_ENABLE (0x63)` & `GUD_REQ_SET_DISPLAY_ENABLE (0x64)`: 1 byte each — blanks & clears pixels when either is `0` (`GUD_EVT_BLANK_CHANGED`)
   - **Shared rectangle applier (`gud_proto_apply_rect`):** validates rectangle bounds, decompresses LZ4 into a scratch buffer when needed, copies rows into `dl165_fb_t`, and updates the dirty rect.

4. **Tests, Host Simulator & `dummy_hcd` Script**
   - `CMakeLists.txt`: add `core/lz4_block.c` and `core/gud_proto.c` to `dl165_core`; add `test_gud_proto` (`ctest`) and `gud-host-sim` (when `libusb-1.0` is available).
   - `tests/test_gud_proto.c`: unit tests for `lz4_block_decompress` (literals, back-references, overlapping RLE matches with `offset=1`/`offset=2`, extended lengths, corrupt/overflow inputs), all EP0 IN/OUT requests + `GET_STATUS`, and `gud_proto_apply_rect` (raw + LZ4, partial + full-screen).
   - `tools/gud_host_sim.c`: `libusb-1.0` host simulator (default safe VID:PID `1d6b:0166`, optional `--lz4`) for end-to-end testing over `dummy_hcd`.
   - `scripts/setup_dummy_gadget.sh`: add `--gud` (`1d50:614d`, loads `gud.ko`) and `--gud-test` (`1d6b:0166`).

5. **Dual-Protocol Daemon (`daemon/dl165d.c`)**
   - Add `--proto dl165|gud` (default `dl165`).
   - In `gud` mode: skip `FUNCTIONFS_ALL_CTRL_RECIP` (use FS+HS V2 with V1 fallback), enlarge EP0 buffer to 4 KB, protect `gud_proto_t` and active bulk transfer state with a mutex, keep EP1 `read()` chunk size at **16 KB** (MediaTek MU3D 16-bit QMU safety), and forward complete transfers via the 28-byte `"GUD1"` IPC header (sending synthetic `MODE`/`BLANK` packets on connect, modeset, and `UNBIND`/`DISABLE`/`SUSPEND`).
   - Guard `tcp_bridge_has_client` under `#ifdef __ANDROID__` to keep desktop builds warning-free.

6. **Android App & Mode Switcher**
   - `android-app/jni/CMakeLists.txt`: add `lz4_block.c` and `gud_proto.c`.
   - `android-app/jni/jni_bridge.c`: peek the first 4 bytes on TCP connect — `"GUD1"` enters the framed GUD receiver loop (immediate tear-free `present_framebuffer()` per `RECT`, instant clear on `BLANK`, HUD `"GUD LIVE • WxH • fps • MiB/s"`), anything else falls through to the existing DL-165 `poll()` loop.
   - `android-app/src/com/firehd10/dl165/MainActivity.java`: add a **GUD** mode button (`"gud"`, teal `0xDD00897B`) alongside **DL-165**, **Test**, and **ADB** (keeping `72 px` height at `y=48..120`).
   - `daemon/dl165_ctl_srv.c` & `scripts/tablet/dl165_ctl.sh`: allowlist `"gud"`, detect `1d50:614d` as `"gud"`, and launch `dl165d --proto gud`. Also fix the minor `/*`-in-comment warning in `dl165_ctl_srv.c`.

### Open-Source Release Checklist
1. Add MIT `LICENSE` file.
2. Polish `README.md` for public readers (GUD vs DL-165 comparison table, architecture diagram, Podman/Docker build & test guide, Fire HD 10 `suez` notes, generic rooted Android ConfigFS notes, and known host issues such as Fedora 45 Mutter multi-GPU hotplug).
3. Verify git history contains no personal IPs, device serials, or private paths (already verified clean on current tree).
4. Build and pass `ctest` (`dl165_proto_tests` + `gud_proto_tests`) and zero-warning ARM64 daemon + dual-ABI APK builds.
5. Deploy to Fire HD 10 (`suez`) and verify live plug-and-play against Fedora's mainline `gud.ko` (checking `dmesg` for any `-EPIPE`/`-EIO`/`-EINVAL`).
6. Commit & push, then flip GitHub repository visibility to public once live GUD testing is confirmed.

---

## 10. Completed Milestone — Phase 7: macOS Userspace DisplayLink DL-1x5 Host App (`macos-dl165-host/`)
**Status: COMPLETE & VERIFIED ON REAL FIRE HD 10 (`suez`) + macOS 27.2 (`arm64`)!**

**Goal:** Build a self-contained, zero-dependency, userspace DisplayLink DL-1x5 (`DL-120`/`125`/`160`/`165`/`195`) host driver/menu-bar app for modern macOS so both legacy USB 2.0 DisplayLink adapters and the Fire HD 10 (`17e9:02ee`) work cleanly with SIP enabled and no kexts/Homebrew/`libusb`.

### Architecture & Key Deliverables
- **Pure ISO C11 wire layer (`dl165_wire.{h,c}` + `test_dl165_wire.c`):** EDID DTD #1 + monitor name parsing, CVT-RB fallback, exact Linux `udl` LFSR16 timing registers (taps `15,4,2,1`), dummy 1-pixel `WRITECOPY16`, blank/unblank, and stateful BGRA8888 → RGB565 diffing (6-px gap coalescing) into `0xAF 0x6B` (`WRITERLX16`) chunks `<= 32 KiB`. Verified pixel-exact against `core/dl165_proto.c`.
- **Native IOKit USB layer (`usb_iokit.{h,c}`):**
  - Matches all `IOUSBDevice` entries and filters VID/PID in `handle_attach()` (placing `idVendor`/`idProduct` at the top level of `IOServiceMatching("IOUSBDevice")` matched 0 devices on macOS 27.2).
  - Handles `kIOReturnExclusiveAccess` from `AppleUSBHostCompositeDevice` by continuing to `USBInterfaceOpen()` on interface `0xFF` and falling back to `ControlRequestTO(intf, 0, &req)` for EP0 transfers (`0x5F` vendor desc, `0x40 0x12` null-key channel select, `0xC0 0x02` byte-by-byte EDID read).
- **Virtual display & capture (`virtual_display_bridge.{h,m}` + `ScreenCapture.swift`):** Runtime `NSClassFromString()` wrapper around private `CGVirtualDisplay*` classes at 1:1 native resolution (`hiDPI = 0`), paired with `ScreenCaptureKit` (`kCVPixelFormatType_32BGRA`, cursor enabled, `dirtyRects` extraction with accumulation across dropped frames).
- **Menu-bar app & packaging (`DisplaySession.swift`, `AppDelegate.swift`, `MenuBarIcon.swift`, `main.swift`, `Info.plist`, `AppIcon.icns`, `build.sh`):**
  - Requests Screen Recording permission immediately on launch via `CGPreflightScreenCaptureAccess()` / `CGRequestScreenCaptureAccess()`.
  - Monochromatic 22×18 template menu-bar icon (display + horizontal USB trident) and retro skeuomorphic beige CRT + BSOD-blue USB `AppIcon.icns`.
  - Built with plain `clang` + `swiftc` using a local `build/module-cache`, ad-hoc signed with `codesign --force --deep --sign -`, linking only standard macOS system frameworks.
  - Documented in [`macos-dl165-host/README.md`](macos-dl165-host/README.md).

### Live Verification
- Verified on real Fire HD 10 (`suez`, `17e9:02ee`) on macOS 27.2 (`arm64`): USB hotplug detection, EP0 handshake, `1280×800` EDID read, modeset, `CGVirtualDisplay` creation, and live screen streaming working end-to-end.
