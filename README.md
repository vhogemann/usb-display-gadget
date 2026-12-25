# USB Display Gadget (`FireHD10-DL165` / `GUD`)

Turn a rooted Android tablet — originally built and verified on the **Amazon Fire HD 10 (2017 / `suez`)** running LineageOS 18.1 — into a plug-and-play **USB 2.0 external monitor** with **zero host-side software** using Linux USB **FunctionFS** and a lightweight Android NDK RGB565 renderer.

Supports **two native USB display protocols** from a single daemon and Android app:
- **DisplayLink DL-165 (`17e9:02ee`)** — Linux (`udl.ko`), **Windows 11** (official DisplayLink `11.5.6380.0` driver), and **macOS 13+** (open-source userspace [DL165Display.app](macos-dl165-host/README.md)).
- **Generic USB Display / GUD (`1d50:614d`)** — Mainline Linux `5.13+` (`drm_gud`) with raw **LZ4 block compression**.

## GUD vs. DisplayLink DL-165

| Feature | DisplayLink DL-165 (`udl`) | Generic USB Display (`gud`) |
| --- | --- | --- |
| **USB VID:PID** | `17e9:02ee` (test: `1d6b:0165`) | `1d50:614d` (test: `1d6b:0166`) |
| **Host OS Support** | Linux (`udl.ko`), Windows 11 (DisplayLink `11.5+`), macOS 13+ ([`macos-dl165-host/`](macos-dl165-host/README.md)) | Linux `5.13+` (`drm_gud`) |
| **Android Kernel Patch** | Required on legacy `android_usb` kernels (`3.18`/`4.4`) for `USB_RECIP_DEVICE`; none needed on `4.14+` ConfigFS with `FUNCTIONFS_ALL_CTRL_RECIP` | **Zero kernel patches** on modern `4.14+` ConfigFS (`USB_RECIP_INTERFACE` only) |
| **Bulk OUT Endpoint** | Hardcoded **`EP 1 OUT`** by `udl.ko` | Dynamically discovered by `drm_gud` (works alongside ADB & on `dummy_hcd`) |
| **Wire Compression** | RLE / RLX16 (`0xAF 0x6B`) + Huffman (`0xAF 0xE0`/`0x78`) | Raw **LZ4 block** (`LZ4_compress_default`, self-contained decoder) |
| **Pixel Byte Order** | Big-endian RGB565 (16 MiB double-buffered VRAM) | Little-endian RGB565 (atomic dirty rectangles) |
| **TCP `:5565` Framing** | Raw `0xAF` command stream | 28-byte `"GUD1"` LE header + payload (auto-detected) |

## Architecture

```text
  Host PC
    ├── Linux udl.ko / Windows DisplayLink 11.5   (DL-165, 17e9:02ee, zero host software)
    ├── macOS 13+ DL165Display.app                (DL-165, 17e9:02ee, userspace IOKit)
    └── Linux 5.13+ drm_gud                       (GUD,    1d50:614d, zero host software)
                         │
                    USB 2.0 Bulk + EP0
                         │
               Linux USB FunctionFS
                 /dev/usb-ffs/dl165
                         │
           dl165d (--proto dl165 | gud)
             ├── core/dl165_proto.c   (EP0 + 0xAF + Huffman + 16 MiB VRAM)
             ├── core/gud_proto.c     (EP0 + LZ4 dirty-rect handler)
             ├── core/lz4_block.c     (zero-dep raw LZ4 block decompressor)
             └── core/edid.c          (dynamic 128B VESA EDID 1.3)
                  │               │
      POSIX SHM (/dl165_fb)    TCP 127.0.0.1:5565
                  │            (raw 0xAF or "GUD1" framed IPC)
                  ▼               ▼
          dl165-preview     Android NDK App (com.firehd10.dl165)
          (Host SDL2)         ├── Auto-detects DL-165 vs GUD1 stream
                              ├── ANativeWindow RGB565 + Contrast LUT
                              ├── 4-way auto-rotation (1280×800 ↔ 800×1280)
                              └── On-screen mode bar (DL-165 / GUD / Test / ADB)
```

## Project Documentation
- [PLAN.md](PLAN.md) — Full phased implementation plan, progress log, protocol breakdown, and architecture notes.
- [macos-dl165-host/README.md](macos-dl165-host/README.md) — Open-source zero-dependency macOS DisplayLink DL-1x5 host app (`DL165Display.app`).
- [REFACTORING_REPORT.md](REFACTORING_REPORT.md) — Summary of the modularization refactor across `core/`, `daemon/`, JNI, and Android UI.
- [Dockerfile](Dockerfile) — Portable multi-stage OCI build/test environment (`core-dev`, `android-dev`, `kernel-dev`) compatible with **Podman** and **Docker**.
- [kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch](kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch) — Minimal 3-file patch for legacy `suez` `3.18.140+` kernels.

## Current Status
- **Phase 0 (Portable Containers):** Done (`dl165-core`, `dl165-android`, and `dl165-kernel` with Linaro GCC 6.3.1).
- **Phase 1 (Host Virtual USB Loopback):** Done (unit tests passing; verified `dummy_hcd` → FunctionFS → `dl165d` → SDL2 preview).
- **Phase 2 (Android 11 NDK Receiver):** Done (dual-ABI APK with tear-free `poll()` frame coalescing, 4-way sensor auto-rotation, USB mode bar, and on-HUD Brightness/Contrast controls).
- **Phase 3 (Windows 11 Native DisplayLink `11.5.6380.0`):** **Verified on real Fire HD 10** — full Windows EP0 (`0x5F`/`0x05`/`0x06`/`0x02`/`0x03`/`0x04`/`0x14`), `0xAF 0xE0`/`0x78` 512-entry Huffman decoder, 8-bit plane sync, Huffman cache replay, and 16 MiB double-buffered VRAM (`unk=0`).
- **Phase 4 (`suez` `3.18.140` Hardware Bring-Up):** **Verified on real Fire HD 10** — patched EP0 forwarding + MT8173 MU3D deferred-OUT stall fix + `ffs_ep0_complete()` status fix + 0-byte EP0 IN ZLP fix, 16 KB EP1 reads for MU3D 16-bit QMU safety (`3.3%` CPU, `3.6 MB` RAM, 0 DMA errors), persistent `/vendor` install with one-tap app controls, screen clearing on disconnect/suspend, and host hotplug udev rule.
- **Phase 5 (Universal Rooted Android Support & Packaging):** **DONE!**
  - ConfigFS (`/config/usb_gadget/g1`) + legacy `android_usb` auto-detection in `scripts/tablet/dl165_ctl.sh` and `daemon/dl165_ctl_srv.c` (preserving original VID/PID on restore).
  - Flashable **Magisk / KernelSU** module (`magisk-module/`) with live SELinux Enforcing `sepolicy.rule`, boot `service.sh`, and `scripts/build-release.sh` packager.
  - 32-bit **`armeabi-v7a`** ABI added to both `build-android-daemon.sh` and `build-apk.sh` (tri-ABI APK: `x86_64` + `arm64-v8a` + `armeabi-v7a`).
  - In-app **Resolution** preset row (`1280×800`, `1600×900`, `1920×1080`, `1920×1200`) in `MainActivity.java` with automatic portrait swapping and clearer standby HUD wording.
- **Phase 6 (GUD Generic USB Display & Open-Source Release):** **DONE & VERIFIED ON REAL FIRE HD 10 (`suez`) + MAINLINE LINUX 7.0 `gud.ko`!**
  - Added `core/lz4_block.{h,c}`, `core/usbdisp_ipc.h`, `core/gud_proto.{h,c}`, `tests/test_gud_proto.c`, `tools/gud_host_sim.c`, `--gud`/`--gud-test` in `scripts/setup_dummy_gadget.sh`, `--proto gud` in `daemon/dl165d.c`, `"gud"` in `daemon/dl165_ctl_srv.c` and `scripts/tablet/dl165_ctl.sh`, `"GUD1"` auto-detection in `android-app/jni/jni_bridge.c`, and the **GUD** button in `MainActivity.java`.
  - Fixed two real-hardware `suez` `3.18.140` bugs in [kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch](kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch): (1) `f_fs.c` `ffs_ep0_complete()` now sets `ffs->ep0req_status = req->status ? req->status : req->actual;` (fixing `read(ep0)` returning `0` on EP0 OUT payloads), and (2) `musb_gadget_ep0.c` `ep0_txstate()` allows 0-byte EP0 IN ZLPs (plus a 10-byte dummy property fallback in `core/gud_proto.c` for unpatched MTK kernels).
  - Live-verified on real Fire HD 10 (`suez`) with Linux 7.0 `gud.ko` and LZ4 compression (`1280×800` → `8,042`-byte first frame, zero `-EPROTO` / `-110` errors).
  - Split `Dockerfile` to add a lightweight `android-build` stage (JDK 17, API 30 SDK, Build-Tools, NDK — no emulator download).
- **Phase 7 (macOS Userspace DisplayLink DL-1x5 Host App):** **DONE & VERIFIED ON REAL FIRE HD 10 (`suez`) + macOS 27.2 (`arm64`)!**
  - Added zero-dependency [`macos-dl165-host/`](macos-dl165-host/README.md) (`DL165Display.app`): hybrid ISO C11 (`dl165_wire.{h,c}` + `usb_iokit.{h,c}`), Objective-C ARC (`virtual_display_bridge.{h,m}`), and Swift (`ScreenCaptureKit` + menu-bar UI).
  - Works with both physical DisplayLink DL-120/125/160/165/195 adapters and the Fire HD 10 in DL-165 (`17e9:02ee`) mode, with automatic hotplug/rotation handling, monochromatic template menu-bar icon, and retro skeuomorphic beige CRT `AppIcon.icns`.

## Quickstart Commands

### 0. Standalone Use on Real Fire HD 10 (No ADB Needed)
1. Open **DL-165 USB Display** on the Fire HD 10.
2. Tap **DL-165** (`17e9:02ee`, Linux `udl.ko` / Windows DisplayLink), **GUD** (`1d50:614d`, Linux `5.13+` `drm_gud`), **Test** (`1d6b:0165`, `dl165-host-sim`), **ADB** (`1949:0288`), or **Auto-Rot** (4-way rotation + automatic `1280×800` ↔ `800×1280` EDID switch).
3. Use the bottom HUD sliders for **Brightness** (`5%..100%` or **Reset** to `Auto`) and **Contrast** (`50%..200%`), saved automatically.
4. Tap anywhere on the display surface to hide/show the HUD for pure fullscreen mode.

### 1. Build Native Host Tools & Run Unit Tests (in `dl165-core` or natively)
```bash
./scripts/dev-shell.sh core
# inside container:
cmake -B build -G Ninja && cmake --build build && ctest --test-dir build --output-on-failure
```

### 2. Test Virtual USB DisplayLink (`dl165`) Over `dummy_hcd`
```bash
# Terminal 1 — Start virtual DL-165 gadget + daemon:
sudo ./scripts/setup_dummy_gadget.sh
sudo ./build/dl165d \
  --ffs /dev/usb-ffs/dl165 \
  --udc-file /sys/kernel/config/usb_gadget/dl165/UDC \
  --udc dummy_udc.0 \
  --tcp-port 5565

# Terminal 2 — Stream animated RLX16 frames:
sudo ./build/dl165-host-sim

# Cleanup:
sudo ./scripts/teardown_dummy_gadget.sh
```

### 3. Test Virtual GUD (`gud`) Over `dummy_hcd`
```bash
# Terminal 1 — Start virtual GUD gadget + daemon (safe test VID:PID 1d6b:0166):
sudo ./scripts/setup_dummy_gadget.sh --gud-test
sudo ./build/dl165d \
  --proto gud \
  --ffs /dev/usb-ffs/dl165 \
  --udc-file /sys/kernel/config/usb_gadget/dl165/UDC \
  --udc dummy_udc.0 \
  --tcp-port 5565

# Terminal 2 — Stream animated LZ4-compressed RGB565 frames:
sudo ./build/gud-host-sim --lz4

# (Use --gud instead of --gud-test to bind mainline Linux gud.ko at 1d50:614d.)
# Cleanup:
sudo ./scripts/teardown_dummy_gadget.sh
```

### 4. View Output (Pick Any One)
- **Host SDL2 Preview:** `./scripts/dev-shell.sh core` → `./build/dl165-preview`
- **Android 11 Emulator (`suez_api30`):** `./scripts/dev-shell.sh android` → `./scripts/run-android-emu.sh`
- **Real Fire HD 10 Preview (over `adb reverse`):**
  ```bash
  adb -s <SERIAL> reverse tcp:5565 tcp:5565
  adb -s <SERIAL> install -r android-app/build/dl165-display.apk
  adb -s <SERIAL> shell am start -n com.firehd10.dl165/.MainActivity
  ```

### 5. Build Distributable Release (Magisk/KernelSU Zip + Tri-ABI APK)
```bash
docker build --target android-build -t dl165-android-build .
docker run --rm --user 1000:1000 -e HOME=/tmp \
  -v "$PWD:/workspace" -w /workspace dl165-android-build \
  ./scripts/build-release.sh v1.0.0
```
Outputs in `dist/`:
- `usb-display-gadget-magisk-v1.0.0.zip` — Flash in **Magisk** or **KernelSU** and reboot (bundles both `arm64-v8a` & `armeabi-v7a` binaries, auto-detects ConfigFS vs `android_usb`, includes `sepolicy.rule`).
- `usb-display-gadget-v1.0.0.apk` — Tri-ABI signed Android app (`x86_64`, `arm64-v8a`, `armeabi-v7a`).
- `SHA256SUMS.txt` — Checksums for both release artifacts.

### 6. macOS Host (`DL165Display.app`)
```bash
./macos-dl165-host/build.sh
open macos-dl165-host/build/DL165Display.app
# Or run with verbose Terminal logs:
./macos-dl165-host/build/DL165Display.app/Contents/MacOS/DL165Display --verbose
```
See [macos-dl165-host/README.md](macos-dl165-host/README.md) for CLI flags, permissions, and troubleshooting.

### 7. Local Windows 11 KVM Debug VM (Optional)
```bash
./scripts/win11-vm.sh start          # initial Windows 11 install (http://localhost:8006)
./scripts/win11-vm.sh stop
./scripts/win11-vm.sh start --usb    # enable 17e9:02ee USB passthrough (see scripts/98-dl165-win11-vm.rules)
./scripts/win11-vm.sh attach         # hot-attach current 17e9:02ee node into QEMU
```

## Notes for Other Rooted Android Devices
- **Modern kernels (`4.14+` / `5.x` / `6.x` with ConfigFS):**
  - **GUD mode** requires **zero kernel patches** and works even in a composite USB config alongside ADB.
  - **DL-165 mode** also requires zero kernel patches when `FUNCTIONFS_ALL_CTRL_RECIP` is supported — just ensure `ffs.dl165` is bound so the Bulk OUT endpoint is assigned `EP 1 OUT`.
- **Legacy kernels (`3.18` / `4.4` using `android_usb`):** Apply the equivalent EP0 forwarding patch from [kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch](kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch) for DL-165 mode (and check your UDC driver for deferred EP0 OUT / 16-bit QMU DMA limits).

## Known Host Issues
- **Fedora 45 / Mutter 51.1 multi-GPU hotplug crash:** Hotplugging a 3rd DRM GPU (`udl`) alongside dual-GPU (`nvidia-drm` + `i915`) laptops can trigger an upstream `SIGSEGV` in `meta_crtc_kms_assign_extra`. Use the safe test VID:PIDs (`1d6b:0165` / `1d6b:0166`) with `dl165-host-sim` / `gud-host-sim` during local development.
- **GNOME Wayland `udl` hotplug detection:** Install [scripts/99-firehd10-dl165-hotplug.rules](scripts/99-firehd10-dl165-hotplug.rules) to `/etc/udev/rules.d/` and reload udev rules to trigger DRM `detect` automatically (~20 s after plug-in, covering Linux's 10 s DRM poll window).

## License
This project is licensed under the [MIT License](LICENSE).
