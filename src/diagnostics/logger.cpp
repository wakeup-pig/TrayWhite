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
        std::wofstream out(path, std::ios::app);
        if (!out) return;
        SYSTEMTIME now{};
        GetLocalTime(&now);
        out << L"[" << now.wYear << L"-" << now.wMonth << L"-" << now.wDay
            << L" " << now.wHour << L":" << now.wMinute << L":" << now.wSecond
            << L"] [" << std::wstring(level.begin(), level.end()) << L"] "
            << message << L"\n";
    } catch (...) {}
}
}
