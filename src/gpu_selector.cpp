#include "gpu_selector.h"
#include <mfapi.h>
#include <mfidl.h>
#include <algorithm>
#include <cwchar>
#include <map>

using Microsoft::WRL::ComPtr;

namespace zframe {

std::wstring VendorShortName(UINT vendorId) {
    switch (vendorId) {
    case 0x10DEu: return L"NVIDIA";
    case 0x8086u: return L"Intel";
    case 0x1002u: return L"AMD";
    default:      return L"GPU";
    }
}

bool SameLuid(LUID a, LUID b) {
    return (a.LowPart == b.LowPart) && (a.HighPart == b.HighPart);
}

bool AdapterHasHardwareEncoder(LUID luid, UINT vendorId) {
    // Check NVENC API DLL availability for NVIDIA adapters first.
    if (vendorId == 0x10DEu) {
        HMODULE hNv = LoadLibraryW(L"nvEncodeAPI64.dll");
        if (hNv) {
            FreeLibrary(hNv);
            return true;
        }
    }

    HRESULT mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    bool mfStarted = SUCCEEDED(mfHr);

    bool found = false;
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1))) {
        UINT64 luid64 = (static_cast<UINT64>(static_cast<uint32_t>(luid.HighPart)) << 32) |
                         static_cast<uint32_t>(luid.LowPart);
        attrs->SetUINT64(MFT_ENUM_ADAPTER_LUID, luid64);

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
        HRESULT hr = MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, flags, nullptr, nullptr, attrs.Get(), &activates, &count);
        if (SUCCEEDED(hr) && activates) {
            found = (count > 0);
            for (UINT32 i = 0; i < count; ++i) {
                activates[i]->Release();
            }
            CoTaskMemFree(activates);
        }
    }

    if (mfStarted) {
        MFShutdown();
    }
    return found;
}

std::vector<GpuAdapterInfo> EnumerateGpuAdapters() {
    std::vector<GpuAdapterInfo> list;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return list;
    }

    HMONITOR hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    std::map<std::wstring, int> idCounts;

    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (desc.VendorId == 0x1414u) continue; // Skip Microsoft Basic Render Driver

        // Deduplicate by LUID.
        bool dup = false;
        for (const auto& existing : list) {
            if (SameLuid(existing.luid, desc.AdapterLuid)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        bool ownsPrimary = false;
        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC oDesc{};
            if (SUCCEEDED(output->GetDesc(&oDesc)) && oDesc.AttachedToDesktop && oDesc.Monitor == hPrimary) {
                ownsPrimary = true;
                break;
            }
        }

        GpuAdapterInfo info;
        info.name = desc.Description;
        info.vendorId = desc.VendorId;
        info.deviceId = desc.DeviceId;
        info.luid = desc.AdapterLuid;
        info.dedicatedVramMB = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
        info.ownsPrimaryDisplay = ownsPrimary;
        info.isDiscrete = (info.dedicatedVramMB >= 1024ULL);
        info.hasHardwareEncoder = AdapterHasHardwareEncoder(info.luid, info.vendorId);

        wchar_t baseBuf[320]{};
        swprintf_s(baseBuf, L"%04X:%04X:%s", info.vendorId, info.deviceId, info.name.c_str());
        std::wstring baseId = baseBuf;
        int idx = ++idCounts[baseId];
        info.id = (idx == 1) ? baseId : (baseId + L"#" + std::to_wstring(idx));

        std::wstring tag = info.ownsPrimaryDisplay ? L"Primary - Zero-Copy" : L"Secondary";
        if (!info.hasHardwareEncoder) {
            tag += L", No HW Enc";
        }
        info.displayLabel = info.name + L" (" + tag + L")";

        list.push_back(std::move(info));
    }

    return list;
}

GpuAdapterInfo ResolveEncodeGpu(const std::wstring& requestedGpuId, const std::vector<GpuAdapterInfo>& gpus) {
    if (gpus.empty()) return {};

    if (!requestedGpuId.empty()) {
        for (const auto& g : gpus) {
            if (g.id == requestedGpuId) return g;
        }
        for (const auto& g : gpus) {
            if (g.name == requestedGpuId) return g;
        }
    }

    auto score = [](const GpuAdapterInfo& g) -> int {
        int s = 0;
        if (g.ownsPrimaryDisplay && g.isDiscrete && g.hasHardwareEncoder) {
            s = 4000;
        } else if (g.isDiscrete && g.hasHardwareEncoder) {
            s = 3000;
            if (g.vendorId == 0x10DEu) s += 300;
            else if (g.vendorId == 0x1002u) s += 200;
            else if (g.vendorId == 0x8086u) s += 100;
            s += static_cast<int>(std::min<uint64_t>(g.dedicatedVramMB / 256ULL, 99ULL));
        } else if (g.ownsPrimaryDisplay && g.hasHardwareEncoder) {
            s = 2000;
        } else if (g.ownsPrimaryDisplay) {
            s = 1000;
        } else {
            s = static_cast<int>(std::min<uint64_t>(g.dedicatedVramMB / 256ULL, 99ULL));
        }
        return s;
    };

    const GpuAdapterInfo* best = &gpus[0];
    int bestScore = score(*best);
    for (size_t i = 1; i < gpus.size(); ++i) {
        int s = score(gpus[i]);
        if (s > bestScore) {
            best = &gpus[i];
            bestScore = s;
        }
    }
    return *best;
}

bool CreateAdapterByLuid(LUID luid, ComPtr<IDXGIAdapter1>& outAdapter) {
    outAdapter.Reset();
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return false;
    }

    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && SameLuid(desc.AdapterLuid, luid)) {
            outAdapter = adapter;
            return true;
        }
    }
    return false;
}

} // namespace zframe
