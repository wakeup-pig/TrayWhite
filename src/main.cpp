#include <windows.h>
#include <mmsystem.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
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
constexpr UINT WM_AUTO_MODE_CHANGED = WM_APP + 2;
enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
HWND g_hwnd = nullptr;
UINT g_taskbarCreatedMessage = 0;
NOTIFYICONDATAW g_nid{};
Mode g_autoContrastMode = Mode::White;
bool g_autoInitialized = false;
ULONGLONG g_lastApplyTick = 0;
Mode g_lastAppliedMode = Mode::Auto;
volatile LONG g_autoContrastModeValue = 1;
HANDLE g_samplerStopEvent = nullptr;
HANDLE g_samplerThread = nullptr;
HANDLE g_samplerTimer = nullptr;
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
std::wstring LogPath() {
    PWSTR downloads = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_CREATE, nullptr, &downloads)) && downloads) {
        std::wstring path = downloads; CoTaskMemFree(downloads); path += L"\\traywhite.log"; return path;
    }
    return DataDir() + L"\\traywhite.log";
}
void Log(const std::wstring& msg) {
    const std::wstring path = LogPath();
    std::error_code ec; constexpr std::uintmax_t kMaxLogBytes = 1024 * 1024;
    if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > kMaxLogBytes) {
        const std::wstring backup = path + L".1"; std::filesystem::remove(backup, ec); ec.clear(); std::filesystem::rename(path, backup, ec);
    }
    SYSTEMTIME now{}; GetLocalTime(&now); std::wstringstream line;
    line << L"[" << now.wYear << L"-" << now.wMonth << L"-" << now.wDay << L" " << now.wHour << L":" << now.wMinute << L":" << now.wSecond << L"] " << msg << L"\r\n";
    const std::wstring wide = line.str();
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return; std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, utf8.data(), bytes, nullptr, nullptr);
    utf8.pop_back();
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) { DWORD written = 0; WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr); CloseHandle(file); }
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

    // Sample the notification-area end of the taskbar, where the tray
    // background behind clock/network/audio actually changes with flyouts and
    // translucent taskbar effects. Sampling the whole monitor-width taskbar
    // lets a dark wallpaper dominate the median even while the tray band is
    // visibly light (especially with a right-aligned compact taskbar surface).
    // Keep a bounded 620px band so the work remains constant on ultrawide
    // displays, and use a 3x3 median to reject glyph pixels and transient noise.
    constexpr int xParts[] = { 15, 50, 85 };
    constexpr int yParts[] = { 25, 50, 75 };
    const int sampleWidth = (std::min)(width, 620);
    const int sampleLeft = rect.right - sampleWidth;
    double values[9]{};
    int count = 0;
    for (int yp : yParts) {
        for (int xp : xParts) {
            const int x = sampleLeft + (sampleWidth * xp) / 100;
            const int y = rect.top + (height * yp) / 100;
            const COLORREF pixel = GetPixel(dc, x, y);
            if (pixel == CLR_INVALID) continue;
            const double luminance =
                0.2126 * Linear(GetRValue(pixel) / 255.0) +
                0.7152 * Linear(GetGValue(pixel) / 255.0) +
                0.0722 * Linear(GetBValue(pixel) / 255.0);
            values[count++] = luminance;
        }
    }
    ReleaseDC(nullptr, dc);
    if (count < 5) return -1.0;

    std::sort(values, values + count);
    return values[count / 2];
}

Mode ChooseAutoContrastMode(double luminance) {
    if (luminance < 0.0) return g_autoContrastMode;
    return luminance >= 0.40 ? Mode::Black : Mode::White;
}

void UpdateAutoContrastMode(double luminance) {
    if (luminance < 0.0) return;

    // Balanced response: moderate hysteresis and two consecutive 10 ms
    // samples. This keeps transitions quick while filtering single-frame noise.
    constexpr double kSwitchToBlackLuminance = 0.46;
    constexpr double kSwitchToWhiteLuminance = 0.34;
    constexpr unsigned int kRequiredStableSamples = 2;
    static Mode pendingMode = Mode::Auto;
    static unsigned int pendingSamples = 0;

    if (!g_autoInitialized) {
        g_autoContrastMode = ChooseAutoContrastMode(luminance);
        InterlockedExchange(&g_autoContrastModeValue, static_cast<LONG>(g_autoContrastMode));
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
        InterlockedExchange(&g_autoContrastModeValue, static_cast<LONG>(target));
        pendingMode = Mode::Auto;
        pendingSamples = 0;
    }
}

Mode AutoContrastModeSnapshot() {
    return static_cast<Mode>(InterlockedCompareExchange(&g_autoContrastModeValue, 0, 0));
}

DWORD WINAPI ContrastSamplerThread(void*) {
    if (g_samplerTimer) {
        HANDLE waits[] = { g_samplerStopEvent, g_samplerTimer };
        for (;;) {
            const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wait == WAIT_OBJECT_0) break;
            if (wait != WAIT_OBJECT_0 + 1) continue;
            const double value = SampleTaskbarLuma();
            if (value < 0.0) continue;
            const Mode previous = AutoContrastModeSnapshot();
            UpdateAutoContrastMode(value);
            const Mode current = AutoContrastModeSnapshot();
            if (current != previous && g_hwnd) {
                PostMessageW(g_hwnd, WM_AUTO_MODE_CHANGED, static_cast<WPARAM>(current), 0);
            }
        }
    } else {
        while (WaitForSingleObject(g_samplerStopEvent, 10) == WAIT_TIMEOUT) {
            const double value = SampleTaskbarLuma();
            if (value < 0.0) continue;
            const Mode previous = AutoContrastModeSnapshot();
            UpdateAutoContrastMode(value);
            const Mode current = AutoContrastModeSnapshot();
            if (current != previous && g_hwnd) {
                PostMessageW(g_hwnd, WM_AUTO_MODE_CHANGED, static_cast<WPARAM>(current), 0);
            }
        }
    }
    return 0;
}

void StartContrastSampler() {
    g_samplerStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_samplerStopEvent) {
        Log(L"Contrast sampler event creation failed; automatic contrast sampling is unavailable.");
        return;
    }
    // Prefer a high-resolution waitable timer for a true 10 ms sampling
    // cadence without changing the system-wide timer resolution.
    // Fall back to the event timeout on older Windows builds.
    g_samplerTimer = CreateWaitableTimerExW(
        nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
        TIMER_ALL_ACCESS);
    if (!g_samplerTimer) g_samplerTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (g_samplerTimer) {
        LARGE_INTEGER dueTime{};
        dueTime.QuadPart = -100000; // first tick after 10 ms
        if (!SetWaitableTimer(g_samplerTimer, &dueTime, 10, nullptr, nullptr, FALSE)) {
            CloseHandle(g_samplerTimer);
            g_samplerTimer = nullptr;
        }
    }
    g_samplerThread = CreateThread(nullptr, 0, ContrastSamplerThread, nullptr, 0, nullptr);
    if (!g_samplerThread) {
        Log(L"Contrast sampler thread creation failed; automatic contrast sampling is unavailable.");
        if (g_samplerTimer) {
            CloseHandle(g_samplerTimer);
            g_samplerTimer = nullptr;
        }
        CloseHandle(g_samplerStopEvent);
        g_samplerStopEvent = nullptr;
    }
}

void StopContrastSampler() {
    if (g_samplerStopEvent) SetEvent(g_samplerStopEvent);
    if (g_samplerThread) {
        WaitForSingleObject(g_samplerThread, INFINITE);
        CloseHandle(g_samplerThread);
        g_samplerThread = nullptr;
    }
    if (g_samplerTimer) {
        CloseHandle(g_samplerTimer);
        g_samplerTimer = nullptr;
    }
    if (g_samplerStopEvent) {
        CloseHandle(g_samplerStopEvent);
        g_samplerStopEvent = nullptr;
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

struct TrayIconTargetRects {
    DWORD magic = 0x54575231; // TWR1
    DWORD flags = 0;
    RECT earTrumpet{};
    RECT weChat{};
    RECT overflowChevron{};
};
constexpr wchar_t kTrayIconTargetsMappingName[] = L"Local\\TrayWhite.IconTargets.v1";

TrayIconTargetRects FindTrayIconTargetRects(HWND taskbar) {
    TrayIconTargetRects targets{};
    // Capture one compact UIA snapshot of the notification-area band per
    // process run. This identifies the real localized names/AutomationIds
    // for native network and audio controls before we add their color hooks.
    static bool loggedNotificationBand = false;
    RECT taskbarBounds{};
    const bool haveTaskbarBounds = GetWindowRect(taskbar, &taskbarBounds) != FALSE;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitialize = SUCCEEDED(init);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) {
        Log(L"Tray icon target lookup skipped: COM initialization failed.");
        return targets;
    }

    IUIAutomation* automation = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&automation));
    IUIAutomationElement* root = nullptr;
    IUIAutomationCondition* all = nullptr;
    IUIAutomationElementArray* elements = nullptr;
    if (SUCCEEDED(hr) && automation)
        hr = automation->ElementFromHandle(taskbar, &root);
    if (SUCCEEDED(hr) && root)
        hr = automation->CreateTrueCondition(&all);
    if (SUCCEEDED(hr) && all && root)
        hr = root->FindAll(TreeScope_Descendants, all, &elements);

    if (SUCCEEDED(hr) && elements) {
        int count = 0;
        elements->get_Length(&count);
        for (int i = 0; i < count; ++i) {
            IUIAutomationElement* element = nullptr;
            if (FAILED(elements->GetElement(i, &element)) || !element) continue;
            BSTR rawName = nullptr;
            RECT rect{};
            element->get_CurrentName(&rawName);
            element->get_CurrentBoundingRectangle(&rect);
            std::wstring name = rawName ? rawName : L"";
            if (rawName) SysFreeString(rawName);
            std::transform(name.begin(), name.end(), name.begin(),
                [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });

            const bool validRect = rect.right > rect.left && rect.bottom > rect.top;
            if (!loggedNotificationBand && validRect && haveTaskbarBounds &&
                rect.right >= taskbarBounds.right - 620 &&
                rect.left <= taskbarBounds.right + 4 &&
                rect.bottom >= taskbarBounds.top) {
                BSTR rawClass = nullptr;
                BSTR rawAutomationId = nullptr;
                element->get_CurrentClassName(&rawClass);
                element->get_CurrentAutomationId(&rawAutomationId);
                std::wstringstream diagnostic;
                diagnostic << L"Tray-band UIA candidate name=\"" << OneLine(name.c_str())
                           << L"\" class=\"" << OneLine(rawClass ? rawClass : L"")
                           << L"\" automationId=\"" << OneLine(rawAutomationId ? rawAutomationId : L"")
                           << L"\" rect=(" << rect.left << L"," << rect.top << L","
                           << rect.right << L"," << rect.bottom << L")";
                Log(diagnostic.str());
                if (rawClass) SysFreeString(rawClass);
                if (rawAutomationId) SysFreeString(rawAutomationId);
            }
            if (validRect && !(targets.flags & 1) &&
                name.find(L"eartrumpet") != std::wstring::npos) {
                targets.earTrumpet = rect;
                targets.flags |= 1;
            }
            if (validRect && !(targets.flags & 2) &&
                (name.find(L"\x5FAE\x4FE1\x8F93\x5165\x6CD5") != std::wstring::npos ||
                 name.find(L"wechat") != std::wstring::npos)) {
                targets.weChat = rect;
                targets.flags |= 2;
            }
            if (validRect && !(targets.flags & 4) &&
                (name.find(L"show hidden icons") != std::wstring::npos ||
                 name.find(L"hidden icons") != std::wstring::npos ||
                 name.find(L"\x663E\x793A\x9690\x85CF\x7684\x56FE\x6807") != std::wstring::npos ||
                 name.find(L"\x9690\x85CF\x7684\x56FE\x6807") != std::wstring::npos ||
                 name.find(L"\x96A0\x308C\x3066\x3044\x308B") != std::wstring::npos)) {
                targets.overflowChevron = rect;
                targets.flags |= 4;
            }
            element->Release();
        }
    }

    if (elements) elements->Release();
    if (all) all->Release();
    if (root) root->Release();
    if (automation) automation->Release();
    if (uninitialize) CoUninitialize();
    loggedNotificationBand = true;

    if (targets.flags & 1) {
        std::wstringstream line;
        line << L"UIA matched EarTrumpet tray icon rect=("
             << targets.earTrumpet.left << L"," << targets.earTrumpet.top << L","
             << targets.earTrumpet.right << L"," << targets.earTrumpet.bottom << L")";
        Log(line.str());
    } else {
        Log(L"UIA did not expose an EarTrumpet tray icon name; image recoloring remains disabled for it.");
    }
    if (targets.flags & 2) {
        std::wstringstream line;
        line << L"UIA matched WeChat input tray icon rect=("
             << targets.weChat.left << L"," << targets.weChat.top << L","
             << targets.weChat.right << L"," << targets.weChat.bottom << L")";
        Log(line.str());
    } else {
        Log(L"UIA did not expose a WeChat input tray icon name; image recoloring remains disabled for it.");
    }
    if (targets.flags & 4) {
        std::wstringstream line;
        line << L"UIA matched hidden-icons chevron rect=("
             << targets.overflowChevron.left << L"," << targets.overflowChevron.top << L","
             << targets.overflowChevron.right << L"," << targets.overflowChevron.bottom << L")";
        Log(line.str());
    } else {
        Log(L"UIA did not expose the hidden-icons chevron by accessible name.");
    }
    return targets;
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
    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, ARRAYSIZE(executablePath));
    if (!pathLength || pathLength >= ARRAYSIZE(executablePath)) {
        Log(L"XAML probe skipped: executable path could not be resolved.");
        return false;
    }
    std::wstring adapterPath(executablePath);
    const size_t separator = adapterPath.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        Log(L"XAML probe skipped: executable directory could not be resolved.");
        return false;
    }
    adapterPath.resize(separator + 1);
    adapterPath += L"TrayWhiteExplorerAdapter.dll";
    HMODULE adapter = LoadLibraryW(adapterPath.c_str());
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
    const TrayIconTargetRects targetRects = FindTrayIconTargetRects(taskbar);
    HANDLE targetMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, sizeof(targetRects), kTrayIconTargetsMappingName);
    if (targetMapping) {
        void* view = MapViewOfFile(targetMapping, FILE_MAP_WRITE, 0, 0, sizeof(targetRects));
        if (view) {
            memcpy(view, &targetRects, sizeof(targetRects));
            UnmapViewOfFile(view);
        } else {
            Log(L"Tray icon target mapping could not be written; image recoloring will be skipped.");
        }
    } else {
        Log(L"Tray icon target mapping could not be created; image recoloring will be skipped.");
    }

    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    DWORD_PTR messageResult = 0;
    const BOOL sent = probeMessage && SendMessageTimeoutW(
        taskbar, probeMessage, static_cast<WPARAM>(colorMode), 0,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &messageResult);
    if (targetMapping) CloseHandle(targetMapping);
    if (!sent) {
        const DWORD error = GetLastError();
        std::wstringstream line;
        line << L"XAML probe message was not completed; error=" << error << L".";
        Log(line.str());
        return false;
    }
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
    const Mode selected = g_mode == Mode::Auto ? AutoContrastModeSnapshot() : g_mode;
    return selected == Mode::White ? 1 : 2;
}

void ApplyCurrentModeToTaskbars() {
    const Mode effective = g_mode == Mode::Auto ? AutoContrastModeSnapshot() : g_mode;
    ProbeAllTaskbarXaml(effective == Mode::White ? 1 : 2);
    g_lastAppliedMode = effective;
    g_lastApplyTick = GetTickCount64();
}

void ApplyCurrentModeIfNeeded() {
    const Mode effective = g_mode == Mode::Auto ? AutoContrastModeSnapshot() : g_mode;
    const ULONGLONG now = GetTickCount64();
    // Contrast is sampled frequently, but Explorer only needs a command when
    // the selected color changes or as a low-frequency recovery refresh.
    if (effective != g_lastAppliedMode || now - g_lastApplyTick >= 10000) {
        ApplyCurrentModeToTaskbars();
    }
}

void ReleaseExplorerHooks() {
    for (auto& state : g_explorerHooks) {
        if (state.hook) UnhookWindowsHookEx(state.hook);
        if (state.module) FreeLibrary(state.module);
    }
    g_explorerHooks.clear();
}

void AddTrayIcon() {
    if (!g_hwnd) return;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void OpenLogFolder() {
    std::wstring path = LogPath();
    const size_t separator = path.find_last_of(L"\\\\/");
    if (separator != std::wstring::npos) path.resize(separator);
    if (path.empty()) path = DataDir();
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT r{};
    GetClientRect(hwnd, &r);
    SetBkMode(dc, TRANSPARENT);
    const std::wstring message =
        L"TrayWhite - experimental taskbar color adaptation\r\n\r\n"
        L"Mode: " + std::wstring(ModeName()) + L"\r\n"
        L"Startup registration: enabled by default\r\n\r\n"
        L"Targets: native clock/date text, exposed monochrome glyphs, and UIA-matched EarTrumpet / WeChat input images.\r\n"
        L"Image recoloring is experimental and only runs when the tray button name and XAML image bounds match.\r\n"
        L"Unmatched third-party icons are left untouched. Wi-Fi / volume / battery support is not yet validated.\r\n\r\n"
        L"Right-click the tray icon to open the menu.\r\n"
        L"Log file: " + LogPath();
    DrawTextW(dc, message.c_str(), -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK);
    EndPaint(hwnd, &ps);
}
void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), 1, L"Auto");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), 2, L"White");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), 3, L"Black");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 6, L"Inspect taskbar UI (diagnostic)");
    AppendMenuW(menu, MF_STRING, 7, L"Apply current mode to native clock text");
    AppendMenuW(menu, MF_STRING, 4, L"Open log folder");
    AppendMenuW(menu, MF_STRING, 5, L"Exit");
    POINT p{};
    GetCursorPos(&p);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) SetMode(Mode::Auto);
    if (cmd == 2) SetMode(Mode::White);
    if (cmd == 3) SetMode(Mode::Black);
    if (cmd == 4) OpenLogFolder();
    if (cmd == 5) DestroyWindow(hwnd);
    if (cmd == 6) {
        InspectTaskbarUi();
        ShellExecuteW(nullptr, L"open", LogPath().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    if (cmd == 7) {
        Log(L"Starting one-shot, read-only Explorer XAML inspection.");
        ProbeAllTaskbarXaml(EffectiveColorMode());
        ShellExecuteW(nullptr, L"open", LogPath().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite - experimental clock text coloring", ARRAYSIZE(g_nid.szTip));
        AddTrayIcon();
        StartContrastSampler();
        SetTimer(hwnd, kTimer, 1000, nullptr);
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
    case WM_TIMER:
        ApplyCurrentModeIfNeeded();
        return 0;
    case WM_AUTO_MODE_CHANGED:
        if (g_mode == Mode::Auto) {
            const Mode current = AutoContrastModeSnapshot();
            Log(std::wstring(L"Auto contrast target changed to: ") +
                (current == Mode::White ? L"White" : L"Black") + L".");
            ApplyCurrentModeIfNeeded();
        }
        return 0;
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu(hwnd);
        else if (lp == WM_LBUTTONDBLCLK) ShowWindow(hwnd, SW_SHOW);
        return 0;
    case WM_PAINT:
        Paint(hwnd);
        return 0;
    case WM_DESTROY:
        ProbeAllTaskbarXaml(0);
        ReleaseExplorerHooks();
        KillTimer(hwnd, kTimer);
        StopContrastSampler();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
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

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"TrayWhite",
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
