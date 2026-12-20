#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <UIAutomation.h>
#include <tlhelp32.h>
#include <cwctype>
#include <cwchar>
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <winver.h>
#include <cstdlib>
#include <string>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>
#include "taskbar_symbols.generated.h"

namespace {
constexpr wchar_t kClass[] = L"TrayWhiteMainWindow";
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT_PTR kTimer = 1001;
enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
HWND g_hwnd = nullptr;
UINT g_taskbarCreatedMessage = 0;
NOTIFYICONDATAW g_nid{};
double g_lastLoggedLuma = -1.0;
Mode g_autoContrastMode = Mode::White;
bool g_autoInitialized = false;
ULONGLONG g_lastApplyTick = 0;
Mode g_lastAppliedMode = Mode::Auto;
struct ExplorerHookState { DWORD threadId = 0; HHOOK hook = nullptr; HMODULE module = nullptr; };
std::vector<ExplorerHookState> g_explorerHooks;

std::wstring DataDir() {
    wchar_t* p = nullptr;
    size_t n = 0;
    _wdupenv_s(&p, &n, L"LOCALAPPDATA");
    std::wstring s = p ? p : L".";
    free(p);
    s += L"\\TrayWhite";
    std::error_code ec;
    std::filesystem::create_directories(s, ec);
    return s;
}

std::wstring g_adapterRuntimePath;
void Log(const std::wstring& msg);

void DeactivateStaleRuntimeAdapters(const std::wstring& runtimeFolder) {
    const UINT resetMessage = RegisterWindowMessageW(
        L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    if (!resetMessage) return;

    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = runtimeFolder + L"\\TrayWhiteExplorerAdapter-*.dll";
    HANDLE search = FindFirstFileW(pattern.c_str(), &findData);
    if (search == INVALID_HANDLE_VALUE) return;

    std::vector<HWND> taskbars;
    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (primary) taskbars.push_back(primary);
    HWND after = nullptr;
    while ((after = FindWindowExW(nullptr, after, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr)
        taskbars.push_back(after);

    do {
        const std::wstring path = runtimeFolder + L"\\" + findData.cFileName;
        HMODULE oldAdapter = LoadLibraryW(path.c_str());
        if (oldAdapter) {
            auto oldHook = reinterpret_cast<HOOKPROC>(
                GetProcAddress(oldAdapter, "TrayWhiteExplorerHook"));
            if (oldHook) {
                for (const auto& taskbar : taskbars) {
                    DWORD processId = 0;
                    const DWORD threadId = GetWindowThreadProcessId(taskbar, &processId);
                    if (!threadId || !processId) continue;
                    HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, oldHook, oldAdapter, threadId);
                    if (!hook) continue;
                    DWORD_PTR result = 0;
                    const BOOL sent = SendMessageTimeoutW(
                        taskbar, resetMessage, 0, 0,
                        SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &result);
                    Log(sent
                        ? L"Previous TrayWhite adapter received a restore-only command."
                        : L"Previous TrayWhite adapter restore command timed out.");
                    UnhookWindowsHookEx(hook);
                }
            }
            FreeLibrary(oldAdapter);
        }
        // A pinned copy may still be mapped in Explorer; DeleteFile then safely
        // fails and the next launch will retry after Explorer releases the image.
        DeleteFileW(path.c_str());
    } while (FindNextFileW(search, &findData));
    FindClose(search);
}

bool PrepareAdapterRuntimeCopy() {
    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(
        nullptr, executablePath, ARRAYSIZE(executablePath));
    if (!pathLength || pathLength >= ARRAYSIZE(executablePath)) {
        Log(L"Adapter staging failed: executable path could not be resolved.");
        return false;
    }

    std::wstring sourcePath(executablePath);
    const size_t separator = sourcePath.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        Log(L"Adapter staging failed: executable directory could not be resolved.");
        return false;
    }
    sourcePath.resize(separator + 1);
    sourcePath += L"TrayWhiteExplorerAdapter.dll";
    if (GetFileAttributesW(sourcePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log(L"Adapter staging failed: package DLL is missing.");
        return false;
    }

    const std::wstring runtimeFolder = DataDir() + L"\\Runtime";
    if (!CreateDirectoryW(runtimeFolder.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        Log(L"Adapter staging failed: runtime folder could not be created.");
        return false;
    }

    // Ask previously pinned adapter versions to restore their original
    // XAML properties before attempting to remove their private runtime copies.
    DeactivateStaleRuntimeAdapters(runtimeFolder);

    // Remove stale runtime copies when Explorer has released them. Copies
    // still mapped by Explorer remain untouched and are harmless.
    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = runtimeFolder + L"\\TrayWhiteExplorerAdapter-*.dll";
    HANDLE search = FindFirstFileW(pattern.c_str(), &findData);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring stalePath = runtimeFolder + L"\\" + findData.cFileName;
            DeleteFileW(stalePath.c_str());
        } while (FindNextFileW(search, &findData));
        FindClose(search);
    }

    g_adapterRuntimePath = runtimeFolder + L"\\TrayWhiteExplorerAdapter-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(GetTickCount64()) + L".dll";
    if (!CopyFileW(sourcePath.c_str(), g_adapterRuntimePath.c_str(), FALSE)) {
        const DWORD error = GetLastError();
        std::wstringstream line;
        line << L"Adapter staging failed: CopyFile error=" << error << L".";
        Log(line.str());
        g_adapterRuntimePath.clear();
        return false;
    }

    Log(L"Explorer adapter staged in per-user runtime cache; package folder DLL will not be loaded or locked.");
    return true;
}

void ScheduleRuntimeAdapterCleanup() {
    if (g_adapterRuntimePath.empty()) return;
    if (!DeleteFileW(g_adapterRuntimePath.c_str())) {
        // Explorer may keep the staged image mapped until its process exits.
        // Defer only this private cache copy; the downloaded package remains free.
        MoveFileExW(g_adapterRuntimePath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
}
void Log(const std::wstring& msg) {
    const std::wstring path = DataDir() + L"\\traywhite.log";
    std::error_code ec;
    constexpr std::uintmax_t kMaxLogBytes = 1024 * 1024;
    if (std::filesystem::exists(path, ec) &&
        std::filesystem::file_size(path, ec) > kMaxLogBytes) {
        const std::wstring backup = path + L".1";
        std::filesystem::remove(backup, ec);
        ec.clear();
        std::filesystem::rename(path, backup, ec);
    }
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::wofstream f(path, std::ios::app);
    if (f) {
        f << L"[" << now.wYear << L"-" << now.wMonth << L"-" << now.wDay
          << L" " << now.wHour << L":" << now.wMinute << L":" << now.wSecond
          << L"] " << msg << L"\n";
    }
}
std::wstring OneLine(const wchar_t* value) {
    if (!value) return L"";
    std::wstring result(value);
    for (auto& ch : result) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t' ||
            (ch >= 0 && ch < 0x20)) {
            ch = L' ';
        }
    }
    return result;
}
const wchar_t* ModeName() {
    switch (g_mode) {
    case Mode::White: return L"White";
    case Mode::Black: return L"Black";
    default: return L"Auto";
    }
}
void ApplyCurrentModeToTaskbars();
void UpdateAdaptiveTrayIcon(Mode mode);

void SetMode(Mode m) {
    g_mode = m;
    Log(std::wstring(L"Mode set: ") + ModeName());
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, TRUE);
    ApplyCurrentModeToTaskbars();
}
bool SetStartup(bool enabled) {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(path) + L"\"";
    LONG rc = enabled
        ? RegSetValueExW(key, L"TrayWhite", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(command.c_str()), DWORD((command.size() + 1) * sizeof(wchar_t)))
        : RegDeleteValueW(key, L"TrayWhite");
    RegCloseKey(key);
    return rc == ERROR_SUCCESS || (!enabled && rc == ERROR_FILE_NOT_FOUND);
}
double Linear(double x) {
    return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
}
double SampleTaskbarLuma() {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!taskbar || !IsWindowVisible(taskbar)) return -1.0;

    RECT rect{};
    if (!GetWindowRect(taskbar, &rect)) return -1.0;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 24 || height < 8) return -1.0;

    HDC dc = GetDC(nullptr);
    if (!dc) return -1.0;

    // Sample a sparse grid over the actual taskbar surface. A median is used
    // so a few app/system icons do not dominate the background estimate.
    constexpr int xParts[] = { 10, 30, 50, 70, 90 };
    constexpr int yParts[] = { 25, 50, 75 };
    double values[15]{};
    int count = 0;
    std::wstringstream sampleReport;
    sampleReport << L"Taskbar sample rect=(" << rect.left << L"," << rect.top
                 << L"," << rect.right << L"," << rect.bottom << L") grid=";
    for (int yp : yParts) {
        for (int xp : xParts) {
            const int x = rect.left + (width * xp) / 100;
            const int y = rect.top + (height * yp) / 100;
            const COLORREF pixel = GetPixel(dc, x, y);
            if (pixel == CLR_INVALID) {
                sampleReport << L" [" << x << L"," << y << L"]=INVALID";
                continue;
            }
            const double luminance =
                0.2126 * Linear(GetRValue(pixel) / 255.0) +
                0.7152 * Linear(GetGValue(pixel) / 255.0) +
                0.0722 * Linear(GetBValue(pixel) / 255.0);
            values[count++] = luminance;
            sampleReport << L" [" << x << L"," << y << L"]=RGB("
                         << static_cast<unsigned>(GetRValue(pixel)) << L","
                         << static_cast<unsigned>(GetGValue(pixel)) << L","
                         << static_cast<unsigned>(GetBValue(pixel)) << L")";
        }
    }
    ReleaseDC(nullptr, dc);
    if (count < 5) {
        Log(L"Taskbar sampling produced fewer than five valid desktop pixels.");
        return -1.0;
    }

    std::sort(values, values + count);
    const double median = values[count / 2];
    sampleReport << L" valid=" << count << L"/15 median=" << median;
    static std::wstring lastSampleReport;
    const std::wstring report = sampleReport.str();
    if (report != lastSampleReport) {
        Log(report);
        lastSampleReport = report;
    }
    return median;
}

Mode ChooseAutoContrastMode(double luminance) {
    if (luminance < 0.0) return g_autoContrastMode;
    return luminance >= 0.40 ? Mode::Black : Mode::White;
}

void UpdateAutoContrastMode(double luminance) {
    if (luminance < 0.0) return;

    // Hysteresis prevents threshold chatter: once White, require a clearly
    // bright surface to switch to Black; once Black, require a clearly dark
    // surface to switch to White. Two consecutive 50 ms samples confirm it.
    constexpr double kSwitchToBlackLuminance = 0.44;
    constexpr double kSwitchToWhiteLuminance = 0.36;
    constexpr unsigned int kRequiredStableSamples = 2;
    static Mode pendingMode = Mode::Auto;
    static unsigned int pendingSamples = 0;

    if (!g_autoInitialized) {
        g_autoContrastMode = ChooseAutoContrastMode(luminance);
        g_autoInitialized = true;
        pendingMode = Mode::Auto;
        pendingSamples = 0;
        return;
    }

    Mode target = g_autoContrastMode;
    if (g_autoContrastMode == Mode::White &&
        luminance >= kSwitchToBlackLuminance) {
        target = Mode::Black;
    } else if (g_autoContrastMode == Mode::Black &&
               luminance <= kSwitchToWhiteLuminance) {
        target = Mode::White;
    }

    if (target == g_autoContrastMode) {
        pendingMode = Mode::Auto;
        pendingSamples = 0;
        return;
    }

    if (pendingMode != target) {
        pendingMode = target;
        pendingSamples = 1;
        return;
    }

    if (++pendingSamples >= kRequiredStableSamples) {
        g_autoContrastMode = target;
        pendingMode = Mode::Auto;
        pendingSamples = 0;
        Log(std::wstring(L"Auto contrast state confirmed by consecutive samples; switching to: ") +
            (target == Mode::White ? L"White" : L"Black") + L".");
    }
}

// Diagnostic only: enumerate the Windows UI Automation tree below Shell_TrayWnd.
// This does not modify Explorer, XAML styles, or any system-tray colors.
struct ChildWindowLogContext { int count = 0; };

BOOL CALLBACK LogTaskbarChildWindow(HWND hwnd, LPARAM parameter) {
    auto* context = reinterpret_cast<ChildWindowLogContext*>(parameter);
    if (!context || context->count >= 100) return FALSE;
    ++context->count;
    wchar_t className[256]{};
    wchar_t title[256]{};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    GetWindowTextW(hwnd, title, ARRAYSIZE(title));
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    RECT rect{};
    GetWindowRect(hwnd, &rect);
    std::wstringstream line;
    line << L"HWND child[" << context->count << L"] class=\"" << OneLine(className)
         << L"\" title=\"" << OneLine(title) << L"\" pid=" << pid
         << L" rect=(" << rect.left << L"," << rect.top << L","
         << rect.right << L"," << rect.bottom << L")";
    Log(line.str());
    return TRUE;
}

bool RvaToFileOffset(DWORD rva, const IMAGE_SECTION_HEADER* sections,
                      WORD sectionCount, DWORD& fileOffset) {
    for (WORD i = 0; i < sectionCount; ++i) {
        const DWORD span = sections[i].SizeOfRawData;
        if (rva >= sections[i].VirtualAddress &&
            rva - sections[i].VirtualAddress < span) {
            fileOffset = sections[i].PointerToRawData +
                         (rva - sections[i].VirtualAddress);
            return true;
        }
    }
    return false;
}

void LogTaskbarModuleIdentity(const std::wstring& path) {
    DWORD ignored = 0;
    const DWORD versionBytes = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (versionBytes) {
        std::vector<BYTE> versionData(versionBytes);
        VS_FIXEDFILEINFO* fixed = nullptr;
        UINT fixedBytes = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, versionBytes, versionData.data()) &&
            VerQueryValueW(versionData.data(), L"\\", reinterpret_cast<void**>(&fixed), &fixedBytes) &&
            fixed && fixedBytes >= sizeof(VS_FIXEDFILEINFO)) {
            wchar_t versionLine[160]{};
            swprintf_s(versionLine, L"taskbar.dll file version: %u.%u.%u.%u",
                HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
                HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
            Log(versionLine);
        }
    }

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Log(L"taskbar.dll PE identity: could not open module file.");
        return;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < sizeof(IMAGE_DOS_HEADER) ||
        size.QuadPart > 512LL * 1024 * 1024) {
        CloseHandle(file);
        Log(L"taskbar.dll PE identity: invalid or unsupported file size.");
        return;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const BYTE* base = mapping ? static_cast<const BYTE*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;
    if (!base) {
        if (mapping) CloseHandle(mapping);
        CloseHandle(file);
        Log(L"taskbar.dll PE identity: could not map module file.");
        return;
    }

    const size_t fileSize = static_cast<size_t>(size.QuadPart);
    bool found = false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= fileSize) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE &&
            nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
            nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            const auto* sections = IMAGE_FIRST_SECTION(nt);
            const size_t sectionBytes = static_cast<size_t>(nt->FileHeader.NumberOfSections) *
                                        sizeof(IMAGE_SECTION_HEADER);
            const size_t sectionOffset = reinterpret_cast<const BYTE*>(sections) - base;
            if (sectionOffset <= fileSize && sectionBytes <= fileSize - sectionOffset &&
                nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_DEBUG) {
                const auto& debugDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
                DWORD debugOffset = 0;
                if (debugDir.Size >= sizeof(IMAGE_DEBUG_DIRECTORY) &&
                    RvaToFileOffset(debugDir.VirtualAddress, sections,
                                    nt->FileHeader.NumberOfSections, debugOffset) &&
                    debugOffset <= fileSize && debugDir.Size <= fileSize - debugOffset) {
                    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + debugOffset);
                    const size_t entryCount = debugDir.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
                    for (size_t i = 0; i < entryCount; ++i) {
                        if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW ||
                            entries[i].SizeOfData < 24) continue;
                        const DWORD cvOffset = entries[i].PointerToRawData;
                        if (cvOffset > fileSize || entries[i].SizeOfData > fileSize - cvOffset) continue;
                        const BYTE* cv = base + cvOffset;
                        DWORD signature = 0;
                        std::memcpy(&signature, cv, sizeof(signature));
                        if (signature != 0x53445352) continue; // "RSDS"
                        GUID pdbGuid{};
                        std::memcpy(&pdbGuid, cv + 4, sizeof(pdbGuid));
                        DWORD age = 0;
                        std::memcpy(&age, cv + 20, sizeof(age));
                        wchar_t guidText[64]{};
                        StringFromGUID2(pdbGuid, guidText, ARRAYSIZE(guidText));
                        const char* pdbName = reinterpret_cast<const char*>(cv + 24);
                        const size_t maxName = entries[i].SizeOfData - 24;
                        std::wstring wideName;
                        const int chars = MultiByteToWideChar(CP_ACP, 0, pdbName,
                            static_cast<int>(strnlen_s(pdbName, maxName)), nullptr, 0);
                        if (chars > 0) {
                            wideName.resize(chars);
                            MultiByteToWideChar(CP_ACP, 0, pdbName,
                                static_cast<int>(strnlen_s(pdbName, maxName)),
                                wideName.data(), chars);
                        }
                        std::wstringstream line;
                        line << L"taskbar.dll PDB identity: file=\"" << wideName
                             << L"\" guid=" << guidText << L" age=" << age;
                        Log(line.str());
                        if (!traywhite::symbols::kAvailable) {
                            Log(L"Explorer adapter capability: disabled; matching PDB symbol metadata was not generated.");
                        } else {
                            GUID expectedGuid{};
                            const HRESULT parseResult = CLSIDFromString(
                                traywhite::symbols::kPdbGuid, &expectedGuid);
                            const bool identityMatches =
                                SUCCEEDED(parseResult) &&
                                IsEqualGUID(pdbGuid, expectedGuid) &&
                                age == traywhite::symbols::kPdbAge;
                            std::wstringstream capability;
                            capability << L"Explorer adapter symbol identity: "
                                       << (identityMatches ? L"MATCH" : L"MISMATCH")
                                       << L"; expected GUID=" << traywhite::symbols::kPdbGuid
                                       << L" age=" << traywhite::symbols::kPdbAge;
                            Log(capability.str());
                        }
                        found = true;
                        break;
                    }
                }
            }
        }
    }
    if (!found) Log(L"taskbar.dll PE identity: CodeView RSDS record not found.");
    UnmapViewOfFile(base);
    CloseHandle(mapping);
    CloseHandle(file);
}

void LogTaskbarRelatedModules(DWORD processId) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, processId);
    if (snapshot == INVALID_HANDLE_VALUE) {
        Log(L"Module snapshot unavailable for taskbar process.");
        return;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot, &entry)) {
        do {
            std::wstring name = entry.szModule;
            std::wstring lower = name;
            for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
            if (lower.find(L"taskbar") != std::wstring::npos ||
                lower.find(L"tray") != std::wstring::npos ||
                lower.find(L"twinui") != std::wstring::npos) {
                std::wstringstream line;
                line << L"Taskbar-related module pid=" << processId
                     << L" name=\"" << entry.szModule
                     << L"\" path=\"" << entry.szExePath << L"\"";
                Log(line.str());
                if (lower == L"taskbar.dll") {
                    LogTaskbarModuleIdentity(entry.szExePath);
                }
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}
struct MonitorLogContext { int count = 0; };

BOOL CALLBACK LogTaskbarWindows(HWND hwnd, LPARAM parameter) {
    auto* context = reinterpret_cast<MonitorLogContext*>(parameter);
    if (!context || context->count >= 16) return FALSE;
    wchar_t className[256]{};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    if (wcscmp(className, L"Shell_TrayWnd") != 0 &&
        wcscmp(className, L"Shell_SecondaryTrayWnd") != 0) return TRUE;
    ++context->count;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    RECT rect{};
    GetWindowRect(hwnd, &rect);
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(monitor, &mi);
    std::wstringstream line;
    line << L"TaskbarWindow[" << context->count << L"] class=\"" << className
         << L"\" hwnd=" << hwnd << L" pid=" << pid
         << L" rect=(" << rect.left << L"," << rect.top << L","
         << rect.right << L"," << rect.bottom << L") monitor=("
         << mi.rcMonitor.left << L"," << mi.rcMonitor.top << L","
         << mi.rcMonitor.right << L"," << mi.rcMonitor.bottom << L")";
    Log(line.str());
    LogTaskbarRelatedModules(pid);
    return TRUE;
}

void LogSystemEnvironment() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion) {
        RTL_OSVERSIONINFOW version{};
        version.dwOSVersionInfoSize = sizeof(version);
        if (rtlGetVersion(&version) == 0) {
            wchar_t line[160]{};
            swprintf_s(line, L"Windows version: %lu.%lu build %lu",
                       version.dwMajorVersion, version.dwMinorVersion,
                       version.dwBuildNumber);
            Log(line);
        }
    }
    MonitorLogContext context{};
    EnumWindows(LogTaskbarWindows, reinterpret_cast<LPARAM>(&context));
    wchar_t summary[80]{};
    swprintf_s(summary, L"Taskbar windows found: %d", context.count);
    Log(summary);
}

void InspectSecondaryTaskbar(IUIAutomation* automation, HWND hwnd, int index) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    wchar_t info[160]{};
    swprintf_s(info, L"Secondary taskbar[%d] HWND=%p PID=%lu", index, hwnd, pid);
    Log(info);
    LogTaskbarRelatedModules(pid);
    IUIAutomationElement* root = nullptr;
    HRESULT hr = automation->ElementFromHandle(hwnd, &root);
    if (FAILED(hr) || !root) {
        Log(L"Secondary taskbar UIA: ElementFromHandle failed.");
        return;
    }
    IUIAutomationCondition* all = nullptr;
    IUIAutomationElementArray* elements = nullptr;
    if (SUCCEEDED(automation->CreateTrueCondition(&all)) &&
        SUCCEEDED(root->FindAll(TreeScope_Descendants, all, &elements)) && elements) {
        int count = 0;
        elements->get_Length(&count);
        wchar_t header[128]{};
        swprintf_s(header, L"Secondary taskbar[%d] UIA descendants: %d (logging at most 300)",
                   index, count);
        Log(header);
        const int limit = count < 300 ? count : 300;
        for (int i = 0; i < limit; ++i) {
            IUIAutomationElement* element = nullptr;
            if (FAILED(elements->GetElement(i, &element)) || !element) continue;
            BSTR name = nullptr, className = nullptr, automationId = nullptr, frameworkId = nullptr;
            CONTROLTYPEID type = 0;
            RECT rect{};
            BOOL isOffscreen = FALSE;
            element->get_CurrentIsOffscreen(&isOffscreen);
            element->get_CurrentName(&name);
            element->get_CurrentClassName(&className);
            element->get_CurrentAutomationId(&automationId);
            element->get_CurrentFrameworkId(&frameworkId);
            element->get_CurrentControlType(&type);
            element->get_CurrentBoundingRectangle(&rect);
            std::wstringstream line;
            line << L"Secondary[" << index << L":" << i << L"] type=" << type
                 << L" class=\"" << OneLine(className ? className : L"") << L"\""
                 << L" id=\"" << OneLine(automationId ? automationId : L"") << L"\""
                 << L" framework=\"" << OneLine(frameworkId ? frameworkId : L"") << L"\""
                 << L" offscreen=" << (isOffscreen ? 1 : 0)
                 << L" name=\"" << OneLine(name ? name : L"") << L"\""
                 << L" rect=(" << rect.left << L"," << rect.top << L","
                 << rect.right << L"," << rect.bottom << L")";
            Log(line.str());
            if (name) SysFreeString(name);
            if (className) SysFreeString(className);
            if (automationId) SysFreeString(automationId);
            if (frameworkId) SysFreeString(frameworkId);
            element->Release();
        }
    } else {
        Log(L"Secondary taskbar UIA: descendant enumeration failed.");
    }
    if (elements) elements->Release();
    if (all) all->Release();
    root->Release();
}

struct SecondaryTaskbarContext { IUIAutomation* automation = nullptr; int count = 0; };
BOOL CALLBACK InspectSecondaryTaskbarWindow(HWND hwnd, LPARAM parameter) {
    auto* context = reinterpret_cast<SecondaryTaskbarContext*>(parameter);
    if (!context || !context->automation) return TRUE;
    wchar_t className[128]{};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    if (wcscmp(className, L"Shell_SecondaryTrayWnd") == 0) {
        ++context->count;
        InspectSecondaryTaskbar(context->automation, hwnd, context->count);
    }
    return TRUE;
}

void InspectTaskbarUi() {
    Log(L"===== System environment begin =====");
    LogSystemEnvironment();
    Log(L"===== System environment end =====");
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = SUCCEEDED(init);
    IUIAutomation* automation = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&automation));
    if (FAILED(hr) || !automation) {
        Log(L"UIA inspection failed: could not create IUIAutomation.");
        if (uninitialize) CoUninitialize();
        return;
    }

    IUIAutomationElement* taskbar = nullptr;
    HWND taskbarHwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (taskbarHwnd) {
        DWORD taskbarPid = 0;
        GetWindowThreadProcessId(taskbarHwnd, &taskbarPid);
        wchar_t windowInfo[160]{};
        swprintf_s(windowInfo, L"Shell_TrayWnd HWND=%p PID=%lu",
                   taskbarHwnd, taskbarPid);
        Log(windowInfo);
        ChildWindowLogContext childContext{};
        EnumChildWindows(taskbarHwnd, LogTaskbarChildWindow,
                         reinterpret_cast<LPARAM>(&childContext));
        wchar_t childSummary[96]{};
        swprintf_s(childSummary, L"Child HWND count logged: %d", childContext.count);
        Log(childSummary);
        hr = automation->ElementFromHandle(taskbarHwnd, &taskbar);
    } else {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    if (FAILED(hr) || !taskbar) {
        Log(L"UIA inspection: could not obtain the Shell_TrayWnd element directly from its HWND.");
    } else {
        IUIAutomationCondition* all = nullptr;
        IUIAutomationElementArray* elements = nullptr;
        if (SUCCEEDED(automation->CreateTrueCondition(&all)) &&
            SUCCEEDED(taskbar->FindAll(TreeScope_Descendants, all, &elements)) && elements) {
            int count = 0;
            elements->get_Length(&count);
            Log(L"----- Taskbar UIA inspection begin -----");
            wchar_t header[96]{};
            swprintf_s(header, L"UIA descendant count: %d (logging at most 500)", count);
            Log(header);
            const int limit = count < 500 ? count : 500;
            for (int i = 0; i < limit; ++i) {
                IUIAutomationElement* element = nullptr;
                if (FAILED(elements->GetElement(i, &element)) || !element) continue;
                BSTR name = nullptr;
                BSTR className = nullptr;
                BSTR automationId = nullptr;
                BSTR frameworkId = nullptr;
                CONTROLTYPEID type = 0;
                BOOL isControl = FALSE;
                BOOL isContent = FALSE;
                int processId = 0;
                RECT rect{};
                element->get_CurrentName(&name);
                element->get_CurrentClassName(&className);
                element->get_CurrentAutomationId(&automationId);
                element->get_CurrentFrameworkId(&frameworkId);
                element->get_CurrentControlType(&type);
                element->get_CurrentIsControlElement(&isControl);
                element->get_CurrentIsContentElement(&isContent);
                element->get_CurrentProcessId(&processId);
                element->get_CurrentBoundingRectangle(&rect);
                std::wstringstream line;
                line << L"[" << i << L"] type=" << type
                     << L" pid=" << processId
                     << L" control=" << (isControl ? 1 : 0)
                     << L" content=" << (isContent ? 1 : 0)
                     << L" class=\"" << OneLine(className ? className : L"") << L"\""
                     << L" id=\"" << OneLine(automationId ? automationId : L"") << L"\""
                     << L" framework=\"" << OneLine(frameworkId ? frameworkId : L"") << L"\""
                     << L" name=\"" << OneLine(name ? name : L"") << L"\""
                     << L" rect=(" << rect.left << L"," << rect.top << L","
                     << rect.right << L"," << rect.bottom << L")";
                Log(line.str());
                if (name) SysFreeString(name);
                if (className) SysFreeString(className);
                if (automationId) SysFreeString(automationId);
                if (frameworkId) SysFreeString(frameworkId);
                element->Release();
            }
            Log(L"----- Taskbar UIA inspection end -----");
        } else {
            Log(L"UIA inspection: failed to enumerate taskbar descendants.");
        }
        if (elements) elements->Release();
        if (all) all->Release();
    }

    SecondaryTaskbarContext secondaryContext{ automation, 0 };
    EnumWindows(InspectSecondaryTaskbarWindow, reinterpret_cast<LPARAM>(&secondaryContext));
    wchar_t secondarySummary[96]{};
    swprintf_s(secondarySummary, L"Secondary taskbar windows inspected: %d", secondaryContext.count);
    Log(secondarySummary);

    if (taskbar) taskbar->Release();
    automation->Release();
    if (uninitialize) CoUninitialize();
    Log(L"UIA inspection finished. Review traywhite.log.");
}
bool ProbeExplorerXaml(HWND taskbar, int colorMode) {
    if (!taskbar || !IsWindow(taskbar)) {
        Log(L"XAML probe skipped: taskbar window is unavailable.");
        return false;
    }
    wchar_t taskbarClass[128]{};
    GetClassNameW(taskbar, taskbarClass, ARRAYSIZE(taskbarClass));
    if (wcscmp(taskbarClass, L"Shell_TrayWnd") != 0 &&
        wcscmp(taskbarClass, L"Shell_SecondaryTrayWnd") != 0) {
        Log(L"XAML probe skipped: target HWND is not a supported Explorer taskbar window.");
        return false;
    }

    DWORD processId = 0;
    const DWORD threadId = GetWindowThreadProcessId(taskbar, &processId);
    if (!threadId || !processId) {
        Log(L"XAML probe skipped: taskbar thread could not be identified.");
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        Log(L"XAML probe skipped: Explorer process identity could not be queried.");
        return false;
    }
    wchar_t imagePath[MAX_PATH]{};
    DWORD imagePathLength = ARRAYSIZE(imagePath);
    const BOOL gotImagePath = QueryFullProcessImageNameW(
        process, 0, imagePath, &imagePathLength);
    CloseHandle(process);
    if (!gotImagePath) {
        Log(L"XAML probe skipped: Explorer image path could not be read.");
        return false;
    }
    const wchar_t* imageName = wcsrchr(imagePath, L'\\');
    imageName = imageName ? imageName + 1 : imagePath;
    if (_wcsicmp(imageName, L"explorer.exe") != 0) {
        Log(L"XAML probe skipped: taskbar window is not hosted by explorer.exe.");
        return false;
    }
    if (g_adapterRuntimePath.empty()) {
        Log(L"XAML probe skipped: staged runtime adapter path is unavailable.");
        return false;
    }
    HMODULE adapter = LoadLibraryW(g_adapterRuntimePath.c_str());
    if (!adapter) {
        const DWORD error = GetLastError();
        std::wstringstream line;
        line << L"XAML probe skipped: adapter DLL could not be loaded, error=" << error << L".";
        Log(line.str());
        return false;
    }
    auto hookProc = reinterpret_cast<HOOKPROC>(GetProcAddress(adapter, "TrayWhiteExplorerHook"));
    if (!hookProc) {
        Log(L"XAML probe skipped: adapter hook export was not found.");
        FreeLibrary(adapter);
        return false;
    }
    bool hookReady = false;
    for (const auto& state : g_explorerHooks) {
        if (state.threadId == threadId && state.hook && state.module) {
            hookReady = true;
            break;
        }
    }
    if (!hookReady) {
        HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, hookProc, adapter, threadId);
        if (!hook) {
            const DWORD error = GetLastError();
            std::wstringstream line;
            line << L"XAML command skipped: Explorer thread hook installation failed, error=" << error << L".";
            Log(line.str());
            FreeLibrary(adapter);
            return false;
        }
        g_explorerHooks.push_back({ threadId, hook, adapter });
    } else {
        FreeLibrary(adapter);
    }
    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    DWORD_PTR messageResult = 0;
    const BOOL sent = probeMessage && SendMessageTimeoutW(
        taskbar, probeMessage, static_cast<WPARAM>(colorMode),
        static_cast<LPARAM>(GetCurrentProcessId()),
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &messageResult);
    if (!sent) {
        const DWORD error = GetLastError();
        std::wstringstream line;
        line << L"XAML probe message was not completed; error=" << error << L".";
        Log(line.str());
        return false;
    }
    Log(L"Explorer clock color command completed; inspect adapter entries in traywhite.log.");
    return true;
}

void ProbeAllTaskbarXaml(int colorMode) {
    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (primary) ProbeExplorerXaml(primary, colorMode);
    HWND after = nullptr;
    while ((after = FindWindowExW(nullptr, after, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ProbeExplorerXaml(after, colorMode);
    }
}

int EffectiveColorMode() {
    const Mode selected = g_mode == Mode::Auto ? g_autoContrastMode : g_mode;
    return selected == Mode::White ? 1 : 2;
}

void ApplyCurrentModeToTaskbars() {
    const Mode effective = g_mode == Mode::Auto ? g_autoContrastMode : g_mode;
    UpdateAdaptiveTrayIcon(effective);
    ProbeAllTaskbarXaml(effective == Mode::White ? 1 : 2);
    g_lastAppliedMode = effective;
    g_lastApplyTick = GetTickCount64();
}

void ApplyCurrentModeIfNeeded() {
    const Mode effective = g_mode == Mode::Auto ? g_autoContrastMode : g_mode;
    const ULONGLONG now = GetTickCount64();
    // Contrast is sampled frequently, but Explorer only needs a command when
    // the selected color changes or as a low-frequency recovery refresh.
    if (effective != g_lastAppliedMode || now - g_lastApplyTick >= 10000) {
        ApplyCurrentModeToTaskbars();
    }
}

void ReleaseExplorerHooks() {
    if (!g_explorerHooks.empty()) {
        const UINT cleanupMessage = RegisterWindowMessageW(
            L"TrayWhite.ExplorerAdapter.Cleanup.v1");
        auto requestRestoreAndCleanup = [cleanupMessage](HWND taskbar) {
            if (!cleanupMessage || !taskbar) return;
            wchar_t eventName[160]{};
            swprintf_s(eventName, L"Local\\TrayWhite.CleanupAck.%lu.%p",
                GetCurrentProcessId(), taskbar);
            HANDLE acknowledgement = CreateEventW(nullptr, TRUE, FALSE, eventName);
            if (!acknowledgement) {
                Log(L"WARNING: could not create Explorer restore acknowledgement event.");
                return;
            }
            const UINT restoreMessage = RegisterWindowMessageW(
                L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
            DWORD_PTR result = 0;
            BOOL sent = restoreMessage && SendMessageTimeoutW(
                taskbar, restoreMessage, 0, static_cast<LPARAM>(GetCurrentProcessId()),
                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2500, &result);
            DWORD ackWait = sent
                ? WaitForSingleObject(acknowledgement, 2500)
                : WAIT_FAILED;
            if (ackWait == WAIT_OBJECT_0) {
                Log(L"Explorer adapter confirmed native taskbar colors were restored before shutdown.");
            } else {
                Log(L"WARNING: standalone taskbar restore was not confirmed; attempting full adapter cleanup anyway.");
            }

            ResetEvent(acknowledgement);
            result = 0;
            sent = SendMessageTimeoutW(
                taskbar, cleanupMessage, static_cast<WPARAM>(GetCurrentProcessId()), 0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2500, &result);
            ackWait = sent
                ? WaitForSingleObject(acknowledgement, 2500)
                : WAIT_FAILED;
            if (ackWait == WAIT_OBJECT_0) {
                Log(L"Explorer adapter confirmed callback removal and overlay cleanup.");
            } else {
                Log(L"WARNING: Explorer did not confirm adapter cleanup; the independent restore command was attempted first.");
            }
            CloseHandle(acknowledgement);
        };
        requestRestoreAndCleanup(FindWindowW(L"Shell_TrayWnd", nullptr));
        HWND after = nullptr;
        while ((after = FindWindowExW(nullptr, after, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr)
            requestRestoreAndCleanup(after);
    }
    for (auto& state : g_explorerHooks) {
        if (state.hook) UnhookWindowsHookEx(state.hook);
        if (state.module) FreeLibrary(state.module);
    }
    g_explorerHooks.clear();
}

HICON g_adaptiveTrayIcon = nullptr;
Mode g_trayIconMode = Mode::Auto;

HICON CreateAdaptiveTrayIcon(Mode mode) {
    constexpr int kSize = 32;
    HDC screen = GetDC(nullptr);
    if (!screen) return nullptr;
    HDC memory = CreateCompatibleDC(screen);
    if (!memory) { ReleaseDC(nullptr, screen); return nullptr; }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = kSize;
    info.bmiHeader.biHeight = -kSize;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP colorBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!colorBitmap || !pixels) {
        if (colorBitmap) DeleteObject(colorBitmap);
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return nullptr;
    }
    std::memset(pixels, 0, kSize * kSize * 4);
    HGDIOBJ oldBitmap = SelectObject(memory, colorBitmap);
    SetBkMode(memory, TRANSPARENT);
    SetTextColor(memory, RGB(255, 255, 255));
    HFONT font = CreateFontW(-23, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ oldFont = font ? SelectObject(memory, font) : nullptr;
    RECT bounds{ 0, 0, kSize, kSize };
    DrawTextW(memory, L"TW", -1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (oldFont) SelectObject(memory, oldFont);
    if (font) DeleteObject(font);

    const bool white = mode != Mode::Black;
    auto* bgra = static_cast<unsigned char*>(pixels);
    for (int i = 0; i < kSize * kSize; ++i) {
        const unsigned char coverage = (std::max)({ bgra[i * 4], bgra[i * 4 + 1], bgra[i * 4 + 2] });
        bgra[i * 4 + 0] = white ? 255 : 0;
        bgra[i * 4 + 1] = white ? 255 : 0;
        bgra[i * 4 + 2] = white ? 255 : 0;
        bgra[i * 4 + 3] = coverage;
    }

    HBITMAP maskBitmap = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = maskBitmap;
    iconInfo.hbmColor = colorBitmap;
    HICON icon = (maskBitmap && colorBitmap) ? CreateIconIndirect(&iconInfo) : nullptr;

    if (maskBitmap) DeleteObject(maskBitmap);
    SelectObject(memory, oldBitmap);
    DeleteObject(colorBitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return icon;
}

void UpdateAdaptiveTrayIcon(Mode mode) {
    if (mode == g_trayIconMode && g_adaptiveTrayIcon) return;
    HICON next = CreateAdaptiveTrayIcon(mode);
    if (!next) {
        Log(L"Adaptive TrayWhite icon creation failed; retaining the previous icon.");
        return;
    }
    HICON previous = g_adaptiveTrayIcon;
    g_adaptiveTrayIcon = next;
    g_trayIconMode = mode;
    if (g_hwnd) {
        g_nid.hIcon = next;
        g_nid.uFlags = NIF_ICON;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(next));
        SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(next));
    }
    if (previous) DestroyIcon(previous);
}

void AddTrayIcon() {
    if (!g_hwnd) return;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT r{};
    GetClientRect(hwnd, &r);
    SetBkMode(dc, TRANSPARENT);
    const std::wstring message =
        L"TrayWhite - experimental native clock text coloring\r\n\r\n"
        L"Mode: " + std::wstring(ModeName()) + L"\r\n"
        L"Startup registration: enabled by default\r\n\r\n"
        L"Experimental: native time/date text recoloring is implemented; system glyphs are not yet supported.\r\n"
        L"White / Black / Auto modes are applied to the native clock text.\r\n\r\n"
        L"Right-click the tray icon to open the menu.\r\n"
        L"Log folder: " + DataDir();
    DrawTextW(dc, message.c_str(), -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK);
    EndPaint(hwnd, &ps);
}
void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), 1, L"自动跟随背景");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), 2, L"白色");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), 3, L"黑色");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 6, L"检查任务栏控件（诊断）");
    AppendMenuW(menu, MF_STRING, 7, L"重新应用当前颜色");
    AppendMenuW(menu, MF_STRING, 4, L"打开日志文件夹");
    AppendMenuW(menu, MF_STRING, 5, L"退出");
    POINT p{};
    GetCursorPos(&p);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) SetMode(Mode::Auto);
    if (cmd == 2) SetMode(Mode::White);
    if (cmd == 3) SetMode(Mode::Black);
    if (cmd == 4) ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (cmd == 5) DestroyWindow(hwnd);
    if (cmd == 6) {
        InspectTaskbarUi();
        ShellExecuteW(nullptr, L"open", (DataDir() + L"\\traywhite.log").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (cmd == 7) {
        Log(L"Starting one-shot, read-only Explorer XAML inspection.");
        ProbeAllTaskbarXaml(EffectiveColorMode());
        ShellExecuteW(nullptr, L"open", (DataDir() + L"\\traywhite.log").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreatedMessage && msg == g_taskbarCreatedMessage) {
        AddTrayIcon();
        Log(L"Explorer taskbar recreated; notification icon registered again.");
        // Explorer may have restarted and discarded all thread hooks and DLL state.
        ReleaseExplorerHooks();
        ApplyCurrentModeToTaskbars();
        return 0;
    }
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        g_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
        g_nid = {};
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.uCallbackMessage = WM_TRAY;
        if (!g_adaptiveTrayIcon) {
            g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(g_autoContrastMode);
            g_trayIconMode = g_autoContrastMode;
        }
        g_nid.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite", ARRAYSIZE(g_nid.szTip));
        AddTrayIcon();
        Log(L"Startup recovery: restoring any stale tray colors left by an earlier TrayWhite build.");
        ProbeAllTaskbarXaml(0);
        SetTimer(hwnd, kTimer, 50, nullptr);
        SetStartup(true);
        wchar_t executablePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, executablePath, ARRAYSIZE(executablePath));
        std::wstringstream startup;
        startup << L"Started. PID=" << GetCurrentProcessId()
                << L" executable=\"" << executablePath
                << L"\". Experimental native clock text coloring build.";
        Log(startup.str());
        return 0;
    }
    case WM_TIMER: {
        const double value = SampleTaskbarLuma();
        if (value >= 0.0 &&
            (g_lastLoggedLuma < 0.0 || std::abs(value - g_lastLoggedLuma) >= 0.015)) {
            wchar_t line[120]{};
            swprintf_s(line, L"Taskbar background median luminance: %.3f", value);
            Log(line);
            g_lastLoggedLuma = value;
        }
        if (g_mode == Mode::Auto && value >= 0.0) {
            const Mode previous = g_autoContrastMode;
            UpdateAutoContrastMode(value);
            if (g_autoContrastMode != previous) {
                Log(std::wstring(L"Auto contrast target changed to: ") +
                    (g_autoContrastMode == Mode::White ? L"White" : L"Black") +
                    L" after stability confirmation.");
            }
        }
        ApplyCurrentModeIfNeeded();
        return 0;
    }
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu(hwnd);
        else if (lp == WM_LBUTTONDBLCLK) ShowWindow(hwnd, SW_SHOW);
        return 0;
    case WM_PAINT:
        Paint(hwnd);
        return 0;
    case WM_DESTROY:
        ReleaseExplorerHooks();
        ScheduleRuntimeAdapterCleanup();
        KillTimer(hwnd, kTimer);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_adaptiveTrayIcon) {
            DestroyIcon(g_adaptiveTrayIcon);
            g_adaptiveTrayIcon = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // Keep one TrayWhite process per interactive user session so multiple
    // copies cannot compete for the tray icon or append confusing diagnostics.
    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\TrayWhite.SingleInstance.v1");
    if (!singleInstance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleInstance);
        return 0;
    }
    if (!PrepareAdapterRuntimeCopy()) {
        MessageBoxW(nullptr,
            L"无法准备任务栏适配组件。请确认 TrayWhite.exe 与 TrayWhiteExplorerAdapter.dll 位于同一文件夹。",
            L"TrayWhite 启动失败", MB_OK | MB_ICONERROR);
        CloseHandle(singleInstance);
        return 1;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(g_autoContrastMode);
    g_trayIconMode = g_autoContrastMode;
    wc.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"TrayWhite - 智能托盘颜色",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 560, 300,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) { CloseHandle(singleInstance); return 1; }
    ShowWindow(hwnd, SW_HIDE);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(singleInstance);
    return 0;
}
