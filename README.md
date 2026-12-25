# USB Display Gadget (`FireHD10-DL165` / `GUD`)

Turn a rooted Android tablet — originally built and verified on the **Amazon Fire HD 10 (2017 / `suez`)** — into a plug-and-play **USB 2.0 external monitor** for **Linux**, **Windows 11**, and **macOS**.

This repository also ships **[`DL165Display.app`](macos-dl165-host/README.md)**, an open-source, zero-dependency userspace **DisplayLink DL-1x5** menu-bar app for modern macOS that drives both this gadget and legacy physical DisplayLink USB adapters (`DL-120`/`125`/`160`/`165`/`195`).

## Supported Hosts

| Host OS | Protocol Mode | Host Software Needed |
| --- | --- | --- |
| **Linux** (`5.13+`) | **GUD** (`1d50:614d`) or **DL-165** (`17e9:02ee`) | **None** (mainline `drm_gud` / `udl.ko`) |
| **Windows 11** | **DL-165** (`17e9:02ee`) | **None** (native DisplayLink `11.5+` driver) |
| **macOS 13+** (Apple Silicon & Intel) | **DL-165** (`17e9:02ee`) | **[`DL165Display.app`](macos-dl165-host/README.md)** (no kexts, no Homebrew, SIP stays enabled; single device for now) |

## Features
- **Dual USB display protocols** — DisplayLink DL-165 (`udl`) and Generic USB Display (`gud`) with LZ4 compression in a single daemon and Android app.
- **Resolution presets & auto-rotation** — `1280×800`, `1600×900`, `1920×1080`, and `1920×1200`, with 4-way rotation and automatic portrait ↔ landscape EDID switching.
- **On-screen HUD controls** — Brightness (`5%..100%` or `Auto`), Contrast (`50%..200%`), one-tap USB mode bar (**DL-165** / **GUD** / **Test** / **ADB**), and tap-to-hide fullscreen mode.
- **Easy Android packaging** — Flashable **Magisk / KernelSU** module (`arm64-v8a` + `armeabi-v7a`, ConfigFS & `android_usb` auto-detect, SELinux Enforcing) plus a tri-ABI APK.
- **Native macOS host app** — Single self-contained `.app` bundle with hotplug/rotation support, monochromatic template menu-bar icon, live FPS/MiB/s stats, and classic skeuomorphic CRT icon.

## Quickstart

### 1. Set Up the Android Tablet
1. Flash `usb-display-gadget-magisk-<version>.zip` in **Magisk** or **KernelSU** and reboot. *(Or build from source — see [TECHNICAL.md](TECHNICAL.md#building-from-source).)*
2. Install `usb-display-gadget-<version>.apk` and open **DL-165 USB Display**.
3. Tap **DL-165** (`17e9:02ee`) for Linux / Windows / macOS, or **GUD** (`1d50:614d`) for Linux `5.13+`.
   - Use **Auto-Rot** for automatic portrait ↔ landscape switching, **Brightness/Contrast** sliders to tune the panel, and tap the display surface to hide/show the HUD.
   - Tap **ADB** (`1949:0288`) at any time to switch back to normal USB debugging.

### 2. Connect to Linux or Windows 11
Plug the tablet into your PC with a USB data cable — it appears automatically as an external monitor with **zero host-side setup**.

### 3. Connect to macOS (`DL165Display.app`)
Build and launch the self-contained macOS menu-bar app (requires macOS 13+ and Xcode Command Line Tools):

```bash
./macos-dl165-host/build.sh
open macos-dl165-host/build/DL165Display.app
```

1. Grant **Screen Recording** permission when prompted (relaunch if macOS asks).
2. Switch the tablet app to **DL-165** mode (or plug in a legacy DisplayLink DL-1x5 USB adapter).
3. A new external display appears in **System Settings → Displays**. Click the display+USB icon in the menu bar for live resolution, FPS, throughput, and **Force Redraw**.

For CLI options (`--vid`, `--pid`, `--fps`, `--verbose`, `--cli`) and troubleshooting, see [macos-dl165-host/README.md](macos-dl165-host/README.md).

## Documentation
- [TECHNICAL.md](TECHNICAL.md) — Protocol comparison, architecture diagram, container builds, `dummy_hcd` testing, Android porting notes, milestones, and known host issues.
- [macos-dl165-host/README.md](macos-dl165-host/README.md) — macOS DisplayLink DL-1x5 host app (`DL165Display.app`) guide.
- [PLAN.md](PLAN.md) — Full phased implementation plan and progress log.
- [REFACTORING_REPORT.md](REFACTORING_REPORT.md) — Modularization summary across `core/`, `daemon/`, JNI, and Android UI.
- [LICENSE](LICENSE) — MIT License.
