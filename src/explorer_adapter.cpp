#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <unknwn.h>
#include <winver.h>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <string>
#include <cmath>
#include <utility>

#include <sstream>
#include <vector>
#include <map>
#include <mutex>
#include <limits>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <winrt/base.h>

struct __declspec(uuid("905a0fef-bc53-11df-8c49-001e4fc686da")) IBufferByteAccess : ::IUnknown {
    virtual HRESULT __stdcall Buffer(uint8_t** value) = 0;
};
#include "taskbar_symbols.generated.h"

using winrt::Windows::UI::Xaml::FrameworkElement;
using winrt::Windows::UI::Xaml::Controls::Control;
using winrt::Windows::UI::Xaml::Controls::TextBlock;
using winrt::Windows::UI::Xaml::Media::Brush;
using winrt::Windows::UI::Xaml::Media::SolidColorBrush;
using winrt::Windows::UI::Xaml::Media::Animation::ColorAnimation;
using winrt::Windows::UI::Xaml::Media::Animation::Storyboard;
using winrt::Windows::UI::Xaml::Media::Animation::CubicEase;
using winrt::Windows::UI::Xaml::Media::Animation::EasingMode;
using winrt::Windows::UI::Xaml::UIElement;
using winrt::Windows::UI::Xaml::XamlRoot;
using winrt::Windows::UI::Xaml::Media::VisualTreeHelper;
using winrt::Windows::UI::Xaml::Media::ImageSource;
using winrt::Windows::UI::Xaml::Controls::Image;
using winrt::Windows::UI::Xaml::Shapes::Shape;
using winrt::Windows::UI::Xaml::Media::Imaging::RenderTargetBitmap;
using winrt::Windows::UI::Xaml::Media::Imaging::WriteableBitmap;
using winrt::Windows::Storage::Streams::DataReader;

namespace {
constexpr wchar_t kProbeMessageName[] = L"TrayWhite.ExplorerAdapter.ColorCommand.v2";

struct SavedForeground { winrt::weak_ref<TextBlock> element; Brush original{ nullptr }; };
struct SavedControlForeground { winrt::weak_ref<Control> element; Brush original{ nullptr }; };
struct ActiveForegroundAnimation { winrt::weak_ref<TextBlock> element; Storyboard storyboard{ nullptr }; };
std::vector<SavedForeground> g_savedForegrounds;

std::vector<ActiveForegroundAnimation> g_activeForegroundAnimations;
SolidColorBrush g_synchronizedForegroundBrush{ nullptr };
winrt::Windows::UI::Color g_synchronizedForegroundTarget{};
bool g_hasSynchronizedForegroundTarget = false;
volatile LONG g_lastRequestedMode = 2;
// Cache clock TextBlocks per taskbar HWND: primary and secondary taskbars can
// belong to different XamlRoots. Weak references avoid retaining stale UI.
std::map<HWND, std::vector<winrt::weak_ref<TextBlock>>> g_clockTextElements;
std::mutex g_clockTextElementsMutex;
std::map<HWND, std::vector<winrt::weak_ref<TextBlock>>> g_trayGlyphElements;
std::mutex g_trayGlyphElementsMutex;
std::mutex g_savedForegroundsMutex;
constexpr wchar_t kLogFolderName[] = L"TrayWhite";
constexpr wchar_t kLogFileName[] = L"traywhite.log";

std::wstring LogPath() {
    PWSTR downloads = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_CREATE, nullptr, &downloads)) && downloads) {
        std::wstring path = downloads; CoTaskMemFree(downloads); path += L"\\"; path += kLogFileName; return path;
    }
    wchar_t localAppData[MAX_PATH]{}; const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, ARRAYSIZE(localAppData));
    if (length == 0 || length >= ARRAYSIZE(localAppData)) return L"";
    std::wstring folder = localAppData; folder += L"\\"; folder += kLogFolderName; CreateDirectoryW(folder.c_str(), nullptr);
    return folder + L"\\" + kLogFileName;
}
void Log(const std::wstring& message) {
    const std::wstring path = LogPath(); if (path.empty()) return;
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME now{}; GetLocalTime(&now); wchar_t line[2048]{};
    swprintf_s(line, L"[ExplorerAdapter %04u-%02u-%02u %02u:%02u:%02u] %s\r\n", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, message.c_str());
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (bytes > 1) { std::vector<char> utf8(static_cast<size_t>(bytes)); WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), bytes, nullptr, nullptr); DWORD written = 0; WriteFile(file, utf8.data(), static_cast<DWORD>(bytes - 1), &written, nullptr); }
    CloseHandle(file);
}

struct TrayIconTargetRects {
    DWORD magic = 0x54575231;
    DWORD flags = 0;
    RECT earTrumpet{};
    RECT weChat{};
    RECT overflowChevron{};
};
constexpr wchar_t kTrayIconTargetsMappingName[] = L"Local\\TrayWhite.IconTargets.v1";

TrayIconTargetRects ReadTrayIconTargetRects() {
    TrayIconTargetRects result{};
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kTrayIconTargetsMappingName);
    if (!mapping) return result;
    const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(result));
    if (view) {
        memcpy(&result, view, sizeof(result));
        UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
    if (result.magic != 0x54575231) return TrayIconTargetRects{};
    return result;
}

// UIA exposes the full tray-button hit target (typically 32x48 px), while
// the XAML Image is only the centered glyph (typically 16x16 px). Comparing
// all four edges made a valid icon impossible to match. Associate by the
// image center falling inside the UIA button rectangle instead.
bool ImageCenterInsideTarget(const RECT& image, const RECT& target) {
    if (image.right <= image.left || image.bottom <= image.top ||
        target.right <= target.left || target.bottom <= target.top) return false;
    const LONG centerX = image.left + (image.right - image.left) / 2;
    const LONG centerY = image.top + (image.bottom - image.top) / 2;
    return centerX >= target.left && centerX < target.right &&
           centerY >= target.top && centerY < target.bottom;
}

struct TargetImageState {
    winrt::weak_ref<Image> image;
    ImageSource original{ nullptr };
    WriteableBitmap bitmap{ nullptr };
    std::vector<uint8_t> alpha;
    std::vector<uint8_t> accentMask;
    int desiredMode = 0;
    bool pending = false;
    int64_t sourceChangedToken = 0;
};
std::map<std::pair<HWND, int>, TargetImageState> g_targetImageStates;
std::mutex g_targetImageStatesMutex;

struct TargetIconState {
    winrt::weak_ref<FrameworkElement> element;
    Brush original{ nullptr };
    int propertyKind = 0; // 1 = Shape.Fill, 2 = Foreground.
};
std::map<HWND, TargetIconState> g_overflowIconStates;
std::mutex g_overflowIconStatesMutex;

void WriteTintedPixels(const WriteableBitmap& bitmap,
                       const std::vector<uint8_t>& alpha, int mode,
                       const std::vector<uint8_t>& accentMask = {}) {
    if (!bitmap || alpha.empty()) return;
    auto pixelBuffer = bitmap.PixelBuffer();
    auto access = pixelBuffer.as<IBufferByteAccess>();
    uint8_t* destination = nullptr;
    winrt::check_hresult(access->Buffer(&destination));
    if (!destination) return;
    const bool white = mode == 1;
    const bool twoTone = accentMask.size() == alpha.size();
    for (size_t i = 0; i < alpha.size(); ++i) {
        const bool pixelWhite = twoTone ? (accentMask[i] ? white : !white) : white;
        const uint8_t value = pixelWhite ? alpha[i] : 0;
        destination[i * 4 + 0] = value;
        destination[i * 4 + 1] = value;
        destination[i * 4 + 2] = value;
        destination[i * 4 + 3] = alpha[i];
    }
    // Publish direct PixelBuffer writes to the XAML compositor.
    bitmap.Invalidate();
}

bool IsSameImage(const winrt::weak_ref<Image>& weak, const Image& image) {
    auto current = weak.get();
    return current && winrt::get_abi(current) == winrt::get_abi(image);
}

// Async WinRT continuations can outlive the WH_CALLWNDPROC hook. Pin this
// small adapter in Explorer once image processing starts so an app exit cannot
// unload code that an outstanding coroutine still needs.
bool EnsureAdapterModulePinned() {
    static const bool pinned = [] {
        HMODULE module = nullptr;
        return GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&EnsureAdapterModulePinned), &module) != FALSE;
    }();
    return pinned;
}

winrt::fire_and_forget BuildTintedTrayImageAsync(
    HWND taskbarWindow, int targetKind, winrt::weak_ref<Image> weakImage,
    ImageSource originalSource) {
    auto image = weakImage.get();
    if (!image) co_return;
    try {
        RenderTargetBitmap rendered;
        co_await rendered.RenderAsync(image);
        auto pixelsBuffer = co_await rendered.GetPixelsAsync();

        // The owning tray application may refresh its HICON while the async
        // render is in flight. Never replace a newer source with a stale frame.
        const auto liveSource = image.Source();
        if (liveSource &&
            winrt::get_unknown(liveSource) != winrt::get_unknown(originalSource)) {
            // A newer coroutine may already have published our own tinted
            // bitmap. Do not mistake that adapter-owned source for an app
            // refresh; doing so creates an endless render/recolor cycle.
            {
                std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
                const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
                if (found != g_targetImageStates.end() &&
                    IsSameImage(found->second.image, image) &&
                    found->second.bitmap &&
                    winrt::get_unknown(liveSource) == winrt::get_unknown(found->second.bitmap)) {
                    found->second.pending = false;
                    co_return;
                }
            }
            ImageSource refreshedSource{ nullptr };
            bool restart = false;
            {
                std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
                const auto key = std::make_pair(taskbarWindow, targetKind);
                auto found = g_targetImageStates.find(key);
                if (found != g_targetImageStates.end() &&
                    IsSameImage(found->second.image, image)) {
                    refreshedSource = liveSource;
                    found->second.original = refreshedSource;
                    found->second.bitmap = nullptr;
                    found->second.alpha.clear();
                    found->second.accentMask.clear();
                    if (found->second.desiredMode == 0) {
                        found->second.pending = false;
                    } else {
                        const bool callbackAlreadyRestarted = found->second.pending;
                        if (!callbackAlreadyRestarted) {
                            found->second.pending = true;
                            restart = true;
                        }
                    }
                }
            }
            if (restart)
                BuildTintedTrayImageAsync(taskbarWindow, targetKind, weakImage, refreshedSource);
            co_return;
        }

        const uint32_t width = rendered.PixelWidth();
        const uint32_t height = rendered.PixelHeight();
        {
            std::wstringstream line;
            line << L"Tray image render completed; kind=" << targetKind
                 << L" size=" << width << L"x" << height
                 << L" bufferBytes=" << pixelsBuffer.Length();
            Log(line.str());
        }
        const size_t pixelBytes = static_cast<size_t>(width) * height * 4;
        if (width == 0 || height == 0 || pixelsBuffer.Length() < pixelBytes) {
            throw winrt::hresult_error(E_FAIL, L"Rendered tray image returned an empty pixel buffer.");
        }

        std::vector<uint8_t> bgra(pixelBytes);
        auto reader = DataReader::FromBuffer(pixelsBuffer);
        reader.ReadBytes(bgra);
        std::vector<uint8_t> alpha;
        std::vector<uint8_t> accentMask;
        alpha.reserve(static_cast<size_t>(width) * height);
        if (targetKind == 2) accentMask.reserve(static_cast<size_t>(width) * height);
        size_t greenPixels = 0, neutralPixels = 0;
        for (size_t i = 0; i < pixelBytes; i += 4) {
            alpha.push_back(bgra[i + 3]);
            if (targetKind == 2) {
                const int blue = bgra[i], green = bgra[i + 1], red = bgra[i + 2];
                const bool greenDisc = bgra[i + 3] > 8 && green > red + 22 && green > blue + 14;
                accentMask.push_back(greenDisc ? 1 : 0);
                if (greenDisc) ++greenPixels;
                else if (bgra[i + 3] > 8) ++neutralPixels;
            }
        }
        if (targetKind == 2 && (greenPixels < 3 || neutralPixels < 2)) accentMask.clear();

        WriteableBitmap tinted(static_cast<int32_t>(width), static_cast<int32_t>(height));
        int desiredMode = 0;
        {
            std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
            const auto key = std::make_pair(taskbarWindow, targetKind);
            auto found = g_targetImageStates.find(key);
            if (found == g_targetImageStates.end() ||
                !IsSameImage(found->second.image, image)) co_return;
            desiredMode = found->second.desiredMode;
            if (desiredMode == 0) {
                found->second.pending = false;
                co_return;
            }
        }

        WriteTintedPixels(tinted, alpha, desiredMode, accentMask);
        {
            std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
            const auto key = std::make_pair(taskbarWindow, targetKind);
            auto found = g_targetImageStates.find(key);
            if (found == g_targetImageStates.end() ||
                !IsSameImage(found->second.image, image)) co_return;
            found->second.original = originalSource;
            found->second.bitmap = tinted;
            found->second.alpha = std::move(alpha);
            found->second.accentMask = std::move(accentMask);
            found->second.pending = false;
        }
        image.Source(tinted);
        Log(targetKind == 1
            ? L"EarTrumpet tray image source replaced with tinted WriteableBitmap."
            : L"WeChat input tray image source replaced with tinted WriteableBitmap.");
    } catch (const winrt::hresult_error& error) {
        {
            std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
            const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
            if (found != g_targetImageStates.end() &&
                IsSameImage(found->second.image, image)) found->second.pending = false;
        }
        std::wstringstream line;
        line << L"Tray image recoloring failed; kind=" << targetKind
             << L" HRESULT=0x" << std::hex << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
        const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
        if (found != g_targetImageStates.end() &&
            IsSameImage(found->second.image, image)) found->second.pending = false;
        Log(L"Tray image recoloring failed with an unexpected exception.");
    }
}

void ApplyTargetTrayImage(HWND taskbarWindow, int targetKind,
                          const winrt::weak_ref<Image>& candidate, int mode) {
    auto image = candidate.get();
    if (!image) {
        Log(targetKind == 1
            ? L"EarTrumpet recolor skipped: no matched XAML Image candidate."
            : L"WeChat recolor skipped: no matched XAML Image candidate.");
        return;
    }
    {
        std::wstringstream line;
        line << L"Applying tray image recolor; kind=" << targetKind
             << L" mode=" << mode << L" sourceType="
             << winrt::get_class_name(image.Source()).c_str();
        Log(line.str());
    }

    Image oldImage{ nullptr };
    ImageSource oldOriginal{ nullptr };
    ImageSource original{ nullptr };
    WriteableBitmap cachedBitmap{ nullptr };
    std::vector<uint8_t> cachedAlpha;
    std::vector<uint8_t> cachedAccentMask;
    bool startBuild = false;
    bool restoreOnly = false;
    {
        std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
        const auto key = std::make_pair(taskbarWindow, targetKind);
        auto found = g_targetImageStates.find(key);
        if (found != g_targetImageStates.end() &&
            !IsSameImage(found->second.image, image)) {
            oldImage = found->second.image.get();
            oldOriginal = found->second.original;
            g_targetImageStates.erase(found);
            found = g_targetImageStates.end();
        }

        if (found != g_targetImageStates.end() && found->second.bitmap) {
            const auto currentSource = image.Source();
            if (currentSource &&
                winrt::get_unknown(currentSource) != winrt::get_unknown(found->second.bitmap) &&
                (!found->second.original ||
                 winrt::get_unknown(currentSource) != winrt::get_unknown(found->second.original))) {
                // The owning tray app replaced its HICON/image source. Treat
                // that new source as the new original before rebuilding tint.
                found->second.original = currentSource;
                found->second.bitmap = nullptr;
                found->second.alpha.clear();
                    found->second.accentMask.clear();
                found->second.pending = false;
            }
        }

        if (mode == 0) {
            if (found != g_targetImageStates.end()) {
                found->second.desiredMode = 0;
                oldImage = found->second.image.get();
                oldOriginal = found->second.original;
                restoreOnly = true;
            }
        } else if (found != g_targetImageStates.end()) {
            found->second.desiredMode = mode;
            if (found->second.bitmap) {
                cachedBitmap = found->second.bitmap;
                cachedAlpha = found->second.alpha;
                cachedAccentMask = found->second.accentMask;
            } else if (!found->second.pending) {
                found->second.pending = true;
                original = found->second.original;
                startBuild = true;
            }
        } else {
            TargetImageState state;
            state.image = candidate;
            state.original = image.Source();
            state.desiredMode = mode;
            state.pending = true;
            original = state.original;
            g_targetImageStates.emplace(key, std::move(state));
            startBuild = true;
        }
    }

    // Observe Image.Source directly: tray apps can replace their bitmap at runtime.
    bool registerSourceCallback = false;
    {
        std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
        const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
        registerSourceCallback = found != g_targetImageStates.end() &&
            IsSameImage(found->second.image, image) && found->second.sourceChangedToken == 0;
    }
    if (registerSourceCallback) {
        const auto token = image.RegisterPropertyChangedCallback(Image::SourceProperty(),
            [taskbarWindow, targetKind, candidate](
                const winrt::Windows::UI::Xaml::DependencyObject&,
                const winrt::Windows::UI::Xaml::DependencyProperty&) {
                auto liveImage = candidate.get();
                if (!liveImage) return;
                int desiredMode = 0;
                {
                    std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
                    const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
                    if (found == g_targetImageStates.end() || !IsSameImage(found->second.image, liveImage)) return;
                    const auto source = liveImage.Source();
                    if ((source && found->second.original &&
                         winrt::get_unknown(source) == winrt::get_unknown(found->second.original)) ||
                        (source && found->second.bitmap &&
                         winrt::get_unknown(source) == winrt::get_unknown(found->second.bitmap))) return;
                    found->second.original = source;
                    found->second.bitmap = nullptr;
                    found->second.alpha.clear();
                    found->second.accentMask.clear();
                    found->second.pending = false;
                    desiredMode = found->second.desiredMode;
                }
                if (desiredMode != 0)
                    ApplyTargetTrayImage(taskbarWindow, targetKind, candidate, desiredMode);
            });
        std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
        const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
        if (found != g_targetImageStates.end() && IsSameImage(found->second.image, image))
            found->second.sourceChangedToken = token;
    }

    if (oldImage && oldOriginal) {
        try { oldImage.Source(oldOriginal); } catch (...) {}
    }
    if (restoreOnly || mode == 0) return;

    if (cachedBitmap) {
        // Update the cached pixel buffer in place. Reassigning Image.Source on
        // every probe raises SourceProperty callbacks and can make the tray
        // repeatedly invalidate/rebuild the same icon while its flyout opens.
        WriteTintedPixels(cachedBitmap, cachedAlpha, mode, cachedAccentMask);
        const auto liveSource = image.Source();
        if (!liveSource ||
            winrt::get_unknown(liveSource) != winrt::get_unknown(cachedBitmap)) {
            image.Source(cachedBitmap);
        }
    } else if (startBuild) {
        Log(targetKind == 1
            ? L"EarTrumpet image tint render queued."
            : L"WeChat image tint render queued.");
        if (EnsureAdapterModulePinned()) {
            BuildTintedTrayImageAsync(taskbarWindow, targetKind, candidate, original);
        } else {
            {
                std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
                const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, targetKind));
                if (found != g_targetImageStates.end()) found->second.pending = false;
            }
            Log(L"Tray image recoloring skipped because the Explorer adapter could not be pinned safely.");
        }
    }
}

int GetOverflowColorPropertyKind(const FrameworkElement& element) {
    if (element.try_as<Shape>()) return 1;
    if (element.try_as<winrt::Windows::UI::Xaml::Controls::IconElement>() ||
        element.try_as<TextBlock>() || element.try_as<Control>()) return 2;
    return 0;
}

Brush GetOverflowElementBrush(const FrameworkElement& element, int propertyKind) {
    if (propertyKind == 1) return element.as<Shape>().Fill();
    if (propertyKind == 2) {
        if (auto icon = element.try_as<winrt::Windows::UI::Xaml::Controls::IconElement>()) return icon.Foreground();
        if (auto text = element.try_as<TextBlock>()) return text.Foreground();
        if (auto control = element.try_as<Control>()) return control.Foreground();
    }
    return nullptr;
}

void SetOverflowElementBrush(const FrameworkElement& element, int propertyKind, const Brush& brush) {
    if (propertyKind == 1) element.as<Shape>().Fill(brush);
    else if (propertyKind == 2) {
        if (auto icon = element.try_as<winrt::Windows::UI::Xaml::Controls::IconElement>()) icon.Foreground(brush);
        else if (auto text = element.try_as<TextBlock>()) text.Foreground(brush);
        else if (auto control = element.try_as<Control>()) control.Foreground(brush);
    }
}

void ApplyTargetOverflowIcon(HWND taskbarWindow,
    const winrt::weak_ref<FrameworkElement>& candidate, int mode) {
    auto element = candidate.get();
    if (!element) return;
    std::lock_guard<std::mutex> lock(g_overflowIconStatesMutex);
    auto found = g_overflowIconStates.find(taskbarWindow);
    if (found != g_overflowIconStates.end()) {
        auto previous = found->second.element.get();
        if (!previous || winrt::get_abi(previous) != winrt::get_abi(element)) {
            if (previous && found->second.original)
                SetOverflowElementBrush(previous, found->second.propertyKind, found->second.original);
            g_overflowIconStates.erase(found);
            found = g_overflowIconStates.end();
        }
    }
    if (mode == 0) {
        if (found != g_overflowIconStates.end()) {
            if (found->second.original)
                SetOverflowElementBrush(element, found->second.propertyKind, found->second.original);
            g_overflowIconStates.erase(found);
            Log(L"Hidden-icons chevron original brush restored.");
        }
        return;
    }
    if (found == g_overflowIconStates.end()) {
        const int propertyKind = GetOverflowColorPropertyKind(element);
        if (propertyKind == 0) return;
        TargetIconState state;
        state.element = candidate;
        state.propertyKind = propertyKind;
        state.original = GetOverflowElementBrush(element, propertyKind);
        found = g_overflowIconStates.emplace(taskbarWindow, std::move(state)).first;
    }
    const auto color = mode == 1
        ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
        : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
    const bool sharedTargetMatches = g_hasSynchronizedForegroundTarget &&
        g_synchronizedForegroundTarget.A == color.A &&
        g_synchronizedForegroundTarget.R == color.R &&
        g_synchronizedForegroundTarget.G == color.G &&
        g_synchronizedForegroundTarget.B == color.B;
    const Brush targetBrush = sharedTargetMatches && g_synchronizedForegroundBrush
        ? g_synchronizedForegroundBrush : Brush{ SolidColorBrush(color) };
    SetOverflowElementBrush(element, found->second.propertyKind, targetBrush);
    Log(mode == 1 ? L"Hidden-icons chevron Fill/Foreground set to white."
                  : L"Hidden-icons chevron Fill/Foreground set to black.");
}

bool ApplyCachedTargetTrayImages(HWND taskbarWindow, int mode, DWORD targetFlags) {
    bool allFound = true;
    for (int kind = 1; kind <= 2; ++kind) {
        const DWORD flag = kind == 1 ? 1u : 2u;
        // On shutdown restore every image we have touched, even if UIA no
        // longer exposes its tray button name.
        if (mode != 0 && (targetFlags & flag) == 0) continue;
        winrt::weak_ref<Image> cached;
        {
            std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
            const auto key = std::make_pair(taskbarWindow, kind);
            const auto found = g_targetImageStates.find(key);
            if (found != g_targetImageStates.end()) {
                cached = found->second.image;
                if (!cached.get()) g_targetImageStates.erase(found);
            }
        }
        if (!cached.get()) {
            if (mode != 0 && (targetFlags & flag)) allFound = false;
            continue;
        }
        ApplyTargetTrayImage(taskbarWindow, kind, cached, mode);
        if (mode != 0) {
            std::lock_guard<std::mutex> lock(g_targetImageStatesMutex);
            const auto found = g_targetImageStates.find(std::make_pair(taskbarWindow, kind));
            if (found == g_targetImageStates.end() || found->second.pending ||
                !found->second.bitmap) allFound = false;
        }
    }
    return allFound;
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

void StopForegroundAnimation(const TextBlock&) {
    // Clock text and AdaptiveTextBlocks share one brush and one animation clock.
    for (auto& active : g_activeForegroundAnimations) {
        try { active.storyboard.Stop(); } catch (...) {}
    }
    g_activeForegroundAnimations.clear();
    g_hasSynchronizedForegroundTarget = false;
}

void AnimateForegroundColor(const TextBlock& text, const winrt::Windows::UI::Color& targetColor) {
    const bool sameTarget = g_hasSynchronizedForegroundTarget &&
        g_synchronizedForegroundTarget.A == targetColor.A &&
        g_synchronizedForegroundTarget.R == targetColor.R &&
        g_synchronizedForegroundTarget.G == targetColor.G &&
        g_synchronizedForegroundTarget.B == targetColor.B;
    if (sameTarget && g_synchronizedForegroundBrush) {
        auto current = text.Foreground();
        if (!current || winrt::get_abi(current) != winrt::get_abi(g_synchronizedForegroundBrush))
            text.Foreground(g_synchronizedForegroundBrush);
        return;
    }
    auto currentBrush = text.Foreground().try_as<SolidColorBrush>();
    const auto startColor = g_synchronizedForegroundBrush
        ? g_synchronizedForegroundBrush.Color()
        : (currentBrush ? currentBrush.Color() : targetColor);
    const bool alreadyCorrect = startColor.A == targetColor.A &&
        startColor.R == targetColor.R && startColor.G == targetColor.G &&
        startColor.B == targetColor.B;
    StopForegroundAnimation(text);
    g_synchronizedForegroundBrush = SolidColorBrush(startColor);
    g_synchronizedForegroundTarget = targetColor;
    g_hasSynchronizedForegroundTarget = true;
    text.Foreground(g_synchronizedForegroundBrush);
    if (alreadyCorrect) return;
    ColorAnimation animation;
    animation.To(targetColor);
    animation.Duration(winrt::Windows::UI::Xaml::Duration{
        winrt::Windows::Foundation::TimeSpan{ 800000 } }); // one shared 80 ms transition
    CubicEase easing;
    easing.EasingMode(EasingMode::EaseInOut);
    animation.EasingFunction(easing);
    Storyboard storyboard;
    storyboard.Children().Append(animation);
    Storyboard::SetTarget(animation, g_synchronizedForegroundBrush);
    Storyboard::SetTargetProperty(animation, L"Color");
    storyboard.Begin();
    g_activeForegroundAnimations.push_back({ winrt::make_weak(text), storyboard });
}

void ApplyNamedClockText(const UIElement& element, int depth, int& changed, int mode,
                         std::vector<winrt::weak_ref<TextBlock>>& clockCache) {
    if (depth > 28 || changed >= 32) return;
    try {
        auto framework = element.try_as<FrameworkElement>();
        if (framework) {
            const auto name = framework.Name();
            if (name == L"TimeInnerTextBlock" || name == L"DateInnerTextBlock") {
                auto text = framework.try_as<TextBlock>();
                if (text) {
                    std::lock_guard<std::mutex> savedLock(g_savedForegroundsMutex);
                    if (mode != 0) {
                        bool alreadyCached = false;
                        for (const auto& cached : clockCache) {
                            auto existing = cached.get();
                            if (existing && winrt::get_abi(existing) == winrt::get_abi(text)) {
                                alreadyCached = true;
                                break;
                            }
                        }
                        if (!alreadyCached) clockCache.push_back(winrt::make_weak(text));
                    }
                    if (mode == 0) {
                        StopForegroundAnimation(text);
                        for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
                            auto savedElement = it->element.get();
                            if (!savedElement) {
                                it = g_savedForegrounds.erase(it);
                                continue;
                            }
                            if (winrt::get_abi(savedElement) == winrt::get_abi(text)) {
                                savedElement.Foreground(it->original);
                                it = g_savedForegrounds.erase(it);
                                ++changed;
                            } else ++it;
                        }
                    } else {
                        if (!HasSavedForeground(text))
                            g_savedForegrounds.push_back({ winrt::make_weak(text), text.Foreground() });
                        const winrt::Windows::UI::Color color = mode == 1
                            ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                            : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
                        AnimateForegroundColor(text, color);
                        ++changed;
                    }
                }
            }
        }
        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && changed < 32; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) ApplyNamedClockText(child, depth + 1, changed, mode, clockCache);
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
bool ApplyCachedClockText(HWND taskbarWindow, int mode, int& changed) {
    std::vector<winrt::weak_ref<TextBlock>> cachedElements;
    {
        std::lock_guard<std::mutex> cacheLock(g_clockTextElementsMutex);
        const auto found = g_clockTextElements.find(taskbarWindow);
        if (found == g_clockTextElements.end() || found->second.size() != 2)
            return false;
        cachedElements = found->second;
    }

    std::vector<TextBlock> elements;
    elements.reserve(cachedElements.size());
    for (const auto& cached : cachedElements) {
        auto element = cached.get();
        if (!element) {
            std::lock_guard<std::mutex> cacheLock(g_clockTextElementsMutex);
            g_clockTextElements.erase(taskbarWindow);
            return false;
        }
        elements.push_back(element);
    }

    std::lock_guard<std::mutex> savedLock(g_savedForegroundsMutex);
    for (const auto& text : elements) {
        if (mode == 0) {
            StopForegroundAnimation(text);
            for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
                auto savedElement = it->element.get();
                if (!savedElement) {
                    it = g_savedForegrounds.erase(it);
                    continue;
                }
                if (winrt::get_abi(savedElement) == winrt::get_abi(text)) {
                    savedElement.Foreground(it->original);
                    it = g_savedForegrounds.erase(it);
                    ++changed;
                } else {
                    ++it;
                }
            }
        } else {
            if (!HasSavedForeground(text))
                g_savedForegrounds.push_back({ winrt::make_weak(text), text.Foreground() });
            const winrt::Windows::UI::Color color = mode == 1
                ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
            AnimateForegroundColor(text, color);
            ++changed;
        }
    }
    if (mode == 0) {
        std::lock_guard<std::mutex> cacheLock(g_clockTextElementsMutex);
        g_clockTextElements.erase(taskbarWindow);
    }
    return true;
}

// Collect the actual glyph TextBlocks, not their parent ContentControl.
// Windows uses AdaptiveTextBlock for monochrome system-tray glyphs. Applying
// the same color animation as the clock keeps both transitions in lockstep.
std::wstring DescribeElementPath(UIElement element) {
    std::wstring path;
    for (int depth = 0; element && depth < 8; ++depth) {
        auto framework = element.try_as<FrameworkElement>();
        const auto className = winrt::get_class_name(element);
        if (!path.empty()) path = L" <- " + path;
        path = className + (framework && !framework.Name().empty()
            ? L"[" + std::wstring(framework.Name()) + L"]" : L"") + path;
        element = VisualTreeHelper::GetParent(element).try_as<UIElement>();
    }
    return path;
}

void CollectTaskbarGlyphs(const UIElement& element, const UIElement& rootContent,
                          HWND taskbarWindow, int depth, bool insideSystemGlyphArea,
                          std::vector<winrt::weak_ref<TextBlock>>& glyphs,
                          int& imageCandidatesLogged, int& nodesVisited,
                          const TrayIconTargetRects& targetRects,
                          winrt::weak_ref<Image>& earTrumpetCandidate,
                          winrt::weak_ref<Image>& weChatCandidate,
                          winrt::weak_ref<FrameworkElement>& overflowCandidate,
                          double& earTrumpetBestDistance,
                          double& weChatBestDistance,
                          double& overflowBestDistance) {
    // Bound traversal independently from the number of native text glyphs.
    // Otherwise 24 early AdaptiveTextBlocks can hide later third-party Images.
    if (depth > 28 || nodesVisited >= 4096) return;
    ++nodesVisited;
    try {
        auto framework = element.try_as<FrameworkElement>();
        bool include = insideSystemGlyphArea;
        if (framework) {
            const auto name = framework.Name();
            const auto className = winrt::get_class_name(framework);
            if (name == L"MainStack" || name == L"ControlCenterButton" ||
                name == L"InputIndicator" || name == L"InputIndicatorButton")
                include = true;

            // Native notification-area glyphs can be hosted outside the
            // legacy MainStack/InputIndicator branches on newer Windows builds.
            // Match the explicit SystemTray glyph class anywhere in this taskbar
            // XamlRoot; do not gate discovery on parent names that vary by build.
            if (className == L"SystemTray.AdaptiveTextBlock") {
                auto text = framework.try_as<TextBlock>();
                if (text) {
                    if (glyphs.size() < 24) glyphs.push_back(winrt::make_weak(text));
                    std::wstringstream diagnostic;
                    diagnostic << L"Adaptive glyph candidate: name=\"" << name.c_str()
                               << L"\" text=\"" << OneLineText(text.Text().c_str())
                               << L"\" width=" << framework.ActualWidth()
                               << L" height=" << framework.ActualHeight();
                    Log(diagnostic.str());
                }
                return;
            }

            // The overflow chevron on current taskbar builds is not always
            // represented by IconElement. It can be a FontIcon/TextBlock or a
            // Path nested inside the button template. Record every renderable
            // foreground/fill candidate at the chevron hit target and choose
            // the closest one after traversal.
            const int overflowPropertyKind = GetOverflowColorPropertyKind(framework);
            if (overflowPropertyKind != 0 && (targetRects.flags & 4)) {
                try {
                    const auto xamlRoot = rootContent.XamlRoot();
                    const double scale = xamlRoot ? xamlRoot.RasterizationScale() : 1.0;
                    const auto transform = element.TransformToVisual(rootContent);
                    const auto point = transform.TransformPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
                    RECT taskbarRect{};
                    if (GetWindowRect(taskbarWindow, &taskbarRect)) {
                        const RECT iconRect{
                            static_cast<LONG>(std::lround(taskbarRect.left + point.X * scale)),
                            static_cast<LONG>(std::lround(taskbarRect.top + point.Y * scale)),
                            static_cast<LONG>(std::lround(taskbarRect.left + (point.X + framework.ActualWidth()) * scale)),
                            static_cast<LONG>(std::lround(taskbarRect.top + (point.Y + framework.ActualHeight()) * scale)) };
                        if (ImageCenterInsideTarget(iconRect, targetRects.overflowChevron)) {
                            const double ix = (static_cast<double>(iconRect.left) + iconRect.right) * 0.5;
                            const double iy = (static_cast<double>(iconRect.top) + iconRect.bottom) * 0.5;
                            const double tx = (static_cast<double>(targetRects.overflowChevron.left) + targetRects.overflowChevron.right) * 0.5;
                            const double ty = (static_cast<double>(targetRects.overflowChevron.top) + targetRects.overflowChevron.bottom) * 0.5;
                            const double dx = ix - tx, dy = iy - ty;
                            const double distance = dx * dx + dy * dy;
                            if (distance < overflowBestDistance) {
                                overflowBestDistance = distance;
                                overflowCandidate = winrt::make_weak(framework);
                                std::wstringstream match;
                                match << L"Selected hidden-icons chevron visual class=\""
                                      << winrt::get_class_name(framework).c_str()
                                      << L"\" centerDistanceSquared=" << distance;
                                Log(match.str());
                            }
                        }
                    }
                } catch (...) { Log(L"Hidden-icons chevron candidate geometry failed."); }
            }

            // Third-party tray icons may live below app-specific containers
            // whose names are not known to Windows. Inspect compact Image
            // elements throughout this taskbar XAML root instead of gating
            // discovery on MainStack/InputIndicator ancestry. This is
            // diagnostic-only: unidentified images are never recolored.
            auto image = framework.try_as<winrt::Windows::UI::Xaml::Controls::Image>();
            const double imageWidth = framework.ActualWidth();
            const double imageHeight = framework.ActualHeight();
            if (image && image.Source() && imageCandidatesLogged < 48 &&
                imageWidth >= 8.0 && imageWidth <= 80.0 &&
                imageHeight >= 8.0 && imageHeight <= 80.0) {
                std::wstringstream diagnostic;
                diagnostic << L"Image icon candidate: path=\""
                           << DescribeElementPath(element)
                           << L"\" sourceType=\""
                           << winrt::get_class_name(image.Source()).c_str()
                           << L"\" width=" << imageWidth
                           << L" height=" << imageHeight
                           << L" opacity=" << framework.Opacity();
                // Record the image's position in physical desktop coordinates.
                // This lets us correlate a specific XAML Image with the UIA
                // bounding rectangle/name of its tray button without guessing
                // from enumeration order. TransformToVisual returns XAML
                // logical coordinates; RasterizationScale converts to pixels.
                try {
                    const auto xamlRoot = rootContent.XamlRoot();
                    const double scale = xamlRoot ? xamlRoot.RasterizationScale() : 1.0;
                    const auto transform = element.TransformToVisual(rootContent);
                    const auto point = transform.TransformPoint(
                        winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
                    RECT taskbarRect{};
                    if (GetWindowRect(taskbarWindow, &taskbarRect)) {
                        const double left = taskbarRect.left + point.X * scale;
                        const double top = taskbarRect.top + point.Y * scale;
                        const double right = left + imageWidth * scale;
                        const double bottom = top + imageHeight * scale;
                        diagnostic << L" screenRect=(" << left << L"," << top
                                   << L"," << right << L"," << bottom
                                   << L") rasterizationScale=" << scale;
                        const RECT imageRect{
                            static_cast<LONG>(std::lround(left)),
                            static_cast<LONG>(std::lround(top)),
                            static_cast<LONG>(std::lround(right)),
                            static_cast<LONG>(std::lround(bottom)) };
                        auto centerDistanceSquared = [](const RECT& a, const RECT& b) {
                            const double ax = (static_cast<double>(a.left) + a.right) * 0.5;
                            const double ay = (static_cast<double>(a.top) + a.bottom) * 0.5;
                            const double bx = (static_cast<double>(b.left) + b.right) * 0.5;
                            const double by = (static_cast<double>(b.top) + b.bottom) * 0.5;
                            const double dx = ax - bx, dy = ay - by;
                            return dx * dx + dy * dy;
                        };
                        if ((targetRects.flags & 1) &&
                            ImageCenterInsideTarget(imageRect, targetRects.earTrumpet)) {
                            const double distance = centerDistanceSquared(imageRect, targetRects.earTrumpet);
                            if (distance < earTrumpetBestDistance) {
                                earTrumpetBestDistance = distance;
                                earTrumpetCandidate = winrt::make_weak(image);
                                std::wstringstream match;
                                match << L"Selected EarTrumpet image candidate; centerDistanceSquared="
                                      << distance << L" rect=(" << imageRect.left << L"," << imageRect.top
                                      << L"," << imageRect.right << L"," << imageRect.bottom << L").";
                                Log(match.str());
                            }
                        }
                        if ((targetRects.flags & 2) &&
                            ImageCenterInsideTarget(imageRect, targetRects.weChat)) {
                            const double distance = centerDistanceSquared(imageRect, targetRects.weChat);
                            if (distance < weChatBestDistance) {
                                weChatBestDistance = distance;
                                weChatCandidate = winrt::make_weak(image);
                                std::wstringstream match;
                                match << L"Selected WeChat image candidate; centerDistanceSquared="
                                      << distance << L" rect=(" << imageRect.left << L"," << imageRect.top
                                      << L"," << imageRect.right << L"," << imageRect.bottom << L").";
                                Log(match.str());
                            }
                        }
                    }
                } catch (...) {
                    diagnostic << L" screenRect=<transform-unavailable>";
                }
                Log(diagnostic.str());
                ++imageCandidatesLogged;
            }
        }

        const int count = VisualTreeHelper::GetChildrenCount(element);
        for (int i = 0; i < count && nodesVisited < 4096; ++i) {
            auto child = VisualTreeHelper::GetChild(element, i).try_as<UIElement>();
            if (child) CollectTaskbarGlyphs(child, rootContent, taskbarWindow,
                                             depth + 1, include, glyphs,
                                             imageCandidatesLogged, nodesVisited,
                                             targetRects, earTrumpetCandidate,
                                             weChatCandidate, overflowCandidate,
                                             earTrumpetBestDistance, weChatBestDistance,
                                             overflowBestDistance);
        }
    } catch (...) {
        // Best-effort discovery; never interrupt clock coloring.
    }
}

bool ApplyCachedTrayGlyphs(HWND taskbarWindow, int mode, int& changed) {
    std::vector<winrt::weak_ref<TextBlock>> cached;
    {
        std::lock_guard<std::mutex> cacheLock(g_trayGlyphElementsMutex);
        const auto found = g_trayGlyphElements.find(taskbarWindow);
        // An empty glyph cache is not a successful discovery: taskbar
        // XAML can populate tray elements after the clock has already been
        // discovered. Force a fresh visual-tree probe on the next color
        // command instead of permanently treating "found nothing" as cached.
        if (found == g_trayGlyphElements.end() || found->second.empty())
            return false;
        cached = found->second;
    }

    std::vector<TextBlock> elements;
    elements.reserve(cached.size());
    for (const auto& weak : cached) {
        auto element = weak.get();
        if (!element) {
            std::lock_guard<std::mutex> cacheLock(g_trayGlyphElementsMutex);
            g_trayGlyphElements.erase(taskbarWindow);
            return false;
        }
        elements.push_back(element);
    }

    std::lock_guard<std::mutex> savedLock(g_savedForegroundsMutex);
    for (const auto& text : elements) {
        if (mode == 0) {
            StopForegroundAnimation(text);
            for (auto it = g_savedForegrounds.begin(); it != g_savedForegrounds.end();) {
                auto savedElement = it->element.get();
                if (!savedElement) {
                    it = g_savedForegrounds.erase(it);
                    continue;
                }
                if (winrt::get_abi(savedElement) == winrt::get_abi(text)) {
                    savedElement.Foreground(it->original);
                    it = g_savedForegrounds.erase(it);
                    ++changed;
                } else {
                    ++it;
                }
            }
        } else {
            if (!HasSavedForeground(text))
                g_savedForegrounds.push_back({ winrt::make_weak(text), text.Foreground() });
            const winrt::Windows::UI::Color color = mode == 1
                ? winrt::Windows::UI::Color{ 255, 255, 255, 255 }
                : winrt::Windows::UI::Color{ 255, 0, 0, 0 };
            AnimateForegroundColor(text, color);
            ++changed;
        }
    }

    if (mode == 0) {
        std::lock_guard<std::mutex> cacheLock(g_trayGlyphElementsMutex);
        g_trayGlyphElements.erase(taskbarWindow);
    }
    return true;
}

void ProbeTaskbar(HWND taskbarWindow, bool secondary, int mode,
                  const TrayIconTargetRects& targetRects) {
    // Fast path: reuse live native clock TextBlocks before touching the
    // build-specific taskbar interfaces or reacquiring the XamlRoot.
    // Avoid disk logging here: this runs on Explorer's UI thread for every
    // color transition, so synchronous file I/O would add visible latency.
    int cachedChanged = 0;
    const bool clockCached = ApplyCachedClockText(taskbarWindow, mode, cachedChanged);
    const bool glyphsCached = ApplyCachedTrayGlyphs(taskbarWindow, mode, cachedChanged);
    const bool targetImagesCached = ApplyCachedTargetTrayImages(
        taskbarWindow, mode, targetRects.flags);
    // The overflow flyout can recreate its icon element when opened/closed.
    // If UIA exposes its button, force a fresh visual-tree lookup.
    if (clockCached && glyphsCached && targetImagesCached && !(targetRects.flags & 4)) return;
    if (!traywhite::symbols::kAvailable) {
        Log(L"Probe refused: no build-matched symbol table was generated.");
        return;
    }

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
        Log(L"Probe refused: one or more generated RVAs do not belong to expected PE sections.");
        return;
    }

    size_t elementOffset = 0;
    if (!SafeReadFrameElementOffset(traywhite::symbols::kTaskbarHostFrameHeight, &elementOffset)) {
        Log(L"Probe refused before calling the private taskbar accessor.");
        return;
    }

    void* taskBandInterface = FindTaskBandInterface(taskbarWindow, secondary, vtableRva);
    if (!taskBandInterface) return;

    void* sharedPair[2]{};
    if (!SafeGetTaskbarHost(taskBandInterface, getterRva, sharedPair)) {
        Log(L"GetTaskbarHost call did not complete.");
        return;
    }
    if (!sharedPair[0] || !sharedPair[1]) {
        if (sharedPair[1]) SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        Log(L"GetTaskbarHost returned an empty or invalid shared_ptr pair.");
        return;
    }

    IUnknown* elementUnknown = nullptr;
    const auto elementAddress = static_cast<BYTE*>(sharedPair[0]) + elementOffset;
    if (!SafeReadPointer(elementAddress, reinterpret_cast<void**>(&elementUnknown)) ||
        !elementUnknown) {
        Log(L"TaskbarHost element IUnknown pointer is not readable.");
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
            std::wstringstream line;
            line << L"Taskbar element QueryInterface failed: 0x" << std::hex
                 << static_cast<unsigned long>(query);
            Log(line.str());
            SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
            return;
        }

        XamlRoot root = taskbarElement.XamlRoot();
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        sharedPair[1] = nullptr;
        if (!root) {
            Log(L"Taskbar FrameworkElement returned a null XamlRoot.");
            return;
        }

        Log(L"XamlRoot acquired successfully; targeted clock text operation requested.");
        UIElement content = root.Content();
        if (!content) {
            Log(L"XamlRoot.Content is null.");
            return;
        }
        int changed = 0;
        std::vector<winrt::weak_ref<TextBlock>> refreshedCache;
        ApplyNamedClockText(content, 0, changed, mode, refreshedCache);
        std::vector<winrt::weak_ref<TextBlock>> refreshedGlyphs;
        int imageCandidatesLogged = 0;
        int nodesVisited = 0;
        winrt::weak_ref<Image> earTrumpetCandidate;
        winrt::weak_ref<Image> weChatCandidate;
        winrt::weak_ref<FrameworkElement> overflowCandidate;
        double earTrumpetBestDistance = (std::numeric_limits<double>::max)();
        double weChatBestDistance = (std::numeric_limits<double>::max)();
        double overflowBestDistance = (std::numeric_limits<double>::max)();
        CollectTaskbarGlyphs(content, content, taskbarWindow, 0, false,
                             refreshedGlyphs, imageCandidatesLogged, nodesVisited,
                             targetRects, earTrumpetCandidate, weChatCandidate,
                             overflowCandidate, earTrumpetBestDistance, weChatBestDistance,
                             overflowBestDistance);
        if (targetRects.flags & 1) {
            if (!earTrumpetCandidate.get()) {
                std::wstringstream line;
                line << L"EarTrumpet target found by UIA but no XAML Image center matched its button rect=("
                     << targetRects.earTrumpet.left << L"," << targetRects.earTrumpet.top << L","
                     << targetRects.earTrumpet.right << L"," << targetRects.earTrumpet.bottom << L").";
                Log(line.str());
            }
            ApplyTargetTrayImage(taskbarWindow, 1, earTrumpetCandidate, mode);
        }
        if (targetRects.flags & 4) {
            if (!overflowCandidate.get())
                Log(L"Hidden-icons chevron target found by UIA but no matching XAML Fill/Foreground element was found.");
            ApplyTargetOverflowIcon(taskbarWindow, overflowCandidate, mode);
        }
        if (targetRects.flags & 2) {
            if (!weChatCandidate.get()) {
                std::wstringstream line;
                line << L"WeChat target found by UIA but no XAML Image center matched its button rect=("
                     << targetRects.weChat.left << L"," << targetRects.weChat.top << L","
                     << targetRects.weChat.right << L"," << targetRects.weChat.bottom << L").";
                Log(line.str());
            }
            ApplyTargetTrayImage(taskbarWindow, 2, weChatCandidate, mode);
        }
        {
            std::wstringstream diagnostic;
            diagnostic << L"Taskbar visual-tree scan complete: nodes=" << nodesVisited
                       << L" adaptiveGlyphs=" << refreshedGlyphs.size()
                       << L" imageCandidates=" << imageCandidatesLogged;
            Log(diagnostic.str());
        }
        if (imageCandidatesLogged == 0)
            Log(L"No compact Image controls found under taskbar XAML root.");
        {
            std::lock_guard<std::mutex> cacheLock(g_clockTextElementsMutex);
            if (mode == 0) g_clockTextElements.erase(taskbarWindow);
            else g_clockTextElements[taskbarWindow] = std::move(refreshedCache);
        }
        {
            std::lock_guard<std::mutex> cacheLock(g_trayGlyphElementsMutex);
            if (mode == 0) g_trayGlyphElements.erase(taskbarWindow);
            else g_trayGlyphElements[taskbarWindow] = std::move(refreshedGlyphs);
        }
        if (mode != 0) ApplyCachedTrayGlyphs(taskbarWindow, mode, changed);
        std::wstringstream summary;
        summary << L"Clock/glyph text elements changed/restored: " << changed
                << L" mode=" << mode;
        Log(summary.str());
    } catch (const winrt::hresult_error& error) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        std::wstringstream line;
        line << L"XAML Root acquisition failed: HRESULT=0x" << std::hex
             << static_cast<unsigned long>(error.code());
        Log(line.str());
    } catch (...) {
        SafeDecref(sharedPair[1], traywhite::symbols::kRefCountBaseDecref);
        Log(L"XAML Root acquisition failed with an unexpected exception.");
    }
    Log(secondary ? L"----- Secondary taskbar XAML probe end -----"
                  : L"----- Primary taskbar XAML probe end -----");
}

} // namespace

void CALLBACK DelayedTaskbarReprobe(HWND taskbar, UINT, UINT_PTR timerId, DWORD) {
    KillTimer(taskbar, timerId);
    DWORD processId = 0;
    GetWindowThreadProcessId(taskbar, &processId);
    if (processId != GetCurrentProcessId()) return;
    wchar_t className[128]{};
    GetClassNameW(taskbar, className, ARRAYSIZE(className));
    const bool secondary = wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
    ProbeTaskbar(taskbar, secondary,
        static_cast<int>(InterlockedCompareExchange(&g_lastRequestedMode, 0, 0)),
        ReadTrayIconTargetRects());
}

extern "C" __declspec(dllexport) LRESULT CALLBACK TrayWhiteExplorerHook(
    int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && lParam) {
        const auto* call = reinterpret_cast<const CWPSTRUCT*>(lParam);
        static const UINT probeMessage = RegisterWindowMessageW(kProbeMessageName);
        static ULONGLONG lastInteractionProbe = 0;
        if (probeMessage && call->message == probeMessage) {
            InterlockedExchange(&g_lastRequestedMode, static_cast<LONG>(call->wParam));
            DWORD processId = 0;
            GetWindowThreadProcessId(call->hwnd, &processId);
            if (processId == GetCurrentProcessId()) {
                wchar_t className[128]{};
                GetClassNameW(call->hwnd, className, ARRAYSIZE(className));
                const bool secondary = wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
                const TrayIconTargetRects targetRects = ReadTrayIconTargetRects();
                ProbeTaskbar(call->hwnd, secondary, static_cast<int>(call->wParam), targetRects);
            }
        } else if (probeMessage &&
                   (call->message == WM_LBUTTONDOWN || call->message == WM_LBUTTONUP ||
                    call->message == WM_POINTERDOWN || call->message == WM_POINTERUP ||
                    call->message == WM_KEYUP)) {
            const ULONGLONG now = GetTickCount64();
            if (now - lastInteractionProbe >= 80) {
                HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
                HWND secondary = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr);
                const DWORD thread = GetWindowThreadProcessId(call->hwnd, nullptr);
                HWND root = primary && GetWindowThreadProcessId(primary, nullptr) == thread ? primary :
                    (secondary && GetWindowThreadProcessId(secondary, nullptr) == thread ? secondary : nullptr);
                if (root) {
                    lastInteractionProbe = now;
                    PostMessageW(root, probeMessage,
                        static_cast<WPARAM>(InterlockedCompareExchange(&g_lastRequestedMode, 0, 0)), 0);
                    SetTimer(root, 0x7F31, 140, DelayedTaskbarReprobe);
                    SetTimer(root, 0x7F32, 360, DelayedTaskbarReprobe);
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
