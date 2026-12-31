# Sunshine for macOS (Apple Silicon Enhanced Fork)

[English](README-macOS.md) | [简体中文](README-macOS.zh-CN.md)

This fork is built on top of [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine) (distributed under **GPL-3.0**) and adds a focused set of macOS host adaptations designed for daily **headless Mac mini / Apple Silicon** remote desktop and low-latency streaming with Moonlight.

## v2026.12.31-macos

This build integrates upstream 2154659d5 (v2026.1230.190632) and introduces opt-in adaptive weak-network anti-jitter (disabled by default): native Moonlight FEC status (`0x5502`) feedback, AIMD bitrate pullback/recovery, dynamic FEC within a hard bandwidth cap, IDR cooldown with deferred flush, live VideoToolbox `AverageBitRate` / `DataRateLimits` updates, and per-session packet pacing. The binaries require Apple Silicon and macOS 27.0 or later.

## v2026.12.19-macos

This build integrates upstream 30662b32. VideoToolbox uses a doubled timeline and two frames in flight for 4K60. It adds HDR10 support, fixes audio loss and retries failed screen capture starts. The binaries require Apple Silicon and macOS 27.0 or later.

---

## Upstream vs. This Fork

| Capability | Upstream Sunshine (macOS) | This Fork (`mac-sunshine`) |
|---|---|---|
| Headless Mac without a physical monitor | Requires external HDMI dummy plug or 3rd-party virtual display tool | Built-in **on-demand virtual display** (`remote-display`), automatically created on connect and torn down after 5 min idle |
| Dynamic resolution & refresh rate | Manual or depends on external tools | Auto-matches client landscape resolution and **30 / 60 / 90 / 120 / 144 Hz**; ignores other remote tools' virtual screens and guards against accidental portrait resets |
| Connect latency & VideoToolbox | Re-probes all encoders on every connect; locks CPU pixel buffer per frame | Skips redundant encoder re-probing on Apple Silicon; zero-lock `CVPixelBuffer` hardware passthrough; color matrix aligned between ScreenCaptureKit & VideoToolbox |
| Menu bar & WebUI management | Standard tray + manual browser login | Native Swift menu bar shell (`SunshineShell.app`) with Keychain auto-login, PIN pairing popup, and zero-subprocess native TCP status probing |
| File copy/paste across host & client | Text clipboard only | **Bidirectional file clipboard** over encrypted control channel + paired HTTPS (1 MB async chunked streaming + 4-way pipelined pulls + per-connection TLS cert isolation) |
| Remote printing | Not included | Built-in **IPP/CUPS printer bridge** (`src/printer_bridge.*` & `printer-bridge.py`) |
| Distribution & upgrades | Bare `.app` or Homebrew | Self-contained **DMG / ZIP** bundling `Sunshine.app` (Qt/OpenSSL/miniupnpc), virtual display, shell, `launchd` agents, and one-click `install.sh` / `rollback.sh` |

---

## Key Modules Added / Modified

1. **On-Demand Headless Virtual Display (`tools/mac-remote-display/remote-display.m`, `session-mode.m`, `src/display_device.cpp`, `src/platform/macos/display_helpers.mm`)**
   - Raises a `CGVirtualDisplay` only when a stream starts with no physical display online; shuts it down after `SUNSHINE_ON_DEMAND_DISPLAY_IDLE_SECONDS` (default 300 s) with zero active streams.
   - Publishes common 1:1 HiDPI-off modes at 60/120 Hz and dynamically adds 30/90/144 Hz when requested by high-refresh clients.
   - Uses `DISPATCH_SOURCE_TYPE_VNODE` directory notifications and signal sources for near-instant mode switching with minimal idle wakeups.
2. **Apple Silicon Capture & Encode Pipeline (`src/platform/macos/display.mm`, `av_img_t.h`, `sc_capture.mm`, `vt_encoder.mm`)**
   - `needs_encoder_reenumeration()` returns `false` on `arm64`, cutting ~0.6–1.0 s of repeated ScreenCaptureKit probing on every reconnect.
   - `av_pixel_buf_t` supports unlocked hardware passthrough when using `VideoToolbox`, avoiding unnecessary `CVPixelBufferLockBaseAddress` calls at 60/120 fps.
   - Aligns ScreenCaptureKit output color matrix with VideoToolbox and defaults to standard rate control with speed priority (plus automatic fallback if low-latency mode drops frames).
3. **Native macOS Menu Bar Shell (`tools/mac-remote-display/MacSunshineShell.swift`)**
   - Single menu bar icon with embedded WebUI window, Keychain credential persistence, live PIN pairing dialogs, and service start/restart/stop via `launchctl`.
   - Uses non-blocking POSIX TCP loopback probing (zero `python3`/`lsof` subprocess polling) and mtime-keyed in-memory `cacert.pem` pinning cache.
4. **Bidirectional File Clipboard & Multi-Client TLS Isolation (`src/file_transfer.*`, `src/platform/macos/clipboard_file_offer.*`, `src/nvhttp.cpp`, `src/stream.cpp`)**
   - Connection-scoped peer certificate lookup in `SunshineHTTPSServer` prevents concurrent paired clients from clobbering each other's TLS identity.
   - 1 MB asynchronous chunked streaming avoids buffering multi-GB downloads in memory; 4-chunk sliding-window pulls accelerate WAN transfers; early `MAX_OFFER_ENTRIES` cutoff prevents huge-folder stalls.
   - Protocol specification: [`docs/file-transfer-protocol.md`](docs/file-transfer-protocol.md).
5. **IPP/CUPS Printer Bridge (`src/printer_bridge.*`, `tools/mac-remote-display/printer-bridge.py`)**
   - Exposes paired HTTPS & encrypted control endpoints for listing macOS CUPS queues and submitting PDF print jobs.
   - Protocol specification: [`docs/printer-bridge-protocol.md`](docs/printer-bridge-protocol.md).

---

## Quick Installation (Prebuilt Release)

1. Download the latest **`.dmg`** (recommended) or **`.zip`** from [Releases](https://github.com/AlexanderLee-lab/Sunshine/releases).
2. **Using `.dmg`**: Double-click the `.dmg`, then double-click **`双击安装.command`** (it automatically backs up any existing installation, installs `Sunshine.app`, virtual display, menu bar shell, and `launchd` agents, and starts the service).
   - **Using `.zip`**: Unzip and run `./install.sh` in Terminal.
3. **First-time macOS permissions**:
   - Because prebuilt releases are ad-hoc / self-signed (not Apple-notarized), macOS may warn on first launch — allow it in **System Settings → Privacy & Security → Open Anyway**.
   - Grant **Screen Recording**, **Accessibility**, and **Microphone** permissions to `Sunshine.app`.
   - Open the control panel from the menu bar icon to create your WebUI username/password and pair Moonlight.
4. **Rollback**: Double-click **`双击回退.command`** (or run `./rollback.sh`) to restore the previous installation snapshot.

---

## Requirements & Notes

- **Hardware / OS**: Apple Silicon Mac (M series), **macOS 27.0+**.
- **Private API notice**: `remote-display` uses Apple's private `CGVirtualDisplay` CoreGraphics API. After major macOS upgrades, verify compatibility with `~/Library/Application Support/RemoteDisplay/bin/remote-display --check`.
- **Building from source**: Follow upstream CMake instructions on macOS, then package with `tools/mac-remote-display/package/build-package.sh <cmake-build-dir> <output-dir>` (configure `SUNSHINE_BREW_PREFIX`, `QT_DIR`, and `SUNSHINE_CODESIGN_IDENTITY` as needed).

---

## License & Contributing

This fork is licensed under the **GNU General Public License v3.0 (GPL-3.0)**, matching upstream [LizardByte/Sunshine](https://github.com/LizardByte/Sunshine). Issues, code reviews, and Pull Requests are very welcome!
