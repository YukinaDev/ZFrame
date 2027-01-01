#pragma once
#include <cstdint>
#include <string>

namespace zframe {

constexpr uint64_t kMaxErrorLogBytes = 256ULL * 1024ULL; // 256 KB rotation threshold

std::wstring GetErrorLogPath();

// Appends a single UTF-8 timestamped error line to logPath, rotating to logPath + ".old"
// when the existing file reaches kMaxErrorLogBytes. No file is created until called.
void LogErrorToPath(const std::wstring& logPath,
                    const std::wstring& component,
                    const std::wstring& message,
                    const std::wstring& context = L"");

void LogError(const std::wstring& component,
              const std::wstring& message,
              const std::wstring& context = L"");

} // namespace zframe
