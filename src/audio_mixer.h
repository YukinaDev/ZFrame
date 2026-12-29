#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

namespace nvsnap {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring friendlyName;
};

class AudioMixer {
public:
    using ChunkCallback = std::function<void(const int16_t* interleavedStereo, size_t frameCount, int64_t pts100ns)>;

    static constexpr uint32_t kSampleRate = 48000;
    static constexpr uint32_t kChannels   = 2;
    static constexpr size_t   kChunkFrames = 480; // 10ms @ 48kHz

    static std::vector<AudioDeviceInfo> EnumerateMicDevices();

    AudioMixer() = default;
    ~AudioMixer();

    bool Start(bool captureSystem, bool captureMic, const std::wstring& micDeviceId, int micVolumePct,
               int64_t startQpc, int64_t qpcFreq, ChunkCallback onChunk, std::wstring& errMsg);
    void Stop();

    bool IsRunning() const { return m_running.load(); }

private:
    void ThreadMain();

    bool          m_captureSystem = true;
    bool          m_captureMic    = true;
    std::wstring  m_micDeviceId;
    float         m_micGain       = 1.0f;
    int64_t       m_startQpc      = 0;
    int64_t       m_qpcFreq       = 1;
    ChunkCallback m_onChunk;

    std::atomic<bool> m_stopFlag{ false };
    std::atomic<bool> m_running{ false };
    std::thread       m_thread;
};

} // namespace nvsnap
