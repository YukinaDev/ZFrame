#pragma once
#include <windows.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

namespace zframe {

struct GpuAdapterInfo {
    std::wstring id;                  // Reboot-stable ID: VVVV:DDDD:Description[#N]
    std::wstring name;
    UINT         vendorId           = 0;
    UINT         deviceId           = 0;
    LUID         luid{};
    uint64_t     dedicatedVramMB    = 0;
    bool         ownsPrimaryDisplay = false;
    bool         isDiscrete         = false;
    bool         hasHardwareEncoder = false;
    std::wstring displayLabel;
};

std::wstring VendorShortName(UINT vendorId);
bool SameLuid(LUID a, LUID b);
bool AdapterHasHardwareEncoder(LUID luid, UINT vendorId);
std::vector<GpuAdapterInfo> EnumerateGpuAdapters();
GpuAdapterInfo ResolveEncodeGpu(const std::wstring& requestedGpuId, const std::vector<GpuAdapterInfo>& gpus);
bool CreateAdapterByLuid(LUID luid, Microsoft::WRL::ComPtr<IDXGIAdapter1>& outAdapter);

} // namespace zframe
