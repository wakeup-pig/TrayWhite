#include <windows.h>
#include <objbase.h>
#include <unknwn.h>
#include <winver.h>
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <string>
#include <sstream>
#include <vector>
#include <mutex>
#include <memory>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <wrl.h>
#include <winrt/base.h>
#include "taskbar_symbols.generated.h"

struct __declspec(uuid("905A0FEF-BC53-11DF-8C49-001E4FC686DA")) ITrayWhiteBufferByteAccess : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Buffer(BYTE** value) = 0;
};

using winrt::Windows::UI::Xaml::FrameworkElement;
using winrt::Windows::UI::Xaml::Controls::Control;
using winrt::Windows::UI::Xaml::Controls::TextBlock;
using winrt::Windows::UI::Xaml::Controls::FontIcon;
using winrt::Windows::UI::Xaml::Controls::IconElement;
using winrt::Windows::UI::Xaml::Media::Brush;
using winrt::Windows::UI::Xaml::Media::SolidColorBrush;
using winrt::Windows::UI::Xaml::UIElement;
using winrt::Windows::UI::Xaml::DependencyObject;
using winrt::Windows::UI::Xaml::DependencyProperty;
using winrt::Windows::UI::Xaml::XamlRoot;
using winrt::Windows::UI::Xaml::Media::VisualTreeHelper;
using winrt::Windows::UI::Xaml::Media::ImageSource;
using winrt::Windows::UI::Xaml::Controls::Image;
using winrt::Windows::UI::Xaml::Controls::Grid;
using winrt::Windows::UI::Xaml::Controls::Panel;
using winrt::Windows::UI::Xaml::Media::Imaging::RenderTargetBitmap;
using winrt::Windows::UI::Xaml::Media::Imaging::WriteableBitmap;
using Microsoft::WRL::ComPtr;

namespace {
constexpr wchar_t kProbeMessageName[] = L"TrayWhite.ExplorerAdapter.ColorCommand.v2";
constexpr wchar_t kCleanupMessageName[] = L"TrayWhite.ExplorerAdapter.Cleanup.v1";
constexpr UINT_PTR kEarTrumpetRefreshTimer = 0x54575250;
VOID CALLBACK EarTrumpetRefreshTimerProc(HWND hwnd, UINT message, UINT_PTR timerId, DWORD time);
volatile LONG g_adapterShuttingDown = 0;
volatile LONG g_pendingImageOperations = 0;
volatile LONG g_modulePinScheduled = 0;
HMODULE g_pinnedModule = nullptr;
ULONGLONG g_lastEarTrumpetWheelTick = 0;
volatile LONG g_forceEarTrumpetRefresh = 0;

DWORD WINAPI DeferredModuleReleaseThread(void* parameter) {
    HMODULE module = static_cast<HMODULE>(parameter);
    Sleep(750);
    if (module) FreeLibraryAndExitThread(module, 0);
    return 0;
}
void MaybeReleaseModulePin() {
    HMODULE pinned = reinterpret_cast<HMODULE>(
        InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(&g_pinnedModule), nullptr, nullptr));
    if (!InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0) ||
        InterlockedCompareExchange(&g_pendingImageOperations, 0, 0) != 0 ||
        !pinned) return;
    if (InterlockedCompareExchange(&g_modulePinScheduled, 1, 0) != 0) return;
    HANDLE worker = CreateThread(nullptr, 0, DeferredModuleReleaseThread, pinned, 0, nullptr);
    if (worker) CloseHandle(worker);
    else InterlockedExchange(&g_modulePinScheduled, 0);
}
struct AsyncImageOperation {
    AsyncImageOperation() { InterlockedIncrement(&g_pendingImageOperations); }
    ~AsyncImageOperation() {
        InterlockedDecrement(&g_pendingImageOperations);
        MaybeReleaseModulePin();
    }
};

struct SavedForeground {
    winrt::weak_ref<TextBlock> element;
    winrt::Windows::Foundation::IInspectable originalLocalValue{ nullptr };
};
int g_nativeTrayMode = 2;

struct ImeForegroundObserver {
    winrt::weak_ref<TextBlock> element;
    std::int64_t token = 0;
};
std::vector<ImeForegroundObserver> g_imeForegroundObservers;

struct EarTrumpetLayoutObserver {
    winrt::weak_ref<FrameworkElement> element;
    winrt::event_token token{};
    winrt::event_token wheelToken{};
    std::int64_t nameChangedToken = 0;
};
std::vector<EarTrumpetLayoutObserver> g_earTrumpetLayoutObservers;
struct EarTrumpetWheelObserver {
    winrt::weak_ref<FrameworkElement> element;
    winrt::Windows::UI::Xaml::Input::PointerEventHandler handler{ nullptr };
};
std::vector<EarTrumpetWheelObserver> g_earTrumpetWheelObservers;
std::vector<SavedForeground> g_savedForegrounds;
std::mutex g_savedForegroundsMutex;
constexpr wchar_t kLogFolderName[] = L"TrayWhite";
constexpr wchar_t kLogFileName[] = L"traywhite.log";

void Log(const std::wstring& message) {
    wchar_t localAppData[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, ARRAYSIZE(localAppData));
    if (length == 0 || length >= ARRAYSIZE(localAppData)) return;

    std::wstring folder = localAppData;
    folder += L"\\";
    folder += kLogFolderName;
    CreateDirectoryW(folder.c_str(), nullptr);

    std::wstring path = folder + L"\\" + kLogFileName;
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
        Log(L"Read-only probe refused: generated taskbar symbol metadata is unavailable.");
        return false;
    }
    if (!module) {
        Log(L"Read-only probe refused: taskbar.dll is not loaded in Explorer.");
        return false;
    }

    const auto* base = reinterpret_cast<const BYTE*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!IsReadable(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE ||
        dos->e_lfanew <= 0) {
        Log(L"Read-only probe refused: invalid taskbar.dll DOS header.");
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) {
        Log(L"Read-only probe refused: unsupported taskbar.dll PE image.");
        return false;
    }

    const auto& debugDirectory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (!debugDirectory.VirtualAddress ||
        debugDirectory.Size < sizeof(IMAGE_DEBUG_DIRECTORY) ||
        debugDirectory.VirtualAddress >= nt->OptionalHeader.SizeOfImage) {
        Log(L"Read-only probe refused: taskbar.dll has no valid debug directory.");
        return false;
    }
    if (debugDirectory.Size >
            nt->OptionalHeader.SizeOfImage - debugDirectory.VirtualAddress) {
        Log(L"Read-only probe refused: taskbar.dll debug directory exceeds the mapped image.");
        return false;
    }
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(
        base + debugDirectory.VirtualAddress);
    if (!IsReadable(entries, debugDirectory.Size)) {
        Log(L"Read-only probe refused: taskbar.dll debug directory is not readable.");
        return false;
    }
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
        Log(matches
            ? L"taskbar.dll PDB identity matches generated symbol metadata."
            : L"Read-only probe refused: taskbar.dll PDB GUID/Age mismatch.");
        return matches;
    }

    Log(L"Read-only probe refused: no RSDS CodeView record in taskbar.dll.");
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

void* FindTaskBandInterface(HWND taskbarWindow, bool secondary,
                              std::uintptr_t vtableRva) {
    HWND taskSwitchWindow = secondary
        ? FindWindowExW(taskbarWindow, nullptr, L"WorkerW", nullptr)
        : reinterpret_cast<HWND>(GetPropW(taskbarWindow, L"TaskbandHWND"));
    if (!taskSwitchWindow) {
        Log(secondary
            ? L"Secondary taskbar WorkerW child was not found."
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
        if (currentVtable == expectedVtable) {
            std::wstringstream line;
            line << L"Taskband interface found at object offset " << (i * sizeof(void*))
                 << L"; object=" << cursor << L"; vtable=" << currentVtable;
            Log(line.str());
            return cursor;
        }
        cursor = static_cast<void**>(cursor) + 1;
    }
    Log(L"Matching taskband interface vtable was not found in the first 20 pointer slots.");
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
    // Build-specific x64 prologue pattern used by the matching public taskbar mod.
    if (code[0] != 0x48 || code[1] != 0x83 || code[2] != 0xEC ||
        code[4] != 0x48 || code[5] != 0x83 || code[6] != 0xC1 ||
        code[7] < 0x10 || code[7] > 0x7F) {
        Log(L"TaskbarHost::FrameHeight prologue does not match the expected x64 pattern.");
        return false;
    }
    *offset = code[7];
    std::wstringstream line;
    line << L"TaskbarHost element IUnknown offset derived from FrameHeight prologue: 0x"
         << std::hex << *offset;
    Log(line.str());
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

std::wstring OneLineText(std::wstring value) {
    for (auto& ch : value) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
    }
    if (value.size() > 96) value.resize(96);
    return value;
}

std::wstring BrushDescription(const Brush& brush) {
    if (!brush) return L"<null>";
    auto solid = brush.try_as<SolidColorBrush>();
    if (solid) {
        const auto color = solid.Color();
        std::wstringstream value;
        value << L"SolidColorBrush(A=" << static_cast<unsigned>(color.A)
              << L",R=" << static_cast<unsigned>(color.R)
              << L",G=" << static_cast<unsigned>(color.G)
              << L",B=" << static_cast<unsigned>(color.B) << L")";
        return value.str();
    }
    const auto brushClass = winrt::get_class_name(brush);
    return std::wstring(brushClass.c_str());
}

std::wstring ForegroundDescription(const FrameworkElement& element) {
    try {
        auto textBlock = element.try_as<TextBlock>();
        if (textBlock) return BrushDescription(textBlock.Foreground());

        auto control = element.try_as<Control>();
        if (control) return BrushDescription(control.Foreground());
    } catch (const winrt::hresult_error& error) {
        std::wstringstream value;
        value << L"<HRESULT=0x" << std::hex
              << static_cast<unsigned long>(error.code()) << L">";
        return value.str();
    } catch (...) {
        return L"<inspection-exception>";
    }
    return L"<no-foreground-property>";
}

void WalkXamlTree(const UIElement& element, int depth, int& visited) {
    if (depth > 28 || visited >= 600) return;
    ++visited;
    try {
        auto frameworkElement = element.try_as<FrameworkElement>();
        if (frameworkElement) {
            const auto name = frameworkElement.Name();
            const auto className = winrt::get_class_name(frameworkElement);
            std::wstringstream line;
            line << L"XAML[" << visited << L"] depth=" << depth
                 << L" class=\"" << className.c_str()
                 << L"\" name=\"" << name.c_str() << L"\""
                 << L" size=" << frameworkElement.ActualWidth()
                 << L"x" << frameworkElement.ActualHeight()
                 << L" foreground=" << ForegroundDescription(frameworkElement);
            Log(line.str());
        }

        const int childCount = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < childCount && visited < 600; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) WalkXamlTree(child, depth + 1, visited);
        }
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"XAML tree traversal HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        Log(L"XAML tree traversal raised an unexpected C++ exception.");
    }
}

void RestoreLocalPropertyValue(
    const DependencyObject& element,
    const DependencyProperty& property,
    const winrt::Windows::Foundation::IInspectable& originalLocalValue) {
    try {
        if (originalLocalValue == DependencyProperty::UnsetValue())
            element.ClearValue(property);
        else if (originalLocalValue)
            element.SetValue(property, originalLocalValue);
        else
            element.ClearValue(property);
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"Dependency property restore failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        Log(L"Dependency property restore failed with an unexpected exception.");
    }
}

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
                auto text = framework.try_as<TextBlock>();
                if (text) {
                    std::lock_guard<std::mutex> savedLock(g_savedForegroundsMutex);
                    if (mode == 0) {
                        for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
                            auto savedElement = it->element.get();
                            if (!savedElement) {
                                it = g_savedForegrounds.erase(it);
                                continue;
                            }
                            if (winrt::get_abi(savedElement) == winrt::get_abi(text)) {
                                RestoreLocalPropertyValue(
                                    savedElement, TextBlock::ForegroundProperty(),
                                    it->originalLocalValue);
                                it = g_savedForegrounds.erase(it);
                                ++changed;
                            } else ++it;
                        }
                    } else {
                        if (!HasSavedForeground(text))
                            g_savedForegrounds.push_back({
                                winrt::make_weak(text),
                                text.ReadLocalValue(TextBlock::ForegroundProperty()) });
                        const winrt::Windows::UI::Color color = mode == 1
                            ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                            : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
                        auto currentBrush = text.Foreground().try_as<SolidColorBrush>();
                        const bool alreadyCorrect = currentBrush &&
                            currentBrush.Color().A == color.A &&
                            currentBrush.Color().R == color.R &&
                            currentBrush.Color().G == color.G &&
                            currentBrush.Color().B == color.B;
                        if (!alreadyCorrect) {
                            text.Foreground(SolidColorBrush(color));
                            ++changed;
                        }
                    }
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
    } catch (...) {
        Log(L"Clock text color operation raised an exception.");
    }
}


struct SavedControlForeground {
    winrt::weak_ref<Control> element;
    winrt::Windows::Foundation::IInspectable originalLocalValue{ nullptr };
};
std::vector<SavedControlForeground> g_savedControlForegrounds;
std::mutex g_savedControlForegroundsMutex;
struct ControlForegroundObserver {
    winrt::weak_ref<Control> element;
    std::int64_t token = 0;
};
std::vector<ControlForegroundObserver> g_controlForegroundObservers;
struct SavedIconForeground {
    winrt::weak_ref<IconElement> element;
    winrt::Windows::Foundation::IInspectable originalLocalValue{ nullptr };
};
struct IconForegroundObserver {
    winrt::weak_ref<IconElement> element;
    std::int64_t token = 0;
};
std::vector<SavedIconForeground> g_savedIconForegrounds;
std::vector<IconForegroundObserver> g_iconForegroundObservers;
std::mutex g_savedIconForegroundsMutex;


struct SavedImageSource {
    winrt::weak_ref<Image> element;
    winrt::weak_ref<Panel> parent;
    ImageSource original{ nullptr };
    Image overlay{ nullptr };
    winrt::Windows::Foundation::IInspectable originalOpacity{ nullptr };
    bool opacityCaptured = false;
    double originalOpacityValue = 1.0;
    ImageSource recoloredSource{ nullptr };
    bool pending = false;
    winrt::event_token imageOpenedToken{};
    bool imageOpenedRegistered = false;
    bool waitingForImageOpened = false;
    ULONGLONG sourceChangedTick = 0;
    int mode = 0;
    int renderedMode = 0;
    std::int64_t sourceChangedToken = 0;
    std::uint64_t sourceGeneration = 0;
};
std::vector<SavedImageSource> g_savedImageSources;

void ApplyEarTrumpetImage(const Image& image, int mode, bool forceRefresh = false);

SavedImageSource* FindSavedImageSource(const Image& image) {
    const auto identity = winrt::get_abi(image);
    for (auto& saved : g_savedImageSources) {
        auto current = saved.element.get();
        if (current && winrt::get_abi(current) == identity) return &saved;
    }
    return nullptr;
}

bool GetBufferBytes(const winrt::Windows::Storage::Streams::IBuffer& buffer,
                    std::uint8_t** bytes) {
    if (!bytes) return false;
    *bytes = nullptr;
    ComPtr<ITrayWhiteBufferByteAccess> access;
    auto unknown = reinterpret_cast<IUnknown*>(winrt::get_abi(buffer));
    if (!unknown || FAILED(unknown->QueryInterface(IID_PPV_ARGS(&access)))) return false;
    BYTE* raw = nullptr;
    if (FAILED(access->Buffer(&raw)) || !raw) return false;
    *bytes = raw;
    return true;
}

winrt::fire_and_forget RecolorEarTrumpetImageAsync(
    winrt::weak_ref<Image> weakImage, int requestedMode, std::uint64_t requestedGeneration) {
    AsyncImageOperation operation;
    if (InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0)) co_return;
    auto image = weakImage.get();
    if (!image) co_return;

    try {
        RenderTargetBitmap rendered;
        const double widthDip = image.ActualWidth();
        const double heightDip = image.ActualHeight();
        if (widthDip <= 0.0 || heightDip <= 0.0) {
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            Log(L"EarTrumpet image recolor deferred: the source Image has no arranged size yet.");
            co_return;
        }
        double rasterizationScale = 1.0;
        try {
            auto root = image.XamlRoot();
            if (root) rasterizationScale = (std::max)(1.0, static_cast<double>(root.RasterizationScale()));
        } catch (...) {}
        const int requestedWidth = (std::min)(256, (std::max)(1,
            static_cast<int>(std::lround(widthDip * rasterizationScale))));
        const int requestedHeight = (std::min)(256, (std::max)(1,
            static_cast<int>(std::lround(heightDip * rasterizationScale))));
        co_await rendered.RenderAsync(image, requestedWidth, requestedHeight);
        if (InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0)) {
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }
        const int width = static_cast<int>(rendered.PixelWidth());
        const int height = static_cast<int>(rendered.PixelHeight());
        if (width <= 0 || height <= 0 || width > 256 || height > 256) {
            Log(L"EarTrumpet image recolor skipped: unexpected rendered dimensions.");
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }

        auto sourceBuffer = co_await rendered.GetPixelsAsync();
        if (InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0)) {
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }
        std::uint8_t* sourcePixels = nullptr;
        if (!GetBufferBytes(sourceBuffer, &sourcePixels)) {
            Log(L"EarTrumpet image recolor skipped: source pixel buffer is inaccessible.");
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }

        const size_t requiredBytes = static_cast<size_t>(width) *
                                     static_cast<size_t>(height) * 4;
        if (sourceBuffer.Length() < requiredBytes) {
            Log(L"EarTrumpet image recolor skipped: source pixel buffer is too small.");
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }

        WriteableBitmap recolored(width, height);
        auto targetBuffer = recolored.PixelBuffer();
        std::uint8_t* targetPixels = nullptr;
        if (!GetBufferBytes(targetBuffer, &targetPixels)) {
            Log(L"EarTrumpet image recolor skipped: target pixel buffer is inaccessible.");
            if (auto saved = FindSavedImageSource(image)) saved->pending = false;
            co_return;
        }

        // RenderTargetBitmap returns premultiplied BGRA pixels. Preserve every
        // alpha value (including antialiasing) and replace only visible RGB.
        std::memcpy(targetPixels, sourcePixels, requiredBytes);
        const std::uint8_t channel = requestedMode == 1 ? 255 : 0;
        for (size_t i = 0; i < requiredBytes; i += 4) {
            const std::uint8_t alpha = sourcePixels[i + 3];
            targetPixels[i + 0] = requestedMode == 1 ? alpha : 0;
            targetPixels[i + 1] = requestedMode == 1 ? alpha : 0;
            targetPixels[i + 2] = requestedMode == 1 ? alpha : 0;
            targetPixels[i + 3] = alpha;
        }
        (void)channel;
        recolored.Invalidate();

        if (InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0)) co_return;
        auto saved = FindSavedImageSource(image);
        if (!saved) co_return;
        if (saved->sourceGeneration != requestedGeneration || saved->mode != requestedMode) {
            const int latestMode = saved->mode;
            saved->pending = false;
            // A newer HICON was assigned but has not completed ImageOpened yet.
            // Never capture its uninitialized/stale frame.
            if (saved->waitingForImageOpened) co_return;
            ApplyEarTrumpetImage(image, latestMode, false);
            co_return;
        }

        if (!saved->overlay) {
            saved->pending = false;
            co_return;
        }
        saved->recoloredSource = recolored;
        saved->renderedMode = requestedMode;
        saved->overlay.Source(recolored);
        saved->overlay.Opacity(saved->originalOpacityValue);
        image.Opacity(0.0);
        saved->pending = false;
        Log(requestedMode == 1
            ? L"Tray image tint overlay updated white; Explorer Image.Source binding preserved."
            : L"Tray image tint overlay updated black; Explorer Image.Source binding preserved.");
    } catch (const winrt::hresult_error& error) {
        if (auto saved = FindSavedImageSource(image)) saved->pending = false;
        std::wstringstream line;
        line << L"EarTrumpet image recolor failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        if (auto saved = FindSavedImageSource(image)) saved->pending = false;
        Log(L"EarTrumpet image recolor failed with an unexpected exception.");
    }
}

void RemoveImageTintOverlay(SavedImageSource& saved) {
    if (auto image = saved.element.get()) {
        if (saved.opacityCaptured) {
            try {
                const auto property = UIElement::OpacityProperty();
                if (saved.originalOpacity == DependencyProperty::UnsetValue())
                    image.ClearValue(property);
                else if (saved.originalOpacity)
                    image.SetValue(property, saved.originalOpacity);
            } catch (...) {}
        }
    }
    if (saved.overlay) {
        // Explorer may reparent the overlay while rebuilding the tray. Try the
        // originally captured panel first, but do not stop merely because that
        // panel is still alive: the overlay may now belong to a different panel.
        try {
            bool removed = false;
            const auto removeFromPanel = [&](const Panel& panel) {
                if (!panel || removed) return;
                auto children = panel.Children();
                for (uint32_t index = 0; index < children.Size(); ++index) {
                    if (children.GetAt(index) == saved.overlay) {
                        children.RemoveAt(index);
                        removed = true;
                        return;
                    }
                }
            };

            removeFromPanel(saved.parent.get());
            if (!removed)
                removeFromPanel(saved.overlay.Parent().try_as<Panel>());
            if (!removed)
                removeFromPanel(
                    VisualTreeHelper::GetParent(saved.overlay).try_as<Panel>());

            if (!removed)
                Log(L"WARNING: EarTrumpet tint overlay was not found in saved/current parent panels during cleanup.");
        } catch (...) {
            Log(L"WARNING: EarTrumpet tint overlay removal raised an exception.");
        }
    }
    saved.overlay = nullptr;
    saved.opacityCaptured = false;
    saved.originalOpacity = nullptr;
    saved.recoloredSource = nullptr;
    saved.renderedMode = 0;
    saved.mode = 0;
}

void ApplyEarTrumpetImage(const Image& image, int mode, bool forceRefresh) {
    auto saved = FindSavedImageSource(image);
    if (mode == 0) {
        if (saved) {
            if (saved->sourceChangedToken)
                image.UnregisterPropertyChangedCallback(Image::SourceProperty(), saved->sourceChangedToken);
            if (saved->imageOpenedRegistered)
                image.ImageOpened(saved->imageOpenedToken);
            RemoveImageTintOverlay(*saved);
            const auto identity = winrt::get_abi(image);
            g_savedImageSources.erase(
                std::remove_if(g_savedImageSources.begin(), g_savedImageSources.end(),
                    [identity](const SavedImageSource& item) {
                        auto current = item.element.get();
                        return !current || winrt::get_abi(current) == identity;
                    }),
                g_savedImageSources.end());
        }
        return;
    }
    if (InterlockedCompareExchange(&g_adapterShuttingDown, 0, 0)) return;

    if (!saved) {
        auto parent = VisualTreeHelper::GetParent(image).try_as<Grid>();
        if (!parent) {
            Log(L"Tray image tint skipped: source image is not hosted by a Grid; original binding left untouched.");
            return;
        }
        auto children = parent.Children();
        uint32_t index = 0;
        bool foundImage = false;
        for (uint32_t childIndex = 0; childIndex < children.Size(); ++childIndex) {
            if (children.GetAt(childIndex) == image) {
                index = childIndex;
                foundImage = true;
                break;
            }
        }
        if (!foundImage) {
            Log(L"Tray image tint skipped: source image was not found in its parent Grid.");
            return;
        }

        SavedImageSource state{};
        state.element = winrt::make_weak(image);
        state.parent = winrt::make_weak(parent.try_as<Panel>());
        state.original = image.Source();
        state.originalOpacity = image.ReadLocalValue(UIElement::OpacityProperty());
        state.originalOpacityValue = image.Opacity();
        state.opacityCaptured = true;

        Image overlay;
        overlay.Name(L"TrayWhiteImageTintOverlay");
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
        overlay.Clip(image.Clip());
        overlay.Visibility(image.Visibility());
        overlay.Opacity(state.originalOpacityValue);
        overlay.RenderTransform(image.RenderTransform());
        overlay.RenderTransformOrigin(image.RenderTransformOrigin());
        Grid::SetRow(overlay, Grid::GetRow(image));
        Grid::SetColumn(overlay, Grid::GetColumn(image));
        Grid::SetRowSpan(overlay, Grid::GetRowSpan(image));
        Grid::SetColumnSpan(overlay, Grid::GetColumnSpan(image));
        children.InsertAt(index + 1, overlay);
        state.overlay = overlay;
        g_savedImageSources.push_back(std::move(state));
        saved = &g_savedImageSources.back();
        Log(L"Separate tint Image overlay attached; original Explorer Image.Source binding remains intact.");
    }

    if (saved->sourceChangedToken == 0) {
        const auto weak = winrt::make_weak(image);
        saved->sourceChangedToken = image.RegisterPropertyChangedCallback(
            Image::SourceProperty(),
            [weak](const DependencyObject&, const DependencyProperty&) {
                if (auto changedImage = weak.get()) {
                    auto state = FindSavedImageSource(changedImage);
                    if (!state) return;
                    const auto currentSource = changedImage.Source();
                    const auto currentIdentity = currentSource ? winrt::get_abi(currentSource) : nullptr;
                    const auto oldIdentity = state->original ? winrt::get_abi(state->original) : nullptr;
                    if (currentIdentity != oldIdentity) {
                        state->original = currentSource;
                        state->recoloredSource = nullptr;
                        state->renderedMode = 0;
                        state->pending = false;
                        state->waitingForImageOpened = true;
                        state->sourceChangedTick = GetTickCount64();
                        ++state->sourceGeneration;
                        changedImage.Opacity(state->originalOpacityValue);
                        Log(L"Taskbar image source changed; kept binding and waiting for new source content.");
                    }
                }
            });
    }

    if (!saved->imageOpenedRegistered) {
        const auto weak = winrt::make_weak(image);
        saved->imageOpenedToken = image.ImageOpened(
            [weak](const winrt::Windows::Foundation::IInspectable&,
                   const winrt::Windows::UI::Xaml::RoutedEventArgs&) {
                if (auto openedImage = weak.get()) {
                    auto state = FindSavedImageSource(openedImage);
                    if (!state || !state->waitingForImageOpened) return;
                    const auto current = openedImage.Source();
                    const auto currentIdentity = current ? winrt::get_abi(current) : nullptr;
                    const auto originalIdentity = state->original ? winrt::get_abi(state->original) : nullptr;
                    if (currentIdentity && currentIdentity == originalIdentity) {
                        state->waitingForImageOpened = false;
                        state->pending = false;
                        ++state->sourceGeneration;
                        ApplyEarTrumpetImage(openedImage, g_nativeTrayMode, false);
                    }
                }
            });
        saved->imageOpenedRegistered = true;
    }

    const auto source = image.Source();
    if (!source || !saved->overlay) return;
    const auto sourceIdentity = winrt::get_abi(source);
    const auto originalIdentity = saved->original ? winrt::get_abi(saved->original) : nullptr;
    if (sourceIdentity != originalIdentity) {
        saved->original = source;
        saved->recoloredSource = nullptr;
        saved->renderedMode = 0;
        saved->waitingForImageOpened = true;
        saved->sourceChangedTick = GetTickCount64();
        saved->pending = false;
        ++saved->sourceGeneration;
        image.Opacity(saved->originalOpacityValue);
    }

    saved->mode = mode;
    if (forceRefresh) {
        saved->recoloredSource = nullptr;
        saved->renderedMode = 0;
        ++saved->sourceGeneration;
        if (saved->pending) return;
    }
    if (saved->waitingForImageOpened) {
        if (image.ActualWidth() <= 0 || image.ActualHeight() <= 0) return;
        // ImageOpened is preferred. If the shell reuses a cached source and
        // emits no event, the staged wheel refreshes release this wait after
        // the replacement has had time to load.
        if (GetTickCount64() - saved->sourceChangedTick < 350) return;
        saved->waitingForImageOpened = false;
    }
    if (saved->pending) return;
    if (saved->recoloredSource && sourceIdentity == originalIdentity &&
        saved->renderedMode == mode && image.Opacity() == 0.0) return;

    saved->pending = true;
    image.Opacity(saved->originalOpacityValue);
    const std::uint64_t generation = saved->sourceGeneration;
    RecolorEarTrumpetImageAsync(winrt::make_weak(image), mode, generation);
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


std::wstring NormalizeImeStatusText(std::wstring value) {
    // Windows may expose the visible one-character glyph with surrounding
    // whitespace or zero-width formatting characters in the XAML Text value.
    value.erase(std::remove_if(value.begin(), value.end(), [](wchar_t ch) {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' ||
               ch == 0x200B || ch == 0xFEFF;
    }), value.end());
    return value;
}

bool IsImeStatusText(const std::wstring& value) {
    const auto normalized = NormalizeImeStatusText(value);
    return normalized == L"中" || normalized == L"英" || normalized == L"A";
}

// Windows 11 stores the language-bar state as AXP/Segoe private-use glyphs,
// not necessarily as the visible strings "中", "英", or "A". These values
// are the known language/IME glyphs used by SystemTray.TextIconContent.
bool IsImeStatusGlyph(const std::wstring& value) {
    const auto normalized = NormalizeImeStatusText(value);
    if (normalized.size() != 1) return false;
    switch (normalized[0]) {
    case L'\uE4D7': case L'\uE4D8': case L'\uE5BF':
    case L'\uE97E': case L'\uE97F': case L'\uE980':
    case L'\uE982': case L'\uE983':
    case L'\uE986': case L'\uE987': case L'\uE988':
    case L'\uEB90':
    case L'\uEE41': case L'\uEE42': case L'\uEE43':
    case L'\uEE44': case L'\uEE45': case L'\uEE75':
    case L'\uEE76':
        return true;
    default:
        return false;
    }
}

bool ContainsInsensitive(std::wstring value, const wchar_t* needle) {
    std::wstring lowerNeedle(needle ? needle : L"");
    for (auto& ch : value) ch = static_cast<wchar_t>(towlower(ch));
    for (auto& ch : lowerNeedle) ch = static_cast<wchar_t>(towlower(ch));
    return !lowerNeedle.empty() && value.find(lowerNeedle) != std::wstring::npos;
}

bool HasNamedAncestor(const FrameworkElement& element, const wchar_t* targetName) {
    try {
        DependencyObject parent = VisualTreeHelper::GetParent(element);
        for (int depth = 0; parent && depth < 20; ++depth) {
            auto framework = parent.try_as<FrameworkElement>();
            if (framework && framework.Name() == targetName) return true;
            parent = VisualTreeHelper::GetParent(parent);
        }
    } catch (...) {}
    return false;
}

bool HasClassAncestor(const FrameworkElement& element, const wchar_t* targetClass) {
    try {
        DependencyObject parent = VisualTreeHelper::GetParent(element);
        for (int depth = 0; parent && depth < 20; ++depth) {
            auto framework = parent.try_as<FrameworkElement>();
            if (framework && winrt::get_class_name(framework) == targetClass) return true;
            parent = VisualTreeHelper::GetParent(parent);
        }
    } catch (...) {}
    return false;
}

void ApplySavedTextForeground(const TextBlock& text, int mode) {
    std::lock_guard<std::mutex> lock(g_savedForegroundsMutex);
    if (mode == 0) {
        for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
            auto saved = it->element.get();
            if (!saved) {
                it = g_savedForegrounds.erase(it);
                continue;
            }
            if (winrt::get_abi(saved) == winrt::get_abi(text)) {
                RestoreLocalPropertyValue(
                    saved, TextBlock::ForegroundProperty(), it->originalLocalValue);
                it = g_savedForegrounds.erase(it);
                Log(L"Restored native tray text foreground.");
            } else {
                ++it;
            }
        }
        return;
    }

    if (!HasSavedForeground(text)) {
        g_savedForegrounds.push_back({
            winrt::make_weak(text),
            text.ReadLocalValue(TextBlock::ForegroundProperty()) });
    }
    const winrt::Windows::UI::Color color = mode == 1
        ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
        : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
    auto current = text.Foreground().try_as<SolidColorBrush>();
    if (!current || current.Color().A != color.A ||
        current.Color().R != color.R || current.Color().G != color.G ||
        current.Color().B != color.B) {
        text.Foreground(SolidColorBrush(color));
    }
}

void EnsureImeForegroundObserver(const TextBlock& text) {
    for (auto it = g_imeForegroundObservers.begin(); it != g_imeForegroundObservers.end();) {
        auto existing = it->element.get();
        if (!existing) {
            it = g_imeForegroundObservers.erase(it);
            continue;
        }
        if (winrt::get_abi(existing) == winrt::get_abi(text)) return;
        ++it;
    }
    const auto weak = winrt::make_weak(text);
    const auto token = text.RegisterPropertyChangedCallback(
        TextBlock::ForegroundProperty(),
        [weak](const DependencyObject&, const DependencyProperty&) {
            if (auto current = weak.get()) {
                const int mode = g_nativeTrayMode;
                if (mode == 0) return;
                const winrt::Windows::UI::Color color = mode == 1
                    ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                    : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
                auto brush = current.Foreground().try_as<SolidColorBrush>();
                if (!brush || brush.Color().A != color.A ||
                    brush.Color().R != color.R || brush.Color().G != color.G ||
                    brush.Color().B != color.B) {
                    // Do not take g_savedForegroundsMutex here: this callback can
                    // be raised synchronously by a Foreground assignment.
                    current.Foreground(SolidColorBrush(color));
                }
            }
        });
    g_imeForegroundObservers.push_back({ weak, token });
}

void ApplySavedControlForeground(const Control& control, int mode) {
    std::lock_guard<std::mutex> lock(g_savedControlForegroundsMutex);
    if (mode == 0) {
        for (auto it = g_savedControlForegrounds.begin();
             it != g_savedControlForegrounds.end();) {
            auto saved = it->element.get();
            if (!saved) {
                it = g_savedControlForegrounds.erase(it);
                continue;
            }
            if (winrt::get_abi(saved) == winrt::get_abi(control)) {
                RestoreLocalPropertyValue(
                    saved, Control::ForegroundProperty(), it->originalLocalValue);
                it = g_savedControlForegrounds.erase(it);
                Log(L"Restored EarTrumpet tray control foreground.");
            } else {
                ++it;
            }
        }
        return;
    }

    bool found = false;
    for (const auto& state : g_savedControlForegrounds) {
        auto saved = state.element.get();
        if (saved && winrt::get_abi(saved) == winrt::get_abi(control)) {
            found = true;
            break;
        }
    }
    if (!found) {
        g_savedControlForegrounds.push_back(
            { winrt::make_weak(control),
              control.ReadLocalValue(Control::ForegroundProperty()) });
    }
    const winrt::Windows::UI::Color color = mode == 1
        ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
        : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
    auto current = control.Foreground().try_as<SolidColorBrush>();
    if (!current || current.Color().A != color.A ||
        current.Color().R != color.R || current.Color().G != color.G ||
        current.Color().B != color.B) {
        control.Foreground(SolidColorBrush(color));
    }
}

void EnsureControlForegroundObserver(const Control& control) {
    for (auto it = g_controlForegroundObservers.begin();
         it != g_controlForegroundObservers.end();) {
        auto existing = it->element.get();
        if (!existing) {
            it = g_controlForegroundObservers.erase(it);
            continue;
        }
        if (winrt::get_abi(existing) == winrt::get_abi(control)) return;
        ++it;
    }
    const auto weak = winrt::make_weak(control);
    const auto token = control.RegisterPropertyChangedCallback(
        Control::ForegroundProperty(),
        [weak](const DependencyObject&, const DependencyProperty&) {
            if (auto current = weak.get()) {
                const int mode = g_nativeTrayMode;
                if (mode == 0) return;
                const winrt::Windows::UI::Color color = mode == 1
                    ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                    : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
                auto brush = current.Foreground().try_as<SolidColorBrush>();
                if (!brush || brush.Color().A != color.A ||
                    brush.Color().R != color.R ||
                    brush.Color().G != color.G ||
                    brush.Color().B != color.B) {
                    current.Foreground(SolidColorBrush(color));
                }
            }
        });
    g_controlForegroundObservers.push_back({ weak, token });
}

// The Chinese/English IME indicator is the supplementary glyph inside
// SystemTray.TextIconContent. Its child TextBlock can be assigned a new
// Foreground and then immediately inherit/reapply the AdaptiveTextBlock
// parent's theme brush. Recolor the named Base parent as well as the glyph.
void ApplyImeAdaptiveParentForeground(const TextBlock& glyph, int mode) {
    try {
        // Do not assume Windows names the AdaptiveTextBlock wrapper "Base".
        // Recolor every foreground-capable ancestor up to the real tray host.
        std::vector<FrameworkElement> ancestors;
        DependencyObject parent = VisualTreeHelper::GetParent(glyph);
        bool insideTextIconContent = false;
        for (int depth = 0; parent && depth < 20; ++depth) {
            auto framework = parent.try_as<FrameworkElement>();
            if (framework) {
                ancestors.push_back(framework);
                const auto className = winrt::get_class_name(framework);
                if (className == L"SystemTray.TextIconContent" ||
                    className == L"SystemTray.LanguageTextIconContent") {
                    insideTextIconContent = true;
                    break;
                }
            }
            parent = VisualTreeHelper::GetParent(parent);
        }
        if (!insideTextIconContent) return;

        int updated = 0;
        for (const auto& ancestor : ancestors) {
            if (auto control = ancestor.try_as<Control>()) {
                ApplySavedControlForeground(control, mode);
                if (mode != 0) EnsureControlForegroundObserver(control);
                ++updated;
            } else if (auto text = ancestor.try_as<TextBlock>()) {
                ApplySavedTextForeground(text, mode);
                if (mode != 0) EnsureImeForegroundObserver(text);
                ++updated;
            }
        }
        std::wstringstream line;
        line << L"IME glyph ancestor chain foreground updated/restored: "
             << updated << L" elements; mode=" << mode;
        Log(line.str());
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"IME AdaptiveTextBlock ancestor update failed: HRESULT=0x"
             << std::hex << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        Log(L"IME AdaptiveTextBlock ancestor update failed unexpectedly.");
    }
}

void ApplySavedIconForeground(const IconElement& icon, int mode) {
    std::lock_guard<std::mutex> lock(g_savedIconForegroundsMutex);
    auto found = g_savedIconForegrounds.end();
    for (auto it = g_savedIconForegrounds.begin(); it != g_savedIconForegrounds.end();) {
        auto saved = it->element.get();
        if (!saved) {
            it = g_savedIconForegrounds.erase(it);
            continue;
        }
        if (winrt::get_abi(saved) == winrt::get_abi(icon)) found = it;
        ++it;
    }
    if (mode == 0) {
        if (found != g_savedIconForegrounds.end()) {
            if (auto saved = found->element.get()) {
                RestoreLocalPropertyValue(
                    saved, IconElement::ForegroundProperty(), found->originalLocalValue);
            }
            g_savedIconForegrounds.erase(found);
        }
        return;
    }
    if (found == g_savedIconForegrounds.end()) {
        g_savedIconForegrounds.push_back({
            winrt::make_weak(icon),
            icon.ReadLocalValue(IconElement::ForegroundProperty()) });
    }
    const winrt::Windows::UI::Color color = mode == 1
        ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
        : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
    auto current = icon.Foreground().try_as<SolidColorBrush>();
    if (!current || current.Color().A != color.A ||
        current.Color().R != color.R || current.Color().G != color.G ||
        current.Color().B != color.B) {
        icon.Foreground(SolidColorBrush(color));
    }
}

void EnsureIconForegroundObserver(const IconElement& icon) {
    for (auto it = g_iconForegroundObservers.begin();
         it != g_iconForegroundObservers.end();) {
        auto existing = it->element.get();
        if (!existing) {
            it = g_iconForegroundObservers.erase(it);
            continue;
        }
        if (winrt::get_abi(existing) == winrt::get_abi(icon)) return;
        ++it;
    }
    const auto weak = winrt::make_weak(icon);
    const auto token = icon.RegisterPropertyChangedCallback(
        IconElement::ForegroundProperty(),
        [weak](const DependencyObject&, const DependencyProperty&) {
            if (auto current = weak.get()) {
                const int mode = g_nativeTrayMode;
                if (mode == 0) return;
                const winrt::Windows::UI::Color color = mode == 1
                    ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                    : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
                auto brush = current.Foreground().try_as<SolidColorBrush>();
                if (!brush || brush.Color().A != color.A ||
                    brush.Color().R != color.R ||
                    brush.Color().G != color.G ||
                    brush.Color().B != color.B) {
                    current.Foreground(SolidColorBrush(color));
                }
            }
        });
    g_iconForegroundObservers.push_back({ weak, token });
}

void RegisterEarTrumpetLayoutObserver(const FrameworkElement& element);
void RegisterEarTrumpetWheelObserver(const FrameworkElement& element);
void ScheduleEarTrumpetDelayedRefresh();
void ApplyImeKnownWindowsLayout(
    const FrameworkElement& framework, const std::wstring& className,
    const std::wstring& name, bool inImeStack, int mode, int& changed);

// This deliberately targets only native volume/network glyphs, the native
// language text indicator, and the explicitly named EarTrumpet notification
// icon. WeChat is excluded by its accessible name before descending.
void ApplyNativeTrayElementsRecursive(
    const UIElement& element, int depth, int mode,
    bool inControlCenter, bool inLanguageText, bool inLanguageImage,
    bool inEarTrumpet, bool inChevron, bool inWeChat, int& changed) {
    if (depth > 30) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool nextControlCenter = inControlCenter;
        bool nextLanguageText = inLanguageText;
        bool nextLanguageImage = inLanguageImage;
        bool nextEarTrumpet = inEarTrumpet;
        bool nextChevron = inChevron;
        bool nextWeChat = inWeChat;

        if (framework) {
            const auto className = winrt::get_class_name(framework);
            const auto name = framework.Name();
            if (name == L"ControlCenterButton") nextControlCenter = true;
            // Use the actual Windows 11 taskbar XAML types. The language
            // indicator's descendants can be TextBlock OR IconElement; the
            // overflow caret is a FontIcon/IconElement inside ChevronIconView.
            const bool insideImeStack = HasNamedAncestor(framework, L"NonActivatableStack");
            if (className == L"SystemTray.LanguageTextIconContent" ||
                name == L"LanguageInnerTextBlock" ||
                (insideImeStack && className == L"SystemTray.TextIconContent"))
                nextLanguageText = true;
            if (className == L"SystemTray.LanguageImageIconContent" ||
                (insideImeStack && className == L"SystemTray.ImageIconContent"))
                nextLanguageImage = true;
            if (className == L"SystemTray.ChevronIconView")
                nextChevron = true;

            std::wstring accessibleName;
            try {
                accessibleName = winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str();
            } catch (...) {}

            const std::wstring frameworkName(name.c_str());

            // Apply the WeChat exclusion before any color operation on this
            // node, not only before descending into its children.
            if (ContainsInsensitive(accessibleName, L"wechat") ||
                ContainsInsensitive(frameworkName, L"wechat") ||
                accessibleName.find(L"微信") != std::wstring::npos ||
                frameworkName.find(L"微信") != std::wstring::npos) {
                nextWeChat = true;
            }

            // Use the same stable XAML path used by the Windows 11 taskbar
            // inspection tools: LanguageInnerTextBlock > InnerTextBlock for
            // the main language indicator, and TextIconContent > ContainerGrid
            // > Base > InnerTextBlock for supplementary IME glyphs.
            if (!nextWeChat) {
                ApplyImeKnownWindowsLayout(
                    framework, std::wstring(className.c_str()), frameworkName,
                    insideImeStack, mode, changed);
            }

            // Windows 11 exposes the actual 中 / 英 / A label on this named
            // AdaptiveTextBlock parent. Setting only its child TextBlock was
            // insufficient on builds where the adaptive parent reapplies its
            // theme foreground after taskbar updates.
            if (!nextWeChat &&
                (frameworkName == L"LanguageInnerTextBlock" ||
                 className == L"SystemTray.LanguageTextIconContent" ||
                 (nextChevron && frameworkName == L"Base"))) {
                if (auto languageControl = framework.try_as<Control>()) {
                    ApplySavedControlForeground(languageControl, mode);
                    if (mode != 0) EnsureControlForegroundObserver(languageControl);
                    ++changed;
                    Log(nextChevron
                        ? L"Windows chevron AdaptiveTextBlock Base foreground updated/restored."
                        : L"Windows language AdaptiveTextBlock foreground updated/restored.");
                }
                if (auto languageText = framework.try_as<TextBlock>()) {
                    ApplySavedTextForeground(languageText, mode);
                    if (mode != 0) EnsureImeForegroundObserver(languageText);
                    ++changed;
                    Log(nextChevron
                        ? L"Windows chevron AdaptiveTextBlock parent TextBlock foreground updated/restored."
                        : L"Windows language parent TextBlock foreground updated/restored.");
                }
            }

            if (!nextWeChat &&
                (ContainsInsensitive(accessibleName, L"eartrumpet") ||
                 ContainsInsensitive(frameworkName, L"eartrumpet"))) {
                nextEarTrumpet = true;
                if (mode != 0) RegisterEarTrumpetLayoutObserver(framework);
            }
            if (!nextWeChat && nextEarTrumpet && mode != 0)
                RegisterEarTrumpetWheelObserver(framework);

            // EarTrumpet registers a notification-area image icon. Its visible
            // pixels are rendered by SystemTray.ImageIconContent > Grid > Image,
            // so changing Foreground on a parent Control cannot recolor it.
            // Tint only the identified EarTrumpet Image with a separate alpha-mask
            // overlay; the Explorer-bound Image.Source is never replaced.
            if (!nextWeChat && (nextLanguageImage || nextLanguageText)) {
                auto image = framework.try_as<Image>();
                if (image) {
                    ApplyEarTrumpetImage(image, mode);
                    ++changed;
                    Log(L"Windows language indicator Image source recolor/restore applied.");
                }
            }

            if (!nextWeChat && nextEarTrumpet) {
                auto image = framework.try_as<Image>();
                if (image && HasClassAncestor(framework, L"SystemTray.ImageIconContent")) {
                    ApplyEarTrumpetImage(
                        image, mode,
                        InterlockedCompareExchange(&g_forceEarTrumpetRefresh, 0, 0) != 0);
                    ++changed;
                    Log(L"EarTrumpet: matched Image under SystemTray.ImageIconContent.");
                }
            }

            // FontIcon, PathIcon and SymbolIcon all inherit IconElement.
            // Windows renders the tray overflow caret and some language/EarTrumpet
            // glyphs through IconElement.Foreground, not TextBlock.Foreground.
            auto iconElement = framework.try_as<IconElement>();
            if (iconElement && !nextWeChat &&
                (nextLanguageText || nextLanguageImage || nextChevron || nextEarTrumpet)) {
                ApplySavedIconForeground(iconElement, mode);
                if (mode != 0) EnsureIconForegroundObserver(iconElement);
                ++changed;
                if (nextChevron) Log(L"Windows tray overflow chevron IconElement foreground updated/restored.");
                else if (nextLanguageText) Log(L"Windows language IconElement foreground updated/restored.");
                else Log(L"EarTrumpet IconElement foreground updated/restored.");
            }

            auto text = framework.try_as<TextBlock>();
            if (text && !nextWeChat) {
                const std::wstring value(text.Text().c_str());
                const bool nativeVolumeOrNetwork = nextControlCenter &&
                    (IsVolumeGlyph(value) || IsNetworkGlyph(value));
                // The taskbar's IME indicator is a tiny text glyph. Some
                // Windows builds expose it outside a TextIconContent-named
                // ancestor, so use the exact three supported glyphs plus a
                // strict taskbar-sized TextBlock bound. WeChat remains excluded
                // by nextWeChat before reaching this point.
                const double glyphWidth = framework.ActualWidth();
                const double glyphHeight = framework.ActualHeight();
                // Exact glyph matching is already highly selective. Do not gate
                // on ActualWidth/Height: taskbar text can report 0 during layout
                // or a width above 64 on scaled/multi-monitor configurations.
                const bool nativeLanguageIndicator =
                    IsImeStatusText(value) || IsImeStatusGlyph(value) || nextLanguageText;
                const bool nativeChevronText =
                    nextChevron && frameworkName == L"InnerTextBlock";
                const bool earTrumpetText = nextEarTrumpet;
                if (nativeVolumeOrNetwork || nativeLanguageIndicator ||
                    nativeChevronText || earTrumpetText) {
                    ApplySavedTextForeground(text, mode);
                    if (mode != 0) EnsureImeForegroundObserver(text);
                    if (nativeLanguageIndicator)
                        ApplyImeAdaptiveParentForeground(text, mode);
                    ++changed;
                    if (nativeVolumeOrNetwork) {
                        Log(IsVolumeGlyph(value)
                            ? L"Native volume glyph foreground updated/restored."
                            : L"Native network glyph foreground updated/restored.");
                    } else if (nativeChevronText) {
                        Log(L"Windows tray overflow chevron AdaptiveTextBlock InnerTextBlock foreground updated/restored.");
                    } else if (nativeLanguageIndicator) {
                        std::wstringstream imeLine;
                        imeLine << L"Native IME glyph '" << value
                                << L"' (PUA=";
                        if (value.size() == 1)
                            imeLine << std::hex << static_cast<unsigned int>(value[0]) << std::dec;
                        else
                            imeLine << L"n/a";
                        imeLine << L") foreground updated/restored; class="
                                << winrt::get_class_name(framework).c_str()
                                << L" name=" << frameworkName
                                << L" size=" << glyphWidth << L"x" << glyphHeight
                                << L" languageAncestor=" << (nextLanguageText ? L"yes" : L"no");
                        Log(imeLine.str());
                    } else {
                        Log(L"EarTrumpet foreground-capable text descendant updated/restored.");
                    }
                }
            }
        }

        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) {
                ApplyNativeTrayElementsRecursive(
                    child, depth + 1, mode, nextControlCenter,
                    nextLanguageText, nextLanguageImage, nextEarTrumpet,
                    nextChevron, nextWeChat, changed);
            }
        }
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"Native tray color operation HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        Log(L"Native tray color operation raised an exception.");
    }
}

FrameworkElement FindImeDescendantByName(
    const UIElement& root, const wchar_t* targetName, int depth = 0) {
    if (!root || depth > 18) return nullptr;
    try {
        auto framework = root.try_as<FrameworkElement>();
        if (framework && framework.Name() == targetName) return framework;
        const int count = VisualTreeHelper::GetChildrenCount(root);
        for (int i = 0; i < count; ++i) {
            auto child = VisualTreeHelper::GetChild(root, i).try_as<UIElement>();
            if (!child) continue;
            auto found = FindImeDescendantByName(child, targetName, depth + 1);
            if (found) return found;
        }
    } catch (...) {}
    return nullptr;
}

void ApplyImeTextElement(const FrameworkElement& adaptiveText, int mode, int& changed) {
    if (!adaptiveText) return;
    if (auto control = adaptiveText.try_as<Control>()) {
        ApplySavedControlForeground(control, mode);
        if (mode != 0) EnsureControlForegroundObserver(control);
        ++changed;
    }
    auto inner = FindImeDescendantByName(adaptiveText, L"InnerTextBlock");
    if (auto text = inner.try_as<TextBlock>()) {
        ApplySavedTextForeground(text, mode);
        if (mode != 0) EnsureImeForegroundObserver(text);
        ++changed;
    }
}

void ApplyImeKnownWindowsLayout(
    const FrameworkElement& framework, const std::wstring& className,
    const std::wstring& name, bool inImeStack, int mode, int& changed) {
    if (name == L"LanguageInnerTextBlock") {
        ApplyImeTextElement(framework, mode, changed);
        Log(L"IME main indicator targeted by exact LanguageInnerTextBlock path.");
        return;
    }

    if (className == L"SystemTray.LanguageTextIconContent") {
        auto adaptive = FindImeDescendantByName(framework, L"LanguageInnerTextBlock");
        if (adaptive) {
            ApplyImeTextElement(adaptive, mode, changed);
            Log(L"IME main indicator targeted through LanguageTextIconContent.");
        }
        return;
    }

    // Do not require NonActivatableStack here: Windows 11 builds can host
    // the language indicator TextIconContent outside that named stack. The
    // exact ContainerGrid/Base/InnerTextBlock path plus the IME glyph whitelist
    // below keeps this target narrow and avoids recoloring unrelated tray text.
    if (className == L"SystemTray.TextIconContent") {
        auto container = FindImeDescendantByName(framework, L"ContainerGrid");
        auto base = container
            ? FindImeDescendantByName(container, L"Base")
            : FrameworkElement{ nullptr };
        auto inner = base
            ? FindImeDescendantByName(base, L"InnerTextBlock")
            : FrameworkElement{ nullptr };
        auto text = inner.try_as<TextBlock>();
        if (text) {
            const std::wstring glyph(text.Text().c_str());
            if (IsImeStatusGlyph(glyph) || IsImeStatusText(glyph)) {
                ApplyImeTextElement(base, mode, changed);
                Log(L"IME supplementary indicator targeted by ContainerGrid/Base/InnerTextBlock path.");
            }
        }
    }
}

void ApplyNativeTrayElementsRecursive(
    const UIElement& element, int depth, int mode,
    bool inControlCenter, bool inLanguageText, bool inLanguageImage,
    bool inEarTrumpet, bool inChevron, bool inWeChat, int& changed);

void ScheduleEarTrumpetDelayedRefresh() {
    if (g_nativeTrayMode == 0) return;
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!taskbar) return;
    constexpr UINT delays[] = { 60, 130, 220, 330, 470, 650, 900, 1250 };
    for (UINT i = 0; i < ARRAYSIZE(delays); ++i)
        SetTimer(taskbar, kEarTrumpetRefreshTimer + i, delays[i], EarTrumpetRefreshTimerProc);
}

void RegisterEarTrumpetLayoutObserver(const FrameworkElement& element) {
    for (auto it = g_earTrumpetLayoutObservers.begin();
         it != g_earTrumpetLayoutObservers.end();) {
        auto existing = it->element.get();
        if (!existing) {
            it = g_earTrumpetLayoutObservers.erase(it);
            continue;
        }
        if (winrt::get_abi(existing) == winrt::get_abi(element)) return;
        ++it;
    }
    const auto weak = winrt::make_weak(element);
    const auto lastTick = std::make_shared<ULONGLONG>(0);
    const auto refreshSubtree = [weak]() {
        if (g_nativeTrayMode == 0) return;
        if (auto root = weak.get()) {
            int changed = 0;
            ApplyNativeTrayElementsRecursive(
                root, 0, g_nativeTrayMode,
                false, false, false, true, false, false, changed);
        }
    };
    const auto token = element.LayoutUpdated(
        [weak, lastTick](const winrt::Windows::Foundation::IInspectable&,
                         const winrt::Windows::Foundation::IInspectable&) {
            if (g_nativeTrayMode == 0) return;
            const ULONGLONG now = GetTickCount64();
            if (now - *lastTick < 120) return;
            *lastTick = now;
            if (auto root = weak.get()) {
                int changed = 0;
                InterlockedExchange(&g_forceEarTrumpetRefresh, 1);
                ApplyNativeTrayElementsRecursive(
                    root, 0, g_nativeTrayMode,
                    false, false, false, true, false, false, changed);
                InterlockedExchange(&g_forceEarTrumpetRefresh, 0);
            }
        });
    const winrt::event_token wheelToken{};
    const auto nameChangedToken = element.RegisterPropertyChangedCallback(
        winrt::Windows::UI::Xaml::Automation::AutomationProperties::NameProperty(),
        [refreshSubtree](const DependencyObject&, const DependencyProperty&) {
            refreshSubtree();
            ScheduleEarTrumpetDelayedRefresh();
        });
    g_earTrumpetLayoutObservers.push_back(
        { weak, token, wheelToken, nameChangedToken });
}

void RegisterEarTrumpetWheelObserver(const FrameworkElement& element) {
    for (auto it = g_earTrumpetWheelObservers.begin();
         it != g_earTrumpetWheelObservers.end();) {
        auto existing = it->element.get();
        if (!existing) {
            it = g_earTrumpetWheelObservers.erase(it);
            continue;
        }
        if (winrt::get_abi(existing) == winrt::get_abi(element)) return;
        ++it;
    }
    const auto weak = winrt::make_weak(element);
    const winrt::Windows::UI::Xaml::Input::PointerEventHandler handler(
        [weak](const winrt::Windows::Foundation::IInspectable&,
               const winrt::Windows::UI::Xaml::Input::PointerRoutedEventArgs&) {
            if (g_nativeTrayMode == 0) return;
            const ULONGLONG now = GetTickCount64();
            if (now - g_lastEarTrumpetWheelTick < 45) return;
            g_lastEarTrumpetWheelTick = now;
            if (auto root = weak.get()) {
                int changed = 0;
                InterlockedExchange(&g_forceEarTrumpetRefresh, 1);
                ApplyNativeTrayElementsRecursive(
                    root, 0, g_nativeTrayMode,
                    false, false, false, true, false, false, changed);
                InterlockedExchange(&g_forceEarTrumpetRefresh, 0);
            }
            ScheduleEarTrumpetDelayedRefresh();
        });
    element.AddHandler(
        winrt::Windows::UI::Xaml::UIElement::PointerWheelChangedEvent(),
        winrt::box_value(handler), true);
    g_earTrumpetWheelObservers.push_back({ weak, handler });
}

void ApplyImeStatusRecursive(
    const UIElement& element, int depth, bool inWeChat, bool inLanguageText,
    bool inLanguageImage, int mode, int& visited, int& matched) {
    // Dedicated pass: earlier tray nodes cannot consume a shared change budget
    // and prevent the language glyph from being reached.
    if (depth > 40 || visited >= 12000) return;
    ++visited;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool nextWeChat = inWeChat;
        bool nextLanguageText = inLanguageText;
        bool nextLanguageImage = inLanguageImage;
        if (framework) {
            const auto name = framework.Name();
            const std::wstring frameworkName(name.c_str());
            const auto className = winrt::get_class_name(framework);
            const bool insideImeStack = HasNamedAncestor(framework, L"NonActivatableStack");
            if (className == L"SystemTray.LanguageTextIconContent" ||
                frameworkName == L"LanguageInnerTextBlock" ||
                (insideImeStack && className == L"SystemTray.TextIconContent"))
                nextLanguageText = true;
            if (className == L"SystemTray.LanguageImageIconContent" ||
                (insideImeStack && className == L"SystemTray.ImageIconContent"))
                nextLanguageImage = true;
            std::wstring accessibleName;
            try {
                accessibleName = winrt::Windows::UI::Xaml::Automation::
                    AutomationProperties::GetName(framework).c_str();
            } catch (...) {}
            if (ContainsInsensitive(accessibleName, L"wechat") ||
                ContainsInsensitive(frameworkName, L"wechat") ||
                accessibleName.find(L"微信") != std::wstring::npos ||
                frameworkName.find(L"微信") != std::wstring::npos) {
                nextWeChat = true;
            }
            if (!nextWeChat) {
                auto text = framework.try_as<TextBlock>();
                if (text) {
                    const std::wstring visibleText(text.Text().c_str());
                    if (nextLanguageText || IsImeStatusText(visibleText) ||
                        IsImeStatusGlyph(visibleText) ||
                        IsImeStatusText(accessibleName) ||
                        IsImeStatusGlyph(accessibleName)) {
                        ApplySavedTextForeground(text, mode);
                        if (mode != 0) EnsureImeForegroundObserver(text);
                        ApplyImeAdaptiveParentForeground(text, mode);
                        ++matched;
                        std::wstringstream line;
                        line << L"Dedicated IME pass applied TextBlock text=\"" << visibleText
                             << L"\" automationName=\"" << accessibleName
                             << L"\" mode=" << mode;
                        Log(line.str());
                    }
                }
                auto languageControl = framework.try_as<Control>();
                if (languageControl && nextLanguageText) {
                    ApplySavedControlForeground(languageControl, mode);
                    if (mode != 0) EnsureControlForegroundObserver(languageControl);
                    ++matched;
                    Log(L"Dedicated IME pass applied language Control foreground.");
                }
                auto iconElement = framework.try_as<IconElement>();
                if (iconElement && (nextLanguageText || nextLanguageImage)) {
                    ApplySavedIconForeground(iconElement, mode);
                    if (mode != 0) EnsureIconForegroundObserver(iconElement);
                    ++matched;
                    Log(L"Dedicated IME pass applied IconElement foreground.");
                }
                auto image = framework.try_as<Image>();
                if (image && (nextLanguageText || nextLanguageImage)) {
                    ApplyEarTrumpetImage(image, mode);
                    ++matched;
                    Log(L"Dedicated IME pass applied language Image source color/restore.");
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && visited < 12000; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child)
                ApplyImeStatusRecursive(child, depth + 1, nextWeChat, nextLanguageText,
                                        nextLanguageImage, mode, visited, matched);
        }
    } catch (const winrt::hresult_error& error) {
        std::wstringstream line;
        line << L"Dedicated IME traversal HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        Log(L"Dedicated IME traversal raised an exception.");
    }
}

void ApplyImeStatus(const UIElement& root, int mode) {
    int visited = 0;
    int matched = 0;
    ApplyImeStatusRecursive(root, 0, false, false, false, mode, visited, matched);
    std::wstringstream line;
    line << L"Dedicated IME pass finished: visited=" << visited
         << " matched=" << matched << " mode=" << mode;
    Log(line.str());
}

void ApplyNativeTrayElements(const UIElement& root, int mode) {
    g_nativeTrayMode = mode;
    int changed = 0;
    ApplyImeStatus(root, mode);
    ApplyNativeTrayElementsRecursive(
        root, 0, mode,
        false, false, false, false, false, false, changed);
    std::wstringstream summary;
    summary << L"Native tray targets processed/restored: " << changed
            << L" mode=" << mode;
    Log(summary.str());
}

bool ProbeTaskbar(HWND taskbarWindow, bool secondary, int mode) {
    Log(secondary ? L"----- Secondary taskbar XAML probe begin -----"
                  : L"----- Primary taskbar XAML probe begin -----");
    if (!traywhite::symbols::kAvailable) {
        Log(L"Probe refused: no build-matched symbol table was generated.");
        return false;
    }

    HMODULE module = GetModuleHandleW(L"taskbar.dll");
    if (!TaskbarPdbMatches(module)) return false;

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
        Log(L"Probe refused: one or more generated RVAs do not belong to expected PE sections.");
        return false;
    }

    size_t elementOffset = 0;
    if (!SafeReadFrameElementOffset(traywhite::symbols::kTaskbarHostFrameHeight, &elementOffset)) {
        Log(L"Probe refused before calling the private taskbar accessor.");
        return false;
    }

    void* taskBandInterface = FindTaskBandInterface(taskbarWindow, secondary, vtableRva);
    if (!taskBandInterface) return false;

    void* sharedPair[2]{};
    if (!SafeGetTaskbarHost(taskBandInterface, getterRva, sharedPair)) {
        Log(L"GetTaskbarHost call did not complete.");
        return false;
    }
    if (!sharedPair[0] || !sharedPair[1]) {
        if (sharedPair[1]) SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        Log(L"GetTaskbarHost returned an empty or invalid shared_ptr pair.");
        return false;
    }

    IUnknown* elementUnknown = nullptr;
    const auto elementAddress = static_cast<BYTE*>(sharedPair[0]) + elementOffset;
    if (!SafeReadPointer(elementAddress, reinterpret_cast<void**>(&elementUnknown)) ||
        !elementUnknown) {
        Log(L"TaskbarHost element IUnknown pointer is not readable.");
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        return false;
    }

    try {
        FrameworkElement taskbarElement{ nullptr };
        const HRESULT query = QueryInterfaceWithSeh(
            elementUnknown,
            winrt::guid_of<winrt::Windows::UI::Xaml::IFrameworkElement>(),
            winrt::put_abi(taskbarElement));
        if (FAILED(query) || !taskbarElement) {
            std::wstringstream line;
            line << L"Taskbar element QueryInterface failed: 0x" << std::hex
                 << static_cast<unsigned long>(query);
            Log(line.str());
            SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
            return false;
        }

        XamlRoot root = taskbarElement.XamlRoot();
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        sharedPair[1] = nullptr;
        if (!root) {
            Log(L"Taskbar FrameworkElement returned a null XamlRoot.");
            return false;
        }

        Log(L"XamlRoot acquired successfully; targeted clock text operation requested.");
        UIElement content = root.Content();
        if (!content) {
            Log(L"XamlRoot.Content is null.");
            return false;
        }
        int changed = 0;
        ApplyNamedClockText(content, 0, changed, mode);
        ApplyNativeTrayElements(content, mode);
        std::wstringstream summary;
        summary << L"Clock text elements changed/restored: " << changed << L" mode=" << mode;
        Log(summary.str());
    } catch (const winrt::hresult_error& error) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        std::wstringstream line;
        line << L"XAML Root acquisition failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
        return false;
    } catch (...) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        Log(L"XAML Root acquisition failed with an unexpected exception.");
        return false;
    }
    Log(secondary ? L"----- Secondary taskbar XAML probe end -----"
                  : L"----- Primary taskbar XAML probe end -----");
    return true;
}

void SignalCleanupAcknowledgement(DWORD requesterPid, HWND taskbarWindow) {
    if (!requesterPid || !taskbarWindow) return;
    wchar_t eventName[160]{};
    swprintf_s(eventName, L"Local\\TrayWhite.CleanupAck.%lu.%p",
        requesterPid, taskbarWindow);
    HANDLE acknowledgement = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (acknowledgement) {
        SetEvent(acknowledgement);
        CloseHandle(acknowledgement);
        Log(L"Cleanup acknowledgement signalled to TrayWhite controller.");
    } else {
        Log(L"Cleanup completed, but controller acknowledgement event could not be opened.");
    }
}

void CleanupAdapterCallbacks(HWND taskbarWindow) {
    InterlockedExchange(&g_adapterShuttingDown, 1);
    g_nativeTrayMode = 0;

    if (taskbarWindow && IsWindow(taskbarWindow)) {
        for (UINT i = 0; i < 8; ++i)
            KillTimer(taskbarWindow, kEarTrumpetRefreshTimer + i);
    }

    for (auto& observer : g_imeForegroundObservers) {
        if (auto element = observer.element.get()) {
            try { element.UnregisterPropertyChangedCallback(TextBlock::ForegroundProperty(), observer.token); } catch (...) {}
        }
    }
    g_imeForegroundObservers.clear();

    for (auto& observer : g_controlForegroundObservers) {
        if (auto element = observer.element.get()) {
            try { element.UnregisterPropertyChangedCallback(Control::ForegroundProperty(), observer.token); } catch (...) {}
        }
    }
    g_controlForegroundObservers.clear();

    for (auto& observer : g_iconForegroundObservers) {
        if (auto element = observer.element.get()) {
            try { element.UnregisterPropertyChangedCallback(IconElement::ForegroundProperty(), observer.token); } catch (...) {}
        }
    }
    g_iconForegroundObservers.clear();

    for (auto& observer : g_earTrumpetLayoutObservers) {
        if (auto element = observer.element.get()) {
            try { element.LayoutUpdated(observer.token); } catch (...) {}
            if (observer.wheelToken.value) {
                try { element.PointerWheelChanged(observer.wheelToken); } catch (...) {}
            }
            if (observer.nameChangedToken) {
                try {
                    element.UnregisterPropertyChangedCallback(
                        winrt::Windows::UI::Xaml::Automation::AutomationProperties::NameProperty(),
                        observer.nameChangedToken);
                } catch (...) {}
            }
        }
    }
    g_earTrumpetLayoutObservers.clear();

    for (auto& observer : g_earTrumpetWheelObservers) {
        if (auto element = observer.element.get()) {
            try {
                element.RemoveHandler(
                    winrt::Windows::UI::Xaml::UIElement::PointerWheelChangedEvent(),
                    winrt::box_value(observer.handler));
            } catch (...) {}
        }
    }
    g_earTrumpetWheelObservers.clear();

    for (auto& saved : g_savedImageSources) {
        if (auto image = saved.element.get()) {
            try {
                if (saved.sourceChangedToken)
                    image.UnregisterPropertyChangedCallback(Image::SourceProperty(), saved.sourceChangedToken);
                if (saved.imageOpenedRegistered)
                    image.ImageOpened(saved.imageOpenedToken);
            } catch (...) {}
        }
        RemoveImageTintOverlay(saved);
    }
    g_savedImageSources.clear();

    {
        std::lock_guard<std::mutex> lock(g_savedForegroundsMutex);
        for (auto& saved : g_savedForegrounds)
            if (auto element = saved.element.get()) {
                RestoreLocalPropertyValue(
                    element, TextBlock::ForegroundProperty(), saved.originalLocalValue);
            }
        g_savedForegrounds.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_savedControlForegroundsMutex);
        for (auto& saved : g_savedControlForegrounds)
            if (auto element = saved.element.get()) {
                RestoreLocalPropertyValue(
                    element, Control::ForegroundProperty(), saved.originalLocalValue);
            }
        g_savedControlForegrounds.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_savedIconForegroundsMutex);
        for (auto& saved : g_savedIconForegrounds)
            if (auto element = saved.element.get()) {
                RestoreLocalPropertyValue(
                    element, IconElement::ForegroundProperty(), saved.originalLocalValue);
            }
        g_savedIconForegrounds.clear();
    }

    Log(L"Cleanup command completed: XAML callbacks removed and original tray properties restored.");
    MaybeReleaseModulePin();
}

VOID CALLBACK EarTrumpetRefreshTimerProc(
    HWND hwnd, UINT, UINT_PTR timerId, DWORD) {
    KillTimer(hwnd, timerId);
    if (g_nativeTrayMode == 0 || !IsWindow(hwnd)) return;
    wchar_t className[128]{};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    const bool secondary = wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
    if (wcscmp(className, L"Shell_TrayWnd") != 0 && !secondary) return;
    const bool forceRefresh =
        timerId == kEarTrumpetRefreshTimer ||
        timerId == kEarTrumpetRefreshTimer + 3 ||
        timerId == kEarTrumpetRefreshTimer + 6 ||
        timerId == kEarTrumpetRefreshTimer + 7;
    if (forceRefresh) InterlockedExchange(&g_forceEarTrumpetRefresh, 1);
    Log(L"EarTrumpet wheel debounce refresh fired; rechecking and refreshing the current taskbar image source.");
    ProbeTaskbar(hwnd, secondary, g_nativeTrayMode);
    if (forceRefresh) InterlockedExchange(&g_forceEarTrumpetRefresh, 0);
}

} // namespace

extern "C" __declspec(dllexport) LRESULT CALLBACK TrayWhiteExplorerHook(
    int code, WPARAM wParam, LPARAM lParam) {
    // Keep a temporary module reference only while callbacks or async image
    // renders may still be executing. Cleanup removes every delegate first,
    // then a deferred worker releases this reference after the hook unwinds.
    if (!InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile*>(&g_pinnedModule), nullptr, nullptr)) {
        HMODULE pinnedModule = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&TrayWhiteExplorerHook),
                &pinnedModule)) {
            const auto previous = InterlockedCompareExchangePointer(
                reinterpret_cast<PVOID volatile*>(&g_pinnedModule), pinnedModule, nullptr);
            if (previous) FreeLibrary(pinnedModule);
        }
    }
    if (code >= 0 && lParam) {
        const auto* call = reinterpret_cast<const CWPSTRUCT*>(lParam);
        static const UINT probeMessage = RegisterWindowMessageW(kProbeMessageName);
        static const UINT cleanupMessage = RegisterWindowMessageW(kCleanupMessageName);
        if ((probeMessage && call->message == probeMessage) ||
            (cleanupMessage && call->message == cleanupMessage)) {
            DWORD processId = 0;
            GetWindowThreadProcessId(call->hwnd, &processId);
            if (processId == GetCurrentProcessId()) {
                wchar_t className[128]{};
                GetClassNameW(call->hwnd, className, ARRAYSIZE(className));
                const bool secondary = wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
                if (cleanupMessage && call->message == cleanupMessage) {
                    Log(L"Exit restore pass: reapplying original taskbar properties before adapter teardown.");
                    ProbeTaskbar(call->hwnd, secondary, 0);
                    CleanupAdapterCallbacks(call->hwnd);
                    SignalCleanupAcknowledgement(
                        static_cast<DWORD>(call->wParam), call->hwnd);
                } else {
                    const int requestedMode = static_cast<int>(call->wParam);
                    const bool probeCompleted =
                        ProbeTaskbar(call->hwnd, secondary, requestedMode);
                    if (requestedMode == 0 && probeCompleted) {
                        SignalCleanupAcknowledgement(
                            static_cast<DWORD>(call->lParam), call->hwnd);
                    } else if (requestedMode == 0) {
                        Log(L"Standalone restore did not complete XAML traversal; no success acknowledgement sent.");
                    }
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
