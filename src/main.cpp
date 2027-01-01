#include "config.h"
#include "error_log.h"
#include "gpu_selector.h"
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
#include <iterator>
#include <sstream>
#include <iomanip>

using Microsoft::WRL::ComPtr;

namespace {

std::string ToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

void EnumerateHardwareVideoEncoders(std::wstringstream& rep) {
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) return;

    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, nullptr, &activates, &count);
    rep << L"[HardwareEncoders] count=" << count << L"\n";
    if (SUCCEEDED(hr) && activates) {
        for (UINT32 i = 0; i < count; ++i) {
            LPWSTR name = nullptr;
            UINT32 nameLen = 0;
            if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &nameLen)) && name) {
                rep << L"  - " << name << L"\n";
                CoTaskMemFree(name);
            }
            activates[i]->Release();
        }
        CoTaskMemFree(activates);
    }
    MFShutdown();
}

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

int RunSelfTest(const std::wstring& outDir) {
    zframe::AppConfig::EnsureDirectoryExists(outDir);
    std::wstring reportPath = outDir + L"\\selftest_report.txt";
    std::wstringstream rep;

    zframe::AppConfig cfg;
    cfg.outputDir = outDir;
    cfg.fps = 120;
    cfg.rateControl = zframe::RateControl::CQP;
    cfg.cqp = 20;
    cfg.preset = zframe::NvencPreset::P4_Medium;
    cfg.captureSystemAudio = true;
    cfg.captureMic = true;
    cfg.screenshotFormat = zframe::ScreenshotFormat::PNG;
    cfg.copyToClipboard = false;
    cfg.showNotification = false;

    int exitCode = 0;
    rep << L"ZFrame Hardware Self-Test Report\n";
    rep << L"================================\n";

    auto gpus = zframe::EnumerateGpuAdapters();
    auto autoGpu = zframe::ResolveEncodeGpu(L"", gpus);
    rep << L"[GPUs] count=" << gpus.size() << L"\n";
    for (const auto& g : gpus) {
        rep << L"  - id=\"" << g.id << L"\""
            << L" name=\"" << g.name << L"\""
            << L" primary=" << (g.ownsPrimaryDisplay ? 1 : 0)
            << L" discrete=" << (g.isDiscrete ? 1 : 0)
            << L" vramMB=" << g.dedicatedVramMB
            << L" hwEnc=" << (g.hasHardwareEncoder ? 1 : 0) << L"\n";
    }
    rep << L"[AutoGpu] id=\"" << autoGpu.id << L"\" name=\"" << autoGpu.name << L"\"\n";

    EnumerateHardwareVideoEncoders(rep);

    // 1. Minimal pulsing red dot HUD + Screenshot test (verifies WDA_EXCLUDEFROMCAPTURE)
    zframe::OverlayHud hud;
    bool hudOk = hud.Initialize(GetModuleHandleW(nullptr));
    if (hudOk) {
        hud.SetRecording(true);
        hud.ShowToast(zframe::ToastKind::Recording, L"Recording started", L"AV1  -  2560x1440  -  120 FPS  -  NVENC Direct", 1500);
        Sleep(120);
    }
    std::wstring shotPath = outDir + L"\\test_screenshot.png";
    auto shot = zframe::TakeStandaloneScreenshot(cfg, shotPath);
    if (hudOk) hud.Shutdown();
    rep << L"[HUD] initOk=" << (hudOk ? 1 : 0) << L"\n";
    rep << L"[Screenshot] ok=" << (shot.ok ? 1 : 0)
        << L" size=" << shot.width << L"x" << shot.height
        << L" bytes=" << FileSizeBytes(shotPath)
        << L" err=" << shot.error << L"\n";
    if (!shot.ok || !hudOk) exitCode = 1;

    // 2. Multi-GPU / multi-backend recording tests (2 seconds each)
    auto runTest = [&](const std::wstring& gpuId, zframe::EncoderBackend backend, zframe::VideoCodec codec,
                       zframe::ResolutionMode resMode, int fps, const wchar_t* name, const wchar_t* file, bool expectCrossGpu) {
        cfg.gpuAdapterId = gpuId;
        cfg.encoderBackend = backend;
        cfg.codec = codec;
        cfg.resolutionMode = resMode;
        cfg.fps = fps;
        std::wstring vidPath = outDir + L"\\" + file;
        zframe::Recorder rec;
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

        rep << L"[" << name << L"] encoder=\"" << st.encoderName << L"\""
            << L" mft=\"" << st.mftName << L"\""
            << L" captureAdapter=\"" << st.captureAdapterName << L"\""
            << L" encodeAdapter=\"" << st.encodeAdapterName << L"\""
            << L" crossGpu=" << (st.crossGpuTransfer ? 1 : 0)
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
        if (!readOk || st.framesEncoded < 40 || dw != st.width || dh != st.height) exitCode = 1;
        if (expectCrossGpu && !st.crossGpuTransfer) exitCode = 1;
    };

    runTest(L"", zframe::EncoderBackend::Auto,           zframe::VideoCodec::AV1,  zframe::ResolutionMode::Native,    120, L"Auto_NVENC_AV1_Native_120fps",  L"test_auto_nvenc_av1_120fps.mp4",  false);
    runTest(L"", zframe::EncoderBackend::Auto,           zframe::VideoCodec::HEVC, zframe::ResolutionMode::Native,    120, L"Auto_NVENC_HEVC_Native_120fps", L"test_auto_nvenc_hevc_120fps.mp4", false);
    runTest(L"", zframe::EncoderBackend::UniversalGpuMF, zframe::VideoCodec::HEVC, zframe::ResolutionMode::FHD_1080p, 120, L"Primary_MF_HEVC_1080p_120fps",  L"test_primary_mf_hevc_1080p.mp4",  false);

    // Test secondary hardware GPU via Cross-GPU pipeline if present (e.g. Intel iGPU).
    for (const auto& g : gpus) {
        if (!g.ownsPrimaryDisplay && g.hasHardwareEncoder) {
            runTest(g.id, zframe::EncoderBackend::Auto, zframe::VideoCodec::HEVC, zframe::ResolutionMode::FHD_1080p, 60,
                    L"SecondaryGPU_CrossGPU_1080p_60fps", L"test_secondary_crossgpu_1080p.mp4", true);
            break;
        }
    }

    // 3. Error-only log write + 256 KB rotation test (writes only to outDir, never next to ZFrame.exe)
    {
        std::wstring testLog = outDir + L"\\test_error.log";
        std::wstring testOld = testLog + L".old";
        DeleteFileW(testLog.c_str());
        DeleteFileW(testOld.c_str());

        zframe::LogErrorToPath(testLog, L"SelfTest", L"Sample error entry", L"codec=HEVC");
        uint64_t sz1 = FileSizeBytes(testLog);
        bool writeOk = (sz1 > 0);
        if (writeOk) {
            std::ifstream chk(testLog, std::ios::binary);
            std::string content((std::istreambuf_iterator<char>(chk)), std::istreambuf_iterator<char>());
            writeOk = (content.find("[SelfTest] Sample error entry | codec=HEVC") != std::string::npos);
        }

        // Pre-fill just above rotation threshold, then append one more line to trigger rotation.
        {
            std::ofstream pad(testLog, std::ios::binary | std::ios::app);
            std::string filler(static_cast<size_t>(zframe::kMaxErrorLogBytes), 'x');
            pad.write(filler.data(), static_cast<std::streamsize>(filler.size()));
        }
        zframe::LogErrorToPath(testLog, L"SelfTest", L"After rotate");
        uint64_t oldSz = FileSizeBytes(testOld);
        uint64_t newSz = FileSizeBytes(testLog);
        bool rotateOk = (oldSz >= zframe::kMaxErrorLogBytes) && (newSz > 0 && newSz < 1024);

        rep << L"[ErrorLog] writeOk=" << (writeOk ? 1 : 0)
            << L" rotateOk=" << (rotateOk ? 1 : 0)
            << L" oldBytes=" << oldSz
            << L" newBytes=" << newSz << L"\n";
        if (!writeOk || !rotateOk) exitCode = 1;
    }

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
        std::wstring outDir = (argc >= 3) ? argv[2] : (zframe::AppConfig::GetExeDir() + L"\\selftest");
        LocalFree(argv);
        int rc = RunSelfTest(outDir);
        if (SUCCEEDED(coHr)) CoUninitialize();
        return rc;
    }
    // Note: "--tray" is accepted explicitly for Windows startup launch; app always starts silently in the system tray.
    if (argv) LocalFree(argv);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Global\\ZFrame_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 0;
    }

    int ret = 0;
    {
        zframe::TrayApp app;
        if (app.Initialize(hInst)) {
            ret = app.Run();
        } else {
            zframe::LogError(L"Startup", L"Failed to initialize ZFrame TrayApp.");
            MessageBoxW(nullptr, L"Failed to initialize ZFrame.", L"ZFrame", MB_ICONERROR);
            ret = 1;
        }
    }

    if (hMutex) CloseHandle(hMutex);
    if (SUCCEEDED(coHr)) CoUninitialize();
    return ret;
}
