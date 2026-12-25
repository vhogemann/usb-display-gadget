# DL165Display — Open-Source DisplayLink DL-1x5 Host for macOS

A **zero-dependency, userspace DisplayLink DL-1x5 (`DL-120` / `125` / `160` / `165` / `195`) host driver and menu-bar app** for modern macOS (Apple Silicon & Intel, macOS 13+).

Works with both **legacy USB 2.0 DisplayLink adapters (`17e9:*`)** that macOS dropped support for and this repository's Android **USB Display Gadget** in DL-165 (`17e9:02ee`) mode — no kernel extensions, no Homebrew, no `libusb`, and SIP stays enabled.

## Features
- **Single self-contained `.app` bundle** (`DL165Display.app`) — links only standard macOS system frameworks (`IOKit`, `CoreGraphics`, `ScreenCaptureKit`, `CoreVideo`, `CoreMedia`, `Cocoa`).
- **Plug-and-play hotplug & auto-rotation** — watches USB attach/detach via IOKit on the main `CFRunLoop`; rotating the tablet (portrait ↔ landscape) automatically tears down and recreates the macOS virtual display at the new EDID resolution.
- **Real DL-1x5 hardware compatibility** — implements exact Linux `udl` LFSR16 timing register encoding (taps `15,4,2,1`), EP0 `0x5F` vendor descriptor probe, EP0 `0x12` null-key channel select, byte-by-byte EDID read (`0x02`, `wIndex = 0x00A1`), and the dummy 1-pixel `WRITECOPY16` required by physical DL-1x5 ASICs.
- **Low-latency RGB565 pipeline** — captures only changed frames via `ScreenCaptureKit` with dirty-rect forwarding, shadow-diffs against the last transmitted frame (6-px gap coalescing), and streams `0xAF 0x6B` (`WRITERLX16`) chunks capped at `32 KiB`.
- **Native macOS polish** — monochromatic template menu-bar icon (display + USB trident), skeuomorphic retro beige CRT + BSOD-blue USB `.icns` app icon, live FPS/MiB/s menu stats, `Force Redraw`, and CLI debug mode.

## Architecture

```text
  macOS WindowServer
         │
         ▼
  CGVirtualDisplay (virtual_display_bridge.m)   ← 1:1 native pixel resolution (hiDPI = 0)
         │
         ▼
  ScreenCaptureKit (ScreenCapture.swift)        ← kCVPixelFormatType_32BGRA + dirtyRects
         │
         ▼
  dl165_wire (dl165_wire.c, pure ISO C11)       ← EDID parser, LFSR16 modeset, RGB565 diff, 0xAF 0x6B RLX16
         │
         ▼
  usb_iokit (usb_iokit.c, native IOKit)         ← hotplug, EP0 handshake/EDID, <=32 KiB Bulk OUT
         │
         ▼
  USB 2.0 DisplayLink DL-1x5 / FireHD10-DL165 (17e9:02ee)
```

## Requirements
- **macOS 13.0 (Ventura) or newer** (Apple Silicon or Intel; verified live on macOS 27.2 / `arm64`)
- **Xcode Command Line Tools** (`xcode-select --install`)

## Build & Unit Tests

```bash
./macos-dl165-host/build.sh
```

`build.sh` automatically:
1. Compiles the C11 (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) and Objective-C ARC (`-Wall -Wextra -Werror`) modules into `macos-dl165-host/build/obj/`.
2. Builds and runs `test_dl165_wire` directly against the repo's device-side decoder (`../core/`), verifying LFSR16, EDID round-trips, modeset, blank/unblank, dirty-rect updates, and pixel-exact RGB565 decoding.
3. Compiles and links the Swift sources into `macos-dl165-host/build/DL165Display.app` using a local `build/module-cache`.
4. Bundles `Info.plist` and `AppIcon.icns`, then ad-hoc signs the app (`codesign --force --deep --sign -`).

To install, drag or copy `macos-dl165-host/build/DL165Display.app` into `/Applications/`.

## Usage

### Menu-Bar Mode (Default)
1. Double-click `DL165Display.app` (or run `open macos-dl165-host/build/DL165Display.app`).
2. On first launch, macOS requests **Screen Recording** permission — grant it (or use **Open Screen Recording Settings…** from the menu bar dropdown) and relaunch if prompted.
3. Switch your Android tablet app to **DL-165** mode (or plug in a legacy DisplayLink DL-1x5 USB adapter). The menu-bar icon lights up at full contrast and a new external display appears in **System Settings → Displays**.
4. Click the menu-bar icon to view live resolution, FPS, USB throughput (`MiB/s`), VID:PID, or trigger **Force Redraw**.

### CLI Options

```bash
./macos-dl165-host/build/DL165Display.app/Contents/MacOS/DL165Display [options]
```

| Flag | Default | Description |
| --- | --- | --- |
| `--vid <hex\|dec>` | `0x17e9` | USB Vendor ID filter |
| `--pid <hex\|dec>` | `0` (any) | USB Product ID filter |
| `--fps <1..60>` | `30` | Capture frame rate limit |
| `--verbose` | off | Print USB, capture, EDID, and throughput logs to `stderr` |
| `--cli` | off | Run headless in Terminal without a menu-bar icon |
| `--help`, `-h` | — | Print usage and exit |

Example targeting the Fire HD 10 **Test** mode (`1d6b:0165`) with verbose logs:
```bash
./macos-dl165-host/build/DL165Display.app/Contents/MacOS/DL165Display --vid 0x1d6b --pid 0x0165 --verbose
```

## Module Breakdown

| File | Language | Responsibility |
| --- | --- | --- |
| `dl165_wire.{h,c}` | ISO C11 | EDID DTD #1 parser, LFSR16 modeset builder, blank/unblank, stateful BGRA→RGB565 diff & `WRITERLX16` encoder |
| `test_dl165_wire.c` | ISO C11 | Round-trip unit tests linked directly against `../core/` |
| `usb_iokit.{h,c}` | C11 / IOKit | USB attach/detach watcher, interface `0xFF` claim, EP0 fallback (`ControlRequestTO`), `WritePipeTO` bulk writer |
| `virtual_display_bridge.{h,m}` | ObjC ARC | Minimal runtime wrapper around private `CGVirtualDisplay*` classes via `NSClassFromString()` |
| `bridging_header.h` | C | Exposes C/ObjC headers to Swift |
| `ScreenCapture.swift` | Swift | `ScreenCaptureKit` stream setup, `dirtyRects` extraction, cursor capture |
| `DisplaySession.swift` | Swift | Device lifecycle, coalescing pending-frame worker queue, 1 Hz stats timer |
| `MenuBarIcon.swift` | Swift | Monochromatic 22×18 template menu-bar icon (display + USB trident) |
| `AppDelegate.swift` | Swift | Menu-bar UI, startup Screen Recording permission request, hotplug dispatch |
| `main.swift` | Swift | CLI argument parsing, `SIGINT`/`SIGTERM` clean shutdown, `NSApplication` entry point |
| `Info.plist` | XML | Bundle ID (`com.usbdisplay.dl165host`), `LSUIElement`, `AppIcon`, Screen Recording usage description |
| `AppIcon.icns` | ICNS | Classic skeuomorphic beige CRT + BSOD-blue USB application icon (16×16 to 512×512@2x) |
| `build.sh` | Bash | Zero-dependency compiler, test runner, bundle assembler, and ad-hoc signer |

## Current Limitations
- **Single display only (for now):** `DL165Display.app` currently manages a single connected DisplayLink DL-1x5 device at a time. Multi-display support (multiple simultaneous adapters or tablets) is planned for a future update.
- **USB 2.0 `DL-1x5` only:** Targets `DL-120` / `125` / `160` / `165` / `195` (`udl` protocol). USB 3.0 `DL-3xxx` / `4xxx` / `5xxx` / `6xxx` docks use a different protocol and are not supported.

## Troubleshooting
- **`0 fps • 0.00 MiB/s` while connected:** Normal on a static desktop — `ScreenCaptureKit` only emits frames when pixels change. Move the cursor or drag a window onto the secondary display to see live updates.
- **Repeated Screen Recording prompt after rebuilding:** Ad-hoc signatures bind TCC permission to the exact binary CDHash, so replacing an ad-hoc build invalidates the old grant. Run `tccutil reset ScreenCapture com.usbdisplay.dl165host` (or remove & re-add `DL165Display` in **System Settings → Privacy & Security → Screen Recording**) and relaunch. To preserve permissions across rebuilds, create a local self-signed codesigning certificate named `DL165Display Dev` in Keychain (picked up automatically by `build.sh`) or pass `DL165_CODESIGN_IDENTITY="<cert name>" ./macos-dl165-host/build.sh`.
- **Composite USB devices:** On modern macOS, `AppleUSBHostCompositeDevice` may hold exclusive device access (`kIOReturnExclusiveAccess`); `usb_iokit.c` automatically falls back to interface-only access and `ControlRequestTO` for EP0 transfers.
- **Device discovery:** `usb_iokit.c` matches all `IOUSBDevice` entries and filters VID/PID in userspace because top-level `idVendor`/`idProduct` keys in `IOServiceMatching("IOUSBDevice")` can return zero matches on modern macOS.

## License
Licensed under the [MIT License](../LICENSE).
