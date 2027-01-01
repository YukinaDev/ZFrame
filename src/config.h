#pragma once
#include <string>
#include <cstdint>
#include <windows.h>

namespace zframe {

enum class EncoderBackend : int {
    Auto           = 0,
    NvencDirect    = 1,
    UniversalGpuMF = 2
};

enum class VideoCodec : int {
    HEVC = 0,
    AV1  = 1,
    H264 = 2
};

enum class RateControl : int {
    CQP = 0,
    VBR = 1
};

enum class NvencPreset : int {
    P2_Fast    = 0,
    P4_Medium  = 1,
    P5_Quality = 2
};

enum class ScreenshotFormat : int {
    PNG = 0,
    JPG = 1
};

enum class ResolutionMode : int {
    Native    = 0,
    UHD_4K    = 1,
    QHD_1440p = 2,
    FHD_1080p = 3,
    HD_720p   = 4,
    Custom    = 5
};

enum class CaptureTargetMode : int {
    FullScreen      = 0, // Active Display (Follow Cursor)
    WindowProcess   = 1,
    SpecificDisplay = 2
};

enum class AfterRecordingAction : int {
    DoNothing               = 0,
    OpenTrimmerIfBookmarked = 1,
    AlwaysOpenTrimmer       = 2
};

struct AppConfig {
    std::wstring outputDir;

    CaptureTargetMode captureTarget = CaptureTargetMode::FullScreen;
    std::wstring      targetDisplayName; // e.g. "\\\\.\\DISPLAY2" for SpecificDisplay
    std::wstring      targetProcessName;
    std::wstring      targetWindowTitle;
    HWND              targetHwnd    = nullptr; // runtime-only, not persisted

    EncoderBackend encoderBackend = EncoderBackend::Auto;
    std::wstring   gpuAdapterId;          // empty = Auto (recommended)
    VideoCodec     codec          = VideoCodec::HEVC;
    int            fps            = 120;        // 30, 60, 120
    ResolutionMode resolutionMode = ResolutionMode::Native;
    int            customWidth    = 1920;       // 320..7680 (even)
    int            customHeight   = 1080;       // 240..4320 (even)
    RateControl    rateControl    = RateControl::CQP;
    int         cqp         = 20;         // 10..40 (lower = better quality)
    int         bitrateMbps = 40;         // 5..200
    NvencPreset preset      = NvencPreset::P4_Medium;

    bool         captureSystemAudio = true;
    bool         captureMic         = true;
    std::wstring micDeviceId;             // empty = default capture device
    int          micVolumePct       = 100; // 0..200

    ScreenshotFormat screenshotFormat = ScreenshotFormat::PNG;
    bool             copyToClipboard  = true;
    bool             showNotification = true;

    UINT hotkeyScreenshotMods = MOD_ALT;
    UINT hotkeyScreenshotVk   = VK_F1;
    UINT hotkeyRegionMods     = MOD_ALT;
    UINT hotkeyRegionVk       = VK_F2;
    UINT hotkeyRecordMods     = MOD_ALT;
    UINT hotkeyRecordVk       = VK_F9;
    UINT hotkeyBookmarkMods   = MOD_ALT;
    UINT hotkeyBookmarkVk     = VK_F8;

    AfterRecordingAction afterRecording = AfterRecordingAction::DoNothing;
    bool startWithWindows = false;
    bool sortByAppFolder  = true;

    static AppConfig Load();
    bool Save() const;

    void ResolveOutputResolution(UINT srcW, UINT srcH, UINT& outW, UINT& outH) const;
    std::wstring ResolveSaveDirectory(const std::wstring& subfolder) const;
    std::wstring EstimateSizeText(UINT dispW, UINT dispH) const;

    static std::wstring GetExeDir();
    static std::wstring GetIniPath();
    static std::wstring GetDefaultOutputDir();
    static std::wstring NormalizeDirectoryPath(std::wstring path);
    static std::wstring JoinPath(const std::wstring& dir, const std::wstring& file);
    static std::wstring FormatWritePermissionHint(const std::wstring& dir, DWORD win32Err);
    static bool EnsureDirectoryExists(const std::wstring& path);
    static bool EnsureDirectoryForCapture(const std::wstring& rawPath, std::wstring& errReason);
    static bool TestDirectoryWritable(const std::wstring& rawPath, std::wstring& errReason);
    static std::wstring FormatHotkey(UINT mods, UINT vk);
    static bool IsMouseHotkeyVk(UINT vk) {
        return vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2;
    }
    static bool SetStartupRegistry(bool enable);
    static bool GetStartupRegistry();
};

} // namespace zframe
