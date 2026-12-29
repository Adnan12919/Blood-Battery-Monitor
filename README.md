# Bloody Battery Monitor

A lightweight, native Windows peripheral battery monitoring application built with **BloodLang** (`0.0.25`) and Blood's official GPU-accelerated UI framework (`pkg/ui`, `pkg/ui/app`, `ui.kit`, `ui.canvas`).

## Supported Peripherals

| Device | Kind | Transport | Protocol |
|---|---|---|---|
| **HyperX Cloud Stinger 2 Wireless** | Headphones | 2.4 GHz USB HID (`03F0:0D93`, `UP=0xFF90`, `U=0x0303`) | Report `06 FF BB 02` (battery % + mV) and `06 FF BB 03` (charging). Auto-poll capped at once per 60s to preserve link stability. |
| **Logitech G305** | Mouse | LIGHTSPEED USB HID (`046D:C53F`, `UP=0xFF00`, `U=0x0002`) | HID++ 2.0 feature `0x1000` (Battery Status) with fallback to `0x1004` (Unified Battery). Scans device indices `1..6`. |
| **AULA F75** | Keyboard | 2.4 GHz USB HID (`3554:FA09`, `UP=0xFF02`, `U=0x0002`) | Report `13 4A` with status (`rx[2]==0x01`), range (`0..=100`), charging bit (`rx[6] & 0x10`), and additive checksum check (`rx[19]`). |

Bluetooth battery percentages are queried as an honest secondary fallback via Windows `DEVPKEY_Device_BatteryPercentage` (`{104EA319-6EE2-4701-BD47-8DDBF425BBE5}, 2`) when a USB receiver is absent or silent. Hardware percentages are never simulated or hardcoded — unavailable readings show `--`.

## Architecture

| File | Responsibility |
|---|---|
| `package.blood` | Blood package manifest, `ui` / `ui.app` deps, Windows GUI subsystem & FFI links |
| `models.blood` | Domain types, `ui.Choice` enums, `@derive(std.Json)` settings & history schemas, `NativeBridge` extern service |
| `protocol.blood` | Pure BloodLang packet decoders with strict bounds/checksum validation and Bluetooth fallback |
| `alerts.blood` | Per-device notification state machine, thresholds (`5..50%`, presets `10/15/20%`), hysteresis, duplicate suppression |
| `analytics.blood` | History retention pruning, ordinary-least-squares discharge/charge slope, ETA estimates, real-vs-estimated separation |
| `storage.blood` | JSON persistence (`settings.json`, `history.json`) and capped diagnostic log (`monitor.log`) in `%LOCALAPPDATA%\BloodyBatteryMonitor\` |
| `theme.blood` | Windows 11-inspired Light & Dark design tokens, brand colors, custom presets, automatic low-battery red |
| `icons.blood` | GPU vector hardware silhouettes (`Headphones`, `Mouse`, `75% Keyboard`), Ring/Bar/Percent indicators, history area chart |
| `overlay.blood` | Native non-activating hover overlay window (`WindowKind.OverlayHud`) anchored above hovered tray icons |
| `dashboard.blood` | Main Windows 11-inspired app (`Dashboard`, `Analytics`, `Settings`) |
| `main.blood` | Multi-window `ui.app.Runner` event loop, async snapshot ingestion, hotplug sync, tray routing, startup integration |
| `native/win32_bridge.c` | Minimal native Win32 ABI shim compiled directly into the single executable by Blood's `Ffi.windows` toolchain: async overlapped HID I/O, `WM_DEVICECHANGE` hotplug wake, 4× supersampled tray icons, hover dwell tracking, native Windows toast/balloon notifications, `HKCU\...\Run` startup registry, and Windows theme detection |

> **Transparency note:** BloodLang `0.0.25`'s standard library does not yet wrap Win32 `hid.dll`, `setupapi.dll`, `Shell_NotifyIconW`, `CreateIconIndirect`, or `HKCU\...\Run`. Rather than faking functionality or embedding a web runtime, those OS calls live in a thin C11 shim (`native/win32_bridge.c`) linked directly into the native BloodLang binary via `Ffi.windows`. All protocol decoding, state management, analytics, alerts, persistence, logging, and UI rendering are pure BloodLang.

## Features

- **3 independent Windows system tray icons** (Headphones, Mouse, Keyboard) rendered at `128×128` with SDF rounded masks and box-filtered to crisp `32×32` ARGB.
- **3 visualization styles**: Battery Ring, Battery Bar, Battery Percentage.
- **Interactive hover overlay**: Non-activating BloodLang `OverlayHud` displaying icon, percentage, status, ETA, 6h usage graph, last update, and link type.
- **Smart notifications**: Per-device toggle, presets (`10%`, `15%`, `20%`), custom slider (`5%–50%`), duplicate suppression, recovery hysteresis (`+5%`).
- **Configurable monitoring**: `30s`, `1m`, `2m`, `5m`, `10m` intervals, `WM_DEVICECHANGE` hotplug wakeup, retention (`1d`, `7d`, `14d`, `30d`).
- **Windows integration**: Start with Windows (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`), minimize to tray, System/Dark/Light theme sync, tray icon order & visibility toggles.
- **Diagnostics**: `%LOCALAPPDATA%\BloodyBatteryMonitor\monitor.log` (auto-capped at 64 KB).

## Build & Run

Requires Blood `0.0.25+`, LLVM (`clang.exe`, `lld-link.exe`), MSVC Build Tools, and Windows SDK.

```powershell
# Run unit tests (real packet vectors, analytics, alerts, JSON storage)
blood test

# Type-check & lint
blood check
blood lint

# Build standalone native Windows GUI executable
blood build battery_monitor.main -o battery_monitor.exe

# Launch
.\battery_monitor.exe
```

If Windows places any tray icon inside the `^` overflow menu, drag it onto the taskbar to keep all three battery indicators visible.
