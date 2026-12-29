#pragma once
#include "config.h"
#include "d3d_capture.h"
#include "nvenc_encoder.h"
#include "audio_mixer.h"
#include "mp4_writer.h"
#include "screenshot.h"
#include <atomic>
#include <string>
#include <thread>

namespace nvsnap {

struct RecordStats {
    uint64_t framesEncoded = 0;
    uint64_t audioChunks   = 0;
    double   durationSec   = 0.0;
    double   avgFps        = 0.0;
    UINT     width         = 0;
    UINT     height        = 0;
    bool     fragmentedMp4 = false;
    std::wstring filePath;
    std::wstring adapterName;
};

class Recorder {
public:
    Recorder() = default;
    ~Recorder();

    bool Start(const AppConfig& cfg, std::wstring& errMsg, const std::wstring& customPath = L"");
    RecordStats Stop();

    bool IsRecording() const { return m_recording.load(); }
    std::wstring GetCurrentFile() const { return m_currentFile; }

    // Safe to call while recording is active — reuses m_capture's latest GPU texture.
    ScreenshotResult CaptureScreenshotDuringRecording(const AppConfig& cfg, const std::wstring& customPath = L"");

private:
    void WorkerThread();

    AppConfig     m_cfg;
    D3DCapture    m_capture;
    NvencEncoder  m_encoder;
    AudioMixer    m_audio;
    Mp4Writer     m_writer;

    std::atomic<bool>     m_recording{ false };
    std::atomic<bool>     m_stopFlag{ false };
    std::atomic<uint64_t> m_framesEncoded{ 0 };
    std::atomic<uint64_t> m_audioChunks{ 0 };
    std::thread           m_worker;

    int64_t      m_startQpc = 0;
    int64_t      m_qpcFreq  = 1;
    std::wstring m_currentFile;
    std::wstring m_workerError;
};

} // namespace nvsnap
