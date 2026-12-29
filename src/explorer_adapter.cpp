#include <windows.h>
#include <objbase.h>
#include <unknwn.h>
#include <winver.h>
#include <cstdint>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string>
#include <sstream>
#include <vector>
#include <memory>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/base.h>
#include "taskbar_symbols.generated.h"

struct __declspec(uuid("905A0FEF-BC53-11DF-8C49-001E4FC686DA")) ITrayWhiteBufferByteAccess : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Buffer(BYTE** value) = 0;
};

using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::UI::Xaml::DispatcherTimer;
using winrt::Windows::UI::Xaml::FrameworkElement;
using winrt::Windows::UI::Xaml::DependencyObject;
using winrt::Windows::UI::Xaml::DependencyProperty;
using winrt::Windows::UI::Xaml::UIElement;
using winrt::Windows::UI::Xaml::XamlRoot;
using winrt::Windows::UI::Xaml::Visibility;
using winrt::Windows::UI::Xaml::Controls::Control;
using winrt::Windows::UI::Xaml::Controls::Image;
using winrt::Windows::UI::Xaml::Controls::Grid;
using winrt::Windows::UI::Xaml::Controls::Panel;
using winrt::Windows::UI::Xaml::Controls::TextBlock;
using winrt::Windows::UI::Xaml::Media::Brush;
using winrt::Windows::UI::Xaml::Media::SolidColorBrush;
using winrt::Windows::UI::Xaml::Media::ImageSource;
using winrt::Windows::UI::Xaml::Media::VisualTreeHelper;
using winrt::Windows::UI::Xaml::Media::Imaging::RenderTargetBitmap;
using winrt::Windows::UI::Xaml::Media::Imaging::SoftwareBitmapSource;
using winrt::Windows::UI::Xaml::Media::Imaging::WriteableBitmap;

// Bilinear resize for premultiplied BGRA8 glyph buffers: lets us read a
// SoftwareBitmapSource directly (fast) and still produce the same 4x
// supersampled bitmap that RenderTargetBitmap produced for silhouettes.
void UpscaleBgraBilinear(const BYTE* src, int sw, int sh,
                         std::vector<BYTE>& dst, int dw, int dh) {
    dst.assign(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4, 0);
    for (int y = 0; y < dh; ++y) {
        const double sy = (static_cast<double>(y) + 0.5) * sh / dh - 0.5;
        const int y0 = (std::max)(0, (std::min)(sh - 1, static_cast<int>(std::floor(sy))));
        const int y1 = (std::min)(sh - 1, y0 + 1);
        const double fy = (std::max)(0.0, (std::min)(1.0, sy - y0));
        for (int x = 0; x < dw; ++x) {
            const double sx = (static_cast<double>(x) + 0.5) * sw / dw - 0.5;
            const int x0 = (std::max)(0, (std::min)(sw - 1, static_cast<int>(std::floor(sx))));
            const int x1 = (std::min)(sw - 1, x0 + 1);
            const double fx = (std::max)(0.0, (std::min)(1.0, sx - x0));
            const BYTE* p00 = src + (static_cast<size_t>(y0) * sw + x0) * 4;
            const BYTE* p10 = src + (static_cast<size_t>(y0) * sw + x1) * 4;
            const BYTE* p01 = src + (static_cast<size_t>(y1) * sw + x0) * 4;
            const BYTE* p11 = src + (static_cast<size_t>(y1) * sw + x1) * 4;
            BYTE* out = dst.data() + (static_cast<size_t>(y) * dw + x) * 4;
            for (int c = 0; c < 4; ++c) {
                const double v = (1.0 - fx) * (1.0 - fy) * p00[c] +
                                 fx * (1.0 - fy) * p10[c] +
                                 (1.0 - fx) * fy * p01[c] +
                                 fx * fy * p11[c];
                out[c] = static_cast<BYTE>(std::lround(v));
            }
        }
    }
}

namespace {
constexpr wchar_t kProbeMessageName[] = L"TrayWhite.ExplorerAdapter.ColorCommand.v2";
// High bit in the color-command wParam: light refresh of already-tinted icons
// only (no XAML tree scan); keeps in-place glyph changes responsive.
constexpr WPARAM kRefreshIconsFlag = 0x100;
// Fast path: only detect newly created / swapped input-indicator glyphs so
// Explorer's native dark disabled "×" never flashes before our white overlay.
constexpr WPARAM kFastIconRefreshFlag = 0x200;
constexpr wchar_t kLogFolderName[] = L"TrayWhite";
constexpr wchar_t kLogFileName[] = L"traywhite.log";

int g_nativeTrayMode = 2;  // 0 = restore, 1 = white, 2 = black
int g_lastVisualMode = 0;  // mode whose colour is currently displayed
constexpr double kFadeDurationMs = 200.0;

double Clamp01(double value) {
    return value < 0.0 ? 0.0 : (value > 1.0 ? 1.0 : value);
}

double NowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// Quick take-off, gentle landing: the new colour is clearly there at once,
// then settles softly instead of jumping.
double EaseOutCubic(double t) {
    t = Clamp01(t);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

struct SavedForeground {
    winrt::weak_ref<TextBlock> element;
    Brush original{ nullptr };
};
std::vector<SavedForeground> g_savedForegrounds;
SolidColorBrush g_textBrush{ nullptr };
double g_textVisual = 0.0;  // 0 = black, 1 = white (animated for every text icon)
double g_textFrom = 0.0;
double g_textTo = 0.0;
double g_textFadeStart = 0.0;
bool g_textFadeActive = false;

void UpdateTextBrushColor() {
    if (!g_textBrush) return;
    const BYTE level = static_cast<BYTE>(std::lround(255.0 * Clamp01(g_textVisual)));
    g_textBrush.Color(winrt::Windows::UI::Color{ 255, level, level, level });
}

bool HasSavedForeground(const TextBlock& element);

void ApplySavedTextForeground(const TextBlock& text, int mode) {
    // The "IME disabled" indicator shown while a flyout is open is a U+EB90
    // filled disc with a transparent X cut-out. Keep the native glyph and its
    // font intact, and only drive its foreground colour synchronously:
    //   - dark taskbar  -> white disc, dark X showing through the cut-out
    //   - light taskbar -> black disc, light X showing through the cut-out
    // Setting the brush before Explorer renders that TextBlock also removes
    // the black first frame when the flyout opens or closes.
    if (mode == 0) {
        for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
            auto saved = it->element.get();
            if (!saved) {
                it = g_savedForegrounds.erase(it);
                continue;
            }
            if (winrt::get_abi(saved) == winrt::get_abi(text)) {
                saved.Foreground(it->original);
                it = g_savedForegrounds.erase(it);
            } else {
                ++it;
            }
        }
        return;
    }

    if (!HasSavedForeground(text)) {
        g_savedForegrounds.push_back({ winrt::make_weak(text), text.Foreground() });
    }
    if (!g_textBrush) {
        g_textBrush = SolidColorBrush(winrt::Windows::UI::Color{ 255, 255, 255, 255 });
    }
    UpdateTextBrushColor();
    auto current = text.Foreground().try_as<SolidColorBrush>();
    if (!current || winrt::get_abi(current) != winrt::get_abi(g_textBrush)) {
        text.Foreground(g_textBrush);
    }
}

void Log(const std::wstring& message) {
    wchar_t localAppData[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, ARRAYSIZE(localAppData));
    if (length == 0 || length >= ARRAYSIZE(localAppData)) return;

    std::wstring folder = std::wstring(localAppData) + L"\\" + kLogFolderName;
    CreateDirectoryW(folder.c_str(), nullptr);

    const std::wstring path = folder + L"\\" + kLogFileName;
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t line[2048]{};
    swprintf_s(line, L"[ExplorerAdapter %04u-%02u-%02u %02u:%02u:%02u] %s\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
        message.c_str());

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (bytes > 1) {
        std::vector<char> utf8(static_cast<size_t>(bytes));
        WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), bytes, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, utf8.data(), static_cast<DWORD>(bytes - 1), &written, nullptr);
    }
    CloseHandle(file);
}

std::wstring DumpEscape(const std::wstring& value, size_t limit = 100) {
    std::wstring out;
    const size_t count = value.size() < limit ? value.size() : limit;
    wchar_t buffer[8]{};
    for (size_t i = 0; i < count; ++i) {
        const wchar_t ch = value[i];
        if (ch >= 0x20 && ch < 0x7F) {
            out += ch;
        } else {
            swprintf_s(buffer, L"\\u%04X", static_cast<unsigned>(ch & 0xFFFF));
            out += buffer;
        }
    }
    if (value.size() > limit) out += L"...";
    return out;
}

void DumpTreeLog(const std::wstring& line, bool first) {
    wchar_t localAppData[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, ARRAYSIZE(localAppData));
    if (length == 0 || length >= ARRAYSIZE(localAppData)) return;
    const std::wstring folder = std::wstring(localAppData) + L"\\" + kLogFolderName;
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring path = folder + L"\\xamltree.log";
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, first ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const std::wstring text = line + L"\r\n";
    DWORD written = 0;
    WriteFile(file, text.c_str(), static_cast<DWORD>(text.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
}

void DumpXamlTree(const UIElement& element, int depth, int& visited, bool& first) {
    if (depth > 50 || visited >= 6000) return;
    ++visited;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            std::wstringstream line;
            line << L"[" << visited << L"] d" << depth
                 << L" class=" << winrt::get_class_name(framework).c_str()
                 << L" name=" << DumpEscape(framework.Name().c_str());
            try {
                const std::wstring an(winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str());
                if (!an.empty()) line << L" an=" << DumpEscape(an, 70);
            } catch (...) {}
            if (auto text = framework.try_as<TextBlock>()) {
                line << L" text=" << DumpEscape(text.Text().c_str());
            }
            if (auto image = framework.try_as<Image>()) {
                const auto source = image.Source();
                line << L" src=" << (source
                    ? winrt::get_class_name(source).c_str() : L"null");
            }
            line << L" size=" << static_cast<int>(framework.ActualWidth() + 0.5)
                 << L"x" << static_cast<int>(framework.ActualHeight() + 0.5)
                 << L" vis=" << static_cast<int>(framework.Visibility())
                 << L" op=" << framework.Opacity();
            DumpTreeLog(line.str(), first);
            first = false;
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && visited < 6000; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) DumpXamlTree(child, depth + 1, visited, first);
        }
    } catch (...) {
        DumpTreeLog(L"<dump exception>", false);
    }
}

bool IsReadable(const void* address, size_t bytes) {
    if (!address || bytes == 0) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        return false;
    }
    const DWORD protection = info.Protect & 0xff;
    const bool readable = protection == PAGE_READONLY ||
        protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
        protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
        protection == PAGE_EXECUTE_WRITECOPY;
    if (!readable) return false;
    const auto start = reinterpret_cast<std::uintptr_t>(address);
    const auto region = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
    if (start < region) return false;
    const auto delta = start - region;
    return delta <= info.RegionSize && bytes <= info.RegionSize - delta;
}

bool RvaInSection(HMODULE module, DWORD rva, bool requireExecutable) {
    if (!module) return false;
    const auto* base = reinterpret_cast<const BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!IsReadable(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew <= 0) return false;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        static_cast<DWORD>(dos->e_lfanew) >= nt->OptionalHeader.SizeOfImage ||
        rva >= nt->OptionalHeader.SizeOfImage) return false;

    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const size_t sectionBytes = static_cast<size_t>(nt->FileHeader.NumberOfSections) *
                                sizeof(IMAGE_SECTION_HEADER);
    if (!IsReadable(sections, sectionBytes)) return false;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const DWORD begin = sections[i].VirtualAddress;
        const DWORD span = (std::max)(sections[i].Misc.VirtualSize, sections[i].SizeOfRawData);
        if (rva >= begin && rva - begin < span) {
            const bool executable = (sections[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
            return executable == requireExecutable;
        }
    }
    return false;
}

bool TaskbarPdbMatches(HMODULE module) {
    if (!traywhite::symbols::kAvailable) {
        Log(L"Probe refused: generated taskbar symbol metadata is unavailable.");
        return false;
    }
    if (!module) {
        Log(L"Probe refused: taskbar.dll is not loaded in Explorer.");
        return false;
    }

    const auto* base = reinterpret_cast<const BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!IsReadable(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew <= 0) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) {
        return false;
    }

    const auto& debugDirectory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (!debugDirectory.VirtualAddress ||
        debugDirectory.Size < sizeof(IMAGE_DEBUG_DIRECTORY) ||
        debugDirectory.VirtualAddress >= nt->OptionalHeader.SizeOfImage ||
        debugDirectory.Size > nt->OptionalHeader.SizeOfImage - debugDirectory.VirtualAddress) {
        return false;
    }
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(
        base + debugDirectory.VirtualAddress);
    if (!IsReadable(entries, debugDirectory.Size)) return false;
    const size_t count = debugDirectory.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW ||
            entries[i].AddressOfRawData >= nt->OptionalHeader.SizeOfImage ||
            entries[i].SizeOfData < 24) continue;
        const BYTE* cv = base + entries[i].AddressOfRawData;
        if (!IsReadable(cv, 24)) continue;
        DWORD signature = 0;
        std::memcpy(&signature, cv, sizeof(signature));
        if (signature != 0x53445352) continue;

        GUID actualGuid{};
        DWORD actualAge = 0;
        std::memcpy(&actualGuid, cv + 4, sizeof(actualGuid));
        std::memcpy(&actualAge, cv + 20, sizeof(actualAge));
        GUID expectedGuid{};
        const HRESULT parse = CLSIDFromString(traywhite::symbols::kPdbGuid, &expectedGuid);
        const bool matches = SUCCEEDED(parse) &&
            IsEqualGUID(actualGuid, expectedGuid) &&
            actualAge == traywhite::symbols::kPdbAge;
        if (!matches) Log(L"Probe refused: taskbar.dll PDB GUID/Age mismatch.");
        return matches;
    }
    Log(L"Probe refused: no RSDS CodeView record in taskbar.dll.");
    return false;
}

extern "C" __declspec(noinline) HRESULT __cdecl QueryInterfaceWithSeh(
    IUnknown* instance, REFIID iid, void** result) {
    __try {
        return instance->QueryInterface(iid, result);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_POINTER;
    }
}

bool SafeReadPointer(const void* address, void** value) {
    if (!value || !IsReadable(address, sizeof(void*))) return false;
    __try {
        *value = *reinterpret_cast<void* const*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* FindTaskBandInterface(HWND taskbarWindow, bool secondary, std::uintptr_t vtableRva) {
    HWND taskSwitchWindow = secondary
        ? FindWindowExW(taskbarWindow, nullptr, L"WorkerW", nullptr)
        : reinterpret_cast<HWND>(GetPropW(taskbarWindow, L"TaskbandHWND"));
    if (!taskSwitchWindow) {
        Log(secondary ? L"Secondary taskbar WorkerW child was not found."
                      : L"TaskbandHWND property was not found.");
        return nullptr;
    }

    void* taskBand = reinterpret_cast<void*>(GetWindowLongPtrW(taskSwitchWindow, 0));
    if (!IsReadable(taskBand, sizeof(void*))) {
        Log(L"Taskband object pointer is not readable.");
        return nullptr;
    }

    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    const void* expectedVtable = reinterpret_cast<const BYTE*>(module) + vtableRva;
    void* cursor = taskBand;
    for (int i = 0; i < 20; ++i) {
        void* currentVtable = nullptr;
        if (!SafeReadPointer(cursor, &currentVtable)) break;
        if (currentVtable == expectedVtable) return cursor;
        cursor = static_cast<void**>(cursor) + 1;
    }
    Log(L"Matching taskband interface vtable was not found.");
    return nullptr;
}

extern "C" __declspec(noinline) int __cdecl InvokeTaskbarHostWithSeh(
    void* functionAddress, void* interfacePointer, void** sharedPair) {
    __try {
        using GetTaskbarHostFn = void* (WINAPI*)(void*, void**);
        reinterpret_cast<GetTaskbarHostFn>(functionAddress)(interfacePointer, sharedPair);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SafeGetTaskbarHost(void* interfacePointer, std::uintptr_t functionRva, void** sharedPair) {
    if (!interfacePointer || !sharedPair) return false;
    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    if (!module) return false;
    void* functionAddress = reinterpret_cast<BYTE*>(module) + functionRva;
    if (InvokeTaskbarHostWithSeh(functionAddress, interfacePointer, sharedPair)) return true;
    Log(L"GetTaskbarHost call raised a structured exception; probe stopped safely.");
    return false;
}

bool SafeReadFrameElementOffset(std::uintptr_t functionRva, size_t* offset) {
    if (!offset) return false;
    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    const BYTE* code = reinterpret_cast<const BYTE*>(module) + functionRva;
    if (!IsReadable(code, 8)) return false;
    if (code[0] != 0x48 || code[1] != 0x83 || code[2] != 0xEC ||
        code[4] != 0x48 || code[5] != 0x83 || code[6] != 0xC1 ||
        code[7] < 0x10 || code[7] > 0x7F) {
        Log(L"TaskbarHost::FrameHeight prologue does not match the expected x64 pattern.");
        return false;
    }
    *offset = code[7];
    return true;
}

extern "C" __declspec(noinline) int __cdecl InvokeDecrefWithSeh(
    void* functionAddress, void* controlBlock) {
    __try {
        using DecrefFn = void (WINAPI*)(void*);
        reinterpret_cast<DecrefFn>(functionAddress)(controlBlock);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SafeDecref(void* controlBlock, std::uintptr_t functionRva) {
    if (!controlBlock) return true;
    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    if (!module) return false;
    void* functionAddress = reinterpret_cast<BYTE*>(module) + functionRva;
    if (InvokeDecrefWithSeh(functionAddress, controlBlock)) return true;
    Log(L"Shared pointer control-block release raised a structured exception.");
    return false;
}

bool ContainsInsensitive(std::wstring value, const wchar_t* needle) {
    std::wstring lowerNeedle(needle ? needle : L"");
    for (auto& ch : value) ch = static_cast<wchar_t>(towlower(ch));
    for (auto& ch : lowerNeedle) ch = static_cast<wchar_t>(towlower(ch));
    return !lowerNeedle.empty() && value.find(lowerNeedle) != std::wstring::npos;
}

// ---------------------------------------------------------------------------
// Native text elements (clock, network/volume glyphs, language text, chevron)
// ---------------------------------------------------------------------------

bool HasSavedForeground(const TextBlock& element) {
    for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
        auto savedElement = it->element.get();
        if (!savedElement) {
            it = g_savedForegrounds.erase(it);
            continue;
        }
        if (winrt::get_abi(savedElement) == winrt::get_abi(element)) return true;
        ++it;
    }
    return false;
}

void ApplyNamedClockText(const UIElement& element, int depth, int& changed, int mode) {
    if (depth > 28 || changed >= 32) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            const auto name = framework.Name();
            if (name == L"TimeInnerTextBlock" || name == L"DateInnerTextBlock") {
                if (auto text = framework.try_as<TextBlock>()) {
                    ApplySavedTextForeground(text, mode);
                    ++changed;
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && changed < 32; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) ApplyNamedClockText(child, depth + 1, changed, mode);
        }
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"Clock text color operation HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {}
}

bool IsVolumeGlyph(const std::wstring& value) {
    if (value.size() != 1) return false;
    switch (value[0]) {
    case L'\uE74F': case L'\uE992': case L'\uE993': case L'\uE994':
    case L'\uE995': case L'\uEA85': case L'\uEBC5':
        return true;
    default: return false;
    }
}

bool IsNetworkGlyph(const std::wstring& value) {
    if (value.size() != 1) return false;
    switch (value[0]) {
    case L'\uE709': case L'\uE7F4': case L'\uE839':
    case L'\uE86C': case L'\uE86D': case L'\uE86E':
    case L'\uE86F': case L'\uE870':
    case L'\uEC1E': case L'\uEC3C': case L'\uEC3D':
    case L'\uEC3E': case L'\uEC3F': case L'\uF384':
    case L'\uF8C3': case L'\uF8C4': case L'\uF8C5':
    case L'\uF8C6': case L'\uF8C7': case L'\uF8C8':
    case L'\uF8C9': case L'\uF8CA': case L'\uF8CB':
    case L'\uF8CC':
        return true;
    default: return false;
    }
}

void ApplyNativeTrayElementsRecursive(
    const UIElement& element, int depth, int mode,
    bool inControlCenter, bool inLanguageText, bool inChevron,
    bool inEarTrumpet, bool inWeChat, int& changed) {
    if (depth > 25 || changed >= 64) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool nextControlCenter = inControlCenter;
        bool nextLanguageText = inLanguageText;
        bool nextChevron = inChevron;
        bool nextEarTrumpet = inEarTrumpet;
        bool nextWeChat = inWeChat;

        if (framework) {
            const auto className = winrt::get_class_name(framework);
            const std::wstring classText(className.c_str());
            const std::wstring frameworkName(framework.Name().c_str());
            std::wstring accessibleName;
            try {
                accessibleName = winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str();
            } catch (...) {}
            if (frameworkName == L"ControlCenterButton") nextControlCenter = true;
            if (classText.find(L"LanguageTextIconContent") != std::wstring::npos ||
                frameworkName == L"LanguageInnerTextBlock") {
                nextLanguageText = true;
            }
            // Every input-indicator IconView (language glyph, mode glyph, and
            // the disabled "×" glyph shown while a flyout like Quick Settings
            // has focus) lives under one accessible name; tint all of its text
            // regardless of which inner content class Windows chose.
            if (classText == L"SystemTray.IconView" &&
                accessibleName.find(L"任务栏输入指示") != std::wstring::npos) {
                nextLanguageText = true;
            }
            if (classText == L"SystemTray.ChevronIconView") nextChevron = true;
            if (ContainsInsensitive(accessibleName, L"wechat") ||
                ContainsInsensitive(frameworkName, L"wechat") ||
                accessibleName.find(L"微信") != std::wstring::npos ||
                frameworkName.find(L"微信") != std::wstring::npos) {
                nextWeChat = true;
            }
            if (!nextWeChat &&
                (ContainsInsensitive(accessibleName, L"eartrumpet") ||
                 ContainsInsensitive(frameworkName, L"eartrumpet"))) {
                nextEarTrumpet = true;
            }

            if (auto text = framework.try_as<TextBlock>()) {
                const std::wstring value(text.Text().c_str());
                const bool nativeVolumeOrNetwork = nextControlCenter &&
                    (IsVolumeGlyph(value) || IsNetworkGlyph(value));
                // The visible IME indicator is an Image on current Windows 11
                // builds; a text variant is still handled if it appears.
                const bool nativeLanguageIndicator = nextLanguageText;
                const bool nativeChevron = nextChevron;
                const bool earTrumpetText = nextEarTrumpet && !nextWeChat;
                if (!nextWeChat || nativeLanguageIndicator) {
                    if (nativeVolumeOrNetwork || nativeLanguageIndicator ||
                        nativeChevron || earTrumpetText) {
                        ApplySavedTextForeground(text, mode);
                        ++changed;
                    }
                }
            }
        }

        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && changed < 64; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) {
                ApplyNativeTrayElementsRecursive(
                    child, depth + 1, mode, nextControlCenter,
                    nextLanguageText, nextChevron, nextEarTrumpet, nextWeChat, changed);
            }
        }
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"Native tray text operation HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Bitmap tray icons (input-method 中/英 glyph and EarTrumpet)
//
// These icons are XAML Images, so Foreground has no effect. A separate Image
// overlay is placed next to the original in its Grid; the original Image
// (and Explorer's binding for it) is never modified. The overlay shows a
// white silhouette rendered from the original in the background colour
// (fully transparent where the icon is transparent). The original is only
// hidden while a ready overlay is shown, and is restored before the overlay
// is removed, so there is no blank frame in either direction.
// ---------------------------------------------------------------------------

bool GetBufferBytes(const winrt::Windows::Storage::Streams::IBuffer& buffer, BYTE** bytes) {
    if (!bytes) return false;
    *bytes = nullptr;
    auto unknown = reinterpret_cast<IUnknown*>(winrt::get_abi(buffer));
    if (!unknown) return false;
    ITrayWhiteBufferByteAccess* access = nullptr;
    if (FAILED(unknown->QueryInterface(__uuidof(ITrayWhiteBufferByteAccess),
                                       reinterpret_cast<void**>(&access))) || !access) {
        return false;
    }
    BYTE* raw = nullptr;
    const HRESULT hr = access->Buffer(&raw);
    access->Release();
    if (FAILED(hr) || !raw) return false;
    *bytes = raw;
    return true;
}

enum class TintKind { Silhouette, LanguageBadge };
enum class FadeKind { None, Silhouette, BadgeCrossfade };

struct TintedIconState {
    winrt::weak_ref<Image> image;
    winrt::weak_ref<Image> overlay;
    winrt::weak_ref<Image> fadeOverlay;
    winrt::weak_ref<Image> probe;
    winrt::weak_ref<Panel> probeHost;
    winrt::weak_ref<Panel> host;
    winrt::Windows::Foundation::IInspectable originalOpacity{ nullptr };
    double originalOpacityValue = 1.0;
    uintptr_t trackedSource = 0;
    uint64_t generation = 0;
    uint64_t lastHash = 0;
    int lastWidth = 0;
    int lastHeight = 0;
    int lastCovered = 0;
    int readyMode = 0;
    TintKind kind = TintKind::Silhouette;
    bool pending = false;
    bool whiteShown = false;
    bool zeroLogged = false;
    bool hotRefresh = false;
    bool everShown = false;
    bool nativeWhiteLogged = false;
    double visualWhite = 0.0;
    bool fadeActive = false;
    FadeKind fadeKind = FadeKind::None;
    double fadeFrom = 0.0;
    double fadeTo = 0.0;
    double fadeStart = 0.0;
};

std::wstring g_lastTraySummary;

std::vector<std::shared_ptr<TintedIconState>> g_tintedIcons;
// The SystemTrayFrame the tracked icons live under, so the fast refresh tick
// can rescan for icons Explorer rebuilt (e.g. when the input method changes)
// without waiting for the next full probe.
winrt::weak_ref<UIElement> g_trayRoot;

// Synchronous dependency-property watches on the input-indicator subtree.
// Explorer replaces the IME glyph (Image.Source or ContentPresenter.Content)
// inside the same UI-thread call that later renders the frame; our 16 ms poll
// used to see the native dark glyph only after it had already hit the screen.
// These callbacks fire before that frame is composed, so the glyph is hidden
// and its white replacement is queued immediately.
struct PropertyWatch {
    winrt::weak_ref<DependencyObject> object;
    DependencyProperty property{ nullptr };
    int64_t token = 0;
};
std::vector<PropertyWatch> g_propertyWatches;
extern bool g_inputIndicatorViewsReady;
void SyncInputIndicatorNow(int mode);
void UpdateTintedIcon(const Image& image, int mode, bool hotRefresh,
                      TintKind kind);

void OnInputIndicatorPropertyChanged(const DependencyObject&, const DependencyProperty& property) {
    if (g_nativeTrayMode == 1 || g_nativeTrayMode == 2) {
        if (property == winrt::Windows::UI::Xaml::Automation::AutomationProperties::NameProperty()) {
            g_inputIndicatorViewsReady = false;
        }
        SyncInputIndicatorNow(g_nativeTrayMode);
    }
}

void WatchInputIndicatorProperty(const DependencyObject& object,
                                 const DependencyProperty& property) {
    if (!object || !property) return;
    const auto identity = winrt::get_abi(object);
    for (const auto& watch : g_propertyWatches) {
        auto current = watch.object.get();
        if (current && winrt::get_abi(current) == identity &&
            winrt::get_abi(watch.property) == winrt::get_abi(property)) {
            return;
        }
    }
    try {
        const int64_t token = object.RegisterPropertyChangedCallback(
            property,
            winrt::Windows::UI::Xaml::DependencyPropertyChangedCallback(
                &OnInputIndicatorPropertyChanged));
        g_propertyWatches.push_back({ winrt::make_weak(object), property, token });
    } catch (...) {}
}

void ClearInputIndicatorWatches() {
    for (const auto& watch : g_propertyWatches) {
        auto current = watch.object.get();
        if (current && watch.property) {
            try {
                current.UnregisterPropertyChangedCallback(watch.property, watch.token);
            } catch (...) {}
        }
    }
    g_propertyWatches.clear();
}

// Colour transitions run on a DispatcherTimer owned by Explorer's UI thread.
// It only runs for the few hundred milliseconds a fade takes and is stopped
// again once every text/icon has settled, so idle cost stays at the refresh tick.
DispatcherTimer g_animTimer{ nullptr };
winrt::event_token g_animTimerToken{};
bool g_animTimerRunning = false;

void OnAnimationTick();
void EnsureAnimTimer();
void StopAnimTimer();

std::shared_ptr<TintedIconState> FindTintedIcon(const Image& image) {
    const auto identity = winrt::get_abi(image);
    for (auto& state : g_tintedIcons) {
        auto current = state->image.get();
        if (current && winrt::get_abi(current) == identity) return state;
    }
    return nullptr;
}

void RestoreIconOpacity(const std::shared_ptr<TintedIconState>& state) {
    auto image = state->image.get();
    if (!image) return;
    try {
        const auto property = UIElement::OpacityProperty();
        if (state->originalOpacity == DependencyProperty::UnsetValue())
            image.ClearValue(property);
        else if (state->originalOpacity)
            image.SetValue(property, state->originalOpacity);
    } catch (...) {}
}

void RemoveFadeOverlay(const std::shared_ptr<TintedIconState>& state) {
    if (auto fade = state->fadeOverlay.get()) {
        try {
            auto parent = VisualTreeHelper::GetParent(fade).try_as<Panel>();
            if (parent) {
                auto children = parent.Children();
                for (uint32_t index = 0; index < children.Size(); ++index) {
                    if (children.GetAt(index) == fade) {
                        children.RemoveAt(index);
                        break;
                    }
                }
            }
        } catch (...) {}
    }
    state->fadeOverlay = nullptr;
}

void DetachOverlay(const std::shared_ptr<TintedIconState>& state) {
    RemoveFadeOverlay(state);
    if (auto probeHost = state->probeHost.get()) {
        try {
            if (auto parent = VisualTreeHelper::GetParent(probeHost).try_as<Panel>()) {
                auto children = parent.Children();
                for (uint32_t index = 0; index < children.Size(); ++index) {
                    if (children.GetAt(index) == probeHost) {
                        children.RemoveAt(index);
                        break;
                    }
                }
            }
        } catch (...) {}
        state->probeHost = nullptr;
        state->probe = nullptr;
    }
    auto overlay = state->overlay.get();
    if (!overlay) return;
    try {
        auto parent = VisualTreeHelper::GetParent(overlay).try_as<Panel>();
        if (!parent) parent = state->host.get();
        if (parent) {
            auto children = parent.Children();
            for (uint32_t index = 0; index < children.Size(); ++index) {
                if (children.GetAt(index) == overlay) {
                    children.RemoveAt(index);
                    break;
                }
            }
        }
    } catch (...) {}
    state->overlay = nullptr;
}

void ResetStateVisuals(const std::shared_ptr<TintedIconState>& state) {
    RestoreIconOpacity(state);
    RemoveFadeOverlay(state);
    if (auto overlay = state->overlay.get()) {
        try { overlay.Visibility(Visibility::Collapsed); } catch (...) {}
    }
    state->whiteShown = false;
    state->readyMode = 0;
    state->pending = false;
    state->fadeActive = false;
    state->fadeKind = FadeKind::None;
    state->visualWhite = 0.0;
    state->everShown = false;
    state->lastHash = 0;
    ++state->generation;
}

void RestoreTintedIcon(const std::shared_ptr<TintedIconState>& state) {
    // Show the original before removing the overlay: never a blank frame.
    ResetStateVisuals(state);
    DetachOverlay(state);
}

void StopAnimTimer() {
    if (g_animTimer && g_animTimerRunning) {
        try { g_animTimer.Stop(); } catch (...) {}
    }
    g_animTimerRunning = false;
}

void EnsureAnimTimer() {
    try {
        if (!g_animTimer) {
            g_animTimer = DispatcherTimer();
            g_animTimer.Interval(winrt::Windows::Foundation::TimeSpan(std::chrono::milliseconds(12)));
            g_animTimerToken = g_animTimer.Tick([](const IInspectable&, const IInspectable&) {
                OnAnimationTick();
            });
        }
        if (!g_animTimerRunning) {
            g_animTimer.Start();
            g_animTimerRunning = true;
        }
    } catch (...) {
        g_animTimerRunning = false;
    }
}

void RestoreAllTintedIcons() {
    StopAnimTimer();
    for (auto& state : g_tintedIcons) {
        ResetStateVisuals(state);
        DetachOverlay(state);
    }
    g_tintedIcons.clear();
}

std::wstring DescribeVisualAncestors(const DependencyObject& start, int levels) {
    std::wstringstream out;
    DependencyObject current = start;
    for (int i = 0; i < levels && current; ++i) {
        try {
            std::wstring piece;
            if (auto framework = current.try_as<FrameworkElement>()) {
                piece = winrt::get_class_name(framework).c_str();
                const std::wstring name(framework.Name().c_str());
                if (!name.empty()) piece += L"#" + name;
                try {
                    std::wstring an(winrt::Windows::UI::Xaml::Automation::AutomationProperties::
                        GetName(framework).c_str());
                    for (auto& ch : an) {
                        if (ch == L'\r' || ch == L'\n') ch = L' ';
                    }
                    if (!an.empty()) {
                        if (an.size() > 36) an.resize(36);
                        piece += L"{\"" + an + L"\"}";
                    }
                } catch (...) {}
            } else {
                piece = winrt::get_class_name(current).c_str();
            }
            out << (i ? L" < " : L"") << piece;
            current = VisualTreeHelper::GetParent(current);
        } catch (...) { break; }
    }
    return out.str();
}

// Copies every layout property of a tray Image onto an overlay sibling so the
// overlay lines up exactly with the element it replaces (or fades against it).
void ConfigureOverlayLike(Image& overlay, const Image& image) {
    overlay.IsHitTestVisible(false);
    overlay.Stretch(image.Stretch());
    overlay.Width(image.Width());
    overlay.Height(image.Height());
    overlay.MinWidth(image.MinWidth());
    overlay.MaxWidth(image.MaxWidth());
    overlay.MinHeight(image.MinHeight());
    overlay.MaxHeight(image.MaxHeight());
    overlay.Margin(image.Margin());
    overlay.HorizontalAlignment(image.HorizontalAlignment());
    overlay.VerticalAlignment(image.VerticalAlignment());
    overlay.FlowDirection(image.FlowDirection());
    overlay.UseLayoutRounding(image.UseLayoutRounding());
    // A Transform or Clip instance belongs to one visual only; handing the
    // source image's instance to the overlay would corrupt Explorer's XAML
    // tree. Copy plain transforms into fresh objects and keep the overlay
    // otherwise untransformed/unclipped.
    try {
        auto transform = image.RenderTransform();
        if (transform) {
            const std::wstring transformClass(winrt::get_class_name(transform).c_str());
            if (transformClass == L"Windows.UI.Xaml.Media.MatrixTransform") {
                auto source = transform.try_as<winrt::Windows::UI::Xaml::Media::MatrixTransform>();
                winrt::Windows::UI::Xaml::Media::MatrixTransform copy;
                copy.Matrix(source.Matrix());
                overlay.RenderTransform(copy);
            } else if (transformClass == L"Windows.UI.Xaml.Media.TranslateTransform") {
                auto source = transform.try_as<winrt::Windows::UI::Xaml::Media::TranslateTransform>();
                winrt::Windows::UI::Xaml::Media::TranslateTransform copy;
                copy.X(source.X());
                copy.Y(source.Y());
                overlay.RenderTransform(copy);
            } else if (transformClass == L"Windows.UI.Xaml.Media.ScaleTransform") {
                auto source = transform.try_as<winrt::Windows::UI::Xaml::Media::ScaleTransform>();
                winrt::Windows::UI::Xaml::Media::ScaleTransform copy;
                copy.ScaleX(source.ScaleX());
                copy.ScaleY(source.ScaleY());
                copy.CenterX(source.CenterX());
                copy.CenterY(source.CenterY());
                overlay.RenderTransform(copy);
            } else if (transformClass == L"Windows.UI.Xaml.Media.RotateTransform") {
                auto source = transform.try_as<winrt::Windows::UI::Xaml::Media::RotateTransform>();
                winrt::Windows::UI::Xaml::Media::RotateTransform copy;
                copy.Angle(source.Angle());
                copy.CenterX(source.CenterX());
                copy.CenterY(source.CenterY());
                overlay.RenderTransform(copy);
            }
        }
        auto clip = image.Clip();
        if (clip) {
            if (auto rectangle = clip.try_as<winrt::Windows::UI::Xaml::Media::RectangleGeometry>()) {
                winrt::Windows::UI::Xaml::Media::RectangleGeometry copy;
                copy.Rect(rectangle.Rect());
                overlay.Clip(copy);
            }
        }
    } catch (...) {}
    overlay.RenderTransformOrigin(image.RenderTransformOrigin());
    Grid::SetRow(overlay, Grid::GetRow(image));
    Grid::SetColumn(overlay, Grid::GetColumn(image));
    Grid::SetRowSpan(overlay, Grid::GetRowSpan(image));
    Grid::SetColumnSpan(overlay, Grid::GetColumnSpan(image));
}

std::shared_ptr<TintedIconState> CreateTintedIconState(
    const Image& image, bool hotRefresh, TintKind kind) {
    auto parent = VisualTreeHelper::GetParent(image).try_as<Grid>();
    if (!parent) {
        Log(L"Tray image tint skipped: source image is not hosted by a Grid.");
        return nullptr;
    }
    auto children = parent.Children();
    uint32_t index = 0;
    bool found = false;
    for (uint32_t childIndex = 0; childIndex < children.Size(); ++childIndex) {
        if (children.GetAt(childIndex) == image) {
            index = childIndex;
            found = true;
            break;
        }
    }
    if (!found) {
        Log(L"Tray image tint skipped: source image was not found in its parent Grid.");
        return nullptr;
    }

    auto state = std::make_shared<TintedIconState>();
    state->image = winrt::make_weak(image);
    state->hotRefresh = hotRefresh;
    state->kind = kind;
    state->host = winrt::make_weak(parent.try_as<Panel>());
    state->originalOpacity = image.ReadLocalValue(UIElement::OpacityProperty());
    state->originalOpacityValue = image.Opacity();
    if (state->originalOpacityValue <= 0.01) {
        // An earlier instance that was terminated before it could restore
        // (e.g. forced process kill) leaves the original Image at Opacity 0.
        // Never adopt that as the icon's normal opacity: the new overlay
        // would inherit it and both the icon and its overlay stay invisible.
        state->originalOpacity = DependencyProperty::UnsetValue();
        state->originalOpacityValue = 1.0;
        try { image.ClearValue(UIElement::OpacityProperty()); } catch (...) {}
    }
    const auto source = image.Source();
    state->trackedSource = source ? reinterpret_cast<uintptr_t>(winrt::get_abi(source)) : 0;
    if (source) {
        try {
            const std::wstring sourceClass(winrt::get_class_name(source).c_str());
            Log(L"Tray tint source type: " + sourceClass);
        } catch (...) {}
    }

    Image overlay;
    try {
        overlay.Name(L"TrayWhiteImageTintOverlay");
    } catch (...) {}
    ConfigureOverlayLike(overlay, image);
    // Explorer can assign Canvas.ZIndex to the native Image; our overlay must
    // paint above it regardless of child order.
    try {
        winrt::Windows::UI::Xaml::Controls::Canvas::SetZIndex(overlay, 100);
    } catch (...) {}
    overlay.Opacity(state->originalOpacityValue);
    overlay.Visibility(Visibility::Collapsed);
    children.InsertAt(index + 1, overlay);
    state->overlay = winrt::make_weak(overlay);

    // Off-screen probe clone: RenderTargetBitmap can read the glyph from this
    // always-opaque copy without ever changing the live Image's opacity. Its
    // host is named like a tint overlay so the tray scans skip this subtree.
    try {
        using winrt::Windows::UI::Xaml::Controls::Canvas;
        using winrt::Windows::UI::Xaml::HorizontalAlignment;
        using winrt::Windows::UI::Xaml::VerticalAlignment;
        Canvas probeHost;
        probeHost.Name(L"TrayWhiteImageTintOverlay");
        Canvas::SetZIndex(probeHost, -100);
        probeHost.IsHitTestVisible(false);
        probeHost.Width(64.0);
        probeHost.Height(64.0);
        probeHost.HorizontalAlignment(HorizontalAlignment::Left);
        probeHost.VerticalAlignment(VerticalAlignment::Top);
        probeHost.Margin(winrt::Windows::UI::Xaml::Thickness(-100000.0, -100000.0, 0.0, 0.0));
        Image probe;
        probe.Name(L"TrayWhiteImageTintFade");
        ConfigureOverlayLike(probe, image);
        probe.IsHitTestVisible(false);
        probe.Opacity(1.0);
        probe.Visibility(Visibility::Visible);
        probeHost.Children().Append(probe);
        children.InsertAt(index + 2, probeHost);
        state->probeHost = winrt::make_weak(probeHost.try_as<Panel>());
        state->probe = winrt::make_weak(probe);
    } catch (...) {}
    Log(L"Tray image tint overlay created for: " + DescribeVisualAncestors(image, 7));
    return state;
}

// silhouette icons crossfade between Explorer's original dark glyph (weight
// 1 - visualWhite) and the white overlay glyph (weight visualWhite).
void ApplySilhouetteFrame(const std::shared_ptr<TintedIconState>& state, double white) {
    auto image = state->image.get();
    if (!image) return;
    auto overlay = state->overlay.get();
    const double base = state->originalOpacityValue;
    const double w = Clamp01(white);
    state->visualWhite = w;
    if (w > 0.0005 && overlay && state->everShown && overlay.Source()) {
        try {
            if (overlay.Visibility() != Visibility::Visible) overlay.Visibility(Visibility::Visible);
            overlay.Opacity(base * w);
        } catch (...) {}
        try { image.Opacity(base * (1.0 - w)); } catch (...) {}
    } else {
        if (overlay) {
            try { overlay.Visibility(Visibility::Collapsed); } catch (...) {}
        }
        if (w > 0.0005 && state->hotRefresh && g_nativeTrayMode == 1) {
            // Keep the native dark glyph hidden in white mode until the
            // refreshed overlay is ready (flyout close / mode switch).
            try { image.Opacity(0.0); } catch (...) {}
        } else {
            RestoreIconOpacity(state);
        }
    }
}

void StartSilhouetteFade(const std::shared_ptr<TintedIconState>& state, double to) {
    const double target = Clamp01(to);
    if (state->hotRefresh) {
        // Input-indicator glyphs switch immediately: a slow crossfade from
        // the native dark glyph would show a black "×" on grey backgrounds.
        ApplySilhouetteFrame(state, target);
        state->whiteShown = target >= 0.5;
        state->readyMode = target >= 0.5 ? 1 : 0;
        return;
    }
    state->fadeKind = FadeKind::Silhouette;
    state->fadeFrom = state->visualWhite;
    state->fadeTo = target;
    state->fadeStart = NowMs();
    state->fadeActive = std::abs(target - state->visualWhite) > 0.001;
    if (!state->fadeActive) {
        ApplySilhouetteFrame(state, target);
        state->whiteShown = target >= 0.5;
        state->readyMode = target >= 0.5 ? 1 : 0;
        return;
    }
    EnsureAnimTimer();
}

// Creates a temporary sibling above the main overlay holding the previous
// badge bitmap, so the old and new two-tone badges can crossfade.
bool StartBadgeCrossfade(const std::shared_ptr<TintedIconState>& state,
                         const winrt::Windows::UI::Xaml::Media::ImageSource& oldSource) {
    auto overlay = state->overlay.get();
    auto host = state->host.get();
    if (!overlay || !host || !oldSource) return false;
    RemoveFadeOverlay(state);
    Image fade;
    try {
        fade.Name(L"TrayWhiteImageTintFade");
        ConfigureOverlayLike(fade, overlay);
        try { winrt::Windows::UI::Xaml::Controls::Canvas::SetZIndex(fade, 101); } catch (...) {}
        fade.Source(oldSource);
        const double base = state->originalOpacityValue;
        const double current = overlay.Opacity();
        fade.Opacity(current > 0.01 ? current : base);
        fade.Visibility(Visibility::Visible);
        auto children = host.Children();
        uint32_t insertAt = children.Size();
        for (uint32_t i = 0; i < children.Size(); ++i) {
            if (children.GetAt(i) == overlay) {
                insertAt = i + 1;
                break;
            }
        }
        children.InsertAt(insertAt, fade);
        state->fadeOverlay = winrt::make_weak(fade);
        return true;
    } catch (...) {
        return false;
    }
}

void FinishBadgeFade(const std::shared_ptr<TintedIconState>& state) {
    if (auto overlay = state->overlay.get()) {
        try { overlay.Opacity(state->originalOpacityValue); } catch (...) {}
    }
    RemoveFadeOverlay(state);
    if (state->fadeKind == FadeKind::BadgeCrossfade) {
        state->fadeActive = false;
        state->fadeKind = FadeKind::None;
    }
}

// One tick of the colour transition: eased interpolation for every text
// element (via the shared brush), silhouette overlay and badge crossfade.
void OnAnimationTick() {
    try {
        const double now = NowMs();
        bool any = false;

        if (g_textFadeActive) {
            const double p = Clamp01((now - g_textFadeStart) / kFadeDurationMs);
            g_textVisual = g_textFrom + (g_textTo - g_textFrom) * EaseOutCubic(p);
            if (p >= 1.0) {
                g_textVisual = g_textTo;
                g_textFadeActive = false;
            }
            UpdateTextBrushColor();
            if (g_textFadeActive) any = true;
        }

        std::vector<std::shared_ptr<TintedIconState>> snapshot = g_tintedIcons;
        for (const auto& state : snapshot) {
            if (!state->fadeActive) continue;
            const double p = Clamp01((now - state->fadeStart) / kFadeDurationMs);
            const double eased = EaseOutCubic(p);
            if (state->fadeKind == FadeKind::Silhouette) {
                const double w = state->fadeFrom + (state->fadeTo - state->fadeFrom) * eased;
                ApplySilhouetteFrame(state, w);
                if (p >= 1.0) {
                    const double to = state->fadeTo;
                    state->fadeActive = false;
                    state->fadeKind = FadeKind::None;
                    state->visualWhite = to;
                    if (to >= 0.5) {
                        state->whiteShown = true;
                        state->readyMode = 1;
                        ApplySilhouetteFrame(state, 1.0);
                    } else {
                        state->whiteShown = false;
                        state->readyMode = 0;
                        state->lastHash = 0;
                        ApplySilhouetteFrame(state, 0.0);
                    }
                } else {
                    any = true;
                }
            } else if (state->fadeKind == FadeKind::BadgeCrossfade) {
                auto overlay = state->overlay.get();
                auto fade = state->fadeOverlay.get();
                const double base = state->originalOpacityValue;
                if (overlay) overlay.Opacity(base * eased);
                if (fade) fade.Opacity(base * (1.0 - eased));
                if (p >= 1.0) {
                    if (overlay) overlay.Opacity(base);
                    RemoveFadeOverlay(state);
                    state->fadeActive = false;
                    state->fadeKind = FadeKind::None;
                } else {
                    any = true;
                }
            }
        }
        if (!any && !g_textFadeActive) StopAnimTimer();
    } catch (...) {}
}

winrt::fire_and_forget RenderTintedIconAsync(
    winrt::weak_ref<Image> weakImage, std::shared_ptr<TintedIconState> state,
    uint64_t generation, int targetMode) {
    auto finish = [&](bool ok) {
        if (state->generation == generation) state->pending = false;
        (void)ok;
    };
    auto modeStillValid = [&]() {
        if (g_nativeTrayMode != targetMode) return false;
        return state->kind == TintKind::LanguageBadge
            ? (targetMode == 1 || targetMode == 2) : targetMode == 1;
    };
    auto image = weakImage.get();
    if (!image) { finish(false); co_return; }
    try {
        if (state->generation != generation || !modeStillValid()) { finish(false); co_return; }
        const double widthDip = image.ActualWidth();
        const double heightDip = image.ActualHeight();
        if (widthDip <= 0.0 || heightDip <= 0.0) { finish(false); co_return; }
        double scale = 1.0;
        try {
            auto root = image.XamlRoot();
            if (root) scale = (std::max)(1.0, static_cast<double>(root.RasterizationScale()));
        } catch (...) {}
        // Single-colour silhouettes are rendered at 4x and let XAML scale the
        // bitmap back into the icon slot. Rendering them 1:1 at the rounded
        // slot size resampled the glyph and made its strokes visibly bolder.
        const bool silhouette = state->kind == TintKind::Silhouette;
        const double resolution = silhouette ? 4.0 : 1.0;
        const int width = (std::min)(256, (std::max)(1,
            static_cast<int>(std::lround(widthDip * scale * resolution))));
        const int height = (std::min)(256, (std::max)(1,
            static_cast<int>(std::lround(heightDip * scale * resolution))));

        // Explorer updates the input-method glyph inside the same ImageSource
        // object, so a ready overlay is re-rendered on every white-mode tick.
        // The previous overlay stays visible on top while the original
        // is made renderable underneath, so a refresh never blanks the icon.
        const bool wasShown = state->whiteShown && state->readyMode == targetMode;
        auto oldOverlay = state->overlay.get();
        // A badge that is already showing the opposite colour rendition is
        // crossfaded from its old bitmap; the original must be renderable
        // underneath (RenderAsync ignores an Opacity 0 source).
        const bool badgeSwitching = state->kind == TintKind::LanguageBadge && state->whiteShown &&
            state->everShown && state->readyMode != targetMode && oldOverlay && oldOverlay.Source();
        // A freshly detected input-indicator glyph is hidden while its white
        // bitmap renders; restore the original only if no overlay was shown.
        auto restoreOnFailure = [&]() {
            try {
                if (wasShown) image.Opacity(0.0);
                else if (!state->everShown) RestoreIconOpacity(state);
            } catch (...) {}
        };

        // SoftwareBitmapSource is single-subscriber on Windows 11: assigning
        // it to an off-screen probe clone often renders an empty bitmap (and
        // can disturb the live Image), which let the green WeChat input badge
        // show through in dark mode. For that source type render the live
        // Image directly, temporarily making it renderable beneath the
        // existing overlay so no green frame is exposed.
        const auto imageSource = image.Source();
        bool softwareSource = false;
        if (imageSource) {
            try {
                softwareSource = winrt::get_class_name(imageSource) ==
                    L"Windows.UI.Xaml.Media.Imaging.SoftwareBitmapSource";
            } catch (...) {}
        }

        RenderTargetBitmap rendered;
        bool renderOk = true;
        if (softwareSource) {
            const double savedOpacity = image.Opacity();
            struct OpacityGuard {
                winrt::weak_ref<Image> weak;
                double value;
                ~OpacityGuard() {
                    if (auto img = weak.get()) {
                        try { img.Opacity(value); } catch (...) {}
                    }
                }
            } opacityGuard{ winrt::make_weak(image), savedOpacity };
            try {
                if (state->whiteShown && state->everShown && oldOverlay && oldOverlay.Source()) {
                    image.Opacity(1.0);
                } else {
                    image.ClearValue(UIElement::OpacityProperty());
                }
                co_await rendered.RenderAsync(image, width, height);
            } catch (...) { renderOk = false; }
        } else {
            // For other source types read the glyph from an off-screen probe
            // clone instead of unhiding the live Image (grey-background flash).
            auto probe = state->probe.get();
            if (!probe) { finish(false); co_return; }
            probe.Source(imageSource);
            try {
                co_await rendered.RenderAsync(probe, width, height);
            } catch (...) { renderOk = false; }
        }
        if (state->generation != generation || !modeStillValid()) { finish(false); co_return; }
        if (!renderOk) { restoreOnFailure(); finish(false); co_return; }

        int pixelWidth = static_cast<int>(rendered.PixelWidth());
        int pixelHeight = static_cast<int>(rendered.PixelHeight());
        if (pixelWidth <= 0 || pixelHeight <= 0 || pixelWidth > 256 || pixelHeight > 256) {
            restoreOnFailure();
            finish(false); co_return;
        }
        winrt::Windows::Storage::Streams::IBuffer sourceBuffer =
            co_await rendered.GetPixelsAsync();
        if (state->generation != generation || !modeStillValid()) { finish(false); co_return; }
        BYTE* sourcePixels = nullptr;
        if (!GetBufferBytes(sourceBuffer, &sourcePixels)) {
            restoreOnFailure();
            finish(false); co_return;
        }
        const size_t requiredBytes = static_cast<size_t>(pixelWidth) *
                                     static_cast<size_t>(pixelHeight) * 4;
        if (sourceBuffer.Length() < requiredBytes || !sourcePixels) {
            restoreOnFailure();
            finish(false); co_return;
        }

        size_t covered = 0;
        size_t alphaSum = 0;
        size_t redSum = 0;
        uint64_t hash = 1469598103934665603ULL ^ static_cast<uint64_t>(targetMode);
        for (size_t i = 0; i < requiredBytes; i += 4) {
            const BYTE alpha = sourcePixels[i + 3];
            if (alpha) {
                ++covered;
                alphaSum += alpha;
                redSum += sourcePixels[i + 2];
            }
            if (state->kind == TintKind::LanguageBadge) {
                for (size_t channel = 0; channel < 4; ++channel) {
                    hash ^= static_cast<uint64_t>(sourcePixels[i + channel]);
                    hash *= 1099511628211ULL;
                }
            } else {
                hash ^= static_cast<uint64_t>(alpha);
                hash *= 1099511628211ULL;
            }
        }
        if (covered == 0) {
            // The icon bitmap was not ready when rendered. Never reveal the
            // native green/coloured glyph once a monochrome overlay is in
            // place; keep it hidden and retry on the next refresh.
            if (state->everShown && state->whiteShown) {
                try { image.Opacity(0.0); } catch (...) {}
            } else {
                restoreOnFailure();
            }
            if (!state->zeroLogged) {
                state->zeroLogged = true;
                std::wstringstream line;
                line << L"Tray image tint produced an empty bitmap (" << pixelWidth << L"x"
                     << pixelHeight << L"); retrying later.";
                Log(line.str());
            }
            finish(false);
            co_return;
        }
        state->zeroLogged = false;

        // In Windows dark mode Explorer already draws these single-colour
        // icons white. Layering our own white silhouette over them only
        // changes their weight, so leave the native rendering untouched.
        const bool nativeWhite = silhouette && alphaSum > 0 &&
            redSum * 10 >= alphaSum * 6;
        if (nativeWhite && targetMode == 1) {
            if (state->fadeActive) {
                state->fadeActive = false;
                state->fadeKind = FadeKind::None;
                RemoveFadeOverlay(state);
            }
            RestoreIconOpacity(state);
            if (auto overlay = state->overlay.get()) {
                try { overlay.Visibility(Visibility::Collapsed); } catch (...) {}
            }
            state->whiteShown = false;
            state->readyMode = 0;
            state->everShown = false;
            state->visualWhite = 0.0;
            state->lastHash = hash;
            state->lastWidth = pixelWidth;
            state->lastHeight = pixelHeight;
            state->lastCovered = static_cast<int>(covered);
            if (!state->nativeWhiteLogged) {
                state->nativeWhiteLogged = true;
                Log(L"Tray icon kept native (already white): " +
                    DescribeVisualAncestors(image, 3));
            }
            finish(true);
            co_return;
        }

        auto overlay = state->overlay.get();
        if (!overlay) { restoreOnFailure(); finish(false); co_return; }

        if (wasShown && hash == state->lastHash &&
            pixelWidth == state->lastWidth && pixelHeight == state->lastHeight) {
            // Same glyph as before: leave the existing bitmap untouched.
            if (overlay.Visibility() != Visibility::Visible) overlay.Visibility(Visibility::Visible);
            if (state->kind == TintKind::LanguageBadge) {
                if (!state->fadeActive) overlay.Opacity(state->originalOpacityValue);
                image.Opacity(0.0);
            } else if (!state->fadeActive) {
                state->visualWhite = 1.0;
                ApplySilhouetteFrame(state, 1.0);
            }
            finish(true);
            co_return;
        }

        WriteableBitmap tinted(pixelWidth, pixelHeight);
        auto targetBuffer = tinted.PixelBuffer();
        BYTE* targetPixels = nullptr;
        if (!GetBufferBytes(targetBuffer, &targetPixels)) {
            restoreOnFailure();
            finish(false); co_return;
        }
        // Premultiplied BGRA. Two recolouring styles:
        //  - Silhouette: white with the original coverage as alpha.
        //  - LanguageBadge: the green disc and its white glyph swap contrast.
        //    Green has almost no red and the glyph is white, so with
        //    premultiplied pixels the white-ness of a pixel is red / alpha.
        //    Dark background (targetMode 1): white disc, black glyph ->
        //      premultiplied coverage = alpha - red.
        //    Light background (targetMode 2): black disc, white glyph ->
        //      premultiplied coverage = red.
        if (state->kind == TintKind::LanguageBadge) {
            for (size_t i = 0; i < requiredBytes; i += 4) {
                const BYTE alpha = sourcePixels[i + 3];
                const BYTE red = (std::min)(sourcePixels[i + 2], alpha);
                const BYTE value = targetMode == 1
                    ? static_cast<BYTE>(alpha - red) : red;
                targetPixels[i + 0] = value;
                targetPixels[i + 1] = value;
                targetPixels[i + 2] = value;
                targetPixels[i + 3] = alpha;
            }
        } else {
            for (size_t i = 0; i < requiredBytes; i += 4) {
                const BYTE alpha = sourcePixels[i + 3];
                if (softwareSource) {
                    // DEBUG: solid red where source has coverage
                    targetPixels[i + 0] = 0;
                    targetPixels[i + 1] = 0;
                    targetPixels[i + 2] = alpha;
                    targetPixels[i + 3] = alpha;
                } else {
                    targetPixels[i + 0] = alpha;
                    targetPixels[i + 1] = alpha;
                    targetPixels[i + 2] = alpha;
                    targetPixels[i + 3] = alpha;
                }
            }
        }
        tinted.Invalidate();

        if (state->generation != generation || !modeStillValid()) { finish(false); co_return; }
        const bool shouldLog = !wasShown || static_cast<int>(covered) != state->lastCovered;
        if (softwareSource && !state->zeroLogged) {
            const size_t sample = (pixelHeight / 2) * pixelWidth + (pixelWidth / 4);
            const size_t offset = sample * 4;
            std::wstringstream diag;
            diag << L"SoftwareBitmapSource tint diag: kind=" << (state->kind == TintKind::LanguageBadge ? L"badge" : L"silhouette")
                 << L" mode=" << targetMode << L" src=" << static_cast<int>(sourcePixels[offset])
                 << L"," << static_cast<int>(sourcePixels[offset + 1]) << L","
                 << static_cast<int>(sourcePixels[offset + 2]) << L","
                 << static_cast<int>(sourcePixels[offset + 3])
                 << L" tinted=" << static_cast<int>(targetPixels[offset])
                 << L"," << static_cast<int>(targetPixels[offset + 1]) << L","
                 << static_cast<int>(targetPixels[offset + 2]) << L","
                 << static_cast<int>(targetPixels[offset + 3])
                 << L" covered=" << covered << L" redSum=" << redSum << L" alphaSum=" << alphaSum;
            Log(diag.str());
        }
        const double base = state->originalOpacityValue;

        if (state->kind == TintKind::LanguageBadge) {
            if (state->fadeActive && state->fadeKind == FadeKind::BadgeCrossfade) {
                FinishBadgeFade(state);
            }
            const bool modeChanged = badgeSwitching || (wasShown && state->readyMode != targetMode);
            const auto oldSource = overlay.Source();
            if (modeChanged && oldSource && StartBadgeCrossfade(state, oldSource)) {
                overlay.Source(tinted);
                overlay.Visibility(Visibility::Visible);
                overlay.Opacity(0.0);
                image.Opacity(0.0);
                state->fadeKind = FadeKind::BadgeCrossfade;
                state->fadeFrom = 0.0;
                state->fadeTo = 1.0;
                state->fadeStart = NowMs();
                state->fadeActive = true;
                EnsureAnimTimer();
            } else {
                overlay.Source(tinted);
                overlay.Visibility(Visibility::Visible);
                overlay.Opacity(base);
                image.Opacity(0.0);
            }
            state->lastHash = hash;
            state->lastWidth = pixelWidth;
            state->lastHeight = pixelHeight;
            state->lastCovered = static_cast<int>(covered);
            state->whiteShown = true;
            state->readyMode = targetMode;
            state->everShown = true;
            state->visualWhite = targetMode == 1 ? 1.0 : 0.0;
        } else if (!wasShown && state->everShown) {
            // Returning from the dark rendition: fade the white glyph in over
            // the original instead of snapping.
            overlay.Source(tinted);
            overlay.Visibility(Visibility::Visible);
            overlay.Opacity(0.0);
            image.Opacity(base);
            state->whiteShown = true;
            state->readyMode = 1;
            state->visualWhite = 0.0;
            state->lastHash = hash;
            state->lastWidth = pixelWidth;
            state->lastHeight = pixelHeight;
            state->lastCovered = static_cast<int>(covered);
            StartSilhouetteFade(state, 1.0);
        } else if (wasShown) {
            // In-place glyph change while already white: swap pixels at once.
            overlay.Source(tinted);
            overlay.Visibility(Visibility::Visible);
            state->lastHash = hash;
            state->lastWidth = pixelWidth;
            state->lastHeight = pixelHeight;
            state->lastCovered = static_cast<int>(covered);
            if (!state->fadeActive) {
                state->visualWhite = 1.0;
                ApplySilhouetteFrame(state, 1.0);
            }
        } else {
            // First time this icon is tinted: show it straight away.
            overlay.Source(tinted);
            overlay.Visibility(Visibility::Visible);
            overlay.Opacity(base);
            image.Opacity(0.0);
            state->lastHash = hash;
            state->lastWidth = pixelWidth;
            state->lastHeight = pixelHeight;
            state->lastCovered = static_cast<int>(covered);
            state->whiteShown = true;
            state->readyMode = 1;
            state->everShown = true;
            state->visualWhite = 1.0;
        }
        finish(true);
        if (shouldLog) {
            std::wstringstream line;
            line << L"Tray icon tint " << (wasShown ? L"updated: " : L"applied: ")
                 << pixelWidth << L"x" << pixelHeight << L" pixels, covered=" << covered
                 << L", mode=" << targetMode
                 << L", target=" << DescribeVisualAncestors(image, 3);
            Log(line.str());
        }
    } catch (const winrt::hresult_error& error) {
        if (state->generation == generation && modeStillValid() && state->whiteShown) {
            try { image.Opacity(0.0); } catch (...) {}
        }
        finish(false);
        std::wstringstream line;
        line << L"Tray image tint failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        if (state->generation == generation && modeStillValid() && state->whiteShown) {
            try { image.Opacity(0.0); } catch (...) {}
        }
        finish(false);
        Log(L"Tray image tint failed with an unexpected exception.");
    }
}

void UpdateTintedIcon(const Image& image, int mode, bool hotRefresh = false,
                      TintKind kind = TintKind::Silhouette) {
    auto state = FindTintedIcon(image);
    if (mode == 0) {
        if (state) {
            RestoreTintedIcon(state);
            g_tintedIcons.erase(std::remove(g_tintedIcons.begin(), g_tintedIcons.end(), state),
                                g_tintedIcons.end());
        }
        return;
    }
    if (state && state->kind != kind) {
        RestoreTintedIcon(state);
        g_tintedIcons.erase(std::remove(g_tintedIcons.begin(), g_tintedIcons.end(), state),
                            g_tintedIcons.end());
        state.reset();
    }
    if (!state) {
        state = CreateTintedIconState(image, hotRefresh, kind);
        if (!state) return;
        g_tintedIcons.push_back(state);
    } else if (hotRefresh) {
        state->hotRefresh = true;
    }
    if (mode == 1 && kind == TintKind::Silhouette &&
        state->originalOpacityValue > 0.01) {
        // Hide the native dark glyph as soon as it appears (flyout open or
        // close), before the async white silhouette is ready: no black frame.
        try { image.Opacity(0.0); } catch (...) {}
    }

    const auto source = image.Source();
    const uintptr_t sourceIdentity = source
        ? reinterpret_cast<uintptr_t>(winrt::get_abi(source)) : 0;
    if (sourceIdentity != state->trackedSource) {
        state->trackedSource = sourceIdentity;
        state->lastHash = 0;
        state->zeroLogged = false;
        if (state->pending) {
            ++state->generation;
            state->pending = false;
        }
        if (mode == 1 && state->kind == TintKind::Silhouette && source) {
            // Explorer just swapped in a fresh native glyph (e.g. the dark
            // "英" on flyout close). Hide it synchronously before its first
            // frame is composed; the white overlay stays visible until the
            // direct SoftwareBitmapSource read produces the new silhouette.
            try { image.Opacity(0.0); } catch (...) {}
        }
    }

    if (mode == 2 && state->kind == TintKind::Silhouette) {
        // Light background: the untouched original icon is already dark
        // enough; only the language badge needs an explicit dark re-render.
        if (state->pending) {
            ++state->generation;
            state->pending = false;
        }
        if (state->fadeActive) {
            // Flip an in-flight fade back towards the dark rendition.
            if (state->fadeKind == FadeKind::Silhouette && state->fadeTo > 0.5) {
                state->fadeFrom = state->visualWhite;
                state->fadeTo = 0.0;
                state->fadeStart = NowMs();
                state->whiteShown = true;
                state->readyMode = 1;
            }
            return;
        }
        state->whiteShown = false;
        state->readyMode = 0;
        state->lastHash = 0;
        state->visualWhite = 0.0;
        RestoreIconOpacity(state);
        if (auto overlay = state->overlay.get()) {
            try { overlay.Visibility(Visibility::Collapsed); } catch (...) {}
        }
        return;
    }

    if (mode == 1 && state->kind == TintKind::Silhouette && state->fadeActive) {
        if (state->fadeKind == FadeKind::Silhouette && state->fadeTo < 0.5) {
            // Flip an in-flight fade-out back towards white.
            state->fadeFrom = state->visualWhite;
            state->fadeTo = 1.0;
            state->fadeStart = NowMs();
            state->whiteShown = true;
            state->readyMode = 1;
            EnsureAnimTimer();
        }
        return;
    }

    if (!source) return;
    if (state->pending) {
        // The badge follows mode switches immediately: drop an in-flight
        // render for the old colour instead of waiting for it.
        if (state->kind != TintKind::LanguageBadge) return;
        state->pending = false;
    }
    if (image.ActualWidth() <= 0 || image.ActualHeight() <= 0) return;
    state->pending = true;
    ++state->generation;
    RenderTintedIconAsync(winrt::make_weak(image), state, state->generation, mode);
}

bool IsImageAttachedToTree(const Image& image) {
    try {
        return VisualTreeHelper::GetParent(image) != nullptr;
    } catch (...) {
        return false;
    }
}

void SweepTintedIcons();
void ScanTrayImages(const UIElement& element, int depth, bool inInputIndicator,
                    bool inInputGlyphContent, bool inEarTrumpet, bool inWeChat,
                    bool inLanguageBadge, bool inVolumePop, int mode,
                    bool refreshExisting = true);

// Called on Explorer's UI thread by the lightweight refresh tick (active in
// both colour modes). Re-renders the small set of tracked icons so in-place
// glyph changes are picked up without waiting for the next full XAML scan,
// and re-applies text colours so rebuilt text elements (IME switch, or the
// disabled input-indicator glyph shown while a flyout is open) are tinted
// within one tick.
void RefreshTintedIcons() {
    const int mode = g_nativeTrayMode;
    if (mode != 1 && mode != 2) return;
    static uint64_t refreshTick = 0;
    ++refreshTick;
    // The input-method glyph can change on any key press; the other tracked
    // icons only change rarely, so refresh them every 4th tick.
    const bool slowDue = (refreshTick % 4) == 0;

    if (auto tray = g_trayRoot.get()) {
        // Switching the input method makes Explorer rebuild or swap the input
        // indicator: a text glyph (e.g. Microsoft Pinyin 拼/中/英 or the
        // disabled × icon) or an image (WeChat input method 中/英/A plus its
        // badge). Re-apply the text colours as well, remove overlays whose
        // Image already left the tree, and rescan every tick so a rebuilt
        // icon is tinted within one tick instead of waiting for the 3 s probe.
        int changed = 0;
        ApplyNativeTrayElementsRecursive(tray, 0, mode, false, false, false, false, false, changed);
        SyncInputIndicatorNow(mode);
        SweepTintedIcons();
        ScanTrayImages(tray, 0, false, false, false, false, false, false, mode, slowDue);
        return;
    }

    if (g_tintedIcons.empty()) return;
    std::vector<std::shared_ptr<TintedIconState>> snapshot = g_tintedIcons;
    for (const auto& state : snapshot) {
        if (g_nativeTrayMode != mode) break;
        if (!state->hotRefresh && !slowDue) continue;
        auto image = state->image.get();
        if (!image || !IsImageAttachedToTree(image)) continue;
        UpdateTintedIcon(image, mode, state->hotRefresh, state->kind);
    }
}

std::vector<winrt::weak_ref<FrameworkElement>> g_inputIndicatorViews;
bool g_inputIndicatorViewsReady = false;

void CollectInputIndicatorViews(const UIElement& element, int depth) {
    if (depth > 25) return;
    try {
        if (auto framework = element.try_as<FrameworkElement>()) {
            const std::wstring classText(winrt::get_class_name(framework).c_str());
            if (classText == L"SystemTray.IconView") {
                std::wstring accessibleName;
                try {
                    accessibleName = winrt::Windows::UI::Xaml::Automation::
                        AutomationProperties::GetName(framework).c_str();
                } catch (...) {}
                if (accessibleName.find(L"任务栏输入指示") != std::wstring::npos) {
                    g_inputIndicatorViews.push_back(winrt::make_weak(framework));
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) CollectInputIndicatorViews(child, depth + 1);
        }
    } catch (...) {}
}

void SyncInputIndicatorSubtree(const UIElement& element, int mode,
                               bool inIndicator, bool inLanguageBadge, int depth);
void WatchTrayIconViewNames(const UIElement& element, int depth);

// Lightweight per-frame check for newly created / swapped input-indicator glyphs
// (notably the disabled "×" icon Explorer creates when Quick Settings opens).
// Only the two small input-indicator IconView subtrees are visited, so idle
// cost stays negligible.
void RefreshInputIndicatorIcons() {
    if (g_nativeTrayMode != 1 && g_nativeTrayMode != 2) return;
    const int mode = g_nativeTrayMode;
    auto tray = g_trayRoot.get();
    if (!tray) return;
    if (!g_inputIndicatorViewsReady) {
        g_inputIndicatorViews.clear();
        WatchTrayIconViewNames(tray, 0);
        CollectInputIndicatorViews(tray, 0);
        g_inputIndicatorViewsReady = true;
    }
    bool cacheValid = false;
    for (auto it = g_inputIndicatorViews.begin(); it != g_inputIndicatorViews.end();) {
        auto view = it->get();
        bool attached = false;
        try { attached = view && VisualTreeHelper::GetParent(view) != nullptr; } catch (...) {}
        if (attached) {
            SyncInputIndicatorSubtree(view, mode, true, false, 0);
            cacheValid = true;
            ++it;
        } else {
            it = g_inputIndicatorViews.erase(it);
        }
    }
    if (!cacheValid) {
        g_inputIndicatorViewsReady = false;
        SyncInputIndicatorNow(mode);
    }
    SweepTintedIcons();
}

void ScanTrayImages(const UIElement& element, int depth, bool inInputIndicator,
                    bool inInputGlyphContent, bool inEarTrumpet, bool inWeChat,
                    bool inLanguageBadge, bool inVolumePop, int mode,
                    bool refreshExisting) {
    if (depth > 25) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool nextIndicator = inInputIndicator;
        bool nextGlyphContent = inInputGlyphContent;
        bool nextEarTrumpet = inEarTrumpet;
        bool nextWeChat = inWeChat;
        bool nextLanguageBadge = inLanguageBadge;
        bool nextVolumePop = inVolumePop;
        if (framework) {
            const std::wstring frameworkName(framework.Name().c_str());
            if (frameworkName == L"TrayWhiteImageTintOverlay" ||
                frameworkName == L"TrayWhiteImageTintFade") return;
            const auto className = winrt::get_class_name(framework);
            const std::wstring classText(className.c_str());
            // The language-slot logo (on this machine the WeChat input method
            // badge) gets its own two-colour recolouring below; only the
            // taskbar copy is touched, never the popup's icon.
            if (classText == L"SystemTray.LanguageImageIconContent") {
                nextLanguageBadge = true;
            }

            try {
                const std::wstring accessibleName = winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str();
                const bool inputIndicatorName = accessibleName.find(L"任务栏输入指示") != std::wstring::npos;
                if (classText == L"SystemTray.IconView" && inputIndicatorName) {
                    nextIndicator = true;
                }
                if (nextIndicator && classText == L"SystemTray.ImageIconContent") {
                    nextGlyphContent = true;
                }
                if (ContainsInsensitive(accessibleName, L"eartrumpet") ||
                    ContainsInsensitive(frameworkName, L"eartrumpet")) {
                    nextEarTrumpet = true;
                }
                if (ContainsInsensitive(accessibleName, L"volumepop") ||
                    ContainsInsensitive(frameworkName, L"volumepop")) {
                    nextVolumePop = true;
                }
                // WeChat-related icons stay original, except the 中/英 glyph
                // that Windows exposes through the input-indicator slot.
                if (!inputIndicatorName &&
                    (ContainsInsensitive(accessibleName, L"wechat") ||
                     accessibleName.find(L"微信") != std::wstring::npos)) {
                    nextWeChat = true;
                }
            } catch (...) {}

            if (auto image = framework.try_as<Image>()) {
                const bool alreadyTracked = FindTintedIcon(image) != nullptr;
                // A rebuilt icon is always picked up at once. Existing icons
                // are re-rendered every pass during a full probe, every tick
                // for the input-method glyph, and every 4th tick otherwise.
                const bool refreshAllowed = !alreadyTracked || refreshExisting;
                if (nextLanguageBadge) {
                    if (refreshAllowed) {
                        UpdateTintedIcon(image, mode, false, TintKind::LanguageBadge);
                    }
                } else if (!nextWeChat &&
                           (nextGlyphContent || nextEarTrumpet || nextVolumePop)) {
                    const bool hot = nextGlyphContent || nextVolumePop;
                    if (refreshAllowed || nextGlyphContent) {
                        UpdateTintedIcon(image, mode, hot);
                    }
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) {
                ScanTrayImages(child, depth + 1, nextIndicator, nextGlyphContent,
                               nextEarTrumpet, nextWeChat, nextLanguageBadge,
                               nextVolumePop, mode, refreshExisting);
            }
        }
    } catch (...) {}
}

void SweepTintedIcons() {
    for (auto it = g_tintedIcons.begin(); it != g_tintedIcons.end();) {
        auto state = *it;
        auto image = state->image.get();
        if (!image || !IsImageAttachedToTree(image)) {
            // Explorer may drop an Image from the visual tree while the
            // object is still alive; never leave its overlay behind.
            ResetStateVisuals(state);
            DetachOverlay(state);
            it = g_tintedIcons.erase(it);
        } else {
            ++it;
        }
    }
}

bool g_syncingInputIndicator = false;
bool g_iconViewNamesWatched = false;
winrt::event_token g_renderingToken{};
bool g_renderingSubscribed = false;

void SyncInputIndicatorSubtree(const UIElement& element, int mode,
                               bool inIndicator, bool inLanguageBadge, int depth) {
    if (depth > 25) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool nextIndicator = inIndicator;
        bool nextBadge = inLanguageBadge;
        if (framework) {
            const std::wstring name(framework.Name().c_str());
            if (name == L"TrayWhiteImageTintOverlay" || name == L"TrayWhiteImageTintFade") return;
            const std::wstring classText(winrt::get_class_name(framework).c_str());
            if (classText == L"SystemTray.LanguageImageIconContent") nextBadge = true;
            std::wstring accessibleName;
            try {
                accessibleName = winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str();
            } catch (...) {}
            if (classText == L"SystemTray.IconView" &&
                accessibleName.find(L"任务栏输入指示") != std::wstring::npos) {
                nextIndicator = true;
                if (auto contentControl = framework.try_as<
                        winrt::Windows::UI::Xaml::Controls::ContentControl>()) {
                    WatchInputIndicatorProperty(contentControl,
                        winrt::Windows::UI::Xaml::Controls::ContentControl::ContentProperty());
                }
            }
            if (nextIndicator && classText == L"Windows.UI.Xaml.Controls.ContentPresenter") {
                if (auto presenter = framework.try_as<
                        winrt::Windows::UI::Xaml::Controls::ContentPresenter>()) {
                    WatchInputIndicatorProperty(presenter,
                        winrt::Windows::UI::Xaml::Controls::ContentPresenter::ContentProperty());
                }
            }
            if (nextIndicator) {
                // Explorer can reveal a native dark glyph by turning Visibility
                // or Opacity back on, not only by replacing Content/Source.
                WatchInputIndicatorProperty(element, UIElement::VisibilityProperty());
                if (auto text = framework.try_as<TextBlock>()) {
                    // Explorer writes the U+EB90 glyph and its theme brush
                    // directly onto this TextBlock when a flyout opens; watch
                    // both so our contrast brush is applied before the frame.
                    WatchInputIndicatorProperty(text, TextBlock::TextProperty());
                    WatchInputIndicatorProperty(text, TextBlock::ForegroundProperty());
                    ApplySavedTextForeground(text, mode);
                } else if (auto image = framework.try_as<Image>()) {
                    WatchInputIndicatorProperty(image, Image::SourceProperty());
                    WatchInputIndicatorProperty(image, UIElement::OpacityProperty());
                    UpdateTintedIcon(image, mode, true,
                        nextBadge ? TintKind::LanguageBadge : TintKind::Silhouette);
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) SyncInputIndicatorSubtree(child, mode, nextIndicator, nextBadge, depth + 1);
        }
    } catch (...) {}
}

// Explorer can create a new IconView for the "disabled input method" glyph
// with its automation name initially empty, then set the name slightly later.
// Watching Name on every tray IconView lets us catch that exact moment before
// the glyph is composed and invalidate the cached indicator views.
void WatchTrayIconViewNames(const UIElement& element, int depth) {
    if (depth > 25) return;
    try {
        if (auto framework = element.try_as<FrameworkElement>()) {
            if (winrt::get_class_name(framework) == L"SystemTray.IconView") {
                WatchInputIndicatorProperty(framework,
                    winrt::Windows::UI::Xaml::Automation::AutomationProperties::NameProperty());
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) WatchTrayIconViewNames(child, depth + 1);
        }
    } catch (...) {}
}

// Called synchronously from dependency-property change callbacks (before
// Explorer renders the new IME glyph) and from the fast refresh tick.
void SyncInputIndicatorNow(int mode) {
    if (g_syncingInputIndicator) return;
    g_syncingInputIndicator = true;
    struct SyncGuard {
        bool& flag;
        ~SyncGuard() { flag = false; }
    } guard{ g_syncingInputIndicator };
    auto tray = g_trayRoot.get();
    if (!tray) return;
    if (!g_iconViewNamesWatched) {
        WatchTrayIconViewNames(tray, 0);
        g_iconViewNamesWatched = true;
    }
    SyncInputIndicatorSubtree(tray, mode, false, false, 0);
}

// Explorer's XAML composition callback fires immediately before each frame is
// drawn. Running the small input-indicator sync there guarantees a newly
// created native dark glyph can never reach the screen, even when Explorer
// sets its Text/Source after our property watches were registered.
void EnsureCompositionGuard() {
    if (g_renderingSubscribed) return;
    try {
        g_renderingToken = winrt::Windows::UI::Xaml::Media::CompositionTarget::Rendering(
            [](const auto&, const auto&) {
                if (g_nativeTrayMode == 1 || g_nativeTrayMode == 2) {
                    SyncInputIndicatorNow(g_nativeTrayMode);
                }
            });
        g_renderingSubscribed = true;
    } catch (...) {}
}

void StopCompositionGuard() {
    if (!g_renderingSubscribed) return;
    try {
        winrt::Windows::UI::Xaml::Media::CompositionTarget::Rendering(g_renderingToken);
    } catch (...) {}
    g_renderingSubscribed = false;
}

bool IsTrackedOverlay(const UIElement& element) {
    for (const auto& state : g_tintedIcons) {
        auto overlay = state->overlay.get();
        if (overlay && overlay == element) return true;
        auto fade = state->fadeOverlay.get();
        if (fade && fade == element) return true;
        auto probe = state->probe.get();
        if (probe && probe == element) return true;
        auto probeHost = state->probeHost.get();
        if (probeHost && probeHost == element) return true;
    }
    return false;
}

void CollectUntrackedOverlays(const UIElement& element, int depth,
                              std::vector<FrameworkElement>& stale) {
    if (depth > 25) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            const std::wstring name(framework.Name().c_str());
            if (name == L"TrayWhiteImageTintOverlay" || name == L"TrayWhiteImageTintFade") {
                if (!IsTrackedOverlay(element)) stale.push_back(framework);
                return;
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) CollectUntrackedOverlays(child, depth + 1, stale);
        }
    } catch (...) {}
}

// Fade overlays are strictly transient crossfade layers. If a mode switch or
// killed process leaves one stuck on top, it can cover our monochrome overlay
// with the original coloured glyph (e.g. the green WeChat input badge). Drop
// every fade layer on each mode pass and clear their state references.
void CollectStaleFadeOverlays(const UIElement& element, int depth,
                              std::vector<FrameworkElement>& stale) {
    if (depth > 25) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            const std::wstring name(framework.Name().c_str());
            if (name == L"TrayWhiteImageTintFade") {
                stale.push_back(framework);
                return;
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) CollectStaleFadeOverlays(child, depth + 1, stale);
        }
    } catch (...) {}
}

void ClearStaleFadeOverlays(const UIElement& root) {
    std::vector<FrameworkElement> stale;
    CollectStaleFadeOverlays(root, 0, stale);
    for (const auto& fade : stale) {
        try {
            auto parent = VisualTreeHelper::GetParent(fade).try_as<Panel>();
            if (!parent) continue;
            auto children = parent.Children();
            for (uint32_t index = 0; index < children.Size(); ++index) {
                if (children.GetAt(index) == fade) {
                    children.RemoveAt(index);
                    break;
                }
            }
        } catch (...) {}
    }
    for (const auto& state : g_tintedIcons) {
        state->fadeOverlay = nullptr;
        if (state->fadeKind == FadeKind::BadgeCrossfade) {
            state->fadeActive = false;
            state->fadeKind = FadeKind::None;
            if (auto overlay = state->overlay.get()) {
                try { overlay.Opacity(state->originalOpacityValue); } catch (...) {}
            }
        }
    }
}

void RemoveUntrackedOverlays(const UIElement& root) {
    std::vector<FrameworkElement> stale;
    CollectUntrackedOverlays(root, 0, stale);
    for (const auto& overlay : stale) {
        try {
            auto parent = VisualTreeHelper::GetParent(overlay).try_as<Panel>();
            if (!parent) continue;
            auto children = parent.Children();
            // A killed instance leaves its overlay behind while the original
            // Image underneath is still at Opacity 0. Make that sibling
            // visible again before dropping the stale overlay.
            for (uint32_t siblingIndex = 0; siblingIndex < children.Size(); ++siblingIndex) {
                auto sibling = children.GetAt(siblingIndex).try_as<Image>();
                if (!sibling || sibling == overlay) continue;
                const std::wstring siblingName(sibling.Name().c_str());
                if (siblingName == L"TrayWhiteImageTintOverlay" ||
                    siblingName == L"TrayWhiteImageTintFade") continue;
                try { sibling.ClearValue(UIElement::OpacityProperty()); } catch (...) {}
            }
            for (uint32_t index = 0; index < children.Size(); ++index) {
                if (children.GetAt(index) == overlay) {
                    children.RemoveAt(index);
                    Log(L"Removed an untracked tray tint overlay.");
                    break;
                }
            }
        } catch (...) {}
    }
}

UIElement FindSystemTrayFrame(const UIElement& element, int depth) {
    if (depth > 25) return nullptr;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            const auto className = winrt::get_class_name(framework);
            if (std::wstring(className.c_str()) == L"SystemTray.SystemTrayFrame") {
                return element;
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) {
                auto found = FindSystemTrayFrame(child, depth + 1);
                if (found) return found;
            }
        }
    } catch (...) {}
    return nullptr;
}

void EnsureCompositionGuard();
void StopCompositionGuard();

void ApplyNativeTrayElements(const UIElement& root, int mode) {
    const double now = NowMs();
    if (mode == 0) {
        StopCompositionGuard();
        g_iconViewNamesWatched = false;
        StopAnimTimer();
        g_textFadeActive = false;
        g_textVisual = 0.0;
        g_lastVisualMode = 0;
        RestoreAllTintedIcons();
    } else {
        EnsureCompositionGuard();
        const double target = mode == 1 ? 1.0 : 0.0;
        if (g_lastVisualMode != mode) {
            if (g_lastVisualMode == 0) {
                // First apply after starting: show the target colour at once.
                g_textVisual = target;
                g_textFrom = target;
                g_textTo = target;
                g_textFadeActive = false;
            } else {
                // Ease every text element from the currently displayed level
                // to the new colour instead of snapping.
                g_textFrom = g_textVisual;
                g_textTo = target;
                g_textFadeStart = now;
                g_textFadeActive = std::abs(g_textTo - g_textFrom) > 0.001;
                if (g_textFadeActive) EnsureAnimTimer();
            }
            if (g_textBrush) UpdateTextBrushColor();
            if (mode == 2) {
                // Fade the white silhouette overlays out over the originals.
                for (const auto& state : g_tintedIcons) {
                    if (state->kind != TintKind::Silhouette) continue;
                    auto overlay = state->overlay.get();
                    if (!state->whiteShown || !overlay || !overlay.Source()) continue;
                    if (state->fadeActive) {
                        if (state->fadeKind == FadeKind::Silhouette && state->fadeTo > 0.5) {
                            state->fadeFrom = state->visualWhite;
                            state->fadeTo = 0.0;
                            state->fadeStart = now;
                        }
                        continue;
                    }
                    if (state->visualWhite <= 0.001) state->visualWhite = 1.0;
                    StartSilhouetteFade(state, 0.0);
                }
            } else if (mode == 1) {
                // Returning to the dark background: bring the white silhouette
                // overlays back right away with the same eased fade, using
                // their retained bitmap while Explorer's fresh render catches
                // up, so every icon starts moving on the same frame.
                for (const auto& state : g_tintedIcons) {
                    if (state->kind != TintKind::Silhouette) continue;
                    auto overlay = state->overlay.get();
                    if (!state->everShown || !overlay || !overlay.Source()) continue;
                    if (state->fadeActive) {
                        if (state->fadeKind == FadeKind::Silhouette && state->fadeTo < 0.5) {
                            state->fadeFrom = state->visualWhite;
                            state->fadeTo = 1.0;
                            state->fadeStart = now;
                            state->whiteShown = true;
                            state->readyMode = 1;
                        }
                        continue;
                    }
                    if (state->whiteShown && state->visualWhite >= 0.999) continue;
                    state->whiteShown = true;
                    state->readyMode = 1;
                    StartSilhouetteFade(state, 1.0);
                }
            }
            g_lastVisualMode = mode;
        } else if (!g_textFadeActive) {
            // Keep the shared brush at the steady target colour for any text
            // element created since the last pass.
            g_textVisual = target;
            if (g_textBrush) UpdateTextBrushColor();
        }
    }
    UIElement tray = FindSystemTrayFrame(root, 0);
    if (!tray) tray = root;
    if (mode != 0) {
        g_trayRoot = winrt::make_weak(tray);
    } else {
        g_trayRoot = winrt::weak_ref<UIElement>{};
        g_inputIndicatorViews.clear();
        g_inputIndicatorViewsReady = false;
    }
    RemoveUntrackedOverlays(tray);
    ClearStaleFadeOverlays(tray);
    int changed = 0;
    ApplyNativeTrayElementsRecursive(tray, 0, mode, false, false, false, false, false, changed);
    if (mode != 0) {
        SyncInputIndicatorNow(mode);
        ScanTrayImages(tray, 0, false, false, false, false, false, false, mode);
        SweepTintedIcons();
    } else {
        ClearInputIndicatorWatches();
        g_textBrush = nullptr;
        // Explorer keeps running after TrayWhite exits. Drop every XAML/WinRT
        // reference here, on Explorer's UI thread, instead of letting static
        // destructors release them from DllMain while the DLL is unloaded.
        for (auto& saved : g_savedForegrounds) {
            if (auto element = saved.element.get()) {
                try { element.Foreground(saved.original); } catch (...) {}
            }
        }
        g_savedForegrounds.clear();
        g_lastTraySummary.clear();
        if (g_animTimer) {
            try { g_animTimer.Stop(); } catch (...) {}
            try { g_animTimer.Tick(g_animTimerToken); } catch (...) {}
            g_animTimer = nullptr;
        }
        g_animTimerRunning = false;
        g_animTimerToken = {};
        g_trayRoot = winrt::weak_ref<UIElement>{};
        g_tintedIcons.clear();
    }
    std::wstringstream summary;
    summary << L"Native tray targets processed/restored: " << changed
            << L" mode=" << mode << L" tintedIcons=" << g_tintedIcons.size();
    const std::wstring summaryText = summary.str();
    if (summaryText != g_lastTraySummary) {
        g_lastTraySummary = summaryText;
        Log(summaryText);
    }
}

void ProbeTaskbar(HWND taskbarWindow, bool secondary, int mode) {
    if (!traywhite::symbols::kAvailable) return;
    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    if (!TaskbarPdbMatches(module)) return;

    const std::uintptr_t vtableRva = secondary
        ? traywhite::symbols::kCSecondaryTaskBandVtable
        : traywhite::symbols::kCTaskBandVtable;
    const std::uintptr_t getterRva = secondary
        ? traywhite::symbols::kCSecondaryTaskBandGetTaskbarHost
        : traywhite::symbols::kCTaskBandGetTaskbarHost;
    if (!RvaInSection(module, static_cast<DWORD>(vtableRva), false) ||
        !RvaInSection(module, static_cast<DWORD>(getterRva), true) ||
        !RvaInSection(module, static_cast<DWORD>(traywhite::symbols::kTaskbarHostFrameHeight), true) ||
        !RvaInSection(module, static_cast<DWORD>(traywhite::symbols::kRefCountBaseDecref), true)) {
        Log(L"Probe refused: generated RVAs do not belong to expected PE sections.");
        return;
    }

    size_t elementOffset = 0;
    if (!SafeReadFrameElementOffset(traywhite::symbols::kTaskbarHostFrameHeight, &elementOffset)) return;

    void* taskBandInterface = FindTaskBandInterface(taskbarWindow, secondary, vtableRva);
    if (!taskBandInterface) return;

    void* sharedPair[2]{};
    if (!SafeGetTaskbarHost(taskBandInterface, getterRva, sharedPair)) return;
    if (!sharedPair[0] || !sharedPair[1]) {
        if (sharedPair[1]) SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        return;
    }

    IUnknown* elementUnknown = nullptr;
    const auto elementAddress = static_cast<BYTE*>(sharedPair[0]) + elementOffset;
    if (!SafeReadPointer(elementAddress, reinterpret_cast<void**>(&elementUnknown)) || !elementUnknown) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        return;
    }

    try {
        FrameworkElement taskbarElement{ nullptr };
        const HRESULT query = QueryInterfaceWithSeh(
            elementUnknown,
            winrt::guid_of<winrt::Windows::UI::Xaml::IFrameworkElement>(),
            winrt::put_abi(taskbarElement));
        if (FAILED(query) || !taskbarElement) {
            SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
            return;
        }

        XamlRoot root = taskbarElement.XamlRoot();
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        sharedPair[1] = nullptr;
        if (!root) return;

        UIElement content = root.Content();
        if (!content) return;
        if (mode == 3) {
            SYSTEMTIME now{};
            GetLocalTime(&now);
            std::wstringstream head;
            head << L"===== XAML tree dump " << now.wHour << L":" << now.wMinute << L":"
                 << now.wSecond << (secondary ? L" (secondary)" : L" (primary)") << L" =====";
            int visited = 0;
            bool first = true;
            // Write the header through the same append path after truncating.
            DumpTreeLog(head.str(), true);
            first = false;
            DumpXamlTree(content, 0, visited, first);
            DumpTreeLog(L"===== visited=" + std::to_wstring(visited) + L" =====", false);
            return;
        }
        g_nativeTrayMode = mode;
        int changed = 0;
        ApplyNamedClockText(content, 0, changed, mode);
        ApplyNativeTrayElements(content, mode);
    } catch (const winrt::hresult_error& error) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        std::wstringstream line;
        line << L"XAML Root access failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        Log(L"XAML Root access failed with an unexpected exception.");
    }
}

} // namespace

extern "C" __declspec(dllexport) LRESULT CALLBACK TrayWhiteExplorerHook(
    int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && lParam) {
        const auto* call = reinterpret_cast<const CWPSTRUCT*>(lParam);
        static const UINT probeMessage = RegisterWindowMessageW(kProbeMessageName);
        if (probeMessage && call->message == probeMessage) {
            DWORD processId = 0;
            GetWindowThreadProcessId(call->hwnd, &processId);
            if (processId == GetCurrentProcessId()) {
                const WPARAM messageParam = call->wParam;
                if (messageParam & kFastIconRefreshFlag) {
                    RefreshInputIndicatorIcons();
                } else if (messageParam & kRefreshIconsFlag) {
                    RefreshTintedIcons();
                } else {
                    wchar_t className[128]{};
                    GetClassNameW(call->hwnd, className, ARRAYSIZE(className));
                    const bool secondary = wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
                    ProbeTaskbar(call->hwnd, secondary, static_cast<int>(messageParam));
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// Runs after Explorer's taskbar window procedure has mutated XAML, before the
// frame is composed. Property watches alone can miss a brand-new glyph whose
// callbacks are registered after the property was set; this post-message pass
// closes that one-frame gap for the input-indicator glyphs.
extern "C" __declspec(dllexport) LRESULT CALLBACK TrayWhiteExplorerRetHook(
    int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && lParam && (g_nativeTrayMode == 1 || g_nativeTrayMode == 2)) {
        const auto* call = reinterpret_cast<const CWPRETSTRUCT*>(lParam);
        if (call->hwnd) {
            wchar_t className[128]{};
            GetClassNameW(call->hwnd, className, ARRAYSIZE(className));
            if (wcscmp(className, L"Shell_TrayWnd") == 0 ||
                wcscmp(className, L"Shell_SecondaryTrayWnd") == 0) {
                static double lastRetSync = 0.0;
                const double now = NowMs();
                if (now - lastRetSync >= 4.0) {
                    lastRetSync = now;
                    RefreshInputIndicatorIcons();
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
