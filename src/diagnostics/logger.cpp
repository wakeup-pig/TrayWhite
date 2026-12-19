#include "traywhite/diagnostics/logger.h"
#include <windows.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <mutex>
#include <system_error>

namespace traywhite {
void Logger::Write(std::string_view level, std::wstring_view message) noexcept {
    static std::mutex logMutex;
    std::lock_guard<std::mutex> lock(logMutex);
    try {
        PWSTR downloads = nullptr;
        std::filesystem::path folder;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_CREATE, nullptr, &downloads)) && downloads) {
            folder = downloads;
            CoTaskMemFree(downloads);
        } else {
            wchar_t temp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, temp);
            folder = temp;
        }
        const auto path = folder / L"TrayWhite.log";
        const auto previousPath = folder / L"TrayWhite.previous.log";
        std::error_code fileError;
        if (std::filesystem::exists(path, fileError) &&
            std::filesystem::file_size(path, fileError) > 4 * 1024 * 1024) {
            std::filesystem::remove(previousPath, fileError);
            fileError.clear();
            std::filesystem::rename(path, previousPath, fileError);
        }
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::wstring line = L"[" + std::to_wstring(now.wYear) + L"-" +
            std::to_wstring(now.wMonth) + L"-" + std::to_wstring(now.wDay) + L" " +
            std::to_wstring(now.wHour) + L":" + std::to_wstring(now.wMinute) + L":" +
            std::to_wstring(now.wSecond) + L"] [" +
            std::wstring(level.begin(), level.end()) + L"] " + std::wstring(message);
        const int byteCount = WideCharToMultiByte(CP_UTF8, 0, line.data(),
            static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
        if (byteCount <= 0) return;
        std::string utf8(static_cast<size_t>(byteCount), '\\0');
        if (WideCharToMultiByte(CP_UTF8, 0, line.data(), static_cast<int>(line.size()),
            utf8.data(), byteCount, nullptr, nullptr) != byteCount) return;
        std::ofstream out(path, std::ios::binary | std::ios::app);
        if (!out) return;
        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        out.write("\\r\\n", 2);
    } catch (...) {}
}
}
