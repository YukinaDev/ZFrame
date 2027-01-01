#pragma once
#include "config.h"
#include "d3d_capture.h"
#include "nvenc_encoder.h"
#include "audio_mixer.h"
#include "mp4_writer.h"
#include "screenshot.h"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace zframe {

struct RecordStats {
    uint64_t framesEncoded = 0;
    uint64_t audioChunks   = 0;
    double   durationSec   = 0.0;
    double   avgFps        = 0.0;
    UINT     width         = 0;
    UINT     height        = 0;
    bool     fragmentedMp4 = false;
    bool     crossGpuTransfer = false;
    VideoCodec   actualCodec = VideoCodec::HEVC;
    std::wstring encoderName;
    std::wstring mftName;
    std::wstring filePath;
    std::wstring captureAdapterName;
    std::wstring encodeAdapterName;
    std::wstring adapterName;
    std::wstring subfolder;
    std::wstring workerError;
    std::vector<double> bookmarks;
};

class Recorder {
public:
    Recorder() = default;
    ~Recorder();

    bool Start(const AppConfig& cfg, std::wstring& errMsg, const std::wstring& customPath = L"");
    RecordStats Stop();

    bool IsRecording() const { return m_recording.load(); }
    bool AddBookmark(double& outSec, size_t& outCount);
    HMONITOR     GetCaptureMonitor() const { return m_capture.GetMonitor(); }
    bool         IsWindowCapture() const { return m_capture.IsWindowCapture(); }
    UINT         GetOutputWidth() const { return m_capture.GetOutputWidth(); }
    UINT         GetOutputHeight() const { return m_capture.GetOutputHeight(); }
    std::wstring GetCurrentFile() const { return m_currentFile; }
    std::wstring GetActiveSubfolder() const { return m_activeSubfolder; }
    std::wstring GetActiveEncoderName() const { return m_activeEncoderName; }
    VideoCodec   GetActiveCodec() const { return m_activeCodec; }

    // Safe to call while recording is active — reuses m_capture's latest GPU texture.
    ScreenshotResult CaptureScreenshotDuringRecording(const AppConfig& cfg, const std::wstring& customPath = L"");

private:
    bool InitMfNv12Pool(ID3D11Device* dev, UINT width, UINT height);
    void ReleaseMfNv12Pool();
    bool InitCrossGpuResources(LUID targetLuid, UINT width, UINT height, std::wstring& errMsg);
    void ReleaseCrossGpuResources();
    bool PrepareNv12ForEncode(ID3D11Texture2D* targetNv12Tex);
    void WorkerThread();

    AppConfig     m_cfg;
    D3DCapture    m_capture;
    NvencEncoder  m_encoder;
    AudioMixer    m_audio;
    Mp4Writer     m_writer;

    bool m_useNvencDirect = true;
    bool m_crossGpu       = false;
    std::wstring m_encodeAdapterName;
    Microsoft::WRL::ComPtr<ID3D11Device>        m_encodeDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_encodeContext;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>     m_capNv12Gpu;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>     m_capNv12Staging;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>     m_encNv12Staging;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>     m_mfNv12Pool[NvencEncoder::kPoolSize];
    VideoCodec   m_activeCodec = VideoCodec::HEVC;
    std::wstring m_activeEncoderName;
    std::wstring m_activeSubfolder;

    std::atomic<bool>     m_recording{ false };
    std::atomic<bool>     m_stopFlag{ false };
    std::atomic<uint64_t> m_framesEncoded{ 0 };
    std::atomic<uint64_t> m_audioChunks{ 0 };
    std::thread           m_worker;
    std::mutex            m_bookmarkMutex;
    std::vector<double>   m_bookmarks;

    int64_t      m_startQpc = 0;
    int64_t      m_qpcFreq  = 1;
    std::wstring m_currentFile;
    std::wstring m_workerError;
};

} // namespace zframe
