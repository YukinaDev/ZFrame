# ZFrame

ZFrame is a lightweight, native Windows C++20 screenshot and screen recording utility built on a multi-GPU hardware encoding pipeline supporting **NVIDIA**, **Intel**, and **AMD** graphics adapters (both integrated and discrete).

It runs silently in the system tray as a single standalone executable with no runtime dependencies, no game-process hooking, and no background media indexing or continuous SSD writes.

## Key Features

- **Universal Multi-GPU Selection**:
  - **Improved Auto Priority (Default)**: Automatically selects the best encoding adapter in order: Primary Discrete GPU with HW encoder -> Best Discrete GPU with HW encoder (NVIDIA > AMD > Intel, then VRAM) -> Primary Integrated GPU with HW encoder -> Primary Display GPU -> Any hardware adapter.
  - **Manual GPU Selector**: Explicitly pick any detected hardware GPU in Settings (`GPU`). Same-GPU encoding runs fully zero-copy in VRAM; selecting a secondary GPU enables cross-GPU NV12 staging transfer so you can offload encoding to an integrated or secondary discrete adapter.
  - **Encoder Backends**: Auto-selects direct `nvEncodeAPI64.dll` (NVENC API v12.2) on NVIDIA GPUs and Media Foundation Hardware MFTs (`IMFDXGIDeviceManager` + `MFCreateDXGISurfaceBuffer`) on Intel (QuickSync / Arc) and AMD (iGPU / Radeon AMF). Manual backend override is also available.
  - **Graceful Codec Fallback**: In Universal GPU mode, automatically falls back from the selected codec to `HEVC` and then `H.264` if an older GPU does not support AV1 or HEVC hardware encoding.
- **Zero-Copy Primary GPU Pipeline**: When capturing and encoding on the same GPU, frames remain in VRAM from desktop capture through color conversion, resolution scaling, and hardware encoding.
- **Supported Video Codecs**: `AV1`, `HEVC (H.265)`, and `H.264` with BT.709 color metadata and zero B-frames for low latency and monotonic timestamps.
- **GPU-Accelerated Resolution Scaling**: Record at native display resolution, standard presets (`3840x2160`, `2560x1440`, `1920x1080`, `1280x720`), or custom even dimensions (`320..7680` x `240..4320`). Display crop aperture metadata ensures exact dimensions for non-CTU-aligned custom sizes.
- **High Frame Rate Capture**: Supports `30`, `60`, and `120` FPS with high-resolution waitable timers and `CQP` or `VBR` rate control (`P2`, `P4`, `P5` presets).
- **Crash-Resilient Output**: Uses fragmented MP4 (`fMP4`) where supported by Windows Media Foundation so recordings remain readable after unexpected termination.
- **Dual WASAPI Audio Mixing**: Captures system/game audio (WASAPI Loopback) and optional microphone input simultaneously, resampled to 48 kHz stereo with soft limiting and encoded to 256 kbps AAC.
- **Lossless Screenshots & Region Snipping**: Captures native display resolution to PNG (lossless) or JPEG (95%), optionally copying to the clipboard. Also includes an interactive region capture overlay with quick annotation tools (`Pen`, `Marker`, `Box`, `Arrow`, `Blur/Mosaic`, 5 color swatches, `Undo`, `Copy`, `Save`). Safe to trigger while recording.
- **Full Screen, Multi-Monitor, or Window / Process Recording**: Record the **Active Display (Follow Cursor)** by default, pin a **Specific Display** (including vertical/portrait monitors with automatic preset orientation swapping), or capture a specific open window/process (`Windows Graphics Capture`). Full screenshots, region capture, and floating HUD indicators all follow the active monitor with per-monitor DPI scaling. Select targets from Settings or the tray `Record Target` submenu.
- **Press-to-Bind Custom Hotkeys (Keyboard & Mouse)**: Click any hotkey button in Settings to bind single keys, modifier combos (`Ctrl`/`Alt`/`Shift`/`Win` + key), or mouse buttons (`Mouse Mid`, `Mouse 4`, `Mouse 5`, standalone or with modifiers via zero-overhead Raw Input) for Full Screenshot, Region Screenshot, Record, and Bookmark (`Backspace` clears, `Esc` cancels).
- **Rate Control Field Locking**: Automatically disables `Mbps` in `CQP` mode and disables `CQP` in `VBR` mode to avoid confusion.
- **Path Normalization & Write Validation**: Normalizes forward slashes, repeated backslashes, quotes, and drive roots (`C:\`), and checks folder write permissions before saving or recording (warning clearly when Windows blocks writes to protected locations such as `C:\` root).
- **Low Idle Memory Usage**: Shuts down Media Foundation after recording finalizes, clears D3D11 contexts, releases transient UI lists, and trims the process working set when idle.
- **Minimal Visual Indicators**: Displays a subtle click-through pulsing red dot in the top-right corner while recording and brief auto-fading toast notifications showing the active encoder. Both are excluded from screenshots and recordings via `WDA_EXCLUDEFROMCAPTURE`. No audio alerts and no DLL injection.
- **Start with Windows (System Tray)**: Toggle directly from the tray context menu or Settings dialog. Launches silently into the system tray using the `--tray` flag (and automatically clears legacy `NVSnap` startup entries).
- **Built-in Clip Trimmer & Recording Bookmarks**: Review recordings and export multiple lossless MP4 clips (stream copy, no re-encoding) from a single session via `Trim Last Recording...` or `Open Clip Trimmer...` in the tray menu. Uses a dedicated MTA hardware-accelerated DXVA video decoder paired with a D3D11 VideoProcessor SwapChain (`DXGI_SWAP_EFFECT_FLIP_DISCARD`), a separate audio thread with a deeper `waveOut` ring buffer and post-seek pre-roll sync, and flicker-free clipped controls (`WS_CLIPCHILDREN`) for smooth playback even when maximized. Includes audio preview, timeline scrubbing, draggable `In`/`Out` handles, yellow bookmark markers, `Open Folder`, `Open File...`, and confirmed `Delete Original` (closes the trimmer automatically after deletion). The Bookmark hotkey (default `Alt + F8`) is registered only while recording and stored purely in RAM.
- **Live Output Size Estimate**: Displays estimated MB/min and GB/hr in Settings as you adjust codec, FPS, resolution, rate control (`VBR`/`CQP`), and audio.
- **Automatic App / Game Subfolder Sorting**: Optionally organizes screenshots and recordings into `<OutputDir>\<AppOrGameName>\` (or `<OutputDir>\Desktop\` for the desktop/shell), using PE version metadata and window titles for generic engine executables (such as `*-Win64-Shipping.exe`) without game hooking or external databases.
- **Minimal Disk Activity**: Configuration is written only when you explicitly click Save in Settings (where folder write permissions are checked once). Active screenshots and recordings write directly to their single output file with no `.tmp` probe files, no gallery database, thumbnail cache, or telemetry log. When running error-free, no log file is written at all.
- **Error-Only Logging**: Failures (startup, screenshot, recording start, audio init, encoder/writer errors, or finalization errors) append a timestamped UTF-8 entry to `zframe_error.log` alongside `ZFrame.exe`. Worker errors are capped at 3 entries per session to prevent repeated writes, and the file automatically rotates to `zframe_error.log.old` at 256 KB.

## Architecture

```text
Active / Selected Display (DXGI Output, with GPU rotation for portrait displays)
    |
    |  IDXGIOutputDuplication
    v
ID3D11Texture2D (BGRA, VRAM)
    |
    +--> Screenshot Hotkey
    |        Single staging copy -> WIC encoder -> PNG / JPG
    |        (optional CF_DIB clipboard copy)
    |
    +--> Video Recording Hotkey
             D3D11 VideoProcessor (BGRA Full -> NV12 BT.709 Studio + GPU Scale)
                 -> Same GPU: Zero-Copy VRAM handoff
                 -> Secondary GPU (manual choice): NV12 staging transfer
                 -> NVIDIA NVENC Direct (AV1 / HEVC / H.264)
                    OR Universal GPU MF HW MFT (Intel QSV / AMD AMF / NVIDIA MF)
                 -> WASAPI Loopback + Mic (48 kHz stereo PCM -> AAC 256 kbps)
                 -> Media Foundation SinkWriter (fMP4 / MP4)
```

## Requirements

- Windows 10 (2004 or later) or Windows 11 (64-bit)
- Hardware-accelerated GPU with up-to-date display driver:
  - **NVIDIA**: NVENC support (`nvEncodeAPI64.dll`); `AV1` requires RTX 40-series or newer
  - **Intel**: QuickSync Video (integrated or Arc discrete); install the HEVC/AV1 Video Extension if required by Windows Media Foundation
  - **AMD**: Radeon AMF (integrated or discrete)

## Quick Start

1. Download `ZFrame.exe` (or the release archive) from the Releases page.
2. Run `ZFrame.exe`. The application resides silently in the Windows system tray.
3. Right-click the tray icon to open the menu (including quick toggle for **Start with Windows**), or double-click it to open Settings.

### Default Hotkeys

| Action | Default Shortcut |
| :--- | :--- |
| Capture full screenshot (native resolution) | `Alt + F1` |
| Capture region with annotation toolbar | `Alt + F2` |
| Start / Stop video recording | `Alt + F9` |
| Add highlight bookmark (active only while recording) | `Alt + F8` |

Click any hotkey button in Settings to bind a custom single key or modifier combination. Press `Backspace` to clear a binding or `Esc` to cancel.

## Configuration

Settings are stored in `settings.ini` alongside `ZFrame.exe`. The file is created only when you click Save in the Settings dialog.

| Key | Description | Default |
| :--- | :--- | :--- |
| `OutputDir` | Destination folder for screenshots and videos (normalized) | `%USERPROFILE%\Videos\ZFrame` |
| `AfterRecording` | `0` = Do nothing (open from Tray), `1` = Open Trimmer if Bookmarked, `2` = Always open Clip Trimmer | `0` |
| `SortByAppFolder` | Auto-sort captures into `Desktop` or app/game subfolders (`0`/`1`) | `1` |
| `CaptureTarget` | `0` = Active Display (Follow Cursor), `1` = Specific Window / Process, `2` = Specific Display | `0` |
| `TargetDisplay` | Display device name for `CaptureTarget=2` (e.g. `\\.\DISPLAY2`) | `""` |
| `TargetProcess` | Executable basename for window/process target (e.g. `chrome.exe`) | `""` |
| `TargetWindowTitle` | Preferred window title for disambiguating multi-window processes | `""` |
| `GpuAdapter` | Reboot-stable GPU ID (`VVVV:DDDD:Name`), or empty for Auto priority | `""` |
| `EncoderBackend` | `0` = Auto, `1` = NVIDIA NVENC Direct, `2` = Universal GPU (MF HW) | `0` |
| `Codec` | `0` = HEVC, `1` = AV1, `2` = H.264 | `0` |
| `FPS` | Target frame rate (`30`, `60`, `120`) | `120` |
| `ResolutionMode` | `0` = Native, `1` = 4K, `2` = 1440p, `3` = 1080p, `4` = 720p, `5` = Custom | `0` |
| `CustomWidth` | Custom video width (`320` to `7680`, rounded to even) | `1920` |
| `CustomHeight` | Custom video height (`240` to `4320`, rounded to even) | `1080` |
| `RateControl` | `0` = CQP, `1` = VBR | `0` |
| `CQP` | Constant quantization parameter (`10` to `40`, lower is higher quality) | `20` |
| `BitrateMbps` | Average bitrate for VBR mode (`5` to `200` Mbps) | `40` |
| `Preset` | `0` = P2 (Fast), `1` = P4 (Balanced), `2` = P5 (Quality) | `1` |
| `CaptureSystemAudio` | Record system/game audio via WASAPI Loopback (`0`/`1`) | `1` |
| `CaptureMic` | Mix microphone input into the recording (`0`/`1`) | `1` |
| `MicDeviceId` | Endpoint device ID (empty for Windows default) | `""` |
| `MicVolumePct` | Microphone gain percentage (`0` to `200`) | `100` |
| `ScreenshotFormat` | `0` = PNG (lossless), `1` = JPEG (95%) | `0` |
| `CopyToClipboard` | Copy captured screenshots to the clipboard (`0`/`1`) | `1` |
| `ShowNotification` | Show non-capturable floating HUD notifications (`0`/`1`) | `1` |

Command-line flags:
- `--tray`: Launch silently into the system tray (used automatically by the Start with Windows registry entry).
- `--selftest <dir>`: Run automated hardware verification (including GPU enumeration, primary zero-copy encoding, and secondary cross-GPU encoding when present) and write `selftest_report.txt` to `<dir>`.

## Building from Source

### Prerequisites

- Visual Studio 2022 (or Build Tools 2022) with the Desktop development with C++ workload
- Windows 10/11 SDK (tested with `10.0.26100.0`)
- CMake 3.20 or newer

### Build Commands

From an x64 Native Tools Command Prompt for VS 2022:

```bat
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The standalone binary is produced at `build\ZFrame.exe` with embedded multi-resolution icons (`res\zframe.ico`, `res\zframe_rec.ico`) and static MSVC runtime (`/MT`).

## Hardware Self-Test

ZFrame includes a non-interactive hardware verification mode that enumerates detected GPUs and hardware video encoder MFTs, tests the minimal pulsing red dot HUD, verifies native PNG capture, tests primary GPU zero-copy recording, and tests cross-GPU recording if a secondary hardware GPU is installed:

```bat
build\ZFrame.exe --selftest C:\path\to\test_output
```

Results are written to `selftest_report.txt` in the specified output directory, and the process exits with code `0` on success.

## Known Limitations

- SDR capture only (no HDR-to-SDR tone mapping or 10-bit P010 pipeline yet).
- Audio tracks (system audio and microphone) are mixed into a single stereo AAC stream.
- On some Windows builds, Media Foundation's fragmented MP4 muxer rejects Annex-B HEVC sequence headers; ZFrame automatically falls back to standard MP4 for HEVC while preserving `fMP4` for AV1 and H.264.
- When manually selecting a secondary GPU that does not own the primary monitor, frames pass through NV12 staging memory across PCIe/system RAM, which carries higher bandwidth overhead than same-GPU zero-copy mode.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE) for details.

## Third-Party Notice

`third_party/nvEncodeAPI.h` is sourced from the MIT-licensed [FFmpeg/nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) project (NVIDIA Video Codec SDK API v12.2).
