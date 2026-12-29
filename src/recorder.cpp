#include "recorder.h"
#include <mmsystem.h>
#include <cwchar>

namespace nvsnap {

namespace {
std::wstring BuildVideoPath(const AppConfig& cfg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t file[128]{};
    swprintf_s(file, L"NVSnap_%04u%02u%02u_%02u%02u%02u.mp4",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    return cfg.outputDir + L"\\" + file;
}
} // namespace

Recorder::~Recorder() {
    if (m_recording.load()) {
        Stop();
    }
}

bool Recorder::Start(const AppConfig& cfg, std::wstring& errMsg, const std::wstring& customPath) {
    if (m_recording.load()) {
        errMsg = L"Đang quay video rồi.";
        return false;
    }

    m_cfg = cfg;
    m_currentFile = customPath.empty() ? BuildVideoPath(cfg) : customPath;
    if (!customPath.empty()) {
        size_t slash = customPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            AppConfig::EnsureDirectoryExists(customPath.substr(0, slash));
        }
    } else {
        AppConfig::EnsureDirectoryExists(cfg.outputDir);
    }

    if (!m_capture.Initialize(true, errMsg, &m_cfg)) {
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

    if (!m_encoder.Initialize(m_capture.GetDevice(), outW, outH, m_cfg, errMsg)) {
        m_capture.Shutdown();
        return false;
    }

    bool hasAudio = m_cfg.captureSystemAudio || m_cfg.captureMic;
    if (!m_writer.Initialize(
            m_currentFile,
            m_cfg.codec,
            outW,
            outH,
            m_cfg.fps,
            m_encoder.GetSequenceHeader(),
            hasAudio,
            AudioMixer::kSampleRate,
            AudioMixer::kChannels,
            errMsg)) {
        m_encoder.Shutdown();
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

    if (hasAudio) {
        std::wstring audErr;
        m_audio.Start(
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
        );
    }

    m_recording.store(true);
    m_worker = std::thread(&Recorder::WorkerThread, this);
    return true;
}

RecordStats Recorder::Stop() {
    RecordStats stats;
    stats.filePath = m_currentFile;
    stats.width = m_capture.GetOutputWidth();
    stats.height = m_capture.GetOutputHeight();
    stats.adapterName = m_capture.GetAdapterName();
    stats.fragmentedMp4 = m_writer.IsFragmented();

    if (!m_recording.load()) return stats;

    m_stopFlag.store(true);
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_audio.Stop();
    m_encoder.Flush();
    m_writer.Finalize();

    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    stats.durationSec = static_cast<double>(end.QuadPart - m_startQpc) / static_cast<double>(m_qpcFreq);
    stats.framesEncoded = m_framesEncoded.load();
    stats.audioChunks = m_audioChunks.load();
    if (stats.durationSec > 0.0) {
        stats.avgFps = static_cast<double>(stats.framesEncoded) / stats.durationSec;
    }

    m_encoder.Shutdown();
    m_capture.Shutdown();
    m_recording.store(false);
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

    while (!m_stopFlag.load()) {
        // Non-blocking acquire: grab latest updated desktop frame if ready, else reuse last frame.
        bool timeout = false, fatal = false;
        m_capture.AcquireFrame(0, &timeout, &fatal);

        if (m_capture.HasValidFrame()) {
            ID3D11Texture2D* nv12 = m_encoder.GetSlotTexture(slot);
            if (m_capture.ConvertBgraToNv12(nv12)) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                int64_t pts100ns = ((now.QuadPart - m_startQpc) * 10000000LL) / m_qpcFreq;
                if (pts100ns < 0) pts100ns = 0;

                bool isKey = false;
                std::wstring err;
                if (m_encoder.EncodeSlot(slot, pts100ns, packet, isKey, err)) {
                    if (!packet.empty()) {
                        m_writer.WriteVideoSample(packet.data(), packet.size(), pts100ns, framePeriod100ns, isKey);
                        m_framesEncoded.fetch_add(1);
                    }
                } else {
                    m_workerError = err;
                }
                slot = (slot + 1) % NvencEncoder::kPoolSize;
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

} // namespace nvsnap
