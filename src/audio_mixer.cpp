#include "audio_mixer.h"
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <wrl/client.h>
#include <deque>
#include <cmath>
#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace zframe {

namespace {

const GUID kSubTypePcm = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
const GUID kSubTypeFloat = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

inline float SoftLimit(float x) {
    float a = std::fabs(x);
    if (a <= 0.9f) return x;
    float limited = 0.9f + 0.1f * std::tanh((a - 0.9f) * 10.0f);
    return (x >= 0.0f) ? limited : -limited;
}

struct CaptureStream {
    ComPtr<IMMDevice>           device;
    ComPtr<IAudioClient>        client;
    ComPtr<IAudioCaptureClient> cap;
    uint32_t srcRate     = 48000;
    uint32_t srcChannels = 2;
    uint32_t blockAlign  = 8;
    bool     isFloat     = true;
    bool     isInt16     = false;
    bool     active      = false;

    // Resampled 48kHz stereo interleaved float buffer.
    std::deque<float> fifo; // pairs of L, R
    double phase = 0.0;
    std::vector<float> pendingFrames; // pairs of L, R in source rate

    void Close() {
        if (client && active) client->Stop();
        active = false;
        cap.Reset();
        client.Reset();
        device.Reset();
        fifo.clear();
        pendingFrames.clear();
        phase = 0.0;
    }

    bool Open(IMMDeviceEnumerator* en, EDataFlow flow, bool loopback, const std::wstring& deviceId) {
        HRESULT hr = E_FAIL;
        if (!deviceId.empty() && !loopback) {
            hr = en->GetDevice(deviceId.c_str(), &device);
        }
        if (FAILED(hr)) {
            hr = en->GetDefaultAudioEndpoint(flow, loopback ? eConsole : eConsole, &device);
        }
        if (FAILED(hr) || !device) return false;

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr) || !client) return false;

        WAVEFORMATEX* pwfx = nullptr;
        hr = client->GetMixFormat(&pwfx);
        if (FAILED(hr) || !pwfx) return false;

        srcRate = pwfx->nSamplesPerSec;
        srcChannels = pwfx->nChannels;
        blockAlign = pwfx->nBlockAlign;
        isFloat = false;
        isInt16 = false;

        if (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && pwfx->wBitsPerSample == 32) {
            isFloat = true;
        } else if (pwfx->wFormatTag == WAVE_FORMAT_PCM && pwfx->wBitsPerSample == 16) {
            isInt16 = true;
        } else if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pwfx->cbSize >= 22) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
            if (IsEqualGUID(ext->SubFormat, kSubTypeFloat) && pwfx->wBitsPerSample == 32) {
                isFloat = true;
            } else if (IsEqualGUID(ext->SubFormat, kSubTypePcm) && pwfx->wBitsPerSample == 16) {
                isInt16 = true;
            }
        }

        DWORD streamFlags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        REFERENCE_TIME bufferDur = 2000000; // 200ms
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, bufferDur, 0, pwfx, nullptr);
        CoTaskMemFree(pwfx);
        if (FAILED(hr)) return false;

        hr = client->GetService(IID_PPV_ARGS(&cap));
        if (FAILED(hr) || !cap) return false;

        hr = client->Start();
        if (FAILED(hr)) return false;

        active = true;
        return true;
    }

    void Pump(float gain) {
        if (!active || !cap) return;

        UINT32 packetFrames = 0;
        while (SUCCEEDED(cap->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            if (FAILED(cap->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr))) break;

            bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
            pendingFrames.reserve(pendingFrames.size() + static_cast<size_t>(numFrames) * 2);

            for (UINT32 i = 0; i < numFrames; ++i) {
                float l = 0.0f, r = 0.0f;
                if (!silent) {
                    const uint8_t* framePtr = data + static_cast<size_t>(i) * blockAlign;
                    if (isFloat) {
                        const float* f = reinterpret_cast<const float*>(framePtr);
                        l = f[0] * gain;
                        r = (srcChannels >= 2 ? f[1] : f[0]) * gain;
                    } else if (isInt16) {
                        const int16_t* s = reinterpret_cast<const int16_t*>(framePtr);
                        l = (static_cast<float>(s[0]) / 32768.0f) * gain;
                        r = (static_cast<float>(srcChannels >= 2 ? s[1] : s[0]) / 32768.0f) * gain;
                    }
                }
                pendingFrames.push_back(l);
                pendingFrames.push_back(r);
            }

            cap->ReleaseBuffer(numFrames);
        }

        // Linear resample to 48kHz stereo.
        const size_t availIn = pendingFrames.size() / 2;
        if (availIn == 0) return;

        if (srcRate == AudioMixer::kSampleRate) {
            for (float v : pendingFrames) fifo.push_back(v);
            pendingFrames.clear();
            phase = 0.0;
        } else {
            const double step = static_cast<double>(srcRate) / static_cast<double>(AudioMixer::kSampleRate);
            size_t consumed = 0;
            while (phase + 1.0 < static_cast<double>(availIn)) {
                size_t i0 = static_cast<size_t>(phase);
                size_t i1 = i0 + 1;
                float t = static_cast<float>(phase - static_cast<double>(i0));
                float l = pendingFrames[i0 * 2 + 0] * (1.0f - t) + pendingFrames[i1 * 2 + 0] * t;
                float r = pendingFrames[i0 * 2 + 1] * (1.0f - t) + pendingFrames[i1 * 2 + 1] * t;
                fifo.push_back(l);
                fifo.push_back(r);
                phase += step;
                consumed = i1;
            }
            if (consumed > 0) {
                pendingFrames.erase(pendingFrames.begin(), pendingFrames.begin() + static_cast<ptrdiff_t>(consumed * 2));
                phase -= static_cast<double>(consumed);
            }
        }

        // Prevent runaway latency if capture stalls slightly (cap at ~200ms).
        constexpr size_t kMaxFifoFloats = AudioMixer::kSampleRate / 5 * 2;
        while (fifo.size() > kMaxFifoFloats) {
            fifo.pop_front();
            fifo.pop_front();
        }
    }
};

} // namespace

std::vector<AudioDeviceInfo> AudioMixer::EnumerateMicDevices() {
    std::vector<AudioDeviceInfo> list;
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ComPtr<IMMDeviceEnumerator> en;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        ComPtr<IMMDeviceCollection> col;
        if (SUCCEEDED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col))) {
            UINT count = 0;
            col->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (FAILED(col->Item(i, &dev))) continue;

                LPWSTR id = nullptr;
                dev->GetId(&id);

                AudioDeviceInfo info;
                if (id) {
                    info.id = id;
                    CoTaskMemFree(id);
                }

                ComPtr<IPropertyStore> store;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store))) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                        info.friendlyName = pv.pwszVal;
                    }
                    PropVariantClear(&pv);
                }
                if (info.friendlyName.empty()) info.friendlyName = L"Microphone " + std::to_wstring(i + 1);
                list.push_back(std::move(info));
            }
        }
    }

    if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
    return list;
}

AudioMixer::~AudioMixer() {
    Stop();
}

bool AudioMixer::Start(bool captureSystem, bool captureMic, const std::wstring& micDeviceId, int micVolumePct,
                       int64_t startQpc, int64_t qpcFreq, ChunkCallback onChunk, std::wstring& errMsg) {
    Stop();
    if (!captureSystem && !captureMic) return true;

    m_captureSystem = captureSystem;
    m_captureMic = captureMic;
    m_micDeviceId = micDeviceId;
    m_micGain = std::clamp(micVolumePct, 0, 200) / 100.0f;
    m_startQpc = startQpc;
    m_qpcFreq = (qpcFreq > 0) ? qpcFreq : 1;
    m_onChunk = std::move(onChunk);
    m_stopFlag.store(false);
    m_running.store(true);

    m_thread = std::thread(&AudioMixer::ThreadMain, this);
    return true;
}

void AudioMixer::Stop() {
    m_stopFlag.store(true);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_running.store(false);
}

void AudioMixer::ThreadMain() {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIndex = 0;
    HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    ComPtr<IMMDeviceEnumerator> en;
    CaptureStream sysStream, micStream;

    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        if (m_captureSystem) sysStream.Open(en.Get(), eRender, true, L"");
        if (m_captureMic)    micStream.Open(en.Get(), eCapture, false, m_micDeviceId);
    }

    std::vector<int16_t> outBuf(kChunkFrames * kChannels, 0);
    int64_t emittedFrames = 0;

    while (!m_stopFlag.load()) {
        if (sysStream.active) sysStream.Pump(1.0f);
        if (micStream.active) micStream.Pump(m_micGain);

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double elapsedSec = static_cast<double>(now.QuadPart - m_startQpc) / static_cast<double>(m_qpcFreq);
        if (elapsedSec < 0.0) elapsedSec = 0.0;
        int64_t targetFrames = static_cast<int64_t>(elapsedSec * static_cast<double>(kSampleRate));

        while (targetFrames - emittedFrames >= static_cast<int64_t>(kChunkFrames)) {
            for (size_t i = 0; i < kChunkFrames; ++i) {
                float sl = 0.0f, sr = 0.0f;
                if (sysStream.fifo.size() >= 2) {
                    sl = sysStream.fifo.front(); sysStream.fifo.pop_front();
                    sr = sysStream.fifo.front(); sysStream.fifo.pop_front();
                }
                float ml = 0.0f, mr = 0.0f;
                if (micStream.fifo.size() >= 2) {
                    ml = micStream.fifo.front(); micStream.fifo.pop_front();
                    mr = micStream.fifo.front(); micStream.fifo.pop_front();
                }

                float l = SoftLimit(sl + ml);
                float r = SoftLimit(sr + mr);
                outBuf[i * 2 + 0] = static_cast<int16_t>(std::clamp(l * 32767.0f, -32768.0f, 32767.0f));
                outBuf[i * 2 + 1] = static_cast<int16_t>(std::clamp(r * 32767.0f, -32768.0f, 32767.0f));
            }

            int64_t pts100ns = (emittedFrames * 10000000LL) / static_cast<int64_t>(kSampleRate);
            if (m_onChunk) m_onChunk(outBuf.data(), kChunkFrames, pts100ns);
            emittedFrames += static_cast<int64_t>(kChunkFrames);
        }

        Sleep(5);
    }

    sysStream.Close();
    micStream.Close();
    if (hTask) AvRevertMmThreadCharacteristics(hTask);
    if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
}

} // namespace zframe
