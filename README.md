# NVSnap

NVSnap is a lightweight, native Windows C++20 screenshot and screen recording utility designed around a zero-copy GPU pipeline (`DXGI Desktop Duplication` -> `D3D11 VideoProcessor` -> `NVIDIA NVENC`).

It runs silently in the system tray as a single standalone executable (~400 KB) with no runtime dependencies, no game-process hooking, and no background media indexing or continuous SSD writes.

## Key Features

- **Zero-Copy GPU Video Pipeline**: Frames stay in VRAM from desktop capture through color conversion, scaling, and hardware encoding.
- **NVIDIA NVENC Hardware Encoding**: Direct integration with `nvEncodeAPI64.dll` (API v12.2) supporting:
  - `AV1` (RTX 40/50 series, fragmented MP4 container)
  - `HEVC` (H.265)
  - `H.264` (fragmented MP4 container)
- **GPU-Accelerated Resolution Scaling**: Record at native display resolution, standard presets (`3840x2160`, `2560x1440`, `1920x1080`, `1280x720`), or custom even dimensions (`320..7680` x `240..4320`). Scaling is performed on GPU inside the same `ID3D11VideoProcessor` pass as BGRA-to-NV12 conversion.
- **High Frame Rate Capture**: Supports `30`, `60`, and `120` FPS with high-resolution waitable timers and `CQP` or `VBR` rate control (`P2`, `P4`, `P5` presets).
- **Crash-Resilient Output**: Uses fragmented MP4 (`fMP4`) where supported by Windows Media Foundation so recordings remain readable after unexpected termination.
- **Dual WASAPI Audio Mixing**: Captures system/game audio (WASAPI Loopback) and optional microphone input simultaneously, resampled to 48 kHz stereo with soft limiting and encoded to 256 kbps AAC.
- **Lossless Screenshots**: Captures native display resolution to PNG (lossless) or JPEG (95%), optionally copying to the clipboard. Safe to trigger while recording without opening a second DXGI duplication session.
- **Non-Intrusive Visual Indicators**: Displays a subtle click-through `REC MM:SS` capsule and auto-fading toast notifications in the top-right corner, excluded from both screenshots and recordings via `WDA_EXCLUDEFROMCAPTURE`. No audio alerts and no DLL injection.
- **Minimal Disk Activity**: Configuration is written only when you explicitly click Save in Settings. No gallery database, thumbnail cache, or telemetry log is created.

## Architecture

```text
Primary Display (DXGI Output)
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
                 -> NVIDIA NVENC (AV1 / HEVC / H.264, zero B-frames)
                 -> WASAPI Loopback + Mic (48 kHz stereo PCM -> AAC 256 kbps)
                 -> Media Foundation SinkWriter (fMP4 / MP4)
```

## Requirements

- Windows 10 (2004 or later) or Windows 11 (64-bit)
- NVIDIA GPU with NVENC support and up-to-date display driver (`nvEncodeAPI64.dll`)
- `AV1` encoding requires an NVIDIA RTX 40-series or newer GPU

## Quick Start

1. Download `NVSnap.exe` (or `NVSnap-v1.0.0-win64.zip`) from the Releases page.
2. Run `NVSnap.exe`. The application resides in the Windows system tray.
3. Right-click the tray icon to open the menu, or double-click it to open Settings.

### Default Hotkeys

| Action | Default Shortcut |
| :--- | :--- |
| Capture screenshot (native resolution) | `Alt + F1` |
| Start / Stop video recording | `Alt + F9` |

Alternative hotkeys can be selected in the Settings window (`Alt + F2`, `PrtSc`, `Ctrl + Shift + S` for screenshots; `Alt + F10`, `Ctrl + Shift + R` for recording).

## Configuration

Settings are stored in `settings.ini` alongside `NVSnap.exe`. The file is created only when you click Save in the Settings dialog.

| Key | Description | Default |
| :--- | :--- | :--- |
| `OutputDir` | Destination folder for screenshots and videos | `%USERPROFILE%\Videos\NVSnap` |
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

Note: Screenshots are always saved at the primary monitor's native resolution regardless of the video output resolution setting.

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

The standalone binary is produced at `build\NVSnap.exe`. It links statically against the MSVC runtime (`/MT`).

## Hardware Self-Test

NVSnap includes a non-interactive hardware verification mode that tests the HUD overlay, native PNG capture, NVENC encoding (native, preset-scaled, and custom resolutions), WASAPI audio mixing, and Media Foundation MP4 readability:

```bat
build\NVSnap.exe --selftest C:\path\to\test_output
```

Results are written to `selftest_report.txt` in the specified output directory, and the process exits with code `0` on success.

## Known Limitations

- SDR capture only (no HDR-to-SDR tone mapping or 10-bit P010 pipeline yet).
- Captures the primary display monitor.
- Audio tracks (system audio and microphone) are mixed into a single stereo AAC stream.
- On some Windows builds, Media Foundation's fragmented MP4 muxer rejects Annex-B HEVC sequence headers; NVSnap automatically falls back to standard MP4 for HEVC while preserving `fMP4` for AV1 and H.264.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE) for details.

## Third-Party Notice

`third_party/nvEncodeAPI.h` is sourced from the MIT-licensed [FFmpeg/nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) project (NVIDIA Video Codec SDK API v12.2).
