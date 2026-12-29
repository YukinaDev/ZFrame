#include "config.h"
#include "screenshot.h"
#include "recorder.h"
#include "tray_ui.h"
#include "overlay_hud.h"
#include <windows.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <fstream>
#include <sstream>
#include <iomanip>

using Microsoft::WRL::ComPtr;

namespace {

bool VerifyMp4WithSourceReader(const std::wstring& path, UINT& outW, UINT& outH, int& outVideoSamples, int& outAudioSamples, std::wstring& err) {
    outW = 0; outH = 0; outVideoSamples = 0; outAudioSamples = 0;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) { err = L"MFStartup failed"; return false; }

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader);
    if (FAILED(hr)) {
        std::wstringstream ss;
        ss << L"MFCreateSourceReaderFromURL failed (0x" << std::hex << hr << L")";
        err = ss.str();
        MFShutdown();
        return false;
    }

    // Detect actual video stream index (audio can be stream 0 in fragmented MP4!).
    DWORD videoIdx = 0;
    for (DWORD s = 0; s < 4; ++s) {
        ComPtr<IMFMediaType> mt;
        if (FAILED(reader->GetNativeMediaType(s, 0, &mt))) break;
        GUID major{};
        if (SUCCEEDED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major)) && IsEqualGUID(major, MFMediaType_Video)) {
            videoIdx = s;
            MFVideoArea area{};
            UINT32 areaSize = 0;
            if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
                areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                outW = static_cast<UINT>(area.Area.cx);
                outH = static_cast<UINT>(area.Area.cy);
            } else {
                MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &outW, &outH);
            }
            break;
        }
    }

    for (int i = 0; i < 600; ++i) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (sample) {
            if (streamIdx == videoIdx) outVideoSamples++;
            else outAudioSamples++;
        }
    }

    reader.Reset();
    MFShutdown();
    return outVideoSamples > 0;
}

uint64_t FileSizeBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

std::string ToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

int RunSelfTest(const std::wstring& outDir) {
    nvsnap::AppConfig::EnsureDirectoryExists(outDir);
    std::wstring reportPath = outDir + L"\\selftest_report.txt";
    std::wstringstream rep;

    nvsnap::AppConfig cfg;
    cfg.outputDir = outDir;
    cfg.fps = 120;
    cfg.rateControl = nvsnap::RateControl::CQP;
    cfg.cqp = 20;
    cfg.preset = nvsnap::NvencPreset::P4_Medium;
    cfg.captureSystemAudio = true;
    cfg.captureMic = true;
    cfg.screenshotFormat = nvsnap::ScreenshotFormat::PNG;
    cfg.copyToClipboard = false;
    cfg.showNotification = false;

    int exitCode = 0;
    rep << L"NVSnap Hardware Self-Test Report\n";
    rep << L"================================\n";

    // 1. Screenshot test with OverlayHud active (verifies WDA_EXCLUDEFROMCAPTURE hides badge & toast from capture)
    nvsnap::OverlayHud hud;
    bool hudOk = hud.Initialize(GetModuleHandleW(nullptr));
    if (hudOk) {
        hud.SetRecording(true);
        hud.ShowToast(nvsnap::ToastKind::Recording, L"Đang quay video", L"AV1  •  120 FPS (Self-Test)", 1500);
        Sleep(120);
    }
    std::wstring shotPath = outDir + L"\\test_screenshot.png";
    auto shot = nvsnap::TakeStandaloneScreenshot(cfg, shotPath);
    if (hudOk) hud.Shutdown();
    rep << L"[HUD] initOk=" << (hudOk ? 1 : 0) << L"\n";
    rep << L"[Screenshot] ok=" << (shot.ok ? 1 : 0)
        << L" size=" << shot.width << L"x" << shot.height
        << L" bytes=" << FileSizeBytes(shotPath)
        << L" err=" << shot.error << L"\n";
    if (!shot.ok || !hudOk) exitCode = 1;

    // 2. Native & scaled recording tests (2 seconds each)
    auto runCodecTest = [&](nvsnap::VideoCodec codec, nvsnap::ResolutionMode resMode, int cw, int ch, int fps,
                            const wchar_t* name, const wchar_t* file) {
        cfg.codec = codec;
        cfg.resolutionMode = resMode;
        cfg.customWidth = cw;
        cfg.customHeight = ch;
        cfg.fps = fps;
        std::wstring vidPath = outDir + L"\\" + file;
        nvsnap::Recorder rec;
        std::wstring err;
        bool started = rec.Start(cfg, err, vidPath);
        if (!started) {
            rep << L"[" << name << L"] START FAILED: " << err << L"\n";
            exitCode = 1;
            return;
        }
        Sleep(2000);
        auto st = rec.Stop();
        uint64_t bytes = FileSizeBytes(vidPath);

        UINT dw = 0, dh = 0;
        int vs = 0, as = 0;
        std::wstring rErr;
        bool readOk = VerifyMp4WithSourceReader(vidPath, dw, dh, vs, as, rErr);

        rep << L"[" << name << L"] adapter=\"" << st.adapterName << L"\""
            << L" res=" << st.width << L"x" << st.height
            << L" dur=" << std::fixed << std::setprecision(2) << st.durationSec << L"s"
            << L" frames=" << st.framesEncoded
            << L" avgFps=" << std::fixed << std::setprecision(1) << st.avgFps
            << L" audioChunks=" << st.audioChunks
            << L" bytes=" << bytes
            << L" fMP4=" << (st.fragmentedMp4 ? 1 : 0)
            << L" readOk=" << (readOk ? 1 : 0)
            << L" readRes=" << dw << L"x" << dh
            << L" readVidSamples=" << vs
            << L" readAudSamples=" << as
            << L" readErr=" << rErr << L"\n";
        UINT expW = st.width, expH = st.height;
        if (!readOk || st.framesEncoded < 60 || dw != expW || dh != expH) exitCode = 1;
    };

    runCodecTest(nvsnap::VideoCodec::HEVC, nvsnap::ResolutionMode::Native,    1920, 1080, 120, L"HEVC_Native_120fps", L"test_hevc_native_120fps.mp4");
    runCodecTest(nvsnap::VideoCodec::AV1,  nvsnap::ResolutionMode::Native,    1920, 1080, 120, L"AV1_Native_120fps",  L"test_av1_native_120fps.mp4");
    runCodecTest(nvsnap::VideoCodec::AV1,  nvsnap::ResolutionMode::FHD_1080p, 1920, 1080, 120, L"AV1_1080p_120fps",   L"test_av1_1080p_120fps.mp4");
    runCodecTest(nvsnap::VideoCodec::HEVC, nvsnap::ResolutionMode::Custom,    1600,  900,  60, L"HEVC_1600x900_60fps", L"test_hevc_1600x900_60fps.mp4");

    std::string utf8 = ToUtf8(rep.str());
    std::ofstream out(reportPath, std::ios::out | std::ios::binary | std::ios::trunc);
    out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    out.close();
    return exitCode;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2 && wcscmp(argv[1], L"--selftest") == 0) {
        std::wstring outDir = (argc >= 3) ? argv[2] : (nvsnap::AppConfig::GetExeDir() + L"\\selftest");
        LocalFree(argv);
        int rc = RunSelfTest(outDir);
        if (SUCCEEDED(coHr)) CoUninitialize();
        return rc;
    }
    if (argv) LocalFree(argv);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Global\\NVSnap_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 0;
    }

    int ret = 0;
    {
        nvsnap::TrayApp app;
        if (app.Initialize(hInst)) {
            ret = app.Run();
        } else {
            MessageBoxW(nullptr, L"Không thể khởi tạo NVSnap.", L"NVSnap", MB_ICONERROR);
            ret = 1;
        }
    }

    if (hMutex) CloseHandle(hMutex);
    if (SUCCEEDED(coHr)) CoUninitialize();
    return ret;
}
