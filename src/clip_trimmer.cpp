#include "clip_trimmer.h"
#include "config.h"
#include "error_log.h"
#include "memory_trim.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <mmsystem.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <sstream>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace zframe {

namespace {

std::wstring FormatTimeSec(double sec) {
    if (sec < 0.0) sec = 0.0;
    int totalTenths = static_cast<int>(std::llround(sec * 10.0));
    int tenths = totalTenths % 10;
    int totalSec = totalTenths / 10;
    int s = totalSec % 60;
    int m = (totalSec / 60) % 60;
    int h = totalSec / 3600;
    wchar_t buf[32]{};
    if (h > 0) swprintf_s(buf, L"%d:%02d:%02d.%d", h, m, s, tenths);
    else       swprintf_s(buf, L"%02d:%02d.%d", m, s, tenths);
    return buf;
}

std::wstring FileBaseName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? path.substr(slash + 1) : path;
}

std::wstring FileDirName(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? path.substr(0, slash) : L"";
}

bool FileExists(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD a = GetFileAttributesW(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

bool IsHevcType(IMFMediaType* mt) {
    if (!mt) return false;
    GUID sub{};
    return SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &sub)) && IsEqualGUID(sub, MFVideoFormat_HEVC);
}

void AddRounded(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

enum TrimCtrlId : int {
    ID_BTN_PLAY = 6001,
    ID_BTN_IN,
    ID_BTN_OUT,
    ID_BTN_PREV_MK,
    ID_BTN_NEXT_MK,
    ID_BTN_EXPORT,
    ID_BTN_FOLDER,
    ID_BTN_OPEN,
    ID_BTN_DELETE
};

constexpr UINT WM_TRIM_FRAME = WM_APP + 20;
constexpr UINT WM_TRIM_STOP  = WM_APP + 21;

struct AudioRing {
    static constexpr int kBufCount = 12;
    HWAVEOUT hOut = nullptr;
    WAVEHDR  hdrs[kBufCount]{};
    std::vector<uint8_t> data[kBufCount];
    int nextIdx = 0;

    bool Open(uint32_t sampleRate, uint32_t channels) {
        Close();
        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = static_cast<WORD>(channels);
        wfx.nSamplesPerSec = sampleRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = static_cast<WORD>(channels * 2);
        wfx.nAvgBytesPerSec = sampleRate * wfx.nBlockAlign;
        if (waveOutOpen(&hOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            hOut = nullptr;
            return false;
        }
        return true;
    }

    void Write(const uint8_t* bytes, size_t size) {
        if (!hOut || !bytes || size == 0) return;
        WAVEHDR& h = hdrs[nextIdx];
        if (h.dwFlags & WHDR_PREPARED) {
            // Wait briefly if ring slot is still playing.
            for (int w = 0; w < 20 && !(h.dwFlags & WHDR_DONE); ++w) Sleep(2);
            waveOutUnprepareHeader(hOut, &h, sizeof(h));
        }
        data[nextIdx].assign(bytes, bytes + size);
        ZeroMemory(&h, sizeof(h));
        h.lpData = reinterpret_cast<LPSTR>(data[nextIdx].data());
        h.dwBufferLength = static_cast<DWORD>(size);
        if (waveOutPrepareHeader(hOut, &h, sizeof(h)) == MMSYSERR_NOERROR) {
            waveOutWrite(hOut, &h, sizeof(h));
        }
        nextIdx = (nextIdx + 1) % kBufCount;
    }

    void Close() {
        if (!hOut) return;
        waveOutReset(hOut);
        for (int i = 0; i < kBufCount; ++i) {
            if (hdrs[i].dwFlags & WHDR_PREPARED) {
                waveOutUnprepareHeader(hOut, &hdrs[i], sizeof(hdrs[i]));
            }
            ZeroMemory(&hdrs[i], sizeof(hdrs[i]));
            data[i].clear();
        }
        waveOutClose(hOut);
        hOut = nullptr;
        nextIdx = 0;
    }
};

} // namespace

std::wstring BuildNextClipPath(const std::wstring& srcPath) {
    std::wstring dir = FileDirName(srcPath);
    std::wstring name = FileBaseName(srcPath);
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos) ? name.substr(0, dot) : name;
    std::wstring ext  = (dot != std::wstring::npos) ? name.substr(dot) : L".mp4";

    for (int i = 1; i <= 999; ++i) {
        wchar_t suffix[32]{};
        swprintf_s(suffix, L"_clip%02d%s", i, ext.c_str());
        std::wstring cand = dir.empty() ? (stem + suffix) : AppConfig::JoinPath(dir, stem + suffix);
        if (!FileExists(cand)) return cand;
    }
    return dir.empty() ? (stem + L"_clip.mp4") : AppConfig::JoinPath(dir, stem + L"_clip.mp4");
}

bool ExportTrimmedClip(const std::wstring& srcPath,
                       const std::wstring& dstPath,
                       double startSec,
                       double endSec,
                       std::wstring& errMsg) {
    errMsg.clear();
    if (!FileExists(srcPath)) {
        errMsg = L"Source video file does not exist.";
        return false;
    }
    if (endSec <= startSec + 0.05) {
        errMsg = L"Selected trim range is too short.";
        return false;
    }

    std::wstring dstDir = FileDirName(dstPath);
    if (!dstDir.empty() && !AppConfig::EnsureDirectoryForCapture(dstDir, errMsg)) {
        return false;
    }

    HRESULT mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(mfHr)) {
        errMsg = L"MFStartup failed.";
        return false;
    }

    bool ok = false;
    {
        ComPtr<IMFSourceReader> reader;
        HRESULT hr = MFCreateSourceReaderFromURL(srcPath.c_str(), nullptr, &reader);
        if (FAILED(hr) || !reader) {
            errMsg = L"Failed to open source video for trimming.";
            MFShutdown();
            return false;
        }

        DWORD vidIdx = MAXDWORD, audIdx = MAXDWORD;
        ComPtr<IMFMediaType> vidType, audType;

        for (DWORD s = 0; s < 8; ++s) {
            ComPtr<IMFMediaType> mt;
            if (FAILED(reader->GetNativeMediaType(s, 0, &mt)) || !mt) break;
            GUID major{};
            if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
            if (IsEqualGUID(major, MFMediaType_Video) && vidIdx == MAXDWORD) {
                vidIdx = s;
                vidType = mt;
            } else if (IsEqualGUID(major, MFMediaType_Audio) && audIdx == MAXDWORD) {
                audIdx = s;
                audType = mt;
            }
        }

        if (vidIdx == MAXDWORD || !vidType) {
            errMsg = L"Source file has no readable video stream.";
            MFShutdown();
            return false;
        }

        auto tryContainer = [&](const GUID& containerGuid, ComPtr<IMFSinkWriter>& outWriter, DWORD& outVid, DWORD& outAud) -> HRESULT {
            outWriter.Reset();
            outVid = MAXDWORD;
            outAud = MAXDWORD;

            ComPtr<IMFAttributes> attrs;
            HRESULT h = MFCreateAttributes(&attrs, 2);
            if (FAILED(h)) return h;
            attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, containerGuid);

            h = MFCreateSinkWriterFromURL(dstPath.c_str(), nullptr, attrs.Get(), &outWriter);
            if (FAILED(h)) return h;

            h = outWriter->AddStream(vidType.Get(), &outVid);
            if (FAILED(h)) return h;
            h = outWriter->SetInputMediaType(outVid, vidType.Get(), nullptr);
            if (FAILED(h)) return h;

            if (audIdx != MAXDWORD && audType) {
                h = outWriter->AddStream(audType.Get(), &outAud);
                if (FAILED(h)) return h;
                h = outWriter->SetInputMediaType(outAud, audType.Get(), nullptr);
                if (FAILED(h)) return h;
            }
            return outWriter->BeginWriting();
        };

        ComPtr<IMFSinkWriter> writer;
        DWORD outVid = MAXDWORD, outAud = MAXDWORD;
        bool hevc = IsHevcType(vidType.Get());

        hr = tryContainer(hevc ? MFTranscodeContainerType_MPEG4 : MFTranscodeContainerType_FMPEG4, writer, outVid, outAud);
        if (FAILED(hr)) {
            hr = tryContainer(hevc ? MFTranscodeContainerType_FMPEG4 : MFTranscodeContainerType_MPEG4, writer, outVid, outAud);
        }
        if (FAILED(hr) || !writer) {
            errMsg = AppConfig::FormatWritePermissionHint(dstDir, static_cast<DWORD>(hr & 0xFFFF));
            if (hr != HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) &&
                hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) &&
                hr != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
                std::wstringstream ss;
                ss << L"Failed to initialize clip writer (0x" << std::hex << hr << L").";
                errMsg = ss.str();
            }
            MFShutdown();
            return false;
        }

        const LONGLONG start100ns = static_cast<LONGLONG>(std::max(0.0, startSec) * 10000000.0);
        const LONGLONG end100ns   = static_cast<LONGLONG>(endSec * 10000000.0);

        if (start100ns > 0) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_I8;
            pv.hVal.QuadPart = start100ns;
            reader->SetCurrentPosition(GUID_NULL, pv);
            PropVariantClear(&pv);
        }

        bool started = false;
        bool videoDone = false;
        bool audioDone = (outAud == MAXDWORD);
        LONGLONG basePts = 0;
        uint64_t vidSamples = 0;

        while (!videoDone || !audioDone) {
            DWORD streamIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &streamIdx, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (!sample) continue;

            if (streamIdx == vidIdx) {
                if (!started) {
                    UINT32 isClean = 0;
                    sample->GetUINT32(MFSampleExtension_CleanPoint, &isClean);
                    if (isClean || start100ns == 0) {
                        started = true;
                        basePts = ts;
                    } else {
                        continue;
                    }
                }
                if (ts > end100ns) {
                    videoDone = true;
                    continue;
                }
                if (ts < basePts) continue;
                sample->SetSampleTime(ts - basePts);
                if (SUCCEEDED(writer->WriteSample(outVid, sample.Get()))) {
                    ++vidSamples;
                }
            } else if (streamIdx == audIdx && outAud != MAXDWORD) {
                if (!started) continue;
                if (ts > end100ns) {
                    audioDone = true;
                    continue;
                }
                if (ts < basePts) continue;
                sample->SetSampleTime(ts - basePts);
                writer->WriteSample(outAud, sample.Get());
            }
        }

        HRESULT finHr = writer->Finalize();
        writer.Reset();
        reader.Reset();

        if (SUCCEEDED(finHr) && vidSamples > 0) {
            ok = true;
        } else {
            DeleteFileW(dstPath.c_str());
            errMsg = (vidSamples == 0)
                ? L"No video frames found in selected range."
                : L"Failed to finalize trimmed clip.";
        }
    }

    MFShutdown();
    return ok;
}

struct ClipTrimmerWindow::Impl {
    HINSTANCE hInst = nullptr;
    HWND      hwnd  = nullptr;
    HFONT     font  = nullptr;
    ULONG_PTR gdiTok = 0;

    std::wstring videoPath;
    std::wstring lastExportedPath;
    std::wstring statusText;
    std::vector<double> bookmarks;

    bool   mfStarted = false;
    ComPtr<IMFSourceReader> reader;
    DWORD  vidIdx = MAXDWORD;
    DWORD  audIdx = MAXDWORD;
    UINT   vidW = 0, vidH = 0;
    uint32_t audRate = 48000, audCh = 2;
    double durationSec = 0.0;
    double curSec = 0.0;
    double inSec = 0.0;
    double outSec = 0.0;

    std::mutex frameMutex;
    std::vector<uint8_t> frameRgb32;
    UINT frameW = 0, frameH = 0;

    std::atomic<bool> playing{ false };
    std::atomic<bool> stopPlay{ false };
    std::thread playThread;
    AudioRing audio;

    // Layout
    UINT dpi = 96;
    RECT previewRect{};
    RECT timelineRect{};
    int  dragMode = 0; // 0=none, 1=playhead, 2=in, 3=out
    int  S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }

    double XToSec(int x) const {
        int w = std::max(1L, timelineRect.right - timelineRect.left);
        double t = std::clamp(static_cast<double>(x - timelineRect.left) / static_cast<double>(w), 0.0, 1.0);
        return t * durationSec;
    }

    int SecToX(double sec) const {
        if (durationSec <= 0.0) return timelineRect.left;
        double t = std::clamp(sec / durationSec, 0.0, 1.0);
        return timelineRect.left + static_cast<int>(t * static_cast<double>(timelineRect.right - timelineRect.left));
    }

    void StopPlayback() {
        stopPlay.store(true);
        if (playThread.joinable()) playThread.join();
        playing.store(false);
        audio.Close();
        if (hwnd) SetDlgItemTextW(hwnd, ID_BTN_PLAY, L"Play");
    }

    void CloseReader() {
        StopPlayback();
        reader.Reset();
        vidIdx = MAXDWORD;
        audIdx = MAXDWORD;
        vidW = vidH = 0;
        durationSec = 0.0;
        curSec = inSec = outSec = 0.0;
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            frameRgb32.clear();
            frameW = frameH = 0;
        }
        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
    }

    bool DecodeSingleVideoFrameAt(double targetSec) {
        if (!reader || vidIdx == MAXDWORD) return false;
        targetSec = std::clamp(targetSec, 0.0, std::max(0.0, durationSec));
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_I8;
        pv.hVal.QuadPart = static_cast<LONGLONG>(targetSec * 10000000.0);
        reader->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);

        LONGLONG wantPts = static_cast<LONGLONG>(targetSec * 10000000.0);
        for (int i = 0; i < 180; ++i) {
            DWORD sIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(reader->ReadSample(vidIdx, 0, &sIdx, &flags, &ts, &sample))) break;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample) continue;

            if (ts + 200000LL < wantPts && i < 120) continue; // step forward toward requested timestamp
            CopySampleToFrame(sample.Get());
            curSec = std::clamp(static_cast<double>(ts) / 10000000.0, 0.0, durationSec);
            return true;
        }
        return false;
    }

    void CopySampleToFrame(IMFSample* sample) {
        if (!sample || vidW == 0 || vidH == 0) return;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return;
        BYTE* ptr = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (FAILED(buf->Lock(&ptr, &maxLen, &curLen)) || !ptr) return;

        size_t rowBytes = static_cast<size_t>(vidW) * 4;
        size_t needed = rowBytes * vidH;
        if (curLen >= needed) {
            std::lock_guard<std::mutex> lock(frameMutex);
            frameRgb32.resize(needed);
            std::memcpy(frameRgb32.data(), ptr, needed);
            frameW = vidW;
            frameH = vidH;
        }
        buf->Unlock();
    }

    bool LoadVideo(const std::wstring& path, const std::vector<double>& marks) {
        CloseReader();
        videoPath = path;
        lastExportedPath.clear();
        bookmarks = marks;
        std::sort(bookmarks.begin(), bookmarks.end());

        if (!FileExists(path)) {
            statusText = L"File not found or was deleted.";
            if (hwnd) {
                SetWindowTextW(hwnd, L"ZFrame Clip Trimmer");
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return false;
        }

        if (!mfStarted) {
            if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
                statusText = L"Failed to start Media Foundation.";
                return false;
            }
            mfStarted = true;
        }

        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        if (attrs) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader);
        if (FAILED(hr) || !reader) {
            CloseReader();
            statusText = L"Failed to open video file.";
            return false;
        }

        for (DWORD s = 0; s < 8; ++s) {
            ComPtr<IMFMediaType> mt;
            if (FAILED(reader->GetNativeMediaType(s, 0, &mt)) || !mt) break;
            GUID major{};
            if (FAILED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) continue;
            if (IsEqualGUID(major, MFMediaType_Video) && vidIdx == MAXDWORD) {
                vidIdx = s;
                MFVideoArea area{};
                UINT32 areaSize = 0;
                if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
                    areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                    vidW = static_cast<UINT>(area.Area.cx);
                    vidH = static_cast<UINT>(area.Area.cy);
                } else {
                    MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &vidW, &vidH);
                }
            } else if (IsEqualGUID(major, MFMediaType_Audio) && audIdx == MAXDWORD) {
                audIdx = s;
            }
        }

        if (vidIdx == MAXDWORD || vidW == 0 || vidH == 0) {
            CloseReader();
            statusText = L"No readable video stream found.";
            return false;
        }

        // Request RGB32 output for GDI+ preview.
        ComPtr<IMFMediaType> vOut;
        MFCreateMediaType(&vOut);
        vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (FAILED(reader->SetCurrentMediaType(vidIdx, nullptr, vOut.Get()))) {
            CloseReader();
            statusText = L"Could not initialize video decoder.";
            return false;
        }

        ComPtr<IMFMediaType> actualV;
        if (SUCCEEDED(reader->GetCurrentMediaType(vidIdx, &actualV)) && actualV) {
            UINT aw = 0, ah = 0;
            if (SUCCEEDED(MFGetAttributeSize(actualV.Get(), MF_MT_FRAME_SIZE, &aw, &ah)) && aw > 0 && ah > 0) {
                vidW = aw;
                vidH = ah;
            }
        }

        if (audIdx != MAXDWORD) {
            ComPtr<IMFMediaType> aOut;
            MFCreateMediaType(&aOut);
            aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            if (FAILED(reader->SetCurrentMediaType(audIdx, nullptr, aOut.Get()))) {
                audIdx = MAXDWORD;
            } else {
                audRate = 48000;
                audCh = 2;
            }
        }

        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_UI8) durationSec = static_cast<double>(pv.uhVal.QuadPart) / 10000000.0;
            else if (pv.vt == VT_I8) durationSec = static_cast<double>(pv.hVal.QuadPart) / 10000000.0;
        }
        PropVariantClear(&pv);

        inSec = 0.0;
        outSec = durationSec;
        curSec = 0.0;
        DecodeSingleVideoFrameAt(0.0);

        std::wstringstream ss;
        ss << L"Loaded " << FileBaseName(path) << L"  (" << vidW << L"x" << vidH << L", " << FormatTimeSec(durationSec);
        if (!bookmarks.empty()) ss << L", " << bookmarks.size() << L" bookmark(s)";
        ss << L")";
        statusText = ss.str();

        if (hwnd) {
            std::wstring title = L"ZFrame Clip Trimmer - " + FileBaseName(path);
            SetWindowTextW(hwnd, title.c_str());
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return true;
    }

    void StartPlayback() {
        if (!reader || vidIdx == MAXDWORD || playing.load()) return;
        if (curSec >= durationSec - 0.1) curSec = inSec;

        stopPlay.store(false);
        playing.store(true);
        if (hwnd) SetDlgItemTextW(hwnd, ID_BTN_PLAY, L"Pause");

        playThread = std::thread([this]() {
            double startPos = curSec;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_I8;
            pv.hVal.QuadPart = static_cast<LONGLONG>(startPos * 10000000.0);
            reader->SetCurrentPosition(GUID_NULL, pv);
            PropVariantClear(&pv);

            if (audIdx != MAXDWORD) {
                audio.Open(audRate, audCh);
            }

            LARGE_INTEGER freq{}, t0{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
            LONGLONG baseTs = -1;

            while (!stopPlay.load()) {
                DWORD sIdx = 0, flags = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> sample;
                HRESULT hr = reader->ReadSample(MF_SOURCE_READER_ANY_STREAM, 0, &sIdx, &flags, &ts, &sample);
                if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                if (!sample) continue;

                if (sIdx == vidIdx) {
                    if (baseTs < 0) {
                        baseTs = ts;
                        QueryPerformanceCounter(&t0);
                    }
                    double targetWall = static_cast<double>(ts - baseTs) / 10000000.0;
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    double elapsed = static_cast<double>(now.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
                    double waitMs = (targetWall - elapsed) * 1000.0;
                    if (waitMs > 1.5 && waitMs < 500.0) {
                        Sleep(static_cast<DWORD>(waitMs));
                    }
                    CopySampleToFrame(sample.Get());
                    curSec = std::clamp(static_cast<double>(ts) / 10000000.0, 0.0, durationSec);
                    if (hwnd) PostMessageW(hwnd, WM_TRIM_FRAME, 0, 0);
                } else if (sIdx == audIdx) {
                    ComPtr<IMFMediaBuffer> buf;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                        BYTE* ptr = nullptr;
                        DWORD mx = 0, ln = 0;
                        if (SUCCEEDED(buf->Lock(&ptr, &mx, &ln)) && ptr && ln > 0) {
                            audio.Write(ptr, ln);
                            buf->Unlock();
                        }
                    }
                }
            }

            audio.Close();
            playing.store(false);
            if (!stopPlay.load() && hwnd) {
                PostMessageW(hwnd, WM_TRIM_STOP, 0, 0);
            }
        });
    }

    void ExportCurrentSelection() {
        if (videoPath.empty() || !FileExists(videoPath)) {
            statusText = L"Source video is missing.";
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        StopPlayback();

        std::wstring dst = BuildNextClipPath(videoPath);
        std::wstring err;
        bool ok = ExportTrimmedClip(videoPath, dst, inSec, outSec, err);
        if (ok) {
            lastExportedPath = dst;
            statusText = L"Exported: " + FileBaseName(dst) + L"  (" + FormatTimeSec(outSec - inSec) + L" lossless)";
        } else {
            LogError(L"ClipTrimmer", err, videoPath);
            statusText = L"Export failed: " + err;
            MessageBoxW(hwnd, err.c_str(), L"ZFrame Clip Trimmer", MB_ICONERROR | MB_OK);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void JumpBookmark(int dir) {
        if (bookmarks.empty()) return;
        StopPlayback();
        double target = curSec;
        if (dir > 0) {
            auto it = std::upper_bound(bookmarks.begin(), bookmarks.end(), curSec + 0.05);
            target = (it != bookmarks.end()) ? *it : bookmarks.front();
        } else {
            auto it = std::lower_bound(bookmarks.begin(), bookmarks.end(), curSec - 0.05);
            target = (it != bookmarks.begin()) ? *std::prev(it) : bookmarks.back();
        }
        DecodeSingleVideoFrameAt(target);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void DeleteOriginalFile() {
        if (videoPath.empty()) return;
        std::wstring msg = L"Permanently delete the original recording?\n\n" + videoPath;
        if (MessageBoxW(hwnd, msg.c_str(), L"Delete Original", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        std::wstring target = videoPath;
        CloseReader(); // Release all handles before deleting.
        if (DeleteFileW(target.c_str())) {
            videoPath.clear();
            statusText = L"Deleted original recording.";
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;
        } else {
            statusText = L"Could not delete original file (error " + std::to_wstring(GetLastError()) + L").";
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void Paint(HDC hdc) {
        RECT cr{};
        GetClientRect(hwnd, &cr);
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;
        if (cw <= 0 || ch <= 0) return;

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ old = SelectObject(mem, bmp);

        Gdiplus::Graphics g(mem);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(Gdiplus::Color(255, 16, 19, 25));

        // Preview background
        Gdiplus::SolidBrush pvBg(Gdiplus::Color(255, 9, 11, 15));
        g.FillRectangle(&pvBg,
                        static_cast<INT>(previewRect.left),
                        static_cast<INT>(previewRect.top),
                        static_cast<INT>(previewRect.right - previewRect.left),
                        static_cast<INT>(previewRect.bottom - previewRect.top));

        // Draw decoded RGB32 frame letterboxed
        {
            std::lock_guard<std::mutex> lock(frameMutex);
            if (!frameRgb32.empty() && frameW > 0 && frameH > 0) {
                int pw = previewRect.right - previewRect.left;
                int ph = previewRect.bottom - previewRect.top;
                double scale = std::min(static_cast<double>(pw) / frameW, static_cast<double>(ph) / frameH);
                int dw = static_cast<int>(frameW * scale);
                int dh = static_cast<int>(frameH * scale);
                int dx = previewRect.left + (pw - dw) / 2;
                int dy = previewRect.top + (ph - dh) / 2;

                Gdiplus::Bitmap frameBmp(static_cast<INT>(frameW), static_cast<INT>(frameH),
                                         static_cast<INT>(frameW * 4), PixelFormat32bppRGB, frameRgb32.data());
                g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
                g.DrawImage(&frameBmp, dx, dy, dw, dh);
            } else {
                Gdiplus::Font ef(L"Segoe UI", static_cast<float>(S(13)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                Gdiplus::SolidBrush eb(Gdiplus::Color(180, 148, 163, 184));
                Gdiplus::StringFormat sf;
                sf.SetAlignment(Gdiplus::StringAlignmentCenter);
                sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
                g.DrawString(L"No video loaded — use Open File... to choose an MP4.",
                             -1, &ef,
                             Gdiplus::RectF(static_cast<float>(previewRect.left), static_cast<float>(previewRect.top),
                                            static_cast<float>(previewRect.right - previewRect.left),
                                            static_cast<float>(previewRect.bottom - previewRect.top)),
                             &sf, &eb);
            }
        }

        // Info readout line above timeline
        Gdiplus::Font tf(L"Segoe UI Semibold", static_cast<float>(S(12)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush fg(Gdiplus::Color(240, 241, 245, 249));
        Gdiplus::SolidBrush muted(Gdiplus::Color(200, 148, 163, 184));
        std::wstring timeStr = FormatTimeSec(curSec) + L"  /  " + FormatTimeSec(durationSec);
        std::wstring selStr  = L"Selected: " + FormatTimeSec(inSec) + L" -> " + FormatTimeSec(outSec) +
                               L"  (" + FormatTimeSec(std::max(0.0, outSec - inSec)) + L")";
        g.DrawString(timeStr.c_str(), -1, &tf, Gdiplus::PointF(static_cast<float>(timelineRect.left), static_cast<float>(timelineRect.top - S(22))), &fg);
        Gdiplus::StringFormat rf;
        rf.SetAlignment(Gdiplus::StringAlignmentFar);
        g.DrawString(selStr.c_str(), -1, &tf,
                     Gdiplus::RectF(static_cast<float>(timelineRect.left), static_cast<float>(timelineRect.top - S(22)),
                                    static_cast<float>(timelineRect.right - timelineRect.left), static_cast<float>(S(18))),
                     &rf, &muted);

        // Timeline track
        float tx = static_cast<float>(timelineRect.left);
        float ty = static_cast<float>(timelineRect.top);
        float tw = static_cast<float>(timelineRect.right - timelineRect.left);
        float th = static_cast<float>(timelineRect.bottom - timelineRect.top);

        Gdiplus::GraphicsPath trackPath;
        AddRounded(trackPath, tx, ty, tw, th, static_cast<float>(S(5)));
        Gdiplus::SolidBrush trackBg(Gdiplus::Color(255, 30, 36, 48));
        g.FillPath(&trackBg, &trackPath);

        if (durationSec > 0.0) {
            float xIn = static_cast<float>(SecToX(inSec));
            float xOut = static_cast<float>(SecToX(outSec));
            float xCur = static_cast<float>(SecToX(curSec));

            // Selected range highlight
            Gdiplus::SolidBrush selBg(Gdiplus::Color(90, 56, 189, 248));
            g.FillRectangle(&selBg, xIn, ty + 1.0f, std::max(2.0f, xOut - xIn), th - 2.0f);

            // In / Out handles
            Gdiplus::SolidBrush handleCol(Gdiplus::Color(255, 56, 189, 248));
            g.FillRectangle(&handleCol, xIn - S(3), ty - S(2), static_cast<float>(S(6)), th + S(4));
            g.FillRectangle(&handleCol, xOut - S(3), ty - S(2), static_cast<float>(S(6)), th + S(4));

            // Yellow bookmark dots
            Gdiplus::SolidBrush bmCol(Gdiplus::Color(255, 250, 204, 21));
            Gdiplus::Pen bmRing(Gdiplus::Color(220, 15, 23, 42), 1.5f);
            float cy = ty + th * 0.5f;
            float br = static_cast<float>(S(5));
            for (double bm : bookmarks) {
                float bx = static_cast<float>(SecToX(bm));
                g.FillEllipse(&bmCol, bx - br, cy - br, br * 2.0f, br * 2.0f);
                g.DrawEllipse(&bmRing, bx - br, cy - br, br * 2.0f, br * 2.0f);
            }

            // Playhead needle
            Gdiplus::Pen phPen(Gdiplus::Color(255, 248, 250, 252), 2.0f);
            g.DrawLine(&phPen, xCur, ty - S(5), xCur, ty + th + S(5));
        }

        // Status line at bottom
        Gdiplus::Font sfFont(L"Segoe UI", static_cast<float>(S(11)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        g.DrawString(statusText.c_str(), -1, &sfFont,
                     Gdiplus::PointF(static_cast<float>(S(14)), static_cast<float>(ch - S(24))), &muted);

        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }

    void LayoutControls() {
        if (!hwnd) return;
        RECT cr{};
        GetClientRect(hwnd, &cr);
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;

        previewRect = RECT{ S(14), S(12), cw - S(14), ch - S(130) };
        timelineRect = RECT{ S(14), ch - S(96), cw - S(14), ch - S(68) };

        int y = ch - S(56);
        int x = S(14);
        auto place = [&](int id, int w) {
            HWND c = GetDlgItem(hwnd, id);
            if (c) SetWindowPos(c, nullptr, x, y, S(w), S(26), SWP_NOZORDER);
            x += S(w) + S(6);
        };
        place(ID_BTN_PLAY,    70);
        place(ID_BTN_IN,      68);
        place(ID_BTN_OUT,     72);
        place(ID_BTN_PREV_MK, 64);
        place(ID_BTN_NEXT_MK, 64);
        place(ID_BTN_EXPORT,  92);
        place(ID_BTN_FOLDER,  86);
        place(ID_BTN_OPEN,    80);
        place(ID_BTN_DELETE,  104);
    }
};

namespace {
ClipTrimmerWindow::Impl* g_trim = nullptr;

LRESULT CALLBACK TrimWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_trim) return DefWindowProcW(hwnd, msg, wp, lp);
    auto* t = g_trim;

    switch (msg) {
    case WM_SIZE:
        t->LayoutControls();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        t->Paint(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_TRIM_FRAME:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_TRIM_STOP:
        SetDlgItemTextW(hwnd, ID_BTN_PLAY, L"Play");
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_LBUTTONDOWN: {
        if (t->durationSec <= 0.0) return 0;
        POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        RECT hitR = t->timelineRect;
        InflateRect(&hitR, t->S(8), t->S(8));
        if (!PtInRect(&hitR, pt)) return 0;

        t->StopPlayback();

        // Click near bookmark dot snaps playhead straight to it.
        for (double bm : t->bookmarks) {
            if (std::abs(pt.x - t->SecToX(bm)) <= t->S(8)) {
                t->DecodeSingleVideoFrameAt(bm);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }

        int dIn  = std::abs(pt.x - t->SecToX(t->inSec));
        int dOut = std::abs(pt.x - t->SecToX(t->outSec));
        if (dIn <= t->S(10) && dIn <= dOut) t->dragMode = 2;
        else if (dOut <= t->S(10)) t->dragMode = 3;
        else t->dragMode = 1;

        SetCapture(hwnd);
        double s = t->XToSec(pt.x);
        if (t->dragMode == 2) t->inSec = std::min(s, std::max(0.0, t->outSec - 0.1));
        else if (t->dragMode == 3) t->outSec = std::max(s, std::min(t->durationSec, t->inSec + 0.1));
        t->DecodeSingleVideoFrameAt(t->dragMode == 2 ? t->inSec : (t->dragMode == 3 ? t->outSec : s));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (t->dragMode == 0 || t->durationSec <= 0.0) return 0;
        POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        double s = t->XToSec(pt.x);
        if (t->dragMode == 2) {
            t->inSec = std::min(s, std::max(0.0, t->outSec - 0.1));
            t->curSec = t->inSec;
        } else if (t->dragMode == 3) {
            t->outSec = std::max(s, std::min(t->durationSec, t->inSec + 0.1));
            t->curSec = t->outSec;
        } else {
            t->curSec = s;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONUP:
        if (t->dragMode != 0) {
            int m = t->dragMode;
            t->dragMode = 0;
            ReleaseCapture();
            t->DecodeSingleVideoFrameAt(m == 2 ? t->inSec : (m == 3 ? t->outSec : t->curSec));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_KEYDOWN: {
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wp == VK_SPACE) {
            if (t->playing.load()) t->StopPlayback(); else t->StartPlayback();
        } else if (wp == VK_LEFT || wp == VK_RIGHT) {
            t->StopPlayback();
            double delta = (wp == VK_RIGHT ? 1.0 : -1.0) * (shift ? 5.0 : 1.0);
            t->DecodeSingleVideoFrameAt(t->curSec + delta);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == VK_OEM_4) { // '['
            t->inSec = std::min(t->curSec, std::max(0.0, t->outSec - 0.1));
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == VK_OEM_6) { // ']'
            t->outSec = std::max(t->curSec, std::min(t->durationSec, t->inSec + 0.1));
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == VK_RETURN || (ctrl && wp == 'E')) {
            t->ExportCurrentSelection();
        }
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_BTN_PLAY:
            if (t->playing.load()) t->StopPlayback(); else t->StartPlayback();
            break;
        case ID_BTN_IN:
            t->inSec = std::min(t->curSec, std::max(0.0, t->outSec - 0.1));
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case ID_BTN_OUT:
            t->outSec = std::max(t->curSec, std::min(t->durationSec, t->inSec + 0.1));
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case ID_BTN_PREV_MK: t->JumpBookmark(-1); break;
        case ID_BTN_NEXT_MK: t->JumpBookmark(1); break;
        case ID_BTN_EXPORT:  t->ExportCurrentSelection(); break;
        case ID_BTN_FOLDER: {
            std::wstring p = !t->lastExportedPath.empty() ? t->lastExportedPath : t->videoPath;
            std::wstring dir = FileDirName(p);
            if (!dir.empty()) ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case ID_BTN_OPEN: {
            t->StopPlayback();
            IFileOpenDialog* dlg = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
                COMDLG_FILTERSPEC filt[] = { { L"MP4 Video (*.mp4)", L"*.mp4" } };
                dlg->SetFileTypes(1, filt);
                if (SUCCEEDED(dlg->Show(hwnd))) {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(dlg->GetResult(&item))) {
                        PWSTR path = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                            t->LoadVideo(path, {});
                            CoTaskMemFree(path);
                        }
                        item->Release();
                    }
                }
                dlg->Release();
            }
            break;
        }
        case ID_BTN_DELETE:
            t->DeleteOriginalFile();
            break;
        }
        return 0;

    case WM_CLOSE:
        t->CloseReader();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        t->CloseReader();
        t->hwnd = nullptr;
        TrimIdleMemory();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

ClipTrimmerWindow::~ClipTrimmerWindow() {
    Close();
}

void ClipTrimmerWindow::Close() {
    if (m_hwnd && IsWindow(m_hwnd)) {
        DestroyWindow(m_hwnd);
    }
    m_hwnd = nullptr;
    if (m_impl) {
        m_impl->CloseReader();
        if (m_impl->font) DeleteObject(m_impl->font);
        if (m_impl->gdiTok) Gdiplus::GdiplusShutdown(m_impl->gdiTok);
        if (g_trim == m_impl) g_trim = nullptr;
        delete m_impl;
        m_impl = nullptr;
    }
}

bool ClipTrimmerWindow::Open(HINSTANCE hInst, HICON iconBig, HICON iconSmall,
                             const std::wstring& videoPath,
                             const std::vector<double>& bookmarks) {
    if (m_impl && m_impl->hwnd && IsWindow(m_impl->hwnd)) {
        m_impl->LoadVideo(videoPath, bookmarks);
        ShowWindow(m_impl->hwnd, SW_RESTORE);
        SetForegroundWindow(m_impl->hwnd);
        return true;
    }

    Close();
    m_impl = new Impl();
    m_impl->hInst = hInst;
    g_trim = m_impl;

    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&m_impl->gdiTok, &input, nullptr) != Gdiplus::Ok) {
        Close();
        return false;
    }

    static bool s_reg = false;
    const wchar_t* cls = L"ZFrameClipTrimmerClass";
    if (!s_reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = TrimWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        s_reg = true;
    }

    HDC sc = GetDC(nullptr);
    m_impl->dpi = sc ? static_cast<UINT>(GetDeviceCaps(sc, LOGPIXELSX)) : 96;
    if (m_impl->dpi < 96) m_impl->dpi = 96;
    if (sc) ReleaseDC(nullptr, sc);

    int winW = m_impl->S(860);
    int winH = m_impl->S(560);
    int sx = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;

    m_hwnd = CreateWindowExW(
        0, cls, L"ZFrame Clip Trimmer",
        WS_OVERLAPPEDWINDOW,
        sx, sy, winW, winH,
        nullptr, nullptr, hInst, nullptr
    );
    if (!m_hwnd) {
        Close();
        return false;
    }
    m_impl->hwnd = m_hwnd;
    if (iconBig)   SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig));
    if (iconSmall) SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall));

    m_impl->font = CreateFontW(-MulDiv(12, m_impl->dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    auto mkBtn = [&](const wchar_t* text, int id) {
        HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                 0, 0, 60, 26, m_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(m_impl->font), TRUE);
    };
    mkBtn(L"Play", ID_BTN_PLAY);
    mkBtn(L"Set In [", ID_BTN_IN);
    mkBtn(L"Set Out ]", ID_BTN_OUT);
    mkBtn(L"< Mark", ID_BTN_PREV_MK);
    mkBtn(L"Mark >", ID_BTN_NEXT_MK);
    mkBtn(L"Export Clip", ID_BTN_EXPORT);
    mkBtn(L"Open Folder", ID_BTN_FOLDER);
    mkBtn(L"Open File...", ID_BTN_OPEN);
    mkBtn(L"Delete Original", ID_BTN_DELETE);

    m_impl->LayoutControls();
    if (!videoPath.empty()) {
        m_impl->LoadVideo(videoPath, bookmarks);
    } else {
        m_impl->statusText = L"Use Open File... to load an MP4 video.";
    }

    ShowWindow(m_hwnd, SW_SHOW);
    SetForegroundWindow(m_hwnd);
    return true;
}

} // namespace zframe
