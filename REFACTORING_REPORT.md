# Modularization & Decoupling Refactoring Report

**Date:** 2026-12-21  
**Base Commit:** `05b3941` (`main`)  
**Goal:** Break the four largest monolithic source files (`daemon/dl165d.c`, `core/dl165_proto.c`, `android-app/jni/jni_bridge.c`, and `MainActivity.java`) into small, single-responsibility modules with explicit boundaries and zero behavioral regressions.

---

## 1. High-Level Impact

| Original Monolith | Before (lines) | After (entrypoint lines) | Split Into |
| --- | ---: | ---: | --- |
| `daemon/dl165d.c` | 1,510 | 309 | 6 focused C modules + `daemon_backend.h` ops interface |
| `core/dl165_proto.c` | 965 | 401 | 4 focused C modules + `dl165_internal.h` |
| `android-app/jni/jni_bridge.c` | 818 | 234 | 5 focused C modules (`surface_renderer`, `stream_*`, `jni_bridge`) |
| `android-app/src/com/firehd10/dl165/MainActivity.java` | 665 | 333 | 3 focused Java classes (`MainActivity`, `HudOverlay`, `CtlClient`) |

Every refactored file now sits cleanly under **470 lines**, with zero circular dependencies and clear ownership of locks, file descriptors, and protocol state.

---

## 2. Module Breakdown

### 2.1 Core DisplayLink Protocol (`core/`)

The public API in `core/dl165_proto.h` is **100% unchanged**, so existing unit tests, host simulators, the daemon, and the Android app require no API changes.

```text
core/dl165_proto.h (public API)
        │
        ├── core/dl165_internal.h (private shared helpers & inline VRAM hot path)
        │       ├── core/dl165_vram.c     — 16 MiB VRAM, registers, double-buffer flush, init/destroy
        │       ├── core/dl165_ep0.c      — EP0 control requests (0x5F/0x05/0x06/0x02/0x03/0x04/0x12/0x14)
        │       ├── core/dl165_huffman.c  — 0xAF 0xE0 table loader & 0x70/0x78 bit decoders
        │       └── core/dl165_proto.c    — EP1 bulk 0xAF finite state machine
```

| File | Lines | Responsibility |
| --- | ---: | --- |
| `core/dl165_internal.h` | 74 | Private declarations + `static inline` `dl165_fb_offset`, `dl165_addr_in_front_window`, and `dl165_vram_put_pixel` (zero function-call overhead in hot pixel loops). |
| `core/dl165_vram.c` | 219 | 16 MiB virtual VRAM allocation, fill/copy, atomic `flush_vram_to_fb()`, `dl165_apply_register_write()`, and `dl165_proto_init()` / `destroy()`. |
| `core/dl165_ep0.c` | 250 | 26-byte `0x5F` vendor firmware descriptor, polynomial `0x101E` CRC (`0x05`), device status (`0x06`), Linux & Windows EDID reads (`0x02`), and 4 KiB RAM window (`0x03`/`0x04`). |
| `core/dl165_huffman.c` | 132 | `0xAF 0xE0` 512-entry binary tree loader, `0x70` 8-bit plane sync, and `0x78` LSB-first delta RGB565 decoder. |
| `core/dl165_proto.c` | 401 | Byte-by-byte EP1 `0xAF` command parser (`handle_opcode_byte`, `begin_pixel_payload`, `feed_byte`, `dl165_proto_feed_bulk`). |

---

### 2.2 FunctionFS Gadget Daemon (`daemon/`)

Previously, `daemon/dl165d.c` interleaved DL-165 and GUD state inside a single `ep1_ctx_t` struct and branched on `if (is_gud_mode)` throughout startup, EP0 event handling, disconnect blanking, and shutdown.

Introducing a small `daemon_backend_ops_t` vtable (`start`, `on_setup`, `on_enable`, `on_disconnect`, `notify_shutdown`, `stop_and_destroy`) completely decouples the daemon's main loop from protocol-specific state and synchronization primitives.

```text
daemon/dl165d.c (CLI, --demo, signals, generic EP0 event loop)
   ├── daemon/shm_fb.{h,c}         (POSIX /dl165_fb SHM vs Android heap FB)
   ├── daemon/tcp_bridge.{h,c}     (localhost :5565 raw 0xAF & GUD1 IPC bridge)
   ├── daemon/ffs_usb.{h,c}        (FunctionFS V2/V1 descriptors, strings, UDC sysfs, EP1 reopen)
   └── daemon/daemon_backend.h     (protocol-agnostic backend interface)
          ├── daemon/backend_dl165.{h,c}  (dl165_proto_t, 32 KB EP1 reader, Huffman cache)
          └── daemon/backend_gud.{h,c}    (gud_proto_t, transfer handoff condvars, 512B-aligned EP1 reader)
```

| File | Lines | Responsibility |
| --- | ---: | --- |
| `daemon/shm_fb.h` / `.c` | 27 / 105 | Encapsulates desktop POSIX SHM (`shm_open`/`mmap`) vs Android heap allocation, atomic `daemon_shm_publish()`, and shared `daemon_shm_clear_and_blank()` (removes duplicated blanking blocks). |
| `daemon/tcp_bridge.h` / `.c` | 62 / 280 | Localhost `:5565` listener, non-blocking accept with mode + Huffman table replay, DL-165 raw/blank sends, and GUD1 framed `MODE`/`BLANK`/`RECT` sends. Takes `const volatile sig_atomic_t *running` to avoid global coupling. |
| `daemon/ffs_usb.h` / `.c` | 59 / 291 | FunctionFS V2 (`ALL_CTRL_RECIP`) → V2 basic → legacy V1 descriptor registration, interface strings, `ffs_write_sysfs()`, `ffs_unbind_udc()`, and thread-safe `ffs_reopen_ep1()`. |
| `daemon/daemon_backend.h` | 60 | `daemon_env_t` and `daemon_backend_ops_t` interface shared by both backends. |
| `daemon/backend_dl165.h` / `.c` | 13 / 337 | Owns `dl165_proto_t`, `ep1_lock`, 32 KB bulk reader thread (with Android skip-decode optimization and verbose hex dump), and DL-165 EP0/disconnect/enable handlers. |
| `daemon/backend_gud.h` / `.c` | 13 / 469 | Owns `gud_proto_t`, `gud_xfer_state_t`, `lock`/`xfer_ready_cond`/`xfer_done_cond`, zero-copy 512-byte-aligned EP1 reader with short-packet boundary guard, and GUD EP0 IN/OUT handlers. |
| `daemon/dl165d.c` | 309 | CLI parsing, `--demo` animated pattern, signal handling, and protocol-agnostic EP0 `read()` event loop + ordered shutdown. |

**Key decoupling wins:**
- `tcp_bridge` has **zero** Linux USB/FunctionFS dependencies.
- `dl165d.c` has **zero** `if (is_gud_mode)` branches inside the event loop or shutdown path.
- Shutdown ordering is preserved identically (`g_running = 0` → `notify_shutdown()` → `ffs_unbind_udc()` → `stop_and_destroy()` → `tcp_bridge_close()` → `close(ep0_fd)` → `daemon_shm_destroy()`).

---

### 2.3 Android NDK Receiver (`android-app/jni/`)

```text
android-app/jni/jni_bridge.c (JNI methods, receiver thread, TCP reconnect & 4-byte protocol probe)
   ├── surface_renderer.{h,c}  (ANativeWindow geometry, dirty-rect lock, 64K RGB565 contrast LUT)
   ├── stream_common.{h,c}     (TCP connect, monotonic clock, poll-driven exact read, stream_host_t)
   ├── stream_gud.{h,c}        (GUD1 framed loop, 2 ms burst coalescing, LZ4 rect decode, HUD stats)
   └── stream_dl165.{h,c}      (raw 0xAF loop, 3 ms poll coalescing, 33 ms floor, HUD stats)
```

| File | Lines | Responsibility |
| --- | ---: | --- |
| `android-app/jni/surface_renderer.h` / `.c` | 51 / 207 | Owns `ANativeWindow *`, cached geometry, dirty-rect `ANativeWindow_lock()`, 65,536-entry contrast LUT, and `surface_renderer_clear_and_blank()`. |
| `android-app/jni/stream_common.h` / `.c` | 38 / 92 | `stream_host_t` callback struct (removes global `g_state` access from protocol loops), `stream_monotonic_ms()`, `stream_connect_tcp()`, and `stream_recv_exact_poll()`. |
| `android-app/jni/stream_gud.h` / `.c` | 21 / 233 | Framed `"GUD1"` session with 2 ms burst coalescing, `MODE`/`BLANK`/`RECT` dispatch, and per-second GUD HUD telemetry. |
| `android-app/jni/stream_dl165.h` / `.c` | 24 / 122 | Raw `0xAF` DisplayLink session with 3 ms `poll()` coalescing, bottom-scanline/33 ms flush, and logcat/HUD stats. |
| `android-app/jni/jni_bridge.c` | 234 | Exposes the 5 JNI methods (`nativeStart`, `nativeStop`, `nativeSetContrast`, `nativeRequestRedraw`, `nativeGetStatus`) and manages thread lifecycle + `"GUD1"` vs `0xAF` auto-detection. |

---

### 2.4 Android App UI & Control Client (`android-app/src/com/firehd10/dl165/`)

| File | Lines | Responsibility |
| --- | ---: | --- |
| `CtlClient.java` | 102 | Dedicated single-thread executor and TCP `127.0.0.1:5566` client for `dl165_ctl_srv`, parsing `OK <mode> <orient> <res>` replies and posting `Response` back on the UI `Handler`. |
| `HudOverlay.java` | 388 | Constructs and updates the status pill, USB mode + `Auto-Rot` top bar, and bottom Brightness/Contrast/Reset/Resolution panel; communicates user interactions strictly through `HudOverlay.Listener`. |
| `MainActivity.java` | 333 | Thin Activity coordinator for JNI calls, `SurfaceHolder.Callback`, `SharedPreferences`, window brightness, immersive fullscreen, and debounced 4-way EDID orientation sync. |

---

## 3. Build System Updates

All build definitions were updated to compile the new translation units:
- `CMakeLists.txt` — Updated `dl165_core` static library and `dl165d` executable targets (with `daemon/` private include path).
- `scripts/build-android-daemon.sh` — Updated ARM64 (`aarch64-linux-android26`) and ARMv7 (`armv7a-linux-androideabi26`) `dl165d` cross-compile lists.
- `android-app/jni/CMakeLists.txt` — Updated `libdl165_android.so` sources with all split `core/` and `jni/` C files.
- `android-app/build-apk.sh` — Updated `javac` invocation from single `MainActivity.java` to `src/com/firehd10/dl165/*.java`.

---

## 4. Verification Status

### Verified in Docker (`OrbStack`, `--platform linux/amd64`)
- **Linux `core-dev` (Fedora 41, GCC 14.3.1, `-Werror`):**
  - Built all 26 Ninja targets (`libdl165_core.a`, `dl165d`, `dl165-preview`, `dl165-host-sim`, `gud-host-sim`, `test_dl165_proto`, `test_gud_proto`) with **0 warnings**.
  - `ctest --output-on-failure`: **2/2 tests passed** (`dl165_proto_tests`, `gud_proto_tests`).
- **Android `android-build` (Android API 30 SDK, Build-Tools `30.0.3`, NDK `25.2.9519653` / Clang 14.0.7):**
  - `./scripts/build-android-daemon.sh`: compiled `dl165d` (46 KB) and `dl165_ctl_srv` (17 KB / 16 KB) for both `aarch64-linux-android26` and `armv7a-linux-androideabi26` with **0 warnings**.
  - `./android-app/build-apk.sh`: compiled `libdl165_android.so` for all 3 ABIs (`x86_64`, `arm64-v8a`, `armeabi-v7a`), compiled `MainActivity.java`, `HudOverlay.java`, and `CtlClient.java` (`javac --release 8`), converted to DEX, linked resources, aligned, and signed `android-app/build/dl165-display.apk` (458 KB) with **0 warnings**.
- **Shell build scripts:** Verified `scripts/build-android-daemon.sh` and `android-app/build-apk.sh` with `bash -n`.
