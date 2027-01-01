#include "error_log.h"
#include "config.h"
#include <windows.h>
#include <cwchar>
#include <mutex>

namespace zframe {

namespace {
std::mutex g_logMutex;

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

uint64_t GetFileSizeBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}
} // namespace

std::wstring GetErrorLogPath() {
    return AppConfig::GetExeDir() + L"\\zframe_error.log";
}

void LogErrorToPath(const std::wstring& logPath,
                    const std::wstring& component,
                    const std::wstring& message,
                    const std::wstring& context) {
    if (logPath.empty()) return;

    std::lock_guard<std::mutex> lock(g_logMutex);

    if (GetFileSizeBytes(logPath) >= kMaxErrorLogBytes) {
        std::wstring backupPath = logPath + L".old";
        MoveFileExW(logPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t ts[64]{};
    swprintf_s(ts, L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
               st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    std::wstring line = ts;
    line += L"[";
    line += component;
    line += L"] ";
    line += message;
    if (!context.empty()) {
        line += L" | ";
        line += context;
    }
    line += L"\r\n";

    std::string utf8 = WideToUtf8(line);
    if (utf8.empty()) return;

    HANDLE hFile = CreateFileW(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) return;

    DWORD written = 0;
    WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(hFile);
}

void LogError(const std::wstring& component,
              const std::wstring& message,
              const std::wstring& context) {
    LogErrorToPath(GetErrorLogPath(), component, message, context);
}

} // namespace zframe
