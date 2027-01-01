#include "clip_trimmer.h"
#include "config.h"
#include "error_log.h"
#include "memory_trim.h"
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <objbase.h>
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
#include <memory>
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
    static constexpr int kBufCount = 24;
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

    void Write(const uint8_t* bytes, size_t size, const std::atomic<bool>& stopFlag) {
        if (!hOut || !bytes || size == 0 || stopFlag.load()) return;
        WAVEHDR& h = hdrs[nextIdx];
        if (h.dwFlags & WHDR_PREPARED) {
            // Wait briefly if ring slot is still playing.
            for (int w = 0; w < 60 && !(h.dwFlags & WHDR_DONE) && !stopFlag.load(); ++w) Sleep(2);
            if (stopFlag.load()) return;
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

bool BenchmarkTrimDecoder(const std::wstring& path,
                          bool& outHwDxva,
                          uint32_t& outFrames,
                          double& outFps,
                          std::wstring& errMsg) {
    outHwDxva = false;
    outFrames = 0;
    outFps = 0.0;
    errMsg.clear();

    if (!FileExists(path)) {
        errMsg = L"Video file does not exist.";
        return false;
    }

    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        errMsg = L"MFStartup failed.";
        return false;
    }

    bool ok = false;
    {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, &created, &ctx);
        if (FAILED(hr) || !dev || !ctx) {
            errMsg = L"D3D11CreateDevice failed.";
            MFShutdown();
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt)) && mt) mt->SetMultithreadProtected(TRUE);

        UINT resetTok = 0;
        ComPtr<IMFDXGIDeviceManager> dxgiMgr;
        hr = MFCreateDXGIDeviceManager(&resetTok, &dxgiMgr);
        if (FAILED(hr) || !dxgiMgr || FAILED(dxgiMgr->ResetDevice(dev.Get(), resetTok))) {
            errMsg = L"MFCreateDXGIDeviceManager failed.";
            MFShutdown();
            return false;
        }

        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 3);
        if (attrs) {
            attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiMgr.Get());
            attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);
        }

        ComPtr<IMFSourceReader> reader;
        hr = MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader);
        if (FAILED(hr) || !reader) {
            errMsg = L"MFCreateSourceReaderFromURL failed.";
            MFShutdown();
            return false;
        }

        DWORD vidIdx = MAXDWORD;
        for (DWORD s = 0; s < 8; ++s) {
            ComPtr<IMFMediaType> type;
            if (FAILED(reader->GetNativeMediaType(s, 0, &type)) || !type) break;
            GUID major{};
            if (SUCCEEDED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) && IsEqualGUID(major, MFMediaType_Video)) {
                vidIdx = s;
                break;
            }
        }
        if (vidIdx == MAXDWORD) {
            errMsg = L"No video stream found.";
            MFShutdown();
            return false;
        }

        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(vidIdx, TRUE);

        ComPtr<IMFMediaType> vOut;
        MFCreateMediaType(&vOut);
        vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        hr = reader->SetCurrentMediaType(vidIdx, nullptr, vOut.Get());
        if (FAILED(hr)) {
            std::wstringstream ss;
            ss << L"SetCurrentMediaType(NV12) failed (0x" << std::hex << hr << L").";
            errMsg = ss.str();
            MFShutdown();
            return false;
        }

        ComPtr<ID3D11Texture2D> dstTex;
        UINT dstW = 0, dstH = 0;
        DXGI_FORMAT dstFmt = DXGI_FORMAT_UNKNOWN;

        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        while (outFrames < 150) {
            DWORD sIdx = 0, sFlags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(vidIdx, 0, &sIdx, &sFlags, &ts, &sample);
            if (FAILED(hr)) {
                std::wstringstream ss;
                ss << L"ReadSample failed (0x" << std::hex << hr << L").";
                errMsg = ss.str();
                break;
            }
            if (sFlags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample) continue;

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && buf) {
                ComPtr<IMFDXGIBuffer> dxgiBuf;
                if (SUCCEEDED(buf.As(&dxgiBuf)) && dxgiBuf) {
                    ComPtr<ID3D11Texture2D> srcTex;
                    if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&srcTex))) && srcTex) {
                        outHwDxva = true;
                        UINT subIdx = 0;
                        dxgiBuf->GetSubresourceIndex(&subIdx);
                        D3D11_TEXTURE2D_DESC sd{};
                        srcTex->GetDesc(&sd);
                        if (!dstTex || dstW != sd.Width || dstH != sd.Height || dstFmt != sd.Format) {
                            dstTex.Reset();
                            D3D11_TEXTURE2D_DESC td{};
                            td.Width = sd.Width;
                            td.Height = sd.Height;
                            td.MipLevels = 1;
                            td.ArraySize = 1;
                            td.Format = sd.Format;
                            td.SampleDesc.Count = 1;
                            td.Usage = D3D11_USAGE_DEFAULT;
                            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &dstTex))) {
                                dstW = sd.Width;
                                dstH = sd.Height;
                                dstFmt = sd.Format;
                            }
                        }
                        if (dstTex) {
                            ctx->CopySubresourceRegion(dstTex.Get(), 0, 0, 0, 0, srcTex.Get(), subIdx, nullptr);
                        }
                    }
                }
            }
            ++outFrames;
        }

        QueryPerformanceCounter(&t1);
        double elapsed = static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        if (elapsed > 0.0 && outFrames > 0) {
            outFps = static_cast<double>(outFrames) / elapsed;
        }
        ctx->ClearState();
        ctx->Flush();
        ok = (outFrames > 0 && errMsg.empty());
    }

    MFShutdown();
    return ok;
}

bool TestTrimPlaybackPacing(const std::wstring& path,
                            double startSec,
                            double testDurSec,
                            uint32_t& outPresented,
                            double& outWallFps,
                            std::wstring& errMsg) {
    outPresented = 0;
    outWallFps = 0.0;
    errMsg.clear();

    if (!FileExists(path)) {
        errMsg = L"Video file does not exist.";
        return false;
    }
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        errMsg = L"MFStartup failed.";
        return false;
    }

    bool ok = false;
    {
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created{};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &dev, &created, &ctx)) ||
            !dev || !ctx) {
            errMsg = L"D3D11CreateDevice failed.";
            MFShutdown();
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(dev.As(&mt)) && mt) mt->SetMultithreadProtected(TRUE);

        UINT resetTok = 0;
        ComPtr<IMFDXGIDeviceManager> dxgiMgr;
        if (FAILED(MFCreateDXGIDeviceManager(&resetTok, &dxgiMgr)) || !dxgiMgr || FAILED(dxgiMgr->ResetDevice(dev.Get(), resetTok))) {
            errMsg = L"MFCreateDXGIDeviceManager failed.";
            MFShutdown();
            return false;
        }

        std::thread worker([&]() {
            HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            timeBeginPeriod(1);

            ComPtr<IMFAttributes> attrs;
            MFCreateAttributes(&attrs, 3);
            if (attrs) {
                attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiMgr.Get());
                attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
                attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);
            }

            ComPtr<IMFSourceReader> vReader;
            if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &vReader)) || !vReader) {
                errMsg = L"Worker MFCreateSourceReaderFromURL failed.";
            } else {
                DWORD vidIdx = MAXDWORD;
                for (DWORD s = 0; s < 8; ++s) {
                    ComPtr<IMFMediaType> t;
                    if (FAILED(vReader->GetNativeMediaType(s, 0, &t)) || !t) break;
                    GUID maj{};
                    if (SUCCEEDED(t->GetGUID(MF_MT_MAJOR_TYPE, &maj)) && IsEqualGUID(maj, MFMediaType_Video)) {
                        vidIdx = s;
                        break;
                    }
                }
                if (vidIdx == MAXDWORD) {
                    errMsg = L"No video stream found.";
                } else {
                    vReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
                    vReader->SetStreamSelection(vidIdx, TRUE);

                    ComPtr<IMFMediaType> vOut;
                    MFCreateMediaType(&vOut);
                    vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                    if (FAILED(vReader->SetCurrentMediaType(vidIdx, nullptr, vOut.Get()))) {
                        errMsg = L"Worker SetCurrentMediaType(NV12) failed.";
                    } else {
                        PROPVARIANT pv;
                        PropVariantInit(&pv);
                        pv.vt = VT_I8;
                        pv.hVal.QuadPart = static_cast<LONGLONG>(std::max(0.0, startSec) * 10000000.0);
                        vReader->SetCurrentPosition(GUID_NULL, pv);
                        PropVariantClear(&pv);

                        ComPtr<IMFSample> firstSample;
                        double firstSec = startSec;
                        if (startSec > 0.0) {
                            while (true) {
                                DWORD si = 0, fl = 0;
                                LONGLONG ts = 0;
                                ComPtr<IMFSample> s;
                                if (FAILED(vReader->ReadSample(vidIdx, 0, &si, &fl, &ts, &s)) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                                if (!s) continue;
                                double vs = static_cast<double>(ts) / 10000000.0;
                                if (vs >= startSec - 0.02) {
                                    firstSample = s;
                                    firstSec = vs;
                                    break;
                                }
                            }
                        }

                        ComPtr<ID3D11Texture2D> dstTex;
                        UINT dstW = 0, dstH = 0;
                        DXGI_FORMAT dstFmt = DXGI_FORMAT_UNKNOWN;

                        LARGE_INTEGER freq{}, tStart{}, tNow{};
                        QueryPerformanceFrequency(&freq);
                        QueryPerformanceCounter(&tStart);
                        auto clockSecNow = [&]() -> double {
                            LARGE_INTEGER n{};
                            QueryPerformanceCounter(&n);
                            return startSec + static_cast<double>(n.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
                        };

                        int droppedConsec = 0;
                        while (true) {
                            ComPtr<IMFSample> sample;
                            double vidSec = 0.0;
                            if (firstSample) {
                                sample = firstSample;
                                firstSample.Reset();
                                vidSec = firstSec;
                            } else {
                                DWORD si = 0, fl = 0;
                                LONGLONG ts = 0;
                                HRESULT hr = vReader->ReadSample(vidIdx, 0, &si, &fl, &ts, &sample);
                                if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                                if (!sample) continue;
                                vidSec = static_cast<double>(ts) / 10000000.0;
                            }

                            QueryPerformanceCounter(&tNow);
                            double elapsedWall = static_cast<double>(tNow.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
                            if (elapsedWall >= testDurSec) break;

                            double delta = vidSec - clockSecNow();
                            if (delta < -0.025 && droppedConsec < 4) {
                                ++droppedConsec;
                                continue;
                            }
                            droppedConsec = 0;

                            if (delta > 0.5) {
                                LARGE_INTEGER anchor{};
                                QueryPerformanceCounter(&anchor);
                                tStart.QuadPart = anchor.QuadPart - static_cast<LONGLONG>((vidSec - startSec) * static_cast<double>(freq.QuadPart));
                            } else {
                                while (true) {
                                    double rem = vidSec - clockSecNow();
                                    if (rem <= 0.001) break;
                                    DWORD sl = (rem > 0.006) ? 4u : 1u;
                                    Sleep(sl);
                                }
                            }

                            ComPtr<IMFMediaBuffer> buf;
                            if (SUCCEEDED(sample->GetBufferByIndex(0, &buf)) && buf) {
                                ComPtr<IMFDXGIBuffer> db;
                                if (SUCCEEDED(buf.As(&db)) && db) {
                                    ComPtr<ID3D11Texture2D> srcTex;
                                    if (SUCCEEDED(db->GetResource(IID_PPV_ARGS(&srcTex))) && srcTex) {
                                        UINT subIdx = 0;
                                        db->GetSubresourceIndex(&subIdx);
                                        D3D11_TEXTURE2D_DESC sd{};
                                        srcTex->GetDesc(&sd);
                                        if (!dstTex || dstW != sd.Width || dstH != sd.Height || dstFmt != sd.Format) {
                                            dstTex.Reset();
                                            D3D11_TEXTURE2D_DESC td{};
                                            td.Width = sd.Width;
                                            td.Height = sd.Height;
                                            td.MipLevels = 1;
                                            td.ArraySize = 1;
                                            td.Format = sd.Format;
                                            td.SampleDesc.Count = 1;
                                            td.Usage = D3D11_USAGE_DEFAULT;
                                            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                                            if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &dstTex))) {
                                                dstW = sd.Width;
                                                dstH = sd.Height;
                                                dstFmt = sd.Format;
                                            }
                                        }
                                        if (dstTex) {
                                            ctx->CopySubresourceRegion(dstTex.Get(), 0, 0, 0, 0, srcTex.Get(), subIdx, nullptr);
                                        }
                                    }
                                }
                            }
                            ++outPresented;
                        }

                        QueryPerformanceCounter(&tNow);
                        double wall = static_cast<double>(tNow.QuadPart - tStart.QuadPart) / static_cast<double>(freq.QuadPart);
                        if (wall > 0.0) outWallFps = static_cast<double>(outPresented) / wall;
                        ok = (outPresented > 0 && errMsg.empty());
                    }
                }
            }

            timeEndPeriod(1);
            if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
        });
        worker.join();
        ctx->ClearState();
        ctx->Flush();
    }

    MFShutdown();
    return ok;
}

struct ClipTrimmerWindow::Impl {
    HINSTANCE hInst = nullptr;
    HWND      hwnd  = nullptr;
    HWND      previewHwnd = nullptr;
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
    UINT   vidW = 0, vidH = 0; // display aperture size
    UINT   bufW = 0, bufH = 0; // coded frame buffer size
    LONG   defaultStride = 0;
    bool   usingRgbFallback = false;
    uint32_t audRate = 48000, audCh = 2;
    double durationSec = 0.0;
    std::atomic<double> curSec{ 0.0 };
    double inSec = 0.0;
    double outSec = 0.0;

    // D3D11 / DXVA / SwapChain preview resources.
    std::mutex renderMutex;
    ComPtr<ID3D11Device>        d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    ComPtr<ID3D11VideoDevice>   videoDevice;
    ComPtr<ID3D11VideoContext>  videoContext;
    ComPtr<IMFDXGIDeviceManager> dxgiManager;
    UINT dxgiResetToken = 0;

    ComPtr<IDXGISwapChain1> swapChain;
    UINT swapW = 0, swapH = 0;

    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor>           vp;
    ComPtr<ID3D11VideoProcessorInputView>  vpInputView;
    UINT vpSrcW = 0, vpSrcH = 0, vpDstW = 0, vpDstH = 0;
    DXGI_FORMAT vpSrcFmt = DXGI_FORMAT_UNKNOWN;

    ComPtr<ID3D11Texture2D> lastTex;
    ComPtr<ID3D11Texture2D> uploadTex;
    UINT texW = 0, texH = 0;
    DXGI_FORMAT texFmt = DXGI_FORMAT_UNKNOWN;
    bool hasLastFrame = false;

    // Persistent offscreen backbuffer for timeline/status chrome (recreated only on WM_SIZE).
    HDC     backDc  = nullptr;
    HBITMAP backBmp = nullptr;
    HGDIOBJ backOld = nullptr;
    int     backW   = 0;
    int     backH   = 0;

    std::atomic<bool> playing{ false };
    std::atomic<bool> stopPlay{ false };
    std::atomic<bool> framePending{ false };
    std::thread videoPlayThread;
    std::thread audioPlayThread;
    AudioRing audio;

    // Layout
    UINT dpi = 96;
    RECT previewRect{};
    RECT timelineRect{};
    int  dragMode = 0; // 0=none, 1=playhead, 2=in, 3=out
    int  S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }

    bool InitD3D() {
        DestroyD3D();
        if (!previewHwnd || !IsWindow(previewHwnd)) return false;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL created{};

        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &d3dDevice, &created, &d3dContext
        );
        if (FAILED(hr) || !d3dDevice || !d3dContext) {
            DestroyD3D();
            return false;
        }

        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3dDevice.As(&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        d3dDevice.As(&videoDevice);
        d3dContext.As(&videoContext);

        hr = MFCreateDXGIDeviceManager(&dxgiResetToken, &dxgiManager);
        if (FAILED(hr) || !dxgiManager || FAILED(dxgiManager->ResetDevice(d3dDevice.Get(), dxgiResetToken))) {
            dxgiManager.Reset();
        }

        ComPtr<IDXGIDevice> dxgiDev;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(d3dDevice.As(&dxgiDev)) || !dxgiDev ||
            FAILED(dxgiDev->GetAdapter(&adapter)) || !adapter ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) || !factory) {
            DestroyD3D();
            return false;
        }

        RECT pr{};
        GetClientRect(previewHwnd, &pr);
        swapW = static_cast<UINT>(std::max(1L, pr.right - pr.left));
        swapH = static_cast<UINT>(std::max(1L, pr.bottom - pr.top));

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = swapW;
        scd.Height = swapH;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.Scaling = DXGI_SCALING_STRETCH;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        hr = factory->CreateSwapChainForHwnd(d3dDevice.Get(), previewHwnd, &scd, nullptr, nullptr, &swapChain);
        if (FAILED(hr) || !swapChain) {
            DestroyD3D();
            return false;
        }
        factory->MakeWindowAssociation(previewHwnd, DXGI_MWA_NO_ALT_ENTER);

        PresentLastFrame();
        return true;
    }

    void DestroyD3D() {
        std::lock_guard<std::mutex> lock(renderMutex);
        vpInputView.Reset();
        vp.Reset();
        vpEnum.Reset();
        uploadTex.Reset();
        lastTex.Reset();
        swapChain.Reset();
        dxgiManager.Reset();
        dxgiResetToken = 0;
        videoContext.Reset();
        videoDevice.Reset();
        if (d3dContext) {
            d3dContext->ClearState();
            d3dContext->Flush();
        }
        d3dContext.Reset();
        d3dDevice.Reset();
        swapW = swapH = 0;
        texW = texH = 0;
        texFmt = DXGI_FORMAT_UNKNOWN;
        vpSrcW = vpSrcH = vpDstW = vpDstH = 0;
        vpSrcFmt = DXGI_FORMAT_UNKNOWN;
        hasLastFrame = false;
    }

    bool EnsureVideoProcessorLocked(UINT srcW, UINT srcH, DXGI_FORMAT fmt, UINT dstW, UINT dstH) {
        if (!d3dDevice || !videoDevice || !videoContext) return false;
        if (srcW == 0 || srcH == 0) return false;
        dstW = std::max(1u, dstW);
        dstH = std::max(1u, dstH);

        bool srcChanged = (!lastTex || texW != srcW || texH != srcH || texFmt != fmt);
        bool vpChanged = (srcChanged || !vpEnum || !vp || vpSrcW != srcW || vpSrcH != srcH ||
                          vpSrcFmt != fmt || vpDstW != dstW || vpDstH != dstH);

        if (srcChanged) {
            vpInputView.Reset();
            uploadTex.Reset();
            lastTex.Reset();

            D3D11_TEXTURE2D_DESC td{};
            td.Width = srcW;
            td.Height = srcH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = fmt;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            HRESULT hr = d3dDevice->CreateTexture2D(&td, nullptr, &lastTex);
            if (FAILED(hr) && fmt == DXGI_FORMAT_NV12) {
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                hr = d3dDevice->CreateTexture2D(&td, nullptr, &lastTex);
            }
            if (FAILED(hr) || !lastTex) {
                texW = texH = 0;
                texFmt = DXGI_FORMAT_UNKNOWN;
                return false;
            }
            texW = srcW;
            texH = srcH;
            texFmt = fmt;
        }

        if (vpChanged) {
            vpInputView.Reset();
            vp.Reset();
            vpEnum.Reset();

            D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
            cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            cd.InputFrameRate.Numerator = 60;
            cd.InputFrameRate.Denominator = 1;
            cd.InputWidth = srcW;
            cd.InputHeight = srcH;
            cd.OutputFrameRate.Numerator = 60;
            cd.OutputFrameRate.Denominator = 1;
            cd.OutputWidth = dstW;
            cd.OutputHeight = dstH;
            cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

            if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&cd, &vpEnum)) || !vpEnum) {
                return false;
            }
            if (FAILED(videoDevice->CreateVideoProcessor(vpEnum.Get(), 0, &vp)) || !vp) {
                vpEnum.Reset();
                return false;
            }

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
            inCS.Usage = 0;
            inCS.RGB_Range = 0;
            inCS.YCbCr_Matrix = 1; // BT.709
            inCS.YCbCr_xvYCC = 0;
            inCS.Nominal_Range = (fmt == DXGI_FORMAT_NV12)
                ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235
                : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            videoContext->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCS);

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
            outCS.Usage = 0;
            outCS.RGB_Range = 0;
            outCS.YCbCr_Matrix = 1;
            outCS.YCbCr_xvYCC = 0;
            outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            videoContext->VideoProcessorSetOutputColorSpace(vp.Get(), &outCS);
            videoContext->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);

            D3D11_VIDEO_COLOR bg{};
            bg.RGBA.R = 9.0f / 255.0f;
            bg.RGBA.G = 11.0f / 255.0f;
            bg.RGBA.B = 15.0f / 255.0f;
            bg.RGBA.A = 1.0f;
            videoContext->VideoProcessorSetOutputBackgroundColor(vp.Get(), FALSE, &bg);

            vpSrcW = srcW;
            vpSrcH = srcH;
            vpSrcFmt = fmt;
            vpDstW = dstW;
            vpDstH = dstH;
        }

        if (!vpInputView) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = 0;
            if (FAILED(videoDevice->CreateVideoProcessorInputView(lastTex.Get(), vpEnum.Get(), &ivd, &vpInputView)) || !vpInputView) {
                return false;
            }
        }
        return true;
    }

    void PresentLastFrameLocked() {
        if (!swapChain || !d3dDevice || !d3dContext || swapW == 0 || swapH == 0) return;

        ComPtr<ID3D11Texture2D> backBuf;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf))) || !backBuf) return;

        if (!hasLastFrame || !vp || !vpInputView || vidW == 0 || vidH == 0) {
            ComPtr<ID3D11RenderTargetView> rtv;
            if (SUCCEEDED(d3dDevice->CreateRenderTargetView(backBuf.Get(), nullptr, &rtv)) && rtv) {
                const float clearCol[4] = { 9.0f / 255.0f, 11.0f / 255.0f, 15.0f / 255.0f, 1.0f };
                d3dContext->ClearRenderTargetView(rtv.Get(), clearCol);
            }
            swapChain->Present(0, 0);
            return;
        }

        double scale = std::min(static_cast<double>(swapW) / static_cast<double>(vidW),
                                static_cast<double>(swapH) / static_cast<double>(vidH));
        LONG dw = std::max(1L, static_cast<LONG>(static_cast<double>(vidW) * scale));
        LONG dh = std::max(1L, static_cast<LONG>(static_cast<double>(vidH) * scale));
        LONG dx = (static_cast<LONG>(swapW) - dw) / 2;
        LONG dy = (static_cast<LONG>(swapH) - dh) / 2;

        RECT srcRect{ 0, 0, static_cast<LONG>(std::min(vidW, texW)), static_cast<LONG>(std::min(vidH, texH)) };
        RECT dstRect{ dx, dy, dx + dw, dy + dh };
        RECT tgtRect{ 0, 0, static_cast<LONG>(swapW), static_cast<LONG>(swapH) };

        videoContext->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srcRect);
        videoContext->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dstRect);
        videoContext->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &tgtRect);

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ovd.Texture2D.MipSlice = 0;

        ComPtr<ID3D11VideoProcessorOutputView> outView;
        if (SUCCEEDED(videoDevice->CreateVideoProcessorOutputView(backBuf.Get(), vpEnum.Get(), &ovd, &outView)) && outView) {
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = vpInputView.Get();
            videoContext->VideoProcessorBlt(vp.Get(), outView.Get(), 0, 1, &stream);
        }
        swapChain->Present(0, 0);
    }

    void PresentLastFrame() {
        std::lock_guard<std::mutex> lock(renderMutex);
        PresentLastFrameLocked();
    }

    void ResizeSwapChain(UINT w, UINT h) {
        std::lock_guard<std::mutex> lock(renderMutex);
        if (!swapChain || w == 0 || h == 0) return;
        if (w != swapW || h != swapH) {
            if (SUCCEEDED(swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) {
                swapW = w;
                swapH = h;
                if (hasLastFrame && texW > 0 && texH > 0) {
                    EnsureVideoProcessorLocked(texW, texH, texFmt, swapW, swapH);
                }
            }
        }
        PresentLastFrameLocked();
    }

    bool UploadAndPresentSample(IMFSample* sample) {
        if (!sample) return false;
        std::lock_guard<std::mutex> lock(renderMutex);
        if (!d3dDevice || !d3dContext || !swapChain) return false;

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->GetBufferByIndex(0, &buf)) || !buf) return false;

        // Path 1: Zero-copy DXVA GPU texture directly in VRAM.
        ComPtr<IMFDXGIBuffer> dxgiBuf;
        if (SUCCEEDED(buf.As(&dxgiBuf)) && dxgiBuf) {
            ComPtr<ID3D11Texture2D> srcTex;
            if (SUCCEEDED(dxgiBuf->GetResource(IID_PPV_ARGS(&srcTex))) && srcTex) {
                UINT subIdx = 0;
                dxgiBuf->GetSubresourceIndex(&subIdx);
                D3D11_TEXTURE2D_DESC sd{};
                srcTex->GetDesc(&sd);
                if (!EnsureVideoProcessorLocked(sd.Width, sd.Height, sd.Format, swapW, swapH)) {
                    return false;
                }
                d3dContext->CopySubresourceRegion(lastTex.Get(), 0, 0, 0, 0, srcTex.Get(), subIdx, nullptr);
                hasLastFrame = true;
                PresentLastFrameLocked();
                return true;
            }
        }

        // Path 2: Software decoder CPU fallback (NV12 or BGRA/RGB32).
        DXGI_FORMAT fmt = usingRgbFallback ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_NV12;
        UINT sw = (bufW > 0) ? bufW : vidW;
        UINT sh = (bufH > 0) ? bufH : vidH;
        if (sw == 0 || sh == 0) return false;
        if (fmt == DXGI_FORMAT_NV12) {
            sw = (sw + 1u) & ~1u;
            sh = (sh + 1u) & ~1u;
        }
        if (!EnsureVideoProcessorLocked(sw, sh, fmt, swapW, swapH)) {
            return false;
        }
        if (!uploadTex) {
            D3D11_TEXTURE2D_DESC utd{};
            utd.Width = sw;
            utd.Height = sh;
            utd.MipLevels = 1;
            utd.ArraySize = 1;
            utd.Format = fmt;
            utd.SampleDesc.Count = 1;
            utd.Usage = D3D11_USAGE_STAGING;
            utd.BindFlags = 0;
            utd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(d3dDevice->CreateTexture2D(&utd, nullptr, &uploadTex)) || !uploadTex) {
                return false;
            }
        }

        BYTE* srcPtr = nullptr;
        LONG srcPitch = 0;
        bool locked2D = false;
        ComPtr<IMF2DBuffer> buf2D;
        ComPtr<IMFMediaBuffer> contig;

        if (SUCCEEDED(buf.As(&buf2D)) && buf2D && SUCCEEDED(buf2D->Lock2D(&srcPtr, &srcPitch)) && srcPtr) {
            locked2D = true;
        } else {
            if (FAILED(sample->ConvertToContiguousBuffer(&contig)) || !contig) return false;
            DWORD maxLen = 0, curLen = 0;
            if (FAILED(contig->Lock(&srcPtr, &maxLen, &curLen)) || !srcPtr) return false;
            if (defaultStride != 0) srcPitch = defaultStride;
            else srcPitch = (fmt == DXGI_FORMAT_NV12) ? static_cast<LONG>(sw) : static_cast<LONG>(sw * 4);
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        bool uploaded = false;
        if (SUCCEEDED(d3dContext->Map(uploadTex.Get(), 0, D3D11_MAP_WRITE, 0, &mapped)) && mapped.pData) {
            auto* dst = static_cast<uint8_t*>(mapped.pData);
            if (fmt == DXGI_FORMAT_NV12) {
                UINT absPitch = static_cast<UINT>(std::abs(srcPitch));
                UINT copyW = std::min(sw, absPitch);
                const uint8_t* ySrc = srcPtr;
                for (UINT y = 0; y < sh; ++y) {
                    std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch, ySrc + static_cast<size_t>(y) * absPitch, copyW);
                }
                const uint8_t* uvSrc = srcPtr + static_cast<size_t>(sh) * absPitch;
                uint8_t* uvDst = dst + static_cast<size_t>(sh) * mapped.RowPitch;
                for (UINT y = 0; y < sh / 2; ++y) {
                    std::memcpy(uvDst + static_cast<size_t>(y) * mapped.RowPitch, uvSrc + static_cast<size_t>(y) * absPitch, copyW);
                }
            } else {
                UINT rowBytes = sw * 4;
                if (srcPitch < 0) {
                    UINT absPitch = static_cast<UINT>(-srcPitch);
                    UINT copyB = std::min(rowBytes, absPitch);
                    for (UINT y = 0; y < sh; ++y) {
                        std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch,
                                    srcPtr + static_cast<size_t>(sh - 1 - y) * absPitch, copyB);
                    }
                } else {
                    UINT absPitch = static_cast<UINT>(srcPitch);
                    UINT copyB = std::min(rowBytes, absPitch);
                    for (UINT y = 0; y < sh; ++y) {
                        std::memcpy(dst + static_cast<size_t>(y) * mapped.RowPitch,
                                    srcPtr + static_cast<size_t>(y) * absPitch, copyB);
                    }
                }
            }
            d3dContext->Unmap(uploadTex.Get(), 0);
            d3dContext->CopyResource(lastTex.Get(), uploadTex.Get());
            hasLastFrame = true;
            uploaded = true;
        }

        if (locked2D) buf2D->Unlock2D();
        else if (contig) contig->Unlock();

        if (uploaded) {
            PresentLastFrameLocked();
        }
        return uploaded;
    }

    void DestroyBackbuffer() {
        if (backDc) {
            if (backOld) {
                SelectObject(backDc, backOld);
                backOld = nullptr;
            }
            if (backBmp) {
                DeleteObject(backBmp);
                backBmp = nullptr;
            }
            DeleteDC(backDc);
            backDc = nullptr;
        }
        backW = 0;
        backH = 0;
    }

    bool EnsureBackbuffer(HDC refDc, int cw, int ch) {
        if (cw <= 0 || ch <= 0) return false;
        if (backDc && backBmp && backW == cw && backH == ch) return true;
        DestroyBackbuffer();
        backDc = CreateCompatibleDC(refDc);
        if (!backDc) return false;
        backBmp = CreateCompatibleBitmap(refDc, cw, ch);
        if (!backBmp) {
            DeleteDC(backDc);
            backDc = nullptr;
            return false;
        }
        backOld = SelectObject(backDc, backBmp);
        backW = cw;
        backH = ch;
        return true;
    }

    void InvalidateCanvas() {
        if (!hwnd) return;
        RECT cr{};
        GetClientRect(hwnd, &cr);
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;
        if (cw <= 0 || ch <= 0) return;

        // Invalidate only timeline/readout and status strips (previewHwnd is a separate SwapChain child window).
        RECT tlStrip{ S(14), timelineRect.top - S(26), cw - S(14), timelineRect.bottom + S(8) };
        InvalidateRect(hwnd, &tlStrip, FALSE);
        RECT statusStrip{ 0, ch - S(28), cw, ch };
        InvalidateRect(hwnd, &statusStrip, FALSE);
    }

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
        if (videoPlayThread.joinable()) videoPlayThread.join();
        if (audioPlayThread.joinable()) audioPlayThread.join();
        playing.store(false);
        framePending.store(false);
        audio.Close();
        if (hwnd) SetDlgItemTextW(hwnd, ID_BTN_PLAY, L"Play");
    }

    void CloseReader() {
        StopPlayback();
        reader.Reset();
        vidIdx = MAXDWORD;
        audIdx = MAXDWORD;
        vidW = vidH = 0;
        bufW = bufH = 0;
        defaultStride = 0;
        usingRgbFallback = false;
        durationSec = 0.0;
        curSec.store(0.0);
        inSec = outSec = 0.0;
        {
            std::lock_guard<std::mutex> lock(renderMutex);
            hasLastFrame = false;
            PresentLastFrameLocked();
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
            UploadAndPresentSample(sample.Get());
            curSec.store(std::clamp(static_cast<double>(ts) / 10000000.0, 0.0, durationSec));
            return true;
        }
        return false;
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
                InvalidateCanvas();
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

        auto inspectStreams = [&](ComPtr<IMFSourceReader>& r) {
            vidIdx = MAXDWORD;
            audIdx = MAXDWORD;
            vidW = vidH = 0;
            for (DWORD s = 0; s < 8; ++s) {
                ComPtr<IMFMediaType> mt;
                if (FAILED(r->GetNativeMediaType(s, 0, &mt)) || !mt) break;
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
        };

        // Preferred path: hardware DXVA decode directly into D3D11 NV12 textures.
        bool openedHw = false;
        if (dxgiManager) {
            ComPtr<IMFAttributes> attrs;
            MFCreateAttributes(&attrs, 3);
            if (attrs) {
                attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiManager.Get());
                attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
                attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);
            }
            if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader)) && reader) {
                inspectStreams(reader);
                if (vidIdx != MAXDWORD && vidW > 0 && vidH > 0) {
                    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
                    reader->SetStreamSelection(vidIdx, TRUE);

                    ComPtr<IMFMediaType> vOut;
                    MFCreateMediaType(&vOut);
                    vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                    if (SUCCEEDED(reader->SetCurrentMediaType(vidIdx, nullptr, vOut.Get()))) {
                        openedHw = true;
                        usingRgbFallback = false;
                    }
                }
            }
        }

        // Software fallback: RGB32 output if DXVA NV12 initialization fails.
        if (!openedHw) {
            reader.Reset();
            ComPtr<IMFAttributes> attrs;
            MFCreateAttributes(&attrs, 1);
            if (attrs) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &reader)) || !reader) {
                CloseReader();
                statusText = L"Failed to open video file.";
                return false;
            }
            inspectStreams(reader);
            if (vidIdx == MAXDWORD || vidW == 0 || vidH == 0) {
                CloseReader();
                statusText = L"No readable video stream found.";
                return false;
            }
            reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
            reader->SetStreamSelection(vidIdx, TRUE);

            ComPtr<IMFMediaType> vOut;
            MFCreateMediaType(&vOut);
            vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            if (FAILED(reader->SetCurrentMediaType(vidIdx, nullptr, vOut.Get()))) {
                CloseReader();
                statusText = L"Could not initialize video decoder.";
                return false;
            }
            usingRgbFallback = true;
        }

        ComPtr<IMFMediaType> actualV;
        if (SUCCEEDED(reader->GetCurrentMediaType(vidIdx, &actualV)) && actualV) {
            UINT aw = 0, ah = 0;
            if (SUCCEEDED(MFGetAttributeSize(actualV.Get(), MF_MT_FRAME_SIZE, &aw, &ah)) && aw > 0 && ah > 0) {
                bufW = aw;
                bufH = ah;
                if (vidW == 0 || vidH == 0) {
                    vidW = aw;
                    vidH = ah;
                }
            }
            UINT32 st = 0;
            if (SUCCEEDED(actualV->GetUINT32(MF_MT_DEFAULT_STRIDE, &st))) {
                defaultStride = static_cast<LONG>(st);
            }
            MFVideoArea area{};
            UINT32 areaSize = 0;
            if (SUCCEEDED(actualV->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
                areaSize == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                vidW = static_cast<UINT>(area.Area.cx);
                vidH = static_cast<UINT>(area.Area.cy);
            }
        }
        if (bufW == 0 || bufH == 0) {
            bufW = vidW;
            bufH = vidH;
        }

        audRate = 48000;
        audCh = 2;

        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_UI8) durationSec = static_cast<double>(pv.uhVal.QuadPart) / 10000000.0;
            else if (pv.vt == VT_I8) durationSec = static_cast<double>(pv.hVal.QuadPart) / 10000000.0;
        }
        PropVariantClear(&pv);

        inSec = 0.0;
        outSec = durationSec;
        curSec.store(0.0);
        DecodeSingleVideoFrameAt(0.0);

        std::wstringstream ss;
        ss << L"Loaded " << FileBaseName(path) << L"  (" << vidW << L"x" << vidH << L", " << FormatTimeSec(durationSec);
        if (!bookmarks.empty()) ss << L", " << bookmarks.size() << L" bookmark(s)";
        ss << (openedHw ? L", DXVA)" : L", SW)");
        statusText = ss.str();

        if (hwnd) {
            std::wstring title = L"ZFrame Clip Trimmer - " + FileBaseName(path);
            SetWindowTextW(hwnd, title.c_str());
            InvalidateCanvas();
        }
        return true;
    }

    void StartPlayback() {
        if (!reader || vidIdx == MAXDWORD || playing.load()) return;
        double startPos = curSec.load();
        if (startPos >= durationSec - 0.1) {
            startPos = inSec;
            curSec.store(startPos);
        }

        stopPlay.store(false);
        framePending.store(false);
        playing.store(true);
        if (hwnd) SetDlgItemTextW(hwnd, ID_BTN_PLAY, L"Pause");

        const std::wstring path = videoPath;
        const uint32_t rate = audRate;
        const uint32_t ch = audCh;
        const bool hasAudio = (audIdx != MAXDWORD);
        const DWORD vStream = vidIdx;
        const DWORD aStream = audIdx;
        const double totalDur = durationSec;

        struct PlaySync {
            std::atomic<int> ready{ 0 };
            int target = 1;
            std::atomic<int64_t> startQpc{ 0 };
            int64_t freq = 1;
        };
        auto sync = std::make_shared<PlaySync>();
        LARGE_INTEGER freqLi{};
        QueryPerformanceFrequency(&freqLi);
        sync->freq = std::max<int64_t>(1, freqLi.QuadPart);
        sync->target = hasAudio ? 2 : 1;

        auto seekReader = [](IMFSourceReader* r, double posSec) {
            if (!r) return;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_I8;
            pv.hVal.QuadPart = static_cast<LONGLONG>(std::max(0.0, posSec) * 10000000.0);
            r->SetCurrentPosition(GUID_NULL, pv);
            PropVariantClear(&pv);
        };

        auto waitSyncAndStartClock = [this, sync]() {
            sync->ready.fetch_add(1);
            for (int w = 0; w < 500 && !stopPlay.load() && sync->ready.load() < sync->target; ++w) {
                Sleep(2);
            }
            int64_t expected = 0;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            sync->startQpc.compare_exchange_strong(expected, now.QuadPart);
        };

        auto clockSecNow = [sync, startPos]() -> double {
            int64_t base = sync->startQpc.load();
            if (base == 0) return startPos;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            return startPos + static_cast<double>(now.QuadPart - base) / static_cast<double>(sync->freq);
        };

        // Dedicated audio thread with isolated MTA IMFSourceReader + pre-roll before clock start.
        if (hasAudio) {
            audioPlayThread = std::thread([this, path, aStream, rate, ch, startPos, seekReader, waitSyncAndStartClock, clockSecNow]() {
                HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                {
                    ComPtr<IMFSourceReader> aReader;
                    if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &aReader)) && aReader) {
                        aReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
                        aReader->SetStreamSelection(aStream, TRUE);

                        ComPtr<IMFMediaType> aOut;
                        MFCreateMediaType(&aOut);
                        aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                        aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                        aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                        aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
                        aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
                        if (SUCCEEDED(aReader->SetCurrentMediaType(aStream, nullptr, aOut.Get()))) {
                            seekReader(aReader.Get(), startPos);

                            ComPtr<IMFSample> firstAudSample;
                            double firstAudSec = startPos;
                            if (startPos > 0.0) {
                                while (!stopPlay.load()) {
                                    DWORD sIdx = 0, flags = 0;
                                    LONGLONG ts = 0;
                                    ComPtr<IMFSample> s;
                                    HRESULT hr = aReader->ReadSample(aStream, 0, &sIdx, &flags, &ts, &s);
                                    if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                                    if (!s) continue;
                                    double as = static_cast<double>(ts) / 10000000.0;
                                    if (as >= startPos - 0.04) {
                                        firstAudSample = s;
                                        firstAudSec = as;
                                        break;
                                    }
                                }
                            }

                            bool audOpen = !stopPlay.load() && audio.Open(rate, ch);
                            waitSyncAndStartClock();
                            if (audOpen) {
                                while (!stopPlay.load()) {
                                    ComPtr<IMFSample> sample;
                                    double audSec = 0.0;
                                    if (firstAudSample) {
                                        sample = firstAudSample;
                                        firstAudSample.Reset();
                                        audSec = firstAudSec;
                                    } else {
                                        DWORD sIdx = 0, flags = 0;
                                        LONGLONG ts = 0;
                                        HRESULT hr = aReader->ReadSample(aStream, 0, &sIdx, &flags, &ts, &sample);
                                        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                                        if (!sample) continue;
                                        audSec = static_cast<double>(ts) / 10000000.0;
                                    }

                                    // Keep audio buffered ~150ms ahead of the QPC clock.
                                    while (!stopPlay.load()) {
                                        double ahead = audSec - clockSecNow();
                                        if (ahead <= 0.150) break;
                                        Sleep(10);
                                    }
                                    if (stopPlay.load()) break;

                                    ComPtr<IMFMediaBuffer> buf;
                                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                                        BYTE* ptr = nullptr;
                                        DWORD mx = 0, ln = 0;
                                        if (SUCCEEDED(buf->Lock(&ptr, &mx, &ln)) && ptr && ln > 0) {
                                            audio.Write(ptr, ln, stopPlay);
                                            buf->Unlock();
                                        }
                                    }
                                }
                                audio.Close();
                            }
                        } else {
                            waitSyncAndStartClock();
                        }
                    } else {
                        waitSyncAndStartClock();
                    }
                }
                if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
            });
        }

        // Dedicated video thread with its OWN MTA IMFSourceReader (never shares STA UI reader).
        const bool preferHw = !usingRgbFallback && (dxgiManager != nullptr);
        videoPlayThread = std::thread([this, path, vStream, totalDur, startPos, preferHw, sync, seekReader, waitSyncAndStartClock, clockSecNow]() {
            HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            timeBeginPeriod(1);

            {
                ComPtr<IMFSourceReader> vReader;
                bool openedHw = false;
                if (preferHw) {
                    ComPtr<IMFAttributes> attrs;
                    MFCreateAttributes(&attrs, 3);
                    if (attrs) {
                        attrs->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiManager.Get());
                        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
                        attrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, FALSE);
                    }
                    if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &vReader)) && vReader) {
                        vReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
                        vReader->SetStreamSelection(vStream, TRUE);
                        ComPtr<IMFMediaType> vOut;
                        MFCreateMediaType(&vOut);
                        vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                        vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                        if (SUCCEEDED(vReader->SetCurrentMediaType(vStream, nullptr, vOut.Get()))) {
                            openedHw = true;
                        }
                    }
                }

                if (!openedHw) {
                    vReader.Reset();
                    ComPtr<IMFAttributes> attrs;
                    MFCreateAttributes(&attrs, 1);
                    if (attrs) attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
                    if (SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), attrs.Get(), &vReader)) && vReader) {
                        vReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
                        vReader->SetStreamSelection(vStream, TRUE);
                        ComPtr<IMFMediaType> vOut;
                        MFCreateMediaType(&vOut);
                        vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                        vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                        if (FAILED(vReader->SetCurrentMediaType(vStream, nullptr, vOut.Get()))) {
                            vReader.Reset();
                        }
                    }
                }

                if (vReader) {
                    seekReader(vReader.Get(), startPos);

                    // Pre-roll past keyframe GOP frames BEFORE starting the shared clock.
                    ComPtr<IMFSample> firstSample;
                    double firstSec = startPos;
                    if (startPos > 0.0) {
                        while (!stopPlay.load()) {
                            DWORD sIdx = 0, flags = 0;
                            LONGLONG ts = 0;
                            ComPtr<IMFSample> s;
                            HRESULT hr = vReader->ReadSample(vStream, 0, &sIdx, &flags, &ts, &s);
                            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                            if (!s) continue;
                            double vs = static_cast<double>(ts) / 10000000.0;
                            if (vs >= startPos - 0.02) {
                                firstSample = s;
                                firstSec = vs;
                                break;
                            }
                        }
                    }

                    waitSyncAndStartClock();

                    LARGE_INTEGER lastPost{};
                    QueryPerformanceCounter(&lastPost);
                    const double minPostInterval = 1.0 / 30.0;
                    int droppedConsec = 0;

                    while (!stopPlay.load()) {
                        ComPtr<IMFSample> sample;
                        double vidSec = 0.0;
                        if (firstSample) {
                            sample = firstSample;
                            firstSample.Reset();
                            vidSec = firstSec;
                        } else {
                            DWORD sIdx = 0, flags = 0;
                            LONGLONG ts = 0;
                            HRESULT hr = vReader->ReadSample(vStream, 0, &sIdx, &flags, &ts, &sample);
                            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                            if (!sample) continue;
                            vidSec = static_cast<double>(ts) / 10000000.0;
                        }

                        double delta = vidSec - clockSecNow();
                        // Drop at most 4 consecutive late frames so preview never freezes permanently.
                        if (delta < -0.025 && droppedConsec < 4) {
                            ++droppedConsec;
                            curSec.store(std::clamp(vidSec, 0.0, totalDur));
                            continue;
                        }
                        droppedConsec = 0;

                        if (delta > 0.5) {
                            // Re-anchor clock on large timestamp jumps so playback never stalls.
                            LARGE_INTEGER anchor{};
                            QueryPerformanceCounter(&anchor);
                            sync->startQpc.store(anchor.QuadPart - static_cast<int64_t>((vidSec - startPos) * static_cast<double>(sync->freq)));
                        } else {
                            // Direct wall-clock wait (no DWORD truncation spin-loop).
                            while (!stopPlay.load()) {
                                double rem = vidSec - clockSecNow();
                                if (rem <= 0.001) break;
                                DWORD sl = (rem > 0.006) ? 4u : 1u;
                                Sleep(sl);
                            }
                            if (stopPlay.load()) break;
                        }

                        UploadAndPresentSample(sample.Get());
                        curSec.store(std::clamp(vidSec, 0.0, totalDur));

                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        double sincePost = static_cast<double>(now.QuadPart - lastPost.QuadPart) / static_cast<double>(sync->freq);
                        if (hwnd && sincePost >= minPostInterval && !framePending.exchange(true)) {
                            lastPost = now;
                            PostMessageW(hwnd, WM_TRIM_FRAME, 0, 0);
                        }
                    }
                } else {
                    waitSyncAndStartClock();
                }
            }

            timeEndPeriod(1);
            playing.store(false);
            if (!stopPlay.load() && hwnd) {
                PostMessageW(hwnd, WM_TRIM_STOP, 0, 0);
            }
            if (coHr == S_OK || coHr == S_FALSE) CoUninitialize();
        });
    }

    void ExportCurrentSelection() {
        if (videoPath.empty() || !FileExists(videoPath)) {
            statusText = L"Source video is missing.";
            InvalidateCanvas();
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
        InvalidateCanvas();
    }

    void JumpBookmark(int dir) {
        if (bookmarks.empty()) return;
        StopPlayback();
        double c = curSec.load();
        double target = c;
        if (dir > 0) {
            auto it = std::upper_bound(bookmarks.begin(), bookmarks.end(), c + 0.05);
            target = (it != bookmarks.end()) ? *it : bookmarks.front();
        } else {
            auto it = std::lower_bound(bookmarks.begin(), bookmarks.end(), c - 0.05);
            target = (it != bookmarks.begin()) ? *std::prev(it) : bookmarks.back();
        }
        DecodeSingleVideoFrameAt(target);
        InvalidateCanvas();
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
        InvalidateCanvas();
    }

    void Paint(HDC hdc, const RECT& paintRc) {
        RECT cr{};
        GetClientRect(hwnd, &cr);
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;
        if (cw <= 0 || ch <= 0) return;

        if (!EnsureBackbuffer(hdc, cw, ch)) return;

        // Fill dark chrome background (previewHwnd is a clipped child window over previewRect).
        HBRUSH bgBr = CreateSolidBrush(RGB(16, 19, 25));
        FillRect(backDc, &cr, bgBr);
        DeleteObject(bgBr);

        // Use GDI+ only for vector timeline and anti-aliased text overlays.
        Gdiplus::Graphics g(backDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        // Info readout line above timeline
        double cur = curSec.load();
        Gdiplus::Font tf(L"Segoe UI Semibold", static_cast<float>(S(12)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush fg(Gdiplus::Color(240, 241, 245, 249));
        Gdiplus::SolidBrush muted(Gdiplus::Color(200, 148, 163, 184));
        std::wstring timeStr = FormatTimeSec(cur) + L"  /  " + FormatTimeSec(durationSec);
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
            float xCur = static_cast<float>(SecToX(cur));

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

        int bx = paintRc.left;
        int by = paintRc.top;
        int bw = paintRc.right - paintRc.left;
        int bh = paintRc.bottom - paintRc.top;
        if (bw <= 0 || bh <= 0) {
            bx = 0; by = 0; bw = cw; bh = ch;
        }
        BitBlt(hdc, bx, by, bw, bh, backDc, bx, by, SRCCOPY);
    }

    void LayoutControls() {
        if (!hwnd) return;
        RECT cr{};
        GetClientRect(hwnd, &cr);
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;

        previewRect = RECT{ S(14), S(12), cw - S(14), ch - S(130) };
        timelineRect = RECT{ S(14), ch - S(96), cw - S(14), ch - S(68) };

        if (previewHwnd && IsWindow(previewHwnd)) {
            int pw = std::max(1L, previewRect.right - previewRect.left);
            int ph = std::max(1L, previewRect.bottom - previewRect.top);
            SetWindowPos(previewHwnd, nullptr, previewRect.left, previewRect.top, pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
            ResizeSwapChain(static_cast<UINT>(pw), static_cast<UINT>(ph));
        }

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

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        ValidateRect(hwnd, nullptr);
        if (g_trim) g_trim->PresentLastFrame();
        return 0;
    case WM_LBUTTONDOWN:
        if (HWND p = GetParent(hwnd)) SetFocus(p);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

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
        t->Paint(hdc, ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_TRIM_FRAME:
        t->framePending.store(false);
        t->InvalidateCanvas();
        return 0;

    case WM_TRIM_STOP:
        t->StopPlayback();
        t->InvalidateCanvas();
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
                t->InvalidateCanvas();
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
        t->InvalidateCanvas();
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (t->dragMode == 0 || t->durationSec <= 0.0) return 0;
        POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        double s = t->XToSec(pt.x);
        if (t->dragMode == 2) {
            t->inSec = std::min(s, std::max(0.0, t->outSec - 0.1));
            t->curSec.store(t->inSec);
        } else if (t->dragMode == 3) {
            t->outSec = std::max(s, std::min(t->durationSec, t->inSec + 0.1));
            t->curSec.store(t->outSec);
        } else {
            t->curSec.store(s);
        }
        t->InvalidateCanvas();
        return 0;
    }

    case WM_LBUTTONUP:
        if (t->dragMode != 0) {
            int m = t->dragMode;
            t->dragMode = 0;
            ReleaseCapture();
            t->DecodeSingleVideoFrameAt(m == 2 ? t->inSec : (m == 3 ? t->outSec : t->curSec.load()));
            t->InvalidateCanvas();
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
            t->DecodeSingleVideoFrameAt(t->curSec.load() + delta);
            t->InvalidateCanvas();
        } else if (wp == VK_OEM_4) { // '['
            t->inSec = std::min(t->curSec.load(), std::max(0.0, t->outSec - 0.1));
            t->InvalidateCanvas();
        } else if (wp == VK_OEM_6) { // ']'
            t->outSec = std::max(t->curSec.load(), std::min(t->durationSec, t->inSec + 0.1));
            t->InvalidateCanvas();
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
            t->inSec = std::min(t->curSec.load(), std::max(0.0, t->outSec - 0.1));
            t->InvalidateCanvas();
            break;
        case ID_BTN_OUT:
            t->outSec = std::max(t->curSec.load(), std::min(t->durationSec, t->inSec + 0.1));
            t->InvalidateCanvas();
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
        t->DestroyD3D();
        t->DestroyBackbuffer();
        t->previewHwnd = nullptr;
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
        m_impl->DestroyD3D();
        m_impl->DestroyBackbuffer();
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
    const wchar_t* pvCls = L"ZFrameClipPreviewClass";
    if (!s_reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = TrimWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);

        WNDCLASSEXW pvc{};
        pvc.cbSize = sizeof(pvc);
        pvc.lpfnWndProc = PreviewWndProc;
        pvc.hInstance = hInst;
        pvc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        pvc.lpszClassName = pvCls;
        RegisterClassExW(&pvc);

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
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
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

    m_impl->previewHwnd = CreateWindowExW(
        0, pvCls, L"", WS_CHILD | WS_VISIBLE,
        0, 0, 100, 100, m_hwnd, nullptr, hInst, nullptr
    );

    m_impl->LayoutControls();
    if (!m_impl->InitD3D()) {
        m_impl->statusText = L"Failed to initialize D3D11 hardware preview.";
    }
    if (!videoPath.empty()) {
        m_impl->LoadVideo(videoPath, bookmarks);
    } else if (m_impl->statusText.empty()) {
        m_impl->statusText = L"Use Open File... to load an MP4 video.";
    }

    ShowWindow(m_hwnd, SW_SHOW);
    SetForegroundWindow(m_hwnd);
    return true;
}

} // namespace zframe
