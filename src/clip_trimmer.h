#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace zframe {

// Builds the next unused clip output path next to srcPath (e.g. foo_clip01.mp4, foo_clip02.mp4).
std::wstring BuildNextClipPath(const std::wstring& srcPath);

// Lossless Media Foundation stream-copy trim (no re-encoding).
// Seeks to startSec, aligns cleanly to the first video keyframe, and writes video+audio until endSec.
bool ExportTrimmedClip(const std::wstring& srcPath,
                       const std::wstring& dstPath,
                       double startSec,
                       double endSec,
                       std::wstring& errMsg);

// Benchmarks the hardware DXVA decoder path used by Clip Trimmer preview.
bool BenchmarkTrimDecoder(const std::wstring& path,
                          bool& outHwDxva,
                          uint32_t& outFrames,
                          double& outFps,
                          std::wstring& errMsg);

// Tests real-time paced MTA playback (seek + pre-roll + wall-clock pacing loop) without UI.
bool TestTrimPlaybackPacing(const std::wstring& path,
                            double startSec,
                            double testDurSec,
                            uint32_t& outPresented,
                            double& outWallFps,
                            std::wstring& errMsg);

class ClipTrimmerWindow {
public:
    ClipTrimmerWindow() = default;
    ~ClipTrimmerWindow();

    // Opens (or brings to front / loads new file into) the single Clip Trimmer window.
    bool Open(HINSTANCE hInst, HICON iconBig, HICON iconSmall,
              const std::wstring& videoPath,
              const std::vector<double>& bookmarks);
    void Close();
    bool IsOpen() const { return m_hwnd != nullptr && IsWindow(m_hwnd); }

    struct Impl;
private:
    Impl* m_impl = nullptr;
    HWND  m_hwnd = nullptr;
};

} // namespace zframe
