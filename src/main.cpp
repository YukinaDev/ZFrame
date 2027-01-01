#include "config.h"
#include "clip_trimmer.h"
#include "error_log.h"
#include "gpu_selector.h"
#include "memory_trim.h"
#include "region_capture.h"
#include "screenshot.h"
#include "recorder.h"
#include "tray_ui.h"
#include "overlay_hud.h"
#include "window_list.h"
#include <windows.h>
#include <roapi.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfreadwrite.h>
#include <wincodec.h>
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

bool ImageHasNonBlackPixels(const std::wstring& path) {
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    UINT stride = w * 4;
    std::vector<uint8_t> buf(static_cast<size_t>(stride) * h);
    if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(buf.size()), buf.data()))) {
        return false;
    }
    uint64_t nonZero = 0;
    for (UINT y = 0; y < h; y += 8) {
        const uint8_t* row = buf.data() + static_cast<size_t>(y) * stride;
        for (UINT x = 0; x < w; x += 8) {
            if (row[x * 4 + 0] > 4 || row[x * 4 + 1] > 4 || row[x * 4 + 2] > 4) {
                if (++nonZero >= 32) return true;
            }
        }
    }
    return false;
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

    auto displays = zframe::EnumerateDisplays();
    rep << L"[Displays] count=" << displays.size() << L"\n";
    for (const auto& d : displays) {
        rep << L"  - dev=\"" << d.deviceName << L"\""
            << L" primary=" << (d.isPrimary ? 1 : 0)
            << L" bounds=" << d.bounds.left << L"," << d.bounds.top << L"," << d.bounds.right << L"," << d.bounds.bottom
            << L" size=" << d.width << L"x" << d.height
            << L" label=\"" << d.displayLabel << L"\"\n";
    }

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
        cfg.captureTarget = displays.empty() ? zframe::CaptureTargetMode::FullScreen : zframe::CaptureTargetMode::SpecificDisplay;
        cfg.targetDisplayName = displays.empty() ? L"" : displays[0].deviceName;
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
        double bmSec = 0.0;
        size_t bmCount = 0;
        bool bmAdded = rec.AddBookmark(bmSec, bmCount);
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
            << L" bookmarks=" << st.bookmarks.size()
            << L" bytes=" << bytes
            << L" fMP4=" << (st.fragmentedMp4 ? 1 : 0)
            << L" readOk=" << (readOk ? 1 : 0)
            << L" readRes=" << dw << L"x" << dh
            << L" readVidSamples=" << vs
            << L" readAudSamples=" << as
            << L" readErr=" << rErr << L"\n";
        if (!readOk || st.framesEncoded < 40 || dw != st.width || dh != st.height || !bmAdded || st.bookmarks.size() != 1) exitCode = 1;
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

    // 2a. Dual-monitor screenshot & recording verification (when 2+ monitors are connected)
    if (displays.size() >= 2) {
        const auto& d2 = displays[1];
        std::wstring d2ShotPath = outDir + L"\\test_display2_shot.png";
        auto d2Shot = zframe::TakeStandaloneScreenshot(cfg, d2ShotPath, d2.hMonitor);
        bool d2NonBlack = d2Shot.ok && ImageHasNonBlackPixels(d2ShotPath);
        bool d2ShotOk = d2Shot.ok && d2NonBlack && d2Shot.width == d2.width && d2Shot.height == d2.height && (FileSizeBytes(d2ShotPath) > 0);
        rep << L"[Display2_Screenshot] ok=" << (d2ShotOk ? 1 : 0)
            << L" nonBlack=" << (d2NonBlack ? 1 : 0)
            << L" dev=\"" << d2.deviceName << L"\""
            << L" expect=" << d2.width << L"x" << d2.height
            << L" got=" << d2Shot.width << L"x" << d2Shot.height
            << L" bytes=" << FileSizeBytes(d2ShotPath)
            << L" err=\"" << d2Shot.error << L"\"\n";
        if (!d2ShotOk) exitCode = 1;

        zframe::AppConfig d2Cfg = cfg;
        d2Cfg.captureTarget = zframe::CaptureTargetMode::SpecificDisplay;
        d2Cfg.targetDisplayName = d2.deviceName;
        d2Cfg.gpuAdapterId.clear();
        d2Cfg.encoderBackend = zframe::EncoderBackend::Auto;
        d2Cfg.codec = zframe::VideoCodec::HEVC;
        d2Cfg.resolutionMode = zframe::ResolutionMode::Native;
        d2Cfg.fps = 60;
        std::wstring d2VidPath = outDir + L"\\test_display2_record.mp4";
        zframe::Recorder rec;
        std::wstring d2Err;
        if (rec.Start(d2Cfg, d2Err, d2VidPath)) {
            Sleep(1500);
            auto st = rec.Stop();
            UINT dw = 0, dh = 0;
            int vs = 0, as = 0;
            std::wstring rErr;
            bool readOk = VerifyMp4WithSourceReader(d2VidPath, dw, dh, vs, as, rErr);
            bool d2RecOk = readOk && st.width == d2.width && st.height == d2.height && dw == d2.width && dh == d2.height && st.framesEncoded >= 20 && FileSizeBytes(d2VidPath) > 100000;
            rep << L"[Display2_Record] ok=" << (d2RecOk ? 1 : 0)
                << L" dev=\"" << d2.deviceName << L"\""
                << L" res=" << st.width << L"x" << st.height
                << L" frames=" << st.framesEncoded
                << L" avgFps=" << std::fixed << std::setprecision(1) << st.avgFps
                << L" readOk=" << (readOk ? 1 : 0)
                << L" readRes=" << dw << L"x" << dh
                << L" bytes=" << FileSizeBytes(d2VidPath)
                << L" readErr=\"" << rErr << L"\"\n";
            if (!d2RecOk) exitCode = 1;
        } else {
            rep << L"[Display2_Record] START FAILED: dev=\"" << d2.deviceName << L"\" err=\"" << d2Err << L"\"\n";
            exitCode = 1;
        }
    }

    // 2a-bis. Portrait preset orientation swap check
    {
        zframe::AppConfig pCfg = cfg;
        pCfg.resolutionMode = zframe::ResolutionMode::FHD_1080p;
        UINT pw = 0, ph = 0;
        pCfg.ResolveOutputResolution(1440, 2560, pw, ph);
        bool portOk = (pw == 1080 && ph == 1920);
        rep << L"[PortraitPreset] ok=" << (portOk ? 1 : 0) << L" got=" << pw << L"x" << ph << L"\n";
        if (!portOk) exitCode = 1;
    }

    // 2b. Built-in lossless Clip Trimmer verification (AV1 + HEVC stream copy)
    {
        auto testTrim = [&](const wchar_t* label, const wchar_t* srcName, const wchar_t* dstName) {
            std::wstring src = outDir + L"\\" + srcName;
            std::wstring dst = outDir + L"\\" + dstName;
            DeleteFileW(dst.c_str());
            std::wstring tErr;
            bool trimmed = zframe::ExportTrimmedClip(src, dst, 0.0, 1.2, tErr);
            UINT dw = 0, dh = 0;
            int vs = 0, as = 0;
            std::wstring rErr;
            bool readOk = trimmed && VerifyMp4WithSourceReader(dst, dw, dh, vs, as, rErr);
            rep << L"[ClipTrim_" << label << L"] ok=" << (readOk ? 1 : 0)
                << L" res=" << dw << L"x" << dh
                << L" vidSamples=" << vs
                << L" audSamples=" << as
                << L" bytes=" << FileSizeBytes(dst)
                << L" err=\"" << (trimmed ? rErr : tErr) << L"\"\n";
            if (!readOk || dw != 2560 || dh != 1440 || vs <= 0) exitCode = 1;
        };
        testTrim(L"AV1",  L"test_auto_nvenc_av1_120fps.mp4",  L"test_trimmed_av1.mp4");
        testTrim(L"HEVC", L"test_auto_nvenc_hevc_120fps.mp4", L"test_trimmed_hevc.mp4");
    }

    // 2b-bis. Clip Trimmer DXVA hardware decoder benchmark (AV1 + HEVC)
    {
        auto testDecode = [&](const wchar_t* label, const wchar_t* fileName) {
            std::wstring path = outDir + L"\\" + fileName;
            bool hwDxva = false;
            uint32_t frames = 0;
            double fps = 0.0;
            std::wstring dErr;
            bool ok = zframe::BenchmarkTrimDecoder(path, hwDxva, frames, fps, dErr);
            rep << L"[TrimDecode_" << label << L"] ok=" << (ok ? 1 : 0)
                << L" hwDxva=" << (hwDxva ? 1 : 0)
                << L" frames=" << frames
                << L" fps=" << std::fixed << std::setprecision(1) << fps
                << L" err=\"" << dErr << L"\"\n";
            if (!ok || frames < 100 || fps < 60.0) exitCode = 1;
        };
        testDecode(L"AV1",  L"test_auto_nvenc_av1_120fps.mp4");
        testDecode(L"HEVC", L"test_auto_nvenc_hevc_120fps.mp4");

        // Real-time paced playback test (seek to 0.5s + pre-roll + 1.0s wall-clock pacing)
        std::wstring av1Path = outDir + L"\\test_auto_nvenc_av1_120fps.mp4";
        uint32_t presented = 0;
        double wallFps = 0.0;
        std::wstring pErr;
        bool pOk = zframe::TestTrimPlaybackPacing(av1Path, 0.5, 1.0, presented, wallFps, pErr);
        rep << L"[TrimPlayback_AV1] ok=" << (pOk ? 1 : 0)
            << L" presented=" << presented
            << L" wallFps=" << std::fixed << std::setprecision(1) << wallFps
            << L" err=\"" << pErr << L"\"\n";
        if (!pOk || presented < 80 || wallFps < 80.0) exitCode = 1;
    }

    // 2c. Live video size estimator check
    {
        zframe::AppConfig estCfg = cfg;
        estCfg.rateControl = zframe::RateControl::VBR;
        estCfg.bitrateMbps = 40;
        std::wstring vbrTxt = estCfg.EstimateSizeText(2560, 1440);
        estCfg.rateControl = zframe::RateControl::CQP;
        estCfg.cqp = 20;
        std::wstring cqpTxt = estCfg.EstimateSizeText(2560, 1440);
        bool estOk = !vbrTxt.empty() && !cqpTxt.empty();
        rep << L"[SizeEstimate] ok=" << (estOk ? 1 : 0)
            << L" vbr=\"" << vbrTxt << L"\""
            << L" cqp=\"" << cqpTxt << L"\"\n";
        if (!estOk) exitCode = 1;
    }

    // 2d. Hotkey formatting check (including mouse buttons)
    {
        bool hkOk = (zframe::AppConfig::FormatHotkey(MOD_ALT, VK_XBUTTON1) == L"Alt + Mouse 4") &&
                    (zframe::AppConfig::FormatHotkey(0, VK_MBUTTON) == L"Mouse Mid") &&
                    (zframe::AppConfig::FormatHotkey(MOD_CONTROL, VK_XBUTTON2) == L"Ctrl + Mouse 5");
        rep << L"[HotkeyFormat] ok=" << (hkOk ? 1 : 0) << L"\n";
        if (!hkOk) exitCode = 1;
    }

    // 3. Path normalization & permission check
    {
        bool n1 = (zframe::AppConfig::NormalizeDirectoryPath(L"C:/Video/") == L"C:\\Video");
        bool n2 = (zframe::AppConfig::JoinPath(L"C:\\", L"clip.mp4") == L"C:\\clip.mp4");
        bool n3 = (zframe::AppConfig::JoinPath(L"C:/Video/", L"clip.mp4") == L"C:\\Video\\clip.mp4");
        std::wstring outErr;
        bool outWritable = zframe::AppConfig::TestDirectoryWritable(outDir, outErr);
        std::wstring rootErr;
        bool rootWritable = zframe::AppConfig::TestDirectoryWritable(L"C:\\", rootErr);
        bool pathOk = n1 && n2 && n3 && outWritable;
        rep << L"[PathCheck] ok=" << (pathOk ? 1 : 0)
            << L" norm=" << (n1 ? 1 : 0)
            << L" joinRoot=" << (n2 ? 1 : 0)
            << L" joinSub=" << (n3 ? 1 : 0)
            << L" outWritable=" << (outWritable ? 1 : 0)
            << L" cRootWritable=" << (rootWritable ? 1 : 0)
            << L" cRootErr=\"" << rootErr << L"\"\n";
        if (!pathOk) exitCode = 1;
    }

    // 4. Region crop + annotation (Rect + Arrow + Mosaic) verification
    {
        std::vector<uint8_t> fullBgra;
        UINT fw = 0, fh = 0;
        std::wstring capErr;
        bool capOk = zframe::CaptureDesktopBgra(nullptr, fullBgra, fw, fh, capErr);
        bool annotOk = false;
        UINT ow = 0, oh = 0;
        std::wstring annotPath = outDir + L"\\test_region_annot.png";
        if (capOk && fw >= 400 && fh >= 300) {
            RECT crop{ 80, 80, 480, 380 };
            std::vector<zframe::AnnotItem> items;
            zframe::AnnotItem mos{};
            mos.tool = zframe::AnnotTool::Mosaic;
            mos.rect = RECT{ 120, 120, 260, 220 };
            items.push_back(mos);

            zframe::AnnotItem box{};
            box.tool = zframe::AnnotTool::Rect;
            box.argb = 0xFF38BDF8u;
            box.thickness = 3.0f;
            box.rect = RECT{ 200, 140, 430, 310 };
            items.push_back(box);

            zframe::AnnotItem arr{};
            arr.tool = zframe::AnnotTool::Arrow;
            arr.argb = 0xFFEF4444u;
            arr.thickness = 4.0f;
            arr.rect = RECT{ 110, 330, 280, 230 };
            items.push_back(arr);

            std::vector<uint8_t> outBgra;
            zframe::RenderAnnotatedRegion(fullBgra.data(), fw, fh, crop, items, outBgra, ow, oh);
            if (ow == 400 && oh == 300 && !outBgra.empty()) {
                auto sr = zframe::SaveBgraBufferPublic(cfg, annotPath, ow, oh, outBgra.data(), ow * 4, false);
                annotOk = sr.ok && (FileSizeBytes(annotPath) > 0);
            }
        }
        rep << L"[RegionAnnot] ok=" << (annotOk ? 1 : 0)
            << L" size=" << ow << L"x" << oh
            << L" bytes=" << FileSizeBytes(annotPath)
            << L" capErr=" << capErr << L"\n";
        if (!annotOk) exitCode = 1;
    }

    // 5. Window / Process capture via pure-COM Windows Graphics Capture (WGC)
    {
        WNDCLASSEXW twc{};
        twc.cbSize = sizeof(twc);
        twc.hInstance = GetModuleHandleW(nullptr);
        twc.lpszClassName = L"ZFrameWgcTestWin";
        twc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m == WM_PAINT) {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                RECT rc{};
                GetClientRect(h, &rc);
                HBRUSH bg = CreateSolidBrush(RGB(22, 34, 58));
                FillRect(hdc, &rc, bg);
                DeleteObject(bg);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(56, 189, 248));
                DrawTextW(hdc, L"ZFrame WGC Test Window", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                EndPaint(h, &ps);
                return 0;
            }
            return DefWindowProcW(h, m, w, l);
        };
        RegisterClassExW(&twc);

        HWND testWin = CreateWindowExW(
            0, twc.lpszClassName, L"ZFrame WGC Test",
            WS_OVERLAPPEDWINDOW, 100, 100, 640, 360,
            nullptr, nullptr, twc.hInstance, nullptr
        );
        if (testWin) {
            ShowWindow(testWin, SW_SHOWNOACTIVATE);
            UpdateWindow(testWin);
            Sleep(150);
        }

        auto winList = zframe::EnumerateCapturableWindows(true);
        bool foundInEnum = false;
        for (const auto& wi : winList) {
            if (wi.hwnd == testWin) { foundInEnum = true; break; }
        }

        // Subfolder auto-sorting verification
        {
            bool s1 = (zframe::SanitizeFolderName(L"Game: Title* / Test?. ") == L"Game Title Test");
            bool s2 = (zframe::SanitizeFolderName(L"CON") == L"Desktop");
            bool s3 = (zframe::ResolveCaptureSubfolderName(nullptr).size() > 0);
            std::wstring subFromTest = zframe::ResolveCaptureSubfolderName(testWin);
            zframe::AppConfig subCfg = cfg;
            subCfg.sortByAppFolder = true;
            subCfg.outputDir = outDir + L"\\SubfolderTest";
            subCfg.outputDir = subCfg.ResolveSaveDirectory(subFromTest);
            auto subShot = zframe::TakeStandaloneScreenshot(subCfg);
            bool subOk = s1 && s2 && s3 && !subFromTest.empty() && subShot.ok && (FileSizeBytes(subShot.filePath) > 0);
            rep << L"[SubfolderSort] ok=" << (subOk ? 1 : 0)
                << L" sanitize=" << (s1 ? 1 : 0)
                << L" reserved=" << (s2 ? 1 : 0)
                << L" sub=\"" << subFromTest << L"\""
                << L" shotOk=" << (subShot.ok ? 1 : 0) << L"\n";
            if (!subOk) exitCode = 1;
        }

        zframe::AppConfig wcfg = cfg;
        wcfg.captureTarget = zframe::CaptureTargetMode::WindowProcess;
        wcfg.targetHwnd = testWin;
        wcfg.gpuAdapterId.clear();
        wcfg.encoderBackend = zframe::EncoderBackend::Auto;
        wcfg.codec = zframe::VideoCodec::HEVC;
        wcfg.resolutionMode = zframe::ResolutionMode::Custom;
        wcfg.customWidth = 640;
        wcfg.customHeight = 360;
        wcfg.fps = 60;
        std::wstring wgcPath = outDir + L"\\test_wgc_window.mp4";
        zframe::Recorder rec;
        std::wstring wErr;
        bool wgcOk = false;
        if (testWin && rec.Start(wcfg, wErr, wgcPath)) {
            for (int i = 0; i < 15; ++i) {
                InvalidateRect(testWin, nullptr, FALSE);
                UpdateWindow(testWin);
                MSG m{};
                while (PeekMessageW(&m, testWin, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
                Sleep(100);
            }
            auto st = rec.Stop();
            UINT dw = 0, dh = 0;
            int vs = 0, as = 0;
            std::wstring rErr;
            bool readOk = VerifyMp4WithSourceReader(wgcPath, dw, dh, vs, as, rErr);
            wgcOk = readOk && st.framesEncoded >= 30 && dw == 640 && dh == 360;
            rep << L"[WGC_WindowRecord] foundInEnum=" << (foundInEnum ? 1 : 0)
                << L" encoder=\"" << st.encoderName << L"\""
                << L" res=" << st.width << L"x" << st.height
                << L" frames=" << st.framesEncoded
                << L" avgFps=" << std::fixed << std::setprecision(1) << st.avgFps
                << L" readOk=" << (readOk ? 1 : 0)
                << L" readRes=" << dw << L"x" << dh
                << L" bytes=" << FileSizeBytes(wgcPath)
                << L" readErr=" << rErr << L"\n";
        } else {
            rep << L"[WGC_WindowRecord] START FAILED: foundInEnum=" << (foundInEnum ? 1 : 0) << L" err=" << wErr << L"\n";
        }
        if (testWin) DestroyWindow(testWin);
        if (!wgcOk) exitCode = 1;
    }

    // 6. Error-only log write + 256 KB rotation test (writes only to outDir, never next to ZFrame.exe)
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

    // 7. Idle memory trim check
    zframe::TrimIdleMemory();
    double wsMB = 0.0, privMB = 0.0;
    zframe::QueryProcessMemoryMB(wsMB, privMB);
    rep << L"[IdleMemory] workingSetMB=" << std::fixed << std::setprecision(1) << wsMB
        << L" privateMB=" << std::fixed << std::setprecision(1) << privMB << L"\n";

    std::string utf8 = ToUtf8(rep.str());
    std::ofstream out(reportPath, std::ios::out | std::ios::binary | std::ios::trunc);
    out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    out.close();
    return exitCode;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT roHr = RoInitialize(RO_INIT_SINGLETHREADED);
    bool usedRo = SUCCEEDED(roHr);
    HRESULT coHr = usedRo ? E_FAIL : CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2 && wcscmp(argv[1], L"--selftest") == 0) {
        std::wstring outDir = (argc >= 3) ? argv[2] : (zframe::AppConfig::GetExeDir() + L"\\selftest");
        LocalFree(argv);
        int rc = RunSelfTest(outDir);
        if (usedRo) RoUninitialize();
        else if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
        return rc;
    }
    // Note: "--tray" is accepted explicitly for Windows startup launch; app always starts silently in the system tray.
    if (argv) LocalFree(argv);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Global\\ZFrame_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        if (usedRo) RoUninitialize();
        else if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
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
    if (usedRo) RoUninitialize();
    else if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
    return ret;
}
