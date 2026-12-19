# USB Display Gadget (`FireHD10-DL165`)

Emulates a plug-and-play **DisplayLink DL-165 (`udl`)** USB 2.0 display adapter using Linux USB **FunctionFS** and a lightweight Android NDK RGB565 renderer, targeting the **Amazon Fire HD 10 (2017 / `suez`)** running LineageOS 18.1.

## Project Documentation
- [PLAN.md](PLAN.md) — Full phased implementation plan, progress log, DL-165 USB protocol breakdown, architecture, and risk mitigations.
- [Dockerfile](Dockerfile) — Portable multi-stage OCI build/test environment (`core-dev`, `android-dev`, `kernel-dev`) compatible with both **Podman** and **Docker**.
- [../STATUS.md](../STATUS.md) — Fire HD 10 (`suez`) hardware, recovery, and OS setup baseline.

## Current Status
- **Phase 0 (Portable Containers):** Done (`dl165-core`, `dl165-android`, and `dl165-kernel` with **Linaro GCC 6.3.1**).
- **Phase 1 (Host Virtual USB Loopback):** Done (unit tests passing; verified real USB `dummy_hcd` → FunctionFS → `dl165d` → SDL2 preview).
- **Phase 2 (Android 11 NDK Receiver):** Done (`105 KB` dual-ABI APK with tear-free `poll()` frame coalescing, 4-way sensor auto-rotation, USB mode / Auto-Rotate toggle bar, and on-HUD Brightness/Contrast controls).
- **Phase 3 (Windows 11 Native DisplayLink `11.5.6380.0`):** **DONE & VERIFIED ON REAL FIRE HD 10!**
  - Full Windows EP0 support (`0x5F` 26B descriptor + `0x05` CRC, `0x06` status `0xF0005000`, multi-byte `0x02` EDID with NACK, `0x03`/`0x04` 4 KiB RAM window, `0x14`), `0xAF 0xE0`/`0x78` 512-entry Huffman decoder, 8-bit plane sync (`0x60..0x63`, `0x70`), Huffman cache replay on reconnect, and **16 MiB virtual VRAM** with atomic double-buffer page-flipping (`0x306000` ↔ `0xB06000`).
  - Tested live on Windows 11 (official DisplayLink `11.5.6380.0` driver, Extend & Mirror working with `unk=0`) via the included `scripts/win11-vm.sh` Podman KVM debug helper.
- **Phase 4 (`suez` 3.18.140 Hardware Bring-Up):** **DONE & VERIFIED ON REAL FIRE HD 10!**
  - Patched `Long0823-1/kernel_amazon_suez` (`3.18.140+`, 53-line 3-file patch in `kernel-suez/0001-usb-gadget-dl165-ep0-forwarding.patch`): forwards `USB_RECIP_DEVICE` (`0x12`, `0x02` EDID, `0x5F` vendor desc) for `dl165` FunctionFS and fixes the MediaTek MT8173 `musb-mtu3d` deferred EP0 OUT FIFO stall race (`musb_gadget_ep0.c`).
  - Fixed MediaTek MU3D QMU 16-bit RX GPD length wrap by using a 16 KB (`16384`-byte) EP1 bulk read buffer in `dl165d` (`3.3%` CPU, `3.6 MB` RAM, 0 DMA errors).
  - Installed persistently on tablet (`/vendor/bin/dl165d`, `/vendor/bin/dl165_ctl_srv`, `/vendor/bin/dl165_ctl.sh`, `/vendor/etc/init/dl165.rc`) with one-tap **Display (`17e9:02ee`)**, **Test (`1d6b:0165`)**, **ADB (`1949:0288`)**, and **Auto-Rot** buttons right inside the app, 4-way sensor rotation (instant 180° flip + debounced 90° Landscape `1280×800` ↔ Portrait `800×1280` EDID switch), on-HUD **Brightness** (hardware backlight) & **Contrast** (65,536-entry RGB565 LUT) sliders, automatic screen clearing on USB disconnect/suspend, and host hotplug auto-detect rule (`scripts/99-firehd10-dl165-hotplug.rules`).
- **Phase 5 (Universal Rooted Android Support — Next Milestone):** ConfigFS auto-detection, Magisk/KernelSU module with SELinux Enforcing policy, 32-bit `armeabi-v7a` support, and in-app resolution/aspect-ratio picker (see [PLAN.md](PLAN.md)).
- **Phase 6 (GUD Generic USB Display & Open-Source Release — Planned):** Add mainline Linux `5.13+` `drm_gud` (`1d50:614d`) with LZ4 compression alongside DL-165 and prepare public release (see [PLAN.md](PLAN.md)).

## Quickstart Commands

### 0. Standalone Use on Real Fire HD 10 (No ADB Needed!)
1. Open the **DL-165 USB Display** app on the Fire HD 10.
2. Tap **Display** (for real plug-and-play `17e9:02ee` on any stock Linux PC running `udl.ko` or Windows 11 with DisplayLink), **Test** (`1d6b:0165` for `sudo ./build/dl165-host-sim`), **ADB** (`1949:0288` to restore normal ADB), or **Auto-Rot** (lock/unlock 4-way sensor rotation + automatic `1280×800` ↔ `800×1280` EDID switch).
3. Use the bottom HUD sliders to adjust **Brightness** (`5%..100%` or **Reset** to `Auto`) and **Contrast** (`50%..200%`), saved automatically across launches.
4. Tap anywhere on the screen to hide/show the HUD for pure fullscreen monitor mode.
5. *(Optional, GNOME Wayland host)* Install `scripts/99-firehd10-dl165-hotplug.rules` to `/etc/udev/rules.d/` and reload udev rules to trigger `udl` hotplug detection automatically (~20 s after plug-in, matching Linux's 10 s DRM poll window).

### 1. Build Native Host Tools & Run Unit Tests (in `dl165-core`)
```bash
./scripts/dev-shell.sh core
# inside container:
cmake -B build -G Ninja && cmake --build build && ctest --test-dir build --output-on-failure
```

### 2. Run Virtual USB DisplayLink Stream (Host Terminals 1 & 2)
```bash
# Terminal 1 — Start virtual USB gadget + daemon with TCP raw-stream bridge:
sudo ./scripts/setup_dummy_gadget.sh
sudo ./build/dl165d \
  --ffs /dev/usb-ffs/dl165 \
  --udc-file /sys/kernel/config/usb_gadget/dl165/UDC \
  --udc dummy_udc.0 \
  --tcp-port 5565

# Terminal 2 — Stream animated RLX16 DisplayLink frames over virtual USB:
sudo ./build/dl165-host-sim

# Cleanup when finished:
sudo ./scripts/teardown_dummy_gadget.sh
```

### 3. View Output (Pick Any One)
- **Host SDL2 Preview:** `./scripts/dev-shell.sh core` → `./build/dl165-preview`
- **Android 11 Emulator (`suez_api30`):** `./scripts/dev-shell.sh android` → `./scripts/run-android-emu.sh`
- **Real Fire HD 10 Preview (over `adb reverse`):**
  ```bash
  adb kill-server && adb start-server   # ensures host adb owns port 5037
  adb -s <SERIAL> reverse tcp:5565 tcp:5565
  adb -s <SERIAL> install -r android-app/build/dl165-display.apk
  adb -s <SERIAL> shell am start -n com.firehd10.dl165/.MainActivity
  ```

### 4. Rebuild Android 11 Dual-ABI APK (`x86_64` + `arm64-v8a`)
```bash
./scripts/dev-shell.sh android
# inside container:
./android-app/build-apk.sh
```

### 5. Local Windows 11 KVM Debug VM (Optional)
```bash
./scripts/win11-vm.sh start          # initial Windows 11 install (http://localhost:8006)
./scripts/win11-vm.sh stop
./scripts/win11-vm.sh start --usb    # enable 17e9:02ee USB passthrough (see scripts/98-dl165-win11-vm.rules)
./scripts/win11-vm.sh attach         # hot-attach current 17e9:02ee node into QEMU
```

## License
This project is licensed under the [MIT License](LICENSE).
