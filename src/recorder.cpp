#include "recorder.h"
#include "error_log.h"
#include "gpu_selector.h"
#include "memory_trim.h"
#include "window_list.h"
#include <d3d10.h>
#include <mmsystem.h>
#include <cstring>
#include <cwchar>

using Microsoft::WRL::ComPtr;

namespace zframe {

namespace {
std::wstring BuildVideoPath(const AppConfig& cfg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t file[128]{};
    swprintf_s(file, L"ZFrame_%04u%02u%02u_%02u%02u%02u.mp4",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    return AppConfig::JoinPath(cfg.outputDir, file);
}
} // namespace

Recorder::~Recorder() {
    if (m_recording.load()) {
        Stop();
    }
}

bool Recorder::InitMfNv12Pool(ID3D11Device* dev, UINT width, UINT height) {
    ReleaseMfNv12Pool();
    if (!dev) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (int i = 0; i < NvencEncoder::kPoolSize; ++i) {
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &m_mfNv12Pool[i]))) {
            ReleaseMfNv12Pool();
            return false;
        }
    }
    return true;
}

void Recorder::ReleaseMfNv12Pool() {
    for (int i = 0; i < NvencEncoder::kPoolSize; ++i) {
        m_mfNv12Pool[i].Reset();
    }
}

bool Recorder::InitCrossGpuResources(LUID targetLuid, UINT width, UINT height, std::wstring& errMsg) {
    ReleaseCrossGpuResources();

    ComPtr<IDXGIAdapter1> targetAdapter;
    if (!CreateAdapterByLuid(targetLuid, targetAdapter)) {
        errMsg = L"Selected encode GPU adapter could not be opened.";
        return false;
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL created{};

    HRESULT hr = D3D11CreateDevice(
        targetAdapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &m_encodeDevice,
        &created,
        &m_encodeContext
    );
    if (FAILED(hr)) {
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            targetAdapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            &m_encodeDevice,
            &created,
            &m_encodeContext
        );
    }
    if (FAILED(hr)) {
        errMsg = L"Failed to create D3D11 device on selected encode GPU.";
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_encodeDevice.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    D3D11_TEXTURE2D_DESC gpuTd{};
    gpuTd.Width = width;
    gpuTd.Height = height;
    gpuTd.MipLevels = 1;
    gpuTd.ArraySize = 1;
    gpuTd.Format = DXGI_FORMAT_NV12;
    gpuTd.SampleDesc.Count = 1;
    gpuTd.Usage = D3D11_USAGE_DEFAULT;
    gpuTd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(m_capture.GetDevice()->CreateTexture2D(&gpuTd, nullptr, &m_capNv12Gpu))) {
        errMsg = L"Failed to allocate cross-GPU NV12 conversion surface.";
        ReleaseCrossGpuResources();
        return false;
    }

    D3D11_TEXTURE2D_DESC capStage = gpuTd;
    capStage.Usage = D3D11_USAGE_STAGING;
    capStage.BindFlags = 0;
    capStage.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(m_capture.GetDevice()->CreateTexture2D(&capStage, nullptr, &m_capNv12Staging))) {
        errMsg = L"Failed to allocate capture NV12 staging texture.";
        ReleaseCrossGpuResources();
        return false;
    }

    D3D11_TEXTURE2D_DESC encStage = gpuTd;
    encStage.Usage = D3D11_USAGE_STAGING;
    encStage.BindFlags = 0;
    encStage.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_encodeDevice->CreateTexture2D(&encStage, nullptr, &m_encNv12Staging))) {
        errMsg = L"Failed to allocate encode NV12 staging texture.";
        ReleaseCrossGpuResources();
        return false;
    }

    m_crossGpu = true;
    return true;
}

void Recorder::ReleaseCrossGpuResources() {
    m_encNv12Staging.Reset();
    m_capNv12Staging.Reset();
    m_capNv12Gpu.Reset();
    if (m_encodeContext) {
        m_encodeContext->ClearState();
        m_encodeContext->Flush();
    }
    m_encodeContext.Reset();
    m_encodeDevice.Reset();
    m_crossGpu = false;
}

bool Recorder::PrepareNv12ForEncode(ID3D11Texture2D* targetNv12Tex) {
    if (!targetNv12Tex) return false;
    if (!m_crossGpu) {
        return m_capture.ConvertBgraToNv12(targetNv12Tex);
    }

    if (!m_capNv12Gpu || !m_capNv12Staging || !m_encNv12Staging || !m_encodeContext) {
        return false;
    }
    if (!m_capture.ConvertBgraToNv12(m_capNv12Gpu.Get())) {
        return false;
    }

    ID3D11DeviceContext* capCtx = m_capture.GetContext();
    capCtx->CopyResource(m_capNv12Staging.Get(), m_capNv12Gpu.Get());

    D3D11_MAPPED_SUBRESOURCE srcMap{};
    if (FAILED(capCtx->Map(m_capNv12Staging.Get(), 0, D3D11_MAP_READ, 0, &srcMap))) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE dstMap{};
    if (FAILED(m_encodeContext->Map(m_encNv12Staging.Get(), 0, D3D11_MAP_WRITE, 0, &dstMap))) {
        capCtx->Unmap(m_capNv12Staging.Get(), 0);
        return false;
    }

    const UINT w = m_capture.GetOutputWidth();
    const UINT h = m_capture.GetOutputHeight();
    const UINT totalRows = h + (h / 2);
    const auto* srcBytes = static_cast<const uint8_t*>(srcMap.pData);
    auto* dstBytes = static_cast<uint8_t*>(dstMap.pData);

    for (UINT row = 0; row < totalRows; ++row) {
        std::memcpy(
            dstBytes + static_cast<size_t>(row) * dstMap.RowPitch,
            srcBytes + static_cast<size_t>(row) * srcMap.RowPitch,
            w
        );
    }

    m_encodeContext->Unmap(m_encNv12Staging.Get(), 0);
    capCtx->Unmap(m_capNv12Staging.Get(), 0);

    m_encodeContext->CopyResource(targetNv12Tex, m_encNv12Staging.Get());
    return true;
}

bool Recorder::Start(const AppConfig& cfg, std::wstring& errMsg, const std::wstring& customPath) {
    if (m_recording.load()) {
        errMsg = L"Recording is already in progress.";
        return false;
    }

    m_cfg = cfg;
    m_activeSubfolder.clear();
    HMONITOR captureMon = (cfg.captureTarget == CaptureTargetMode::WindowProcess)
        ? nullptr
        : ResolveDisplayMonitor(cfg);

    if (!customPath.empty()) {
        m_currentFile = customPath;
        size_t slash = customPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            if (!AppConfig::EnsureDirectoryForCapture(customPath.substr(0, slash), errMsg)) {
                return false;
            }
        }
    } else {
        if (cfg.sortByAppFolder) {
            HWND targetHwnd = nullptr;
            if (cfg.captureTarget == CaptureTargetMode::WindowProcess) {
                targetHwnd = ResolveTargetWindow(cfg);
            } else {
                HWND fg = GetForegroundWindow();
                if (fg && MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) == captureMon) {
                    targetHwnd = fg;
                } else {
                    POINT pt{};
                    if (GetCursorPos(&pt) && MonitorFromPoint(pt, MONITOR_DEFAULTTONULL) == captureMon) {
                        HWND under = WindowFromPoint(pt);
                        if (under) under = GetAncestor(under, GA_ROOT);
                        if (under && MonitorFromWindow(under, MONITOR_DEFAULTTONULL) == captureMon) {
                            targetHwnd = under;
                        }
                    }
                }
            }
            m_activeSubfolder = ResolveCaptureSubfolderName(targetHwnd);
            m_cfg.outputDir = cfg.ResolveSaveDirectory(m_activeSubfolder);
        } else {
            m_cfg.outputDir = AppConfig::NormalizeDirectoryPath(cfg.outputDir);
        }
        if (!AppConfig::EnsureDirectoryForCapture(m_cfg.outputDir, errMsg)) {
            return false;
        }
        m_currentFile = BuildVideoPath(m_cfg);
    }

    if (!m_capture.Initialize(true, errMsg, &m_cfg, captureMon)) {
        return false;
    }

    // Grab an initial real frame (LastPresentTime != 0) so m_lastBgraTex is valid from frame 0.
    for (int i = 0; i < 6; ++i) {
        bool timeout = false, fatal = false;
        if (m_capture.AcquireFrame(200, &timeout, &fatal)) break;
        if (fatal) break;
    }

    UINT outW = m_capture.GetOutputWidth();
    UINT outH = m_capture.GetOutputHeight();
    bool hasAudio = m_cfg.captureSystemAudio || m_cfg.captureMic;

    m_useNvencDirect = false;
    m_activeCodec = m_cfg.codec;
    m_activeEncoderName.clear();
    m_crossGpu = false;

    // Resolve target encode GPU using improved Auto priority or user's manual choice.
    auto gpus = EnumerateGpuAdapters();
    GpuAdapterInfo targetGpu = ResolveEncodeGpu(m_cfg.gpuAdapterId, gpus);

    bool needCrossGpu = !targetGpu.name.empty() && !SameLuid(targetGpu.luid, m_capture.GetAdapterLuid());
    if (needCrossGpu) {
        std::wstring xgErr;
        if (!InitCrossGpuResources(targetGpu.luid, outW, outH, xgErr)) {
            if (m_cfg.gpuAdapterId.empty()) {
                // In Auto mode, gracefully fall back to the primary capture GPU.
                ReleaseCrossGpuResources();
                needCrossGpu = false;
            } else {
                errMsg = xgErr;
                m_capture.Shutdown();
                return false;
            }
        }
    }

    ID3D11Device* encDev = m_crossGpu ? m_encodeDevice.Get() : m_capture.GetDevice();
    UINT encVendorId = m_crossGpu ? targetGpu.vendorId : m_capture.GetVendorId();
    m_encodeAdapterName = m_crossGpu ? targetGpu.name : m_capture.GetAdapterName();

    bool tryNvenc = (encVendorId == 0x10DEu) && (m_cfg.encoderBackend != EncoderBackend::UniversalGpuMF);

    bool initialized = false;
    if (tryNvenc) {
        std::wstring nvErr;
        if (m_encoder.Initialize(encDev, outW, outH, m_cfg, nvErr)) {
            if (m_writer.Initialize(
                    m_currentFile,
                    m_cfg.codec,
                    outW,
                    outH,
                    m_cfg.fps,
                    m_encoder.GetSequenceHeader(),
                    hasAudio,
                    AudioMixer::kSampleRate,
                    AudioMixer::kChannels,
                    nvErr)) {
                m_useNvencDirect = true;
                m_activeCodec = m_cfg.codec;
                m_activeEncoderName = L"NVENC Direct";
                initialized = true;
            } else {
                m_encoder.Shutdown();
                errMsg = nvErr;
            }
        } else {
            errMsg = nvErr;
        }
    }

    // Universal GPU fallback / explicit MF Hardware Encode (Intel QuickSync, AMD AMF, or NVIDIA MF).
    if (!initialized && (m_cfg.encoderBackend != EncoderBackend::NvencDirect || encVendorId != 0x10DEu)) {
        if (!InitMfNv12Pool(encDev, outW, outH)) {
            errMsg = L"Failed to allocate GPU NV12 texture pool.";
            ReleaseCrossGpuResources();
            m_capture.Shutdown();
            return false;
        }

        // Try requested codec, then gracefully fall back HEVC -> H.264 for older iGPUs.
        VideoCodec candidates[3]{};
        int nCand = 0;
        candidates[nCand++] = m_cfg.codec;
        if (m_cfg.codec != VideoCodec::HEVC) candidates[nCand++] = VideoCodec::HEVC;
        if (m_cfg.codec != VideoCodec::H264) candidates[nCand++] = VideoCodec::H264;

        std::wstring mfErr;
        for (int i = 0; i < nCand; ++i) {
            if (m_writer.InitializeHardwareEncode(
                    m_currentFile,
                    encDev,
                    candidates[i],
                    outW,
                    outH,
                    m_cfg.fps,
                    m_cfg,
                    hasAudio,
                    AudioMixer::kSampleRate,
                    AudioMixer::kChannels,
                    mfErr)) {
                m_useNvencDirect = false;
                m_activeCodec = candidates[i];
                m_activeEncoderName = VendorShortName(encVendorId) + L" MF HW";
                initialized = true;
                break;
            }
        }
        if (!initialized) {
            errMsg = mfErr;
            ReleaseMfNv12Pool();
        }
    }

    if (!initialized) {
        ReleaseCrossGpuResources();
        m_capture.Shutdown();
        return false;
    }

    LARGE_INTEGER freq{}, start{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    m_qpcFreq = freq.QuadPart;
    m_startQpc = start.QuadPart;

    m_framesEncoded.store(0);
    m_audioChunks.store(0);
    m_stopFlag.store(false);
    m_workerError.clear();
    {
        std::lock_guard<std::mutex> lock(m_bookmarkMutex);
        m_bookmarks.clear();
    }

    if (hasAudio) {
        std::wstring audErr;
        if (!m_audio.Start(
                m_cfg.captureSystemAudio,
                m_cfg.captureMic,
                m_cfg.micDeviceId,
                m_cfg.micVolumePct,
                m_startQpc,
                m_qpcFreq,
                [this](const int16_t* pcm, size_t frames, int64_t pts100ns) {
                    if (m_writer.WriteAudioSample(pcm, frames, pts100ns, AudioMixer::kSampleRate, AudioMixer::kChannels)) {
                        m_audioChunks.fetch_add(1);
                    }
                },
                audErr
            )) {
            LogError(L"Audio", audErr.empty() ? L"Audio capture failed to start." : audErr, L"file=" + m_currentFile);
        }
    }

    m_recording.store(true);
    m_worker = std::thread(&Recorder::WorkerThread, this);
    return true;
}

bool Recorder::AddBookmark(double& outSec, size_t& outCount) {
    outSec = 0.0;
    outCount = 0;
    if (!m_recording.load() || m_qpcFreq <= 0) return false;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double sec = static_cast<double>(now.QuadPart - m_startQpc) / static_cast<double>(m_qpcFreq);
    if (sec < 0.0) sec = 0.0;

    std::lock_guard<std::mutex> lock(m_bookmarkMutex);
    m_bookmarks.push_back(sec);
    outSec = sec;
    outCount = m_bookmarks.size();
    return true;
}

RecordStats Recorder::Stop() {
    RecordStats stats;
    stats.filePath = m_currentFile;
    stats.width = m_capture.GetOutputWidth();
    stats.height = m_capture.GetOutputHeight();
    stats.captureAdapterName = m_capture.GetAdapterName();
    stats.encodeAdapterName = m_encodeAdapterName;
    stats.adapterName = m_encodeAdapterName;
    stats.crossGpuTransfer = m_crossGpu;
    stats.fragmentedMp4 = m_writer.IsFragmented();
    stats.actualCodec = m_activeCodec;
    stats.encoderName = m_activeEncoderName;
    stats.mftName = m_writer.GetActiveMftName();
    stats.subfolder = m_activeSubfolder;

    if (!m_recording.load()) return stats;

    m_stopFlag.store(true);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_audio.Stop();
    if (m_useNvencDirect) {
        m_encoder.Flush();
    }
    if (!m_writer.Finalize()) {
        LogError(L"Mp4Writer", L"Finalize failed.", m_currentFile);
    }
    stats.workerError = m_workerError;
    {
        std::lock_guard<std::mutex> lock(m_bookmarkMutex);
        stats.bookmarks = m_bookmarks;
        m_bookmarks.clear();
    }

    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    stats.durationSec = static_cast<double>(end.QuadPart - m_startQpc) / static_cast<double>(m_qpcFreq);
    stats.framesEncoded = m_framesEncoded.load();
    stats.audioChunks = m_audioChunks.load();
    if (stats.durationSec > 0.0) {
        stats.avgFps = static_cast<double>(stats.framesEncoded) / stats.durationSec;
    }

    m_encoder.Shutdown();
    ReleaseMfNv12Pool();
    ReleaseCrossGpuResources();
    m_capture.Shutdown();
    m_recording.store(false);
    TrimIdleMemory();
    return stats;
}

ScreenshotResult Recorder::CaptureScreenshotDuringRecording(const AppConfig& cfg, const std::wstring& customPath) {
    return SaveScreenshotFromCapture(m_capture, cfg, customPath);
}

void Recorder::WorkerThread() {
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!hTimer) {
        hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    const double framePeriodSec = 1.0 / static_cast<double>(m_cfg.fps);
    const int64_t framePeriod100ns = static_cast<int64_t>(10000000.0 / static_cast<double>(m_cfg.fps));
    const int64_t framePeriodQpc = static_cast<int64_t>(static_cast<double>(m_qpcFreq) * framePeriodSec);

    int slot = 0;
    int64_t nextQpc = m_startQpc;
    std::vector<uint8_t> packet;
    int loggedErrors = 0;
    constexpr int kMaxWorkerLogsPerSession = 3;

    auto recordWorkerErr = [&](const std::wstring& msg) {
        if (m_workerError.empty()) m_workerError = msg;
        if (loggedErrors < kMaxWorkerLogsPerSession) {
            ++loggedErrors;
            std::wstring ctx = L"encoder=" + m_activeEncoderName + L" adapter=" + m_encodeAdapterName;
            LogError(L"Recorder", msg, ctx);
        }
    };

    while (!m_stopFlag.load()) {
        // Non-blocking acquire: grab latest updated desktop frame if ready, else reuse last frame.
        bool timeout = false, fatal = false;
        m_capture.AcquireFrame(0, &timeout, &fatal);
        if (fatal) {
            recordWorkerErr(L"Fatal DXGI AcquireFrame error.");
        }

        if (m_capture.HasValidFrame()) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            int64_t pts100ns = ((now.QuadPart - m_startQpc) * 10000000LL) / m_qpcFreq;
            if (pts100ns < 0) pts100ns = 0;

            if (m_useNvencDirect) {
                ID3D11Texture2D* nv12 = m_encoder.GetSlotTexture(slot);
                if (PrepareNv12ForEncode(nv12)) {
                    bool isKey = false;
                    std::wstring err;
                    if (m_encoder.EncodeSlot(slot, pts100ns, packet, isKey, err)) {
                        if (!packet.empty()) {
                            if (m_writer.WriteVideoSample(packet.data(), packet.size(), pts100ns, framePeriod100ns, isKey)) {
                                m_framesEncoded.fetch_add(1);
                            } else {
                                recordWorkerErr(L"WriteVideoSample failed.");
                            }
                        }
                    } else {
                        recordWorkerErr(err.empty() ? L"NVENC EncodeSlot failed." : err);
                    }
                    slot = (slot + 1) % NvencEncoder::kPoolSize;
                }
            } else {
                ID3D11Texture2D* nv12 = m_mfNv12Pool[slot].Get();
                if (nv12 && PrepareNv12ForEncode(nv12)) {
                    if (m_writer.WriteVideoTexture(nv12, pts100ns, framePeriod100ns)) {
                        m_framesEncoded.fetch_add(1);
                    } else {
                        recordWorkerErr(L"WriteVideoTexture failed.");
                    }
                    slot = (slot + 1) % NvencEncoder::kPoolSize;
                }
            }
        }

        nextQpc += framePeriodQpc;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        int64_t remainingQpc = nextQpc - now.QuadPart;
        if (remainingQpc > 0) {
            int64_t wait100ns = (remainingQpc * 10000000LL) / m_qpcFreq;
            if (hTimer && wait100ns > 2000) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait100ns;
                SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(hTimer, 100);
            } else {
                Sleep(1);
            }
        } else if (remainingQpc < -framePeriodQpc * 4) {
            // Reset pacing after severe hitch instead of bursting frames.
            nextQpc = now.QuadPart;
        }
    }

    if (hTimer) CloseHandle(hTimer);
    timeEndPeriod(1);
}

} // namespace zframe
