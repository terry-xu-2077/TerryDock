#include "App.h"

#include "Utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <propsys.h>
#include <shlobj.h>

#include <cmath>

namespace ld
{

namespace
{

/// Rapid tracking without ringing when the pointer stops or reverses.
const SpringParams kScaleSpring{9.0f, 1.0f, 0.0002f, 0.01f};
const SpringParams kDropFeedback{5.4f, 1.0f, 0.002f, 0.06f};

/// Launch bounce: slow, springy, clearly visible.
const BounceParams kBounce;

constexpr double kAttentionHop1Seconds = 0.36;
constexpr double kAttentionHop2Seconds = 0.32;
constexpr double kAttentionSettleSeconds = 0.14;
constexpr double kAttentionBounceDuration =
    kAttentionHop1Seconds + kAttentionHop2Seconds + kAttentionSettleSeconds;

/// Two crisp constant-gravity parabolic hops plus a tiny cushion settle.
/// Never dips below 0 so the icon stays cleanly above the dock baseline.
float AttentionBounceHeight(double elapsed)
{
    if (elapsed <= 0.0 || elapsed >= kAttentionBounceDuration)
    {
        return 0.0f;
    }

    if (elapsed < kAttentionHop1Seconds)
    {
        const float u = static_cast<float>(elapsed / kAttentionHop1Seconds);
        return 18.0f * 4.0f * u * (1.0f - u);
    }

    elapsed -= kAttentionHop1Seconds;
    if (elapsed < kAttentionHop2Seconds)
    {
        const float u = static_cast<float>(elapsed / kAttentionHop2Seconds);
        return 13.5f * 4.0f * u * (1.0f - u);
    }

    elapsed -= kAttentionHop2Seconds;
    const float u = static_cast<float>(elapsed / kAttentionSettleSeconds);
    return 2.4f * 4.0f * u * (1.0f - u);
}

/// The wider panel travels farther than a single icon.
const SpringParams kPanelSpring{4.4f, 1.0f, 0.03f, 0.75f};
const SpringParams kFullscreenSlideSpring{5.2f, 0.92f, 0.001f, 0.03f};
constexpr float kTooltipScaleBaseline = 0.8f;

// The springs smooth the release too. Keep the input tail short.
constexpr double kReleaseSeconds = 0.023;
constexpr float kReleaseCutoff = 0.001f;

/// Process polling period.
constexpr double kPollIntervalSeconds = 1.0;

/// Gap between the bottom of the dock and the bottom of the work area.
constexpr float kBottomGap = 4.0f;

/// Id of the temporary item shown while a file is dragged over the Dock.
/// It must never be saved: it only exists until the drop/leave.
constexpr wchar_t kExternalDragPreviewId[] = L"__external_drag_preview__";

int FindItemIndex(const std::vector<std::unique_ptr<DockItem>>& items,
                  const wchar_t* id)
{
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (items[i]->id == id)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool GetVisibleWindowBounds(HWND hwnd, RECT& bounds)
{
    if (!hwnd)
    {
        return false;
    }

    RECT visible{};
    if (SUCCEEDED(DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
            &visible, sizeof(visible))))
    {
        bounds = visible;
        return true;
    }

    return GetWindowRect(hwnd, &bounds) != FALSE;
}

bool RectCovers(const RECT& outer, const RECT& inner, LONG tolerance)
{
    return outer.left <= inner.left + tolerance
        && outer.top <= inner.top + tolerance
        && outer.right >= inner.right - tolerance
        && outer.bottom >= inner.bottom - tolerance;
}

bool IsOrdinaryMaximizedWindow(HWND hwnd)
{
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    const bool maximized =
        IsZoomed(hwnd) != FALSE
        || (GetWindowPlacement(hwnd, &placement)
            && placement.showCmd == SW_SHOWMAXIMIZED);

    if (!maximized)
    {
        return false;
    }

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);

    // Ordinary maximized desktop windows keep their normal resize/caption
    // frame. Borderless fullscreen windows typically drop one or both.
    return (style & WS_THICKFRAME) != 0
        && (style & WS_CAPTION) != 0;
}

std::wstring WindowProcessPath(HWND hwnd)
{
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == 0)
    {
        return {};
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, processId);
    if (!process)
    {
        return {};
    }

    wchar_t path[32768]{};
    DWORD pathLength = ARRAYSIZE(path);
    const BOOL gotPath = QueryFullProcessImageNameW(
        process, 0, path, &pathLength);
    CloseHandle(process);

    return gotPath && pathLength > 0
        ? std::wstring(path, pathLength)
        : std::wstring();
}

std::wstring WindowProcessName(HWND hwnd)
{
    const std::wstring path = WindowProcessPath(hwnd);
    return path.empty() ? std::wstring() : GetFileName(path);
}

bool StartsWithIgnoreCase(std::wstring_view text, std::wstring_view prefix)
{
    return text.size() >= prefix.size()
        && _wcsnicmp(text.data(), prefix.data(), prefix.size()) == 0;
}

bool IsSpecificAppFolder(const std::wstring& folderWithTrailingSlash)
{
    if (folderWithTrailingSlash.empty())
    {
        return false;
    }

    std::wstring trimmed = folderWithTrailingSlash;
    while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/'))
    {
        trimmed.pop_back();
    }

    // Reject drive roots (e.g. "C:") and shared system/program root folders.
    if (trimmed.size() <= 2 || trimmed.back() == L':')
    {
        return false;
    }

    const std::wstring leaf = GetFileName(trimmed);
    return !EqualsIgnoreCase(leaf, L"Windows")
        && !EqualsIgnoreCase(leaf, L"System32")
        && !EqualsIgnoreCase(leaf, L"SysWOW64")
        && !EqualsIgnoreCase(leaf, L"Program Files")
        && !EqualsIgnoreCase(leaf, L"Program Files (x86)");
}

bool IsBottomTaskbarWindow(HWND hwnd, HMONITOR targetMonitor)
{
    if (!hwnd || !IsWindow(hwnd) || !targetMonitor)
    {
        return false;
    }

    if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != targetMonitor)
    {
        return false;
    }

    wchar_t className[128]{};
    if (GetClassNameW(hwnd, className, ARRAYSIZE(className)) == 0)
    {
        return false;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(targetMonitor, &mi))
    {
        return false;
    }
    const LONG midY = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;

    if (wcscmp(className, L"Shell_TrayWnd") == 0)
    {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = hwnd;
        if (SHAppBarMessage(ABM_GETTASKBARPOS, &abd))
        {
            return abd.uEdge == ABE_BOTTOM;
        }
        RECT rc{};
        return GetWindowRect(hwnd, &rc) && rc.top >= midY;
    }

    if (wcscmp(className, L"Shell_SecondaryTrayWnd") == 0)
    {
        RECT rc{};
        return GetWindowRect(hwnd, &rc)
            && rc.right > rc.left
            && rc.bottom > rc.top
            && rc.top >= midY;
    }

    return false;
}

struct BottomTaskbarSearch
{
    HMONITOR monitor = nullptr;
    std::vector<HWND> windows;
};

BOOL CALLBACK CollectBottomTaskbar(HWND hwnd, LPARAM parameter)
{
    auto* search = reinterpret_cast<BottomTaskbarSearch*>(parameter);
    if (search && IsBottomTaskbarWindow(hwnd, search->monitor))
    {
        if (std::find(search->windows.begin(), search->windows.end(), hwnd)
            == search->windows.end())
        {
            search->windows.push_back(hwnd);
        }
    }
    return TRUE;
}

std::vector<HWND> FindBottomTaskbarsOnMonitor(HMONITOR targetMonitor)
{
    BottomTaskbarSearch search;
    search.monitor = targetMonitor;
    if (targetMonitor)
    {
        EnumWindows(CollectBottomTaskbar, reinterpret_cast<LPARAM>(&search));
    }
    return search.windows;
}


std::wstring PropertyStoreString(
    IPropertyStore* store,
    const PROPERTYKEY& key)
{
    if (!store)
    {
        return {};
    }

    PROPVARIANT value{};
    PropVariantInit(&value);

    std::wstring result;
    if (SUCCEEDED(store->GetValue(key, &value)))
    {
        if (value.vt == VT_LPWSTR && value.pwszVal)
        {
            result = value.pwszVal;
        }
        else if (value.vt == VT_BSTR && value.bstrVal)
        {
            result.assign(value.bstrVal, SysStringLen(value.bstrVal));
        }
    }

    PropVariantClear(&value);
    return result;
}

const PROPERTYKEY& RelaunchDisplayNameKey()
{
    static const PROPERTYKEY key =
    {
        {0x9F4C2855, 0x9F79, 0x4B39,
         {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
        4
    };
    return key;
}

const PROPERTYKEY& AppUserModelIdKey()
{
    static const PROPERTYKEY key =
    {
        {0x9F4C2855, 0x9F79, 0x4B39,
         {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
        5
    };
    return key;
}

ComPtr<IPropertyStore> WindowPropertyStore(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return {};
    }

    using GetStoreFn = HRESULT (WINAPI*)(HWND, REFIID, void**);
    static GetStoreFn getStore = []() -> GetStoreFn
    {
        HMODULE shell = GetModuleHandleW(L"shell32.dll");
        if (!shell)
        {
            shell = LoadLibraryW(L"shell32.dll");
        }

        return shell
            ? reinterpret_cast<GetStoreFn>(
                GetProcAddress(shell, "SHGetPropertyStoreForWindow"))
            : nullptr;
    }();

    if (!getStore)
    {
        return {};
    }

    ComPtr<IPropertyStore> store;
    if (FAILED(getStore(
            hwnd, IID_IPropertyStore,
            reinterpret_cast<void**>(store.AddressOf()))))
    {
        return {};
    }

    return store;
}

std::wstring ResolveIndirectShellString(const std::wstring& value)
{
    if (value.empty())
    {
        return {};
    }

    wchar_t resolved[1024]{};
    if (SUCCEEDED(SHLoadIndirectString(
            value.c_str(), resolved, ARRAYSIZE(resolved), nullptr))
        && resolved[0] != L'\0')
    {
        return resolved;
    }

    // Some Win32 property stores return a direct display name instead of an
    // indirect @... resource reference.
    return value.front() == L'@' ? std::wstring() : value;
}

std::wstring ApplicationUserModelIdForProcess(DWORD processId)
{
    if (processId == 0)
    {
        return {};
    }

    using GetApplicationUserModelIdFn =
        LONG (WINAPI*)(HANDLE, UINT32*, PWSTR);

    static GetApplicationUserModelIdFn getApplicationUserModelId = []()
        -> GetApplicationUserModelIdFn
    {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        return kernel
            ? reinterpret_cast<GetApplicationUserModelIdFn>(
                GetProcAddress(kernel, "GetApplicationUserModelId"))
            : nullptr;
    }();

    if (!getApplicationUserModelId)
    {
        return {};
    }

    HANDLE process = OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
    {
        return {};
    }

    UINT32 length = 0;
    const LONG first =
        getApplicationUserModelId(process, &length, nullptr);
    if (first != ERROR_INSUFFICIENT_BUFFER || length <= 1)
    {
        CloseHandle(process);
        return {};
    }

    std::wstring id(length, L'\0');
    const LONG second =
        getApplicationUserModelId(process, &length, id.data());
    CloseHandle(process);

    if (second != ERROR_SUCCESS || length <= 1)
    {
        return {};
    }

    if (!id.empty() && id.back() == L'\0')
    {
        id.pop_back();
    }
    return id;
}

std::wstring DirectWindowAppUserModelId(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return {};
    }

    if (ComPtr<IPropertyStore> store = WindowPropertyStore(hwnd))
    {
        const std::wstring id =
            PropertyStoreString(store.Get(), AppUserModelIdKey());
        if (!id.empty())
        {
            return id;
        }
    }

    // Do not accept the host process identity for a UWP frame. Its child
    // window belongs to the real packaged application and carries the AUMID
    // that Windows uses for the taskbar label/icon.
    if (EqualsIgnoreCase(
            WindowProcessName(hwnd), L"ApplicationFrameHost.exe"))
    {
        return {};
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    return ApplicationUserModelIdForProcess(processId);
}

struct ChildApplicationIdentitySearch
{
    DWORD hostProcessId = 0;
    std::wstring appUserModelId;
};

BOOL CALLBACK FindChildApplicationIdentity(HWND hwnd, LPARAM parameter)
{
    auto* search =
        reinterpret_cast<ChildApplicationIdentitySearch*>(parameter);
    if (!search || !search->appUserModelId.empty())
    {
        return FALSE;
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);

    // ApplicationFrameHost owns the outer frame; the real packaged app
    // normally owns a descendant CoreWindow/XAML window with a different PID.
    if (processId != 0 && processId != search->hostProcessId)
    {
        search->appUserModelId = DirectWindowAppUserModelId(hwnd);
    }

    return search->appUserModelId.empty() ? TRUE : FALSE;
}

std::wstring ApplicationUserModelIdFromWindow(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return {};
    }

    if (const std::wstring direct = DirectWindowAppUserModelId(hwnd);
        !direct.empty())
    {
        return direct;
    }

    ChildApplicationIdentitySearch search;
    GetWindowThreadProcessId(hwnd, &search.hostProcessId);
    EnumChildWindows(
        hwnd, FindChildApplicationIdentity,
        reinterpret_cast<LPARAM>(&search));

    return search.appUserModelId;
}

std::wstring LocalizedApplicationNameFromAumid(
    const std::wstring& appUserModelId)
{
    if (appUserModelId.empty())
    {
        return {};
    }

    const std::wstring parsingName =
        L"shell:AppsFolder\\" + appUserModelId;

    ComPtr<IShellItem> shellItem;
    if (FAILED(SHCreateItemFromParsingName(
            parsingName.c_str(), nullptr,
            IID_PPV_ARGS(shellItem.AddressOf())))
        || !shellItem)
    {
        return {};
    }

    wchar_t* name = nullptr;
    if (FAILED(shellItem->GetDisplayName(SIGDN_NORMALDISPLAY, &name))
        || !name)
    {
        return {};
    }

    std::wstring localized(name);
    CoTaskMemFree(name);
    return localized;
}

std::wstring LocalizedApplicationNameFromWindow(HWND hwnd, bool lookupIdentity = true)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return {};
    }

    // Win32 apps that explicitly set a taskbar display resource can be
    // resolved without an AUMID.
    if (ComPtr<IPropertyStore> store = WindowPropertyStore(hwnd))
    {
        const std::wstring displayResource =
            PropertyStoreString(store.Get(), RelaunchDisplayNameKey());
        if (const std::wstring localized =
                ResolveIndirectShellString(displayResource);
            !localized.empty())
        {
            return localized;
        }
    }

    // Hosted/packaged apps need their real application identity, not the
    // ApplicationFrameHost.exe file description.
    return lookupIdentity ? LocalizedApplicationNameFromAumid(
        ApplicationUserModelIdFromWindow(hwnd)) : std::wstring{};
}

bool IsWindowsShellUiWindow(HWND hwnd)
{
    const std::wstring name = WindowProcessName(hwnd);
    return EqualsIgnoreCase(name, L"StartMenuExperienceHost.exe")
        || EqualsIgnoreCase(name, L"SearchHost.exe")
        || EqualsIgnoreCase(name, L"SearchApp.exe")
        || EqualsIgnoreCase(name, L"SearchUI.exe")
        || EqualsIgnoreCase(name, L"ShellExperienceHost.exe")
        || EqualsIgnoreCase(name, L"TextInputHost.exe")
        || EqualsIgnoreCase(name, L"LockApp.exe");
}

bool IsWindowsShellUiForeground()
{
    HWND foreground = GetForegroundWindow();
    HWND root = foreground ? GetAncestor(foreground, GA_ROOT) : nullptr;
    return root && IsWindowsShellUiWindow(root);
}

bool IsWindows11OrLater()
{
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);

    static const bool windows11 = []()
    {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll)
        {
            return false;
        }

        auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
            GetProcAddress(ntdll, "RtlGetVersion"));
        if (!rtlGetVersion)
        {
            return false;
        }

        OSVERSIONINFOW version{};
        version.dwOSVersionInfoSize = sizeof(version);
        if (rtlGetVersion(&version) != 0)
        {
            return false;
        }

        return version.dwMajorVersion > 10
            || (version.dwMajorVersion == 10
                && version.dwBuildNumber >= 22000);
    }();

    return windows11;
}

std::wstring WindowTitleWithoutApplicationName(
    const std::wstring& title,
    const std::wstring& applicationName,
    const std::wstring& processName)
{
    if (title.empty())
    {
        return title;
    }

    std::vector<std::wstring> candidates;
    if (!applicationName.empty())
    {
        candidates.push_back(applicationName);
    }

    // Explorer's executable metadata and its localized window-title suffix
    // are not always the same string. Cover the common shell labels so
    // "TerryDock - 文件资源管理器" becomes simply "TerryDock".
    if (EqualsIgnoreCase(processName, L"explorer.exe"))
    {
        candidates.emplace_back(L"文件资源管理器");
        candidates.emplace_back(L"资源管理器");
        candidates.emplace_back(L"File Explorer");
        candidates.emplace_back(L"Windows Explorer");
    }
    else if (EqualsIgnoreCase(processName, L"chrome.exe"))
    {
        candidates.emplace_back(L"Google Chrome");
    }
    else if (EqualsIgnoreCase(processName, L"msedge.exe"))
    {
        candidates.emplace_back(L"Microsoft Edge");
    }
    else if (EqualsIgnoreCase(processName, L"firefox.exe"))
    {
        candidates.emplace_back(L"Mozilla Firefox");
        candidates.emplace_back(L"Firefox");
    }
    else if (EqualsIgnoreCase(processName, L"Code.exe"))
    {
        candidates.emplace_back(L"Visual Studio Code");
    }

    static constexpr const wchar_t* separators[] =
    {
        L" - ", L" – ", L" — ", L" | "
    };

    for (const std::wstring& candidate : candidates)
    {
        if (candidate.empty() || EqualsIgnoreCase(title, candidate))
        {
            continue;
        }

        for (const wchar_t* separator : separators)
        {
            const std::wstring suffix =
                std::wstring(separator) + candidate;
            if (title.size() > suffix.size()
                && _wcsicmp(title.c_str() + title.size() - suffix.size(),
                            suffix.c_str()) == 0)
            {
                return title.substr(0, title.size() - suffix.size());
            }

            const std::wstring prefix =
                candidate + separator;
            if (title.size() > prefix.size()
                && _wcsnicmp(title.c_str(), prefix.c_str(), prefix.size()) == 0)
            {
                return title.substr(prefix.size());
            }
        }
    }

    return title;
}

struct VisibleTaskbarContext
{
    RECT monitor{};
    DockEdge edge = DockEdge::Bottom;
    int inset = 0;
};

BOOL CALLBACK FindVisibleTaskbarInset(HWND hwnd, LPARAM parameter)
{
    auto* context = reinterpret_cast<VisibleTaskbarContext*>(parameter);
    if (!context || !IsWindowVisible(hwnd))
    {
        return TRUE;
    }

    wchar_t className[128]{};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    if (wcscmp(className, L"Shell_TrayWnd") != 0
        && wcscmp(className, L"Shell_SecondaryTrayWnd") != 0)
    {
        return TRUE;
    }

    RECT rect{};
    if (!GetWindowRect(hwnd, &rect))
    {
        return TRUE;
    }

    const RECT& monitor = context->monitor;
    const LONG overlapLeft = (std::max)(rect.left, monitor.left);
    const LONG overlapTop = (std::max)(rect.top, monitor.top);
    const LONG overlapRight = (std::min)(rect.right, monitor.right);
    const LONG overlapBottom = (std::min)(rect.bottom, monitor.bottom);

    if (overlapRight <= overlapLeft || overlapBottom <= overlapTop)
    {
        return TRUE;
    }

    int inset = 0;
    switch (context->edge)
    {
    case DockEdge::Top:
        if (rect.top <= monitor.top + 2
            && rect.bottom > monitor.top)
        {
            inset = static_cast<int>(
                overlapBottom - monitor.top);
        }
        break;

    case DockEdge::Left:
        if (rect.left <= monitor.left + 2
            && rect.right > monitor.left)
        {
            inset = static_cast<int>(
                overlapRight - monitor.left);
        }
        break;

    case DockEdge::Right:
        if (rect.right >= monitor.right - 2
            && rect.left < monitor.right)
        {
            inset = static_cast<int>(
                monitor.right - overlapLeft);
        }
        break;

    case DockEdge::Bottom:
    default:
        if (rect.bottom >= monitor.bottom - 2
            && rect.top < monitor.bottom)
        {
            inset = static_cast<int>(
                monitor.bottom - overlapTop);
        }
        break;
    }

    // Auto-hidden taskbars leave only a one- or two-pixel activation strip.
    // Ignore that strip; only react when Explorer has actually revealed the
    // taskbar (for example because Start/Search was opened).
    if (inset >= 6)
    {
        context->inset = (std::max)(context->inset, inset);
    }

    return TRUE;
}

int VisibleTaskbarInset(const RECT& monitor, DockEdge edge)
{
    VisibleTaskbarContext context;
    context.monitor = monitor;
    context.edge = edge;
    EnumWindows(FindVisibleTaskbarInset,
                reinterpret_cast<LPARAM>(&context));
    return context.inset;
}

void WaitForInputOrFrame(HANDLE timer, std::chrono::steady_clock::time_point deadline)
{
    using namespace std::chrono;
    const auto remaining = deadline - steady_clock::now();
    if (remaining <= steady_clock::duration::zero())
    {
        return;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -(std::max)(1LL, duration_cast<nanoseconds>(remaining).count() / 100);
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
    {
        MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    else
    {
        MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(ceil<milliseconds>(remaining).count()),
                                    QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

std::wstring FormatByteSize(int64_t bytes)
{
    if (bytes <= 0)
    {
        return L"0 B";
    }

    static constexpr const wchar_t* kUnits[] =
    {
        L"B", L"KB", L"MB", L"GB", L"TB"
    };
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < ARRAYSIZE(kUnits))
    {
        value /= 1024.0;
        ++unit;
    }

    wchar_t buffer[32]{};
    if (unit == 0)
    {
        swprintf(buffer, ARRAYSIZE(buffer), L"%lld B",
                 static_cast<long long>(bytes));
    }
    else if (value >= 100.0)
    {
        swprintf(buffer, ARRAYSIZE(buffer), L"%.0f %ls", value, kUnits[unit]);
    }
    else
    {
        swprintf(buffer, ARRAYSIZE(buffer), L"%.1f %ls", value, kUnits[unit]);
    }
    return buffer;
}

template<class Result>
DWORD WINAPI ShellQueryWorker(LPVOID context)
{
    // Tasks capture values only and can safely outlive App.
    std::unique_ptr<std::packaged_task<Result()>> task(
        static_cast<std::packaged_task<Result()>*>(context));
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (*task)();
    if (SUCCEEDED(com))
    {
        CoUninitialize();
    }
    return 0;
}

template<class Result, class Query>
std::future<Result> QueueShellQuery(Query query)
{
    auto task = std::make_unique<std::packaged_task<Result()>>(std::move(query));
    auto result = task->get_future();
    auto* work = task.release();
    if (!QueueUserWorkItem(ShellQueryWorker<Result>, work, WT_EXECUTELONGFUNCTION))
    {
        delete work;
        return {};
    }
    return result;
}

DWORD WINAPI EmptyTrashWorker(LPVOID)
{
    SHEmptyRecycleBinW(nullptr, nullptr, 0);
    return 0;
}

// --- dialog appearance helpers --------------------------------------------

/// Default plate colour for a new icon.
const D2D1_COLOR_F kDefaultPlateTop{1.0f, 1.0f, 1.0f, 1.0f};
constexpr float kNameBubbleVisualBaseline = 1.25f;
constexpr float kBubbleGap = 12.0f;

D2D1_COLOR_F PlateColor(const std::wstring& text, const D2D1_COLOR_F& fallback)
{
    float r = fallback.r, g = fallback.g, b = fallback.b, a = 1.0f;

    if (ParseHexColor(text, r, g, b, a))
    {
        return D2D1::ColorF(r, g, b, 1.0f);
    }

    return fallback;
}

/// The automatically derived gradient partner stays close to the selected
/// colour; white therefore fades to #EBEBEB instead of a dark gray.
D2D1_COLOR_F DerivedPlateBottom(const D2D1_COLOR_F& top)
{
    return D2D1::ColorF(
        top.r * 0.92f, top.g * 0.92f, top.b * 0.92f, 1.0f);
}

enum class SystemDockGlyph
{
    Start,
    Search,
    Clock,
    Collection,

    SystemTray,
    Settings,
};

ComPtr<IWICBitmap> CreateSystemDockGlyph(IWICImagingFactory* wic,
                                         SystemDockGlyph glyph)
{
    if (!wic)
    {
        return {};
    }

    constexpr UINT kSize = 256;
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmap(
            kSize, kSize, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad, bitmap.AddressOf())))
    {
        return {};
    }

    WICRect area{0, 0, static_cast<INT>(kSize), static_cast<INT>(kSize)};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(bitmap->Lock(&area, WICBitmapLockWrite, lock.AddressOf())))
    {
        return {};
    }

    UINT stride = 0;
    UINT byteCount = 0;
    BYTE* pixels = nullptr;
    if (FAILED(lock->GetStride(&stride))
        || FAILED(lock->GetDataPointer(&byteCount, &pixels))
        || !pixels)
    {
        return {};
    }

    std::memset(pixels, 0, byteCount);

    auto writePixel = [&](int x, int y, BYTE r, BYTE g, BYTE b, float coverage)
    {
        if (x < 0 || x >= static_cast<int>(kSize)
            || y < 0 || y >= static_cast<int>(kSize))
        {
            return;
        }

        coverage = ClampF(coverage, 0.0f, 1.0f);
        BYTE* pixel = pixels + static_cast<size_t>(y) * stride
            + static_cast<size_t>(x) * 4;
        const BYTE alpha = static_cast<BYTE>(
            std::lround(coverage * 255.0f));

        if (alpha <= pixel[3])
        {
            return;
        }

        pixel[3] = alpha;
        pixel[2] = static_cast<BYTE>(
            (static_cast<unsigned int>(r) * alpha + 127) / 255);
        pixel[1] = static_cast<BYTE>(
            (static_cast<unsigned int>(g) * alpha + 127) / 255);
        pixel[0] = static_cast<BYTE>(
            (static_cast<unsigned int>(b) * alpha + 127) / 255);
    };

    if (glyph == SystemDockGlyph::Start)
    {
        // Windows 11 Fluent 4-pane Start glyph: smooth diagonal cyan-to-azure
        // gradient with crisp anti-aliased rounded panes.
        constexpr float pane = 84.0f;
        constexpr float gap = 10.0f;
        constexpr float total = pane * 2.0f + gap;
        constexpr float left0 = (256.0f - total) * 0.5f;
        constexpr float top0 = (256.0f - total) * 0.5f;
        constexpr float cornerR = 6.5f;

        for (int py = 0; py < 2; ++py)
        {
            for (int px = 0; px < 2; ++px)
            {
                const float x0 = left0 + px * (pane + gap);
                const float y0 = top0 + py * (pane + gap);
                const float pcx = x0 + pane * 0.5f;
                const float pcy = y0 + pane * 0.5f;
                const float half = pane * 0.5f;

                const int minY = (std::max)(0, static_cast<int>(std::floor(y0 - 2.0f)));
                const int maxY = (std::min)(static_cast<int>(kSize) - 1, static_cast<int>(std::ceil(y0 + pane + 2.0f)));
                const int minX = (std::max)(0, static_cast<int>(std::floor(x0 - 2.0f)));
                const int maxX = (std::min)(static_cast<int>(kSize) - 1, static_cast<int>(std::ceil(x0 + pane + 2.0f)));

                for (int y = minY; y <= maxY; ++y)
                {
                    const float fy = static_cast<float>(y) + 0.5f;
                    for (int x = minX; x <= maxX; ++x)
                    {
                        const float fx = static_cast<float>(x) + 0.5f;
                        const float ax = std::fabs(fx - pcx) - (half - cornerR);
                        const float ay = std::fabs(fy - pcy) - (half - cornerR);
                        const float ox = (std::max)(ax, 0.0f);
                        const float oy = (std::max)(ay, 0.0f);
                        const float sdf = std::sqrt(ox * ox + oy * oy)
                            + (std::min)((std::max)(ax, ay), 0.0f) - cornerR;
                        const float cov = ClampF(0.5f - sdf, 0.0f, 1.0f);
                        if (cov <= 0.0f)
                        {
                            continue;
                        }

                        // Diagonal luminous-cyan (top-left) to Windows azure (bottom-right).
                        const float t = ClampF(
                            ((fx - left0) + (fy - top0)) / (total * 2.0f),
                            0.0f, 1.0f);
                        const BYTE r = static_cast<BYTE>(std::lround(118.0f - 110.0f * t));
                        const BYTE g = static_cast<BYTE>(std::lround(236.0f - 98.0f * t));
                        const BYTE b = static_cast<BYTE>(std::lround(255.0f - 13.0f * t));
                        writePixel(x, y, r, g, b, cov);
                    }
                }
            }
        }
    }
    else if (glyph == SystemDockGlyph::Clock)
    {
        // Clean anti-aliased clock face with hour/minute hands for menus.
        constexpr BYTE r = 235;
        constexpr BYTE g = 238;
        constexpr BYTE b = 245;
        constexpr float cx = 128.0f;
        constexpr float cy = 128.0f;
        constexpr float radius = 84.0f;
        constexpr float ringThickness = 15.0f;

        auto drawSeg = [&](float x0, float y0, float x1, float y1,
                           float halfW, BYTE sr, BYTE sg, BYTE sb)
        {
            const float vx = x1 - x0;
            const float vy = y1 - y0;
            const float vv = vx * vx + vy * vy;
            if (vv <= 0.001f)
            {
                return;
            }
            for (int y = 24; y < 232; ++y)
            {
                for (int x = 24; x < 232; ++x)
                {
                    const float fx = static_cast<float>(x) + 0.5f;
                    const float fy = static_cast<float>(y) + 0.5f;
                    const float t = ClampF(
                        ((fx - x0) * vx + (fy - y0) * vy) / vv, 0.0f, 1.0f);
                    const float dx = fx - (x0 + vx * t);
                    const float dy = fy - (y0 + vy * t);
                    const float dist = std::sqrt(dx * dx + dy * dy) - halfW;
                    const float cov = ClampF(1.0f - dist, 0.0f, 1.0f);
                    if (cov > 0.0f)
                    {
                        writePixel(x, y, sr, sg, sb, cov);
                    }
                }
            }
        };

        for (int y = 24; y < 232; ++y)
        {
            for (int x = 24; x < 232; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;
                const float fy = static_cast<float>(y) + 0.5f;
                const float dx = fx - cx;
                const float dy = fy - cy;
                const float radial = std::sqrt(dx * dx + dy * dy);
                const float ringDist =
                    std::fabs(radial - radius) - ringThickness * 0.5f;
                const float cov = ClampF(1.0f - ringDist, 0.0f, 1.0f);
                if (cov > 0.0f)
                {
                    writePixel(x, y, r, g, b, cov);
                }
            }
        }

        // 10:10-style clean hands (minute white, hour amber accent).
        drawSeg(cx, cy, cx, cy - 48.0f, 7.5f, r, g, b);
        drawSeg(cx, cy, cx + 36.0f, cy + 20.0f, 7.5f, 255, 159, 10);
    }

    else if (glyph == SystemDockGlyph::Collection)
    {
        // Four clean rounded tiles forming a 2x2 stack grid.
        struct TileTint { BYTE r, g, b; };
        constexpr TileTint tints[4] =
        {
            {118, 178, 255},
            {255, 159, 89},
            {115, 224, 168},
            {226, 232, 242},
        };
        const float left = 44.0f;
        const float top = 44.0f;
        const float cell = 76.0f;
        const float gap = 16.0f;
        const float cr = 18.0f;
        for (int row = 0; row < 2; ++row)
        {
            for (int col = 0; col < 2; ++col)
            {
                const int idx = row * 2 + col;
                const float x0 = left + static_cast<float>(col) * (cell + gap);
                const float y0 = top + static_cast<float>(row) * (cell + gap);
                const float cxTile = x0 + cell * 0.5f;
                const float cyTile = y0 + cell * 0.5f;
                const float half = cell * 0.5f - cr;
                for (int y = static_cast<int>(y0) - 2; y <= static_cast<int>(y0 + cell) + 2; ++y)
                {
                    for (int x = static_cast<int>(x0) - 2; x <= static_cast<int>(x0 + cell) + 2; ++x)
                    {
                        const float dx = std::fabs((x + 0.5f) - cxTile) - half;
                        const float dy = std::fabs((y + 0.5f) - cyTile) - half;
                        const float ox = (std::max)(dx, 0.0f);
                        const float oy = (std::max)(dy, 0.0f);
                        const float dist = std::sqrt(ox * ox + oy * oy)
                            + (std::min)((std::max)(dx, dy), 0.0f) - cr;
                        const float cov = ClampF(0.5f - dist, 0.0f, 1.0f);
                        if (cov > 0.0f)
                        {
                            writePixel(x, y, tints[idx].r, tints[idx].g, tints[idx].b, cov);
                        }
                    }
                }
            }
        }
    }
    else if (glyph == SystemDockGlyph::Search)
    {
        // Windows 11 Fluent magnifier: bold silver-white ring and rounded
        // diagonal handle with a subtle tinted glass lens interior.
        constexpr float cx = 112.0f;
        constexpr float cy = 110.0f;
        constexpr float outerR = 74.0f;
        constexpr float innerR = 50.0f;
        constexpr float hx0 = 158.0f;
        constexpr float hy0 = 156.0f;
        constexpr float hx1 = 212.0f;
        constexpr float hy1 = 210.0f;
        constexpr float handleR = 12.0f;

        const float vx = hx1 - hx0;
        const float vy = hy1 - hy0;
        const float vv = vx * vx + vy * vy;

        auto blendOver = [&](float& dr, float& dg, float& db, float& da,
                             float sr, float sg, float sb, float sa)
        {
            const float outA = sa + da * (1.0f - sa);
            if (outA <= 0.0f)
            {
                return;
            }
            dr = (sr * sa + dr * da * (1.0f - sa)) / outA;
            dg = (sg * sa + dg * da * (1.0f - sa)) / outA;
            db = (sb * sa + db * da * (1.0f - sa)) / outA;
            da = outA;
        };

        for (int y = 20; y < 236; ++y)
        {
            const float fy = static_cast<float>(y) + 0.5f;
            const float ty = ClampF((fy - 36.0f) / 184.0f, 0.0f, 1.0f);
            for (int x = 20; x < 236; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;
                const float dx = fx - cx;
                const float dy = fy - cy;
                const float radial = std::sqrt(dx * dx + dy * dy);

                float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;

                // Subtle dark translucent lens inside the ring.
                const float lensCov = ClampF(0.5f - (radial - (innerR + 1.5f)), 0.0f, 1.0f);
                if (lensCov > 0.0f)
                {
                    blendOver(pr, pg, pb, pa, 62.0f, 66.0f, 74.0f, lensCov * 0.65f);
                }

                // Bold ring + rounded handle union.
                const float ringSdf = (std::max)(radial - outerR, innerR - radial);
                const float wx = fx - hx0;
                const float wy = fy - hy0;
                const float t = ClampF((wx * vx + wy * vy) / vv, 0.0f, 1.0f);
                const float qx = hx0 + vx * t;
                const float qy = hy0 + vy * t;
                const float handleSdf = std::sqrt(
                    (fx - qx) * (fx - qx) + (fy - qy) * (fy - qy)) - handleR;
                const float bodySdf = (std::min)(ringSdf, handleSdf);
                const float bodyCov = ClampF(0.5f - bodySdf, 0.0f, 1.0f);
                if (bodyCov > 0.0f)
                {
                    const float br = 248.0f - 30.0f * ty;
                    const float bg = 250.0f - 28.0f * ty;
                    const float bb = 252.0f - 24.0f * ty;
                    blendOver(pr, pg, pb, pa, br, bg, bb, bodyCov);
                }

                if (pa <= 0.0f)
                {
                    continue;
                }

                BYTE* pixel = pixels + static_cast<size_t>(y) * stride
                    + static_cast<size_t>(x) * 4;
                const BYTE alpha = static_cast<BYTE>(std::lround(ClampF(pa, 0.0f, 1.0f) * 255.0f));
                pixel[3] = alpha;
                pixel[2] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pr, 0.0f, 255.0f))) * alpha + 127) / 255);
                pixel[1] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pg, 0.0f, 255.0f))) * alpha + 127) / 255);
                pixel[0] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pb, 0.0f, 255.0f))) * alpha + 127) / 255);
            }
        }
    }
    else if (glyph == SystemDockGlyph::SystemTray)
    {
        // Minimal white rounded square frame with a centered white upward chevron.
        constexpr BYTE r = 240;
        constexpr BYTE g = 242;
        constexpr BYTE b = 246;

        constexpr float cx = 128.0f;
        constexpr float cy = 128.0f;
        constexpr float halfSize = 78.0f;
        constexpr float cornerR = 34.0f;
        constexpr float strokeHalf = 7.5f;

        for (int y = 36; y <= 220; ++y)
        {
            for (int x = 36; x <= 220; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;
                const float fy = static_cast<float>(y) + 0.5f;
                const float ax = std::fabs(fx - cx) - (halfSize - cornerR);
                const float ay = std::fabs(fy - cy) - (halfSize - cornerR);
                const float ox = (std::max)(ax, 0.0f);
                const float oy = (std::max)(ay, 0.0f);
                const float sdf = std::sqrt(ox * ox + oy * oy)
                    + (std::min)((std::max)(ax, ay), 0.0f) - cornerR;
                const float strokeDist = std::fabs(sdf) - strokeHalf;
                if (strokeDist < 1.0f)
                {
                    writePixel(x, y, r, g, b,
                               ClampF(1.0f - strokeDist, 0.0f, 1.0f));
                }
            }
        }

        auto drawSegment = [&](float x0, float y0, float x1, float y1,
                               float radius)
        {
            const float vx = x1 - x0;
            const float vy = y1 - y0;
            const float vv = (std::max)(1.0f, vx * vx + vy * vy);
            const int minX = (std::max)(0, static_cast<int>(std::floor((std::min)(x0, x1) - radius - 2.0f)));
            const int maxX = (std::min)(static_cast<int>(kSize) - 1, static_cast<int>(std::ceil((std::max)(x0, x1) + radius + 2.0f)));
            const int minY = (std::max)(0, static_cast<int>(std::floor((std::min)(y0, y1) - radius - 2.0f)));
            const int maxY = (std::min)(static_cast<int>(kSize) - 1, static_cast<int>(std::ceil((std::max)(y0, y1) + radius + 2.0f)));
            for (int y = minY; y <= maxY; ++y)
            {
                for (int x = minX; x <= maxX; ++x)
                {
                    const float fx = static_cast<float>(x) + 0.5f;
                    const float fy = static_cast<float>(y) + 0.5f;
                    const float t = ClampF(((fx - x0) * vx + (fy - y0) * vy) / vv, 0.0f, 1.0f);
                    const float dx = fx - (x0 + vx * t);
                    const float dy = fy - (y0 + vy * t);
                    const float dist = std::sqrt(dx * dx + dy * dy) - radius;
                    if (dist < 1.0f)
                    {
                        writePixel(x, y, r, g, b, ClampF(1.0f - dist, 0.0f, 1.0f));
                    }
                }
            }
        };

        // Optically centered upward chevron (^).
        drawSegment(88.0f, 146.0f, 128.0f, 104.0f, 8.5f);
        drawSegment(128.0f, 104.0f, 168.0f, 146.0f, 8.5f);
    }
    else if (glyph == SystemDockGlyph::Settings)
    {
        // Transparent-background 6-tooth slate gear with white inner ring
        // and deep blue center disc, so the Dock's own customizable plate
        // (or floating mode, like the Start icon) frames it at full size.
        constexpr float cx = 128.0f;
        constexpr float cy = 128.0f;
        constexpr float kPi = 3.14159265358979323846f;
        constexpr float gearRadius = 110.0f;

        auto blendOver = [&](float& dr, float& dg, float& db, float& da,
                             float sr, float sg, float sb, float sa)
        {
            const float outA = sa + da * (1.0f - sa);
            if (outA <= 0.0f)
            {
                return;
            }
            dr = (sr * sa + dr * da * (1.0f - sa)) / outA;
            dg = (sg * sa + dg * da * (1.0f - sa)) / outA;
            db = (sb * sa + db * da * (1.0f - sa)) / outA;
            da = outA;
        };

        for (int y = 12; y <= 244; ++y)
        {
            const float fy = static_cast<float>(y) + 0.5f;
            const float ty = ClampF((fy - (cy - gearRadius)) / (gearRadius * 2.0f),
                                    0.0f, 1.0f);
            for (int x = 12; x <= 244; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;
                const float dx = fx - cx;
                const float dy = fy - cy;
                const float dist = std::sqrt(dx * dx + dy * dy);

                // 6-tooth sculpted gear silhouette (no baked-in plate).
                float gearSdf = dist - gearRadius;
                for (int k = 0; k < 6; ++k)
                {
                    const float angle = (30.0f + 60.0f * static_cast<float>(k))
                        * (kPi / 180.0f);
                    const float vx = cx + std::cos(angle) * 122.0f;
                    const float vy = cy + std::sin(angle) * 122.0f;
                    const float vDist = std::sqrt(
                        (fx - vx) * (fx - vx) + (fy - vy) * (fy - vy));
                    gearSdf = (std::max)(gearSdf, 40.0f - vDist);
                }
                const float gearCov = ClampF(0.5f - gearSdf, 0.0f, 1.0f);
                if (gearCov <= 0.0f)
                {
                    continue;
                }

                float pr = 136.0f - 26.0f * ty;
                float pg = 144.0f - 26.0f * ty;
                float pb = 152.0f - 26.0f * ty;
                float pa = gearCov;

                // Crisp white inner ring around the center disc.
                const float ringCov = ClampF(0.5f - (dist - 56.0f), 0.0f, 1.0f);
                if (ringCov > 0.0f)
                {
                    const float wr = 248.0f - 16.0f * ty;
                    const float wg = 250.0f - 14.0f * ty;
                    const float wb = 252.0f - 10.0f * ty;
                    blendOver(pr, pg, pb, pa, wr, wg, wb, ringCov);
                }

                // Deep Windows-blue center circle.
                const float centerCov = ClampF(0.5f - (dist - 37.0f), 0.0f, 1.0f);
                if (centerCov > 0.0f)
                {
                    const float ct = ClampF((fy - (cy - 37.0f)) / 74.0f, 0.0f, 1.0f);
                    const float cr = 18.0f - 12.0f * ct;
                    const float cg = 116.0f - 36.0f * ct;
                    const float cb = 200.0f - 44.0f * ct;
                    blendOver(pr, pg, pb, pa, cr, cg, cb, centerCov);
                }

                BYTE* pixel = pixels + static_cast<size_t>(y) * stride
                    + static_cast<size_t>(x) * 4;
                const BYTE alpha = static_cast<BYTE>(std::lround(ClampF(pa, 0.0f, 1.0f) * 255.0f));
                pixel[3] = alpha;
                pixel[2] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pr, 0.0f, 255.0f))) * alpha + 127) / 255);
                pixel[1] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pg, 0.0f, 255.0f))) * alpha + 127) / 255);
                pixel[0] = static_cast<BYTE>(
                    (static_cast<unsigned int>(std::lround(ClampF(pb, 0.0f, 255.0f))) * alpha + 127) / 255);
            }
        }
    }

    return bitmap;
}

void SendWinKeyCombo(WORD vk)
{
    INPUT inputs[4]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_LWIN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = vk;
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_LWIN;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, inputs, sizeof(INPUT));
}

std::wstring SystemToolPath(const wchar_t* name)
{
    wchar_t directory[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(directory, ARRAYSIZE(directory));
    if (length == 0 || length >= ARRAYSIZE(directory))
    {
        return {};
    }
    return std::wstring(directory, length) + L"\\" + name;
}

void OpenSystemTerminal(HWND owner, bool elevated)
{
    wchar_t localAppData[MAX_PATH]{};
    std::wstring terminal;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr,
                                   SHGFP_TYPE_CURRENT, localAppData)))
    {
        terminal = std::wstring(localAppData) + L"\\Microsoft\\WindowsApps\\wt.exe";
    }

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.hwnd = owner;
    info.lpVerb = elevated ? L"runas" : L"open";
    info.nShow = SW_SHOWNORMAL;
    if (FileExists(terminal))
    {
        info.lpFile = terminal.c_str();
        info.lpParameters = L"-w new";
        ShellExecuteExW(&info);
        return;
    }

    // Older Windows installations may not have the Terminal app alias.
    const std::wstring powershell = SystemToolPath(
        L"WindowsPowerShell\\v1.0\\powershell.exe");
    if (!powershell.empty())
    {
        info.lpFile = powershell.c_str();
        ShellExecuteExW(&info);
    }
}

bool IsWindowCloakedSimple(HWND hwnd)
{
    if (!hwnd)
    {
        return false;
    }
    BOOL cloaked = FALSE;
    return SUCCEEDED(DwmGetWindowAttribute(
        hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != FALSE;
}

bool IsTrayShellWindowClass(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
    {
        return false;
    }
    wchar_t cls[128]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) == 0)
    {
        return false;
    }
    return wcscmp(cls, L"Shell_TrayWnd") == 0
        || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0
        || wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0
        || wcscmp(cls, L"NotifyIconOverflowWindow") == 0
        || wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0
        || wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0
        || wcscmp(cls, L"ControlCenterWindow") == 0;
}

bool IsSystemTrayPopupOpen()
{
    static constexpr const wchar_t* kClasses[] =
    {
        L"#32768",
        L"TopLevelWindowForOverflowXamlIsland",
        L"NotifyIconOverflowWindow",
        L"ControlCenterWindow",
    };
    for (const wchar_t* cls : kClasses)
    {
        HWND hwnd = FindWindowW(cls, nullptr);
        while (hwnd)
        {
            if (IsWindowVisible(hwnd) && !IsWindowCloakedSimple(hwnd))
            {
                RECT rc{};
                if (GetWindowRect(hwnd, &rc)
                    && rc.right > rc.left && rc.bottom > rc.top)
                {
                    return true;
                }
            }
            hwnd = FindWindowExW(nullptr, hwnd, cls, nullptr);
        }
    }
    return false;
}

bool IsDirectoryPath(const std::wstring& path)
{
    if (path.empty())
    {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES
        && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring NormalizeFolderPath(std::wstring path)
{
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/'))
    {
        path.pop_back();
    }
    if (path.size() == 2 && path[1] == L':')
    {
        path.push_back(L'\\');
    }
    return path;
}

const std::wstring& DownloadsPath()
{
    static const std::wstring path = [] {
        PWSTR raw = nullptr;
        SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &raw);
        std::wstring result = raw ? NormalizeFolderPath(raw) : std::wstring{};
        CoTaskMemFree(raw);
        return result;
    }();
    return path;
}

bool IsDownloadsPath(const std::wstring& path)
{
    return !DownloadsPath().empty() && EqualsIgnoreCase(NormalizeFolderPath(path), DownloadsPath());
}

ULONGLONG FolderWriteStamp(const std::wstring& folderPath)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (folderPath.empty()
        || !GetFileAttributesExW(folderPath.c_str(), GetFileExInfoStandard, &data))
    {
        return 0;
    }
    ULARGE_INTEGER uli{};
    uli.LowPart = data.ftLastWriteTime.dwLowDateTime;
    uli.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return uli.QuadPart;
}

std::wstring FriendlyCollectionItemName(const std::wstring& fileName,
                                        bool isDir)
{
    if (isDir)
    {
        return fileName;
    }
    const std::wstring ext = GetFileExtension(fileName);
    if (EqualsIgnoreCase(ext, L".lnk") || EqualsIgnoreCase(ext, L".url"))
    {
        const std::wstring stem = GetFileStem(fileName);
        if (!stem.empty())
        {
            return stem;
        }
    }
    return fileName;
}

std::vector<CollectionEntry> EnumerateFolderCollectionEntries(
    const std::wstring& folderPath, bool downloads = false, size_t limit = 3)
{
    std::vector<CollectionEntry> result;
    if (!IsDirectoryPath(folderPath))
    {
        return result;
    }

    std::wstring base = NormalizeFolderPath(folderPath);
    std::wstring pattern = base;
    if (!pattern.empty() && pattern.back() != L'\\')
    {
        pattern.push_back(L'\\');
    }
    pattern += L"*";

    struct RawItem
    {
        CollectionEntry entry;
        bool isDir = false;

    };
    std::vector<RawItem> items;


    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
    {
        return result;
    }

    do
    {
        const std::wstring fileName = fd.cFileName;
        if (fileName == L"." || fileName == L"..")
        {
            continue;
        }
        if ((fd.dwFileAttributes
             & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0)
        {
            continue;
        }

        const bool isDir =
            (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (downloads)
        {
            const auto ext = GetFileExtension(fileName);
            if (ext == L".crdownload" || ext == L".part" || ext == L".tmp"
                || ext == L".downloading" || ext == L".download" || ext == L".td"
                || ext == L".xltd" || ext == L".aria2" || ext == L".bc!") continue;
        }
        if (downloads && isDir) continue;
        std::wstring fullPath = base;
        if (!fullPath.empty() && fullPath.back() != L'\\')
        {
            fullPath.push_back(L'\\');
        }
        fullPath += fileName;

        CollectionEntry entry;
        entry.name = downloads ? fileName : FriendlyCollectionItemName(fileName, isDir);
        entry.path = std::move(fullPath);
        entry.resolvedPath = entry.path;

        RawItem raw;
        raw.entry = std::move(entry);
        raw.entry.created = fd.ftCreationTime;
        raw.isDir = isDir;
        items.push_back(std::move(raw));
    }
    while (FindNextFileW(find, &fd));

    FindClose(find);

    std::sort(items.begin(), items.end(),
              [downloads](const RawItem& a, const RawItem& b)
              {
                  if (downloads)
                  {
                      const LONG order = CompareFileTime(&a.entry.created, &b.entry.created);
                      if (order != 0) return order > 0;
                  }
                  if (a.isDir != b.isDir)
                  {
                      return a.isDir > b.isDir;
                  }
                  return _wcsicmp(a.entry.name.c_str(), b.entry.name.c_str()) < 0;
              });
    if (downloads && items.size() > limit) items.resize(limit);

    result.reserve(items.size());
    for (RawItem& raw : items)
    {
        result.push_back(std::move(raw.entry));
    }
    return result;
}

std::wstring MakeCollectionIconFile(const std::wstring& seed)
{
    return L"col_" + MakeStableId(seed) + L".png";
}

PlateStyle DefaultCollectionPlate()
{
    PlateStyle plate;
    plate.enabled = true;
    plate.iconScale = 0.0f;
    plate.opacity = 0.80f;
    plate.customBottom = false;
    plate.top = L"#323745";
    plate.strokeColor.clear();
    plate.strokeOpacity = 0.34f;
    return plate;
}

ComPtr<IWICBitmapSource> AsBitmapSource(IWICBitmap* bitmap)
{
    if (bitmap)
    {
        bitmap->AddRef();
    }
    return ComPtr<IWICBitmapSource>(bitmap);
}

void SendShellShortcut(bool search)
{
    INPUT inputs[4]{};
    UINT count = 0;

    inputs[count].type = INPUT_KEYBOARD;
    inputs[count].ki.wVk = VK_LWIN;
    ++count;

    if (search)
    {
        inputs[count].type = INPUT_KEYBOARD;
        inputs[count].ki.wVk = L'S';
        ++count;

        inputs[count].type = INPUT_KEYBOARD;
        inputs[count].ki.wVk = L'S';
        inputs[count].ki.dwFlags = KEYEVENTF_KEYUP;
        ++count;
    }

    inputs[count].type = INPUT_KEYBOARD;
    inputs[count].ki.wVk = VK_LWIN;
    inputs[count].ki.dwFlags = KEYEVENTF_KEYUP;
    ++count;

    SendInput(count, inputs, sizeof(INPUT));
}

bool IsMatchingShellPopupProcess(HWND hwnd, bool search)
{
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == 0)
    {
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, processId);
    if (!process)
    {
        return false;
    }

    wchar_t path[32768]{};
    DWORD pathLength = ARRAYSIZE(path);
    const BOOL gotPath = QueryFullProcessImageNameW(
        process, 0, path, &pathLength);
    CloseHandle(process);

    if (!gotPath || pathLength == 0)
    {
        return false;
    }

    const std::wstring name =
        GetFileName(std::wstring(path, pathLength));

    if (search)
    {
        return EqualsIgnoreCase(name, L"SearchHost.exe")
            || EqualsIgnoreCase(name, L"SearchApp.exe")
            || EqualsIgnoreCase(name, L"SearchUI.exe");
    }

    return EqualsIgnoreCase(name, L"StartMenuExperienceHost.exe")
        || EqualsIgnoreCase(name, L"ShellExperienceHost.exe");
}

struct ShellPopupWindowSearch
{
    bool search = false;
    HMONITOR monitor = nullptr;
    HWND foreground = nullptr;
    HWND best = nullptr;
    std::uint64_t bestScore = 0;
};

BOOL CALLBACK FindShellPopupWindow(HWND hwnd, LPARAM parameter)
{
    auto* search =
        reinterpret_cast<ShellPopupWindowSearch*>(parameter);
    if (!search || !IsWindowVisible(hwnd) || IsIconic(hwnd))
    {
        return TRUE;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(
            hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
        && cloaked != 0)
    {
        return TRUE;
    }

    if (!IsMatchingShellPopupProcess(hwnd, search->search))
    {
        return TRUE;
    }

    if (search->monitor
        && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
            != search->monitor)
    {
        return TRUE;
    }

    RECT rect{};
    if (!GetVisibleWindowBounds(hwnd, rect))
    {
        return TRUE;
    }

    const LONG width = rect.right - rect.left;
    const LONG height = rect.bottom - rect.top;
    if (width < 160 || height < 120)
    {
        return TRUE;
    }

    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (search->monitor
        && GetMonitorInfoW(search->monitor, &monitorInfo))
    {
        const LONG monitorWidth =
            monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left;
        const LONG monitorHeight =
            monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top;

        // Ignore transparent/full-monitor shell host surfaces. We only want
        // the compact Start/Search popup that the user actually sees.
        if (width >= monitorWidth * 95 / 100
            && height >= monitorHeight * 95 / 100)
        {
            return TRUE;
        }
    }

    std::uint64_t score =
        static_cast<std::uint64_t>(width)
        * static_cast<std::uint64_t>(height);

    if (hwnd == search->foreground)
    {
        score += (1ull << 62);
    }

    if (!search->best || score > search->bestScore)
    {
        search->best = hwnd;
        search->bestScore = score;
    }

    return TRUE;
}

} // namespace

int App::Run(HINSTANCE instance)
{
    DockWindow::EnablePerMonitorDpiAwareness();

    // TEMP-DIAG-BEGIN
    for (int i = 0; i < __argc; ++i)
    {
        const std::wstring arg = __wargv[i];
        const std::wstring key = L"--diag-hover=";

        if (arg.rfind(key, 0) == 0)
        {
            diagMouseX_ = static_cast<float>(_wtof(arg.c_str() + key.size()));
        }
    }
    // TEMP-DIAG-END

    // RegisterDragDrop requires OLE initialization, not just COM STA.
    const HRESULT com = OleInitialize(nullptr);
    if (FAILED(com))
    {
        MessageBoxW(nullptr, L"无法初始化 Windows 拖放服务。", L"LightDock", MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!Initialize(instance))
    {
        if (SUCCEEDED(com))
        {
            OleUninitialize();
        }

        return 1;
    }

    running_ = true;
    timeBeginPeriod(1);

    // High-resolution waitable timers avoid the coarse timer quantum that
    // Remote Desktop sessions can apply to ordinary waitable timers.
    constexpr ULONG kCreateWaitableTimerHighResolution = 0x00000002u;
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, kCreateWaitableTimerHighResolution,
        TIMER_ALL_ACCESS);
    if (!timer)
    {
        timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    lastFrame_ = std::chrono::steady_clock::now();
    lastPoll_ = lastFrame_;
    lastDisplayCheck_ = lastFrame_;
    lastFullscreenCheck_ = lastFrame_;

    MSG message{};
    auto nextFrame = lastFrame_ + framePeriod_;

    while (running_)
    {
        // Input can wake the loop early. Keep the deadline anchored to the
        // previous frame so neither mouse traffic nor drawing time adds drift.
        const bool paced = animating_ || shellPopupPlacementPending_
            || cursorInDockBounds_;
        WaitForInputOrFrame(timer, paced ? nextFrame
            : lastFrame_ + std::chrono::milliseconds(kIdleIntervalMs));

        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                running_ = false;
                break;
            }

            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (!running_)
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        if (paced && now < nextFrame)
        {
            continue;
        }
        const double dt =
            std::chrono::duration<double>(now - lastFrame_).count();
        lastFrame_ = now;
        nextFrame = (paced && now - nextFrame < framePeriod_ ? nextFrame : now)
            + framePeriod_;

        CheckPointer();
        UpdateShellPopupPlacement();
        ApplyProcessQuery();

        if (now - lastPoll_ >= std::chrono::duration<double>(kPollIntervalSeconds))
        {
            lastPoll_ = now;
            PollProcesses();
        }

        if (displayResyncPending_
            || now - lastDisplayCheck_ >= std::chrono::seconds(1))
        {
            lastDisplayCheck_ = now;
            CheckDisplayChange();
        }

        if (now - lastFullscreenCheck_ >= std::chrono::milliseconds(250))
        {
            lastFullscreenCheck_ = now;
            CheckFullscreen();
        }

        if (animating_ || needsRender_)
        {
            needsRender_ = false;
            Tick(dt);
        }
    }

    timeEndPeriod(1);

    if (timer)
    {
        CloseHandle(timer);
    }

    Shutdown();

    if (SUCCEEDED(com))
    {
        OleUninitialize();
    }

    return 0;
}

bool App::Initialize(HINSTANCE instance)
{
    instance_ = instance;

    config_ = Config::Load();
    fullscreenVisibility_.Reset(config_.settings.autoHide ? 0.0f : 1.0f);
    hideAnimationStart_ = fullscreenVisibility_.value;
    hideAnimationTarget_ = fullscreenVisibility_.value;
    hideIndicatorVisibility_.Reset(0.0f);

    EnsureDirectoryExists(Config::Directory());
    EnsureDirectoryExists(GetIconCacheDir());

    if (!icons_.Initialize())
    {
        return false;
    }

    if (!renderer_.Initialize())
    {
        return false;
    }

    if (!window_.Create(instance, this))
    {
        return false;
    }

    // Thumbnail previews are an enhancement, not a startup dependency.
    // If the helper window cannot be created on a particular Windows/DWM
    // configuration, keep LightDock running and simply omit thumbnails.
    windowPreview_.Initialize(instance, window_.Handle(), this);
    launcher_.Initialize(window_.Handle(), this, config_.search);

    RefreshMonitors();
    DetectRefreshRate();
    if (monitorIndex_ >= 0
        && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        window_.SetDpi(DockWindow::QueryMonitorDpi(
            monitors_[static_cast<size_t>(monitorIndex_)].handle,
            window_.Handle()));
    }
    LoadItems();
    RefreshClock();
    RefreshTrash(true);
    RebuildMetrics();
    UpdateBottomTaskbarBlocking();
    PollProcesses();

    window_.AddTrayIcon(MakeTrayIcon(GetSystemMetrics(SM_CXSMICON)), L"LightDock");

    // Give Explorer time to clean up stale reservations from older updaters
    // before validating our AppBar against the actual desktop work area.
    initialAppBarRecoveryPending_ = !config_.settings.autoHide;
    initialAppBarRecoveryAt_ = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(1200);

    return true;
}

void App::Shutdown()
{
    RestoreBottomTaskbar();
    window_.RemoveTrayIcon();

    items_.clear();
    pointers_.clear();

    launcher_.Shutdown();
    windowPreview_.Shutdown();
    renderer_.Shutdown();
    window_.Destroy();
}

// ---------------------------------------------------------------------------
// Data
// ---------------------------------------------------------------------------

PlateStyle DefaultClockPlate()
{
    PlateStyle plate;
    plate.enabled = true;
    plate.iconScale = 0.0f;
    plate.opacity = 0.82f;
    plate.customBottom = true;
    plate.top = L"#2B3B54";
    plate.bottom = L"#182233";
    plate.strokeColor.clear();
    plate.strokeOpacity = 0.34f;
    return plate;
}

std::unique_ptr<DockItem> App::CreateBuiltInDockItem(DockItemKind kind)
{
    auto item = std::make_unique<DockItem>();
    item->kind = kind;
    item->plate.enabled = false;

    switch (kind)
    {
    case DockItemKind::StartButton:
        item->id = L"__lightdock_start";
        item->name = UiText(L"开始");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Start);
        break;

    case DockItemKind::SearchButton:
        item->id = L"__lightdock_search";
        item->name = UiText(L"搜索");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Search);
        break;

    case DockItemKind::DownloadsWidget:
        item->id = L"__lightdock_downloads";
        item->name = UiText(L"下载");
        item->iconSource = icons_.LoadDownloadsIcon(256);
        if (!item->iconSource) item->iconSource = icons_.Inspect(DownloadsPath(), 256).icon;
        break;

    case DockItemKind::TrashWidget:
        item->id = L"__lightdock_trash";
        item->name = UiText(L"回收站");
        if (!trashEmptyIcon_)
        {
            item->iconSource = icons_.LoadRecycleBinIcon(false, 256);
        }
        else
        {
            item->iconSource = (trashItemCount_ > 0 && trashFullIcon_)
                ? trashFullIcon_ : trashEmptyIcon_;
        }
        break;

    case DockItemKind::SystemTray:
        item->id = L"__lightdock_tray";
        item->name = UiText(L"系统托盘");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::SystemTray);
        break;

    case DockItemKind::SystemSettings:
        item->id = L"__lightdock_settings";
        item->name = UiText(L"系统设置");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Settings);
        break;

    case DockItemKind::ClockWidget:
    default:
        item->kind = DockItemKind::ClockWidget;
        item->id = L"__lightdock_clock";
        item->name = UiText(L"数字时钟");
        item->plate = DefaultClockPlate();
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Clock);
        break;
    }

    item->scale = 1.0f;
    item->scaleSpring.Reset(1.0f);
    item->bounceSpring.Reset(0.0f);
    return item;
}

bool App::HasBuiltInDockItem(DockItemKind kind) const
{
    return std::any_of(items_.begin(), items_.end(),
                       [kind](const std::unique_ptr<DockItem>& item)
                       {
                           return item->kind == kind;
                       });
}

void App::RefreshClock()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);

    const int hour = static_cast<int>(st.wHour);
    const int minute = static_cast<int>(st.wMinute);
    const int day = static_cast<int>(st.wYear) * 10000
        + static_cast<int>(st.wMonth) * 100
        + static_cast<int>(st.wDay);

    if (hour == clockHour_ && minute == clockMinute_ && day == clockDay_)
    {
        return;
    }

    clockHour_ = hour;
    clockMinute_ = minute;
    clockMonth_ = static_cast<int>(st.wMonth);
    clockDayOfMonth_ = static_cast<int>(st.wDay);
    clockDay_ = day;

    static constexpr const wchar_t* kWeekdaysZh[] =
    {
        L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"
    };
    static constexpr const wchar_t* kWeekdaysEn[] =
    {
        L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"
    };
    static constexpr const wchar_t* kMonthsEn[] =
    {
        L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
        L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"
    };

    const int dow = std::clamp(static_cast<int>(st.wDayOfWeek), 0, 6);
    const int month = std::clamp(static_cast<int>(st.wMonth), 1, 12);

    wchar_t label[64]{};
    if (config_.settings.englishLanguage)
    {
        swprintf(label, ARRAYSIZE(label), L"%02d:%02d · %ls, %ls %u",
                 hour, minute, kWeekdaysEn[dow], kMonthsEn[month - 1],
                 static_cast<unsigned>(st.wDay));
    }
    else
    {
        swprintf(label, ARRAYSIZE(label), L"%02d:%02d · %u月%u日 %ls",
                 hour, minute, static_cast<unsigned>(st.wMonth),
                 static_cast<unsigned>(st.wDay), kWeekdaysZh[dow]);
    }

    bool hasClock = false;
    for (auto& item : items_)
    {
        if (item->kind == DockItemKind::ClockWidget)
        {
            item->name = label;
            hasClock = true;
        }
    }

    if (hasClock)
    {
        needsRender_ = true;
    }
}

void App::OnTrashChanged()
{
    // Coalesce bursts even while a scan is in flight, without starving
    // updates during a long sequence of deletions.
    const auto now = std::chrono::steady_clock::now();
    if (trashBurstDeadline_ == std::chrono::steady_clock::time_point{})
    {
        trashBurstDeadline_ = now + std::chrono::seconds(4);
    }
    nextTrashQuery_ = (std::min)(now + std::chrono::milliseconds(750), trashBurstDeadline_);
}

void App::RefreshDownloadStack()
{
    auto pos = std::find_if(items_.begin(), items_.end(),
        [](const auto& item) { return item->IsDownloads(); });
    if (pos == items_.end() || !config_.settings.downloadDisplay)
    {
        previewFolders_.clear();
        return;
    }
    auto& item = **pos;
    const auto& folders = config_.settings.downloadFolders;
    if (downloadQuery_.valid())
    {
        if (downloadQuery_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        auto result = downloadQuery_.get();
        if (result.folders == folders)
        {
            previewFolders_ = std::move(result.folders);
            previewStamps_ = std::move(result.stamps);
            for (int i = 0; i < 3; ++i)
                item.collectionPreviewSources[i] = std::move(result.images[i]);
            item.ResetCollectionBitmaps();
            WakeAnimation();
        }
    }
    std::vector<ULONGLONG> stamps;
    for (const auto& path : folders) stamps.push_back(FolderWriteStamp(path));
    if (folders == previewFolders_ && stamps == previewStamps_) return;
    downloadQuery_ = QueueShellQuery<DownloadPreview>([folders, stamps] {
        DownloadPreview result;
        result.folders = folders;
        result.stamps = stamps;
        IconLoader loader;
        if (!loader.Initialize()) return result;
        std::vector<CollectionEntry> recent;
        for (const auto& path : folders)
        {
            auto batch = EnumerateFolderCollectionEntries(path, true);
            recent.insert(recent.end(), batch.begin(), batch.end());
        }
        std::stable_sort(recent.begin(), recent.end(), [](const auto& a, const auto& b) {
            return CompareFileTime(&a.created, &b.created) > 0;
        });
        int count = 0;
        for (const auto& entry : recent)
        {
            auto image = loader.LoadMediaThumbnail(entry.path, 256);
            if (!image) image = loader.Inspect(entry.path, 256).icon;
            if (image) result.images[count++] = std::move(image);
            if (count == 3) break;
        }
        return result;
    });
}

void App::RefreshTrash(bool force)
{
    if (!trashEmptyIcon_)
    {
        trashEmptyIcon_ = icons_.LoadRecycleBinIcon(false, 256);
    }
    if (!trashFullIcon_)
    {
        trashFullIcon_ = icons_.LoadRecycleBinIcon(true, 256);
    }

    // A shell scan can take seconds on large bins. Never wait for it on
    // the message thread, or queue a second scan while one is outstanding.
    const auto now = std::chrono::steady_clock::now();
    const bool wasFull = trashItemCount_ > 0;
    bool updateWidget = force;
    if (trashQuery_.valid()
        && trashQuery_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        const auto [count, bytes] = trashQuery_.get();
        if (count < 0)
        {
            nextTrashQuery_ = (std::min)(nextTrashQuery_, now + std::chrono::seconds(30));
        }
        else if (count != trashItemCount_ || bytes != trashTotalBytes_)
        {
            trashItemCount_ = count;
            trashTotalBytes_ = bytes;
            updateWidget = true;
        }
    }

    if (!trashQuery_.valid() && now >= nextTrashQuery_)
    {
        trashQuery_ = QueueShellQuery<std::pair<int64_t, int64_t>>([]() -> std::pair<int64_t, int64_t>
        {
            SHQUERYRBINFO info{};
            info.cbSize = sizeof(info);
            if (FAILED(SHQueryRecycleBinW(nullptr, &info)))
            {
                return {-1, -1};
            }
            return {info.i64NumItems, info.i64Size};
        });
        nextTrashQuery_ = now + (trashQuery_.valid()
            ? std::chrono::minutes(5) : std::chrono::seconds(30));
        trashBurstDeadline_ = {};
    }

    if (!updateWidget || trashItemCount_ < 0)
    {
        return;
    }
    const bool isFull = trashItemCount_ > 0;

    std::wstring label;
    if (!isFull)
    {
        label = config_.settings.englishLanguage
            ? L"Recycle Bin (Empty)" : L"回收站（空）";
    }
    else
    {
        const std::wstring sizeText = FormatByteSize(trashTotalBytes_);
        wchar_t buffer[96]{};
        if (config_.settings.englishLanguage)
        {
            swprintf(buffer, ARRAYSIZE(buffer),
                     L"Recycle Bin (%lld items · %ls)",
                     static_cast<long long>(trashItemCount_),
                     sizeText.c_str());
        }
        else
        {
            swprintf(buffer, ARRAYSIZE(buffer),
                     L"回收站（%lld 项 · %ls）",
                     static_cast<long long>(trashItemCount_),
                     sizeText.c_str());
        }
        label = buffer;
    }

    bool changed = false;
    for (auto& item : items_)
    {
        if (item->kind != DockItemKind::TrashWidget)
        {
            continue;
        }

        if (item->name != label)
        {
            item->name = label;
            changed = true;
        }

        if (force || wasFull != isFull || !item->iconSource)
        {
            ComPtr<IWICBitmap> chosen =
                (isFull && trashFullIcon_) ? trashFullIcon_ : trashEmptyIcon_;
            if (chosen)
            {
                item->iconSource = std::move(chosen);
                item->icon.Reset();
                item->iconBitmapScale = 0.0f;
                item->iconCornerFraction = -1.0f;
                changed = true;
            }
        }
    }

    if (changed)
    {
        needsRender_ = true;
    }
}

void App::EmptyTrash()
{
    if (trashItemCount_ <= 0)
    {
        return;
    }

    if (!QueueUserWorkItem(EmptyTrashWorker, nullptr, WT_EXECUTELONGFUNCTION))
    {
        SHEmptyRecycleBinW(window_.Handle(), nullptr, 0);
        OnTrashChanged();
    }
}

void App::OpenTrashProperties()
{
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_INVOKEIDLIST | SEE_MASK_ASYNCOK;
    info.hwnd = window_.Handle();
    info.lpVerb = L"properties";
    info.lpFile = L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}";
    info.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&info);
}

void App::ToggleBuiltInDockApp(DockItemKind kind)
{
    for (size_t i = 0; i < items_.size(); ++i)
    {
        if (items_[i]->kind == kind)
        {
            RemoveApplication(i);
            return;
        }
    }

    std::unique_ptr<DockItem> created = CreateBuiltInDockItem(kind);
    auto insertPos = items_.end();

    if (kind == DockItemKind::StartButton)
    {
        insertPos = items_.begin();
    }
    else if (kind == DockItemKind::SearchButton)
    {
        auto startIt = std::find_if(items_.begin(), items_.end(),
            [](const std::unique_ptr<DockItem>& existing)
            {
                return existing->kind == DockItemKind::StartButton;
            });
        insertPos = (startIt != items_.end()) ? std::next(startIt) : items_.begin();
    }
    else
    {
        insertPos = std::find_if(items_.begin(), items_.end(),
            [](const std::unique_ptr<DockItem>& existing)
            {
                return existing->kind == DockItemKind::RunningTransient;
            });
    }

    items_.insert(insertPos, std::move(created));
    RebuildItemPointers();

    if (kind == DockItemKind::ClockWidget)
    {
        clockDay_ = -1;
        RefreshClock();
    }
    else if (kind == DockItemKind::TrashWidget)
    {
        RefreshTrash(true);
    }

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::LoadItems()
{
    items_.clear();

    const std::wstring cacheDirectory = GetIconCacheDir();
    bool migratedPackagedPins = false;

    auto& sources = config_.settings.downloadFolders;
    if (sources.empty() && !DownloadsPath().empty())
    {
        sources.push_back(DownloadsPath());
        migratedPackagedPins = true;
    }
    if (!config_.settings.downloadsInitialized)
    {
        items_.push_back(CreateBuiltInDockItem(DockItemKind::DownloadsWidget));
        config_.settings.downloadsInitialized = true;
        migratedPackagedPins = true;
    }

    auto addBuiltInFromEntry = [&](DockItemKind kind, const AppEntry& entry)
    {
        if (HasBuiltInDockItem(kind))
        {
            return;
        }
        std::unique_ptr<DockItem> builtIn = CreateBuiltInDockItem(kind);
        if (config_.settings.builtInPlatesInitialized)
        {
            builtIn->plate = entry.plate;
        }
        if ((kind == DockItemKind::StartButton
             || kind == DockItemKind::SearchButton
             || kind == DockItemKind::SystemTray
             || kind == DockItemKind::SystemSettings)
            && !entry.iconFile.empty())
        {
            const std::wstring customPath = cacheDirectory + L"\\" + entry.iconFile;
            if (ComPtr<IWICBitmap> custom = icons_.LoadFromCache(customPath))
            {
                builtIn->iconFile = entry.iconFile;
                builtIn->iconSource = std::move(custom);
            }
        }
        items_.push_back(std::move(builtIn));
    };

    for (const AppEntry& entry : config_.apps)
    {
        if (entry.id == L"__lightdock_downloads"
            || (entry.collectionIsFolder && IsDownloadsPath(entry.targetPath)))
        {
            addBuiltInFromEntry(DockItemKind::DownloadsWidget, entry);
            if (entry.id != L"__lightdock_downloads") migratedPackagedPins = true;
            continue;
        }
        if (entry.id == L"__lightdock_start")
        {
            addBuiltInFromEntry(DockItemKind::StartButton, entry);
            continue;
        }
        if (entry.id == L"__lightdock_search")
        {
            addBuiltInFromEntry(DockItemKind::SearchButton, entry);
            continue;
        }
        if (entry.id == L"__lightdock_clock")
        {
            addBuiltInFromEntry(DockItemKind::ClockWidget, entry);
            continue;
        }
        if (entry.id == L"__lightdock_trash")
        {
            addBuiltInFromEntry(DockItemKind::TrashWidget, entry);
            continue;
        }
        if (entry.id == L"__lightdock_settings")
        {
            addBuiltInFromEntry(DockItemKind::SystemSettings, entry);
            continue;
        }
        if (entry.id == L"__lightdock_tray")
        {
            migratedPackagedPins = true;
            continue;
        }
        if (entry.isCollection)
        {
            auto item = std::make_unique<DockItem>();
            item->kind = DockItemKind::Collection;
            item->id = entry.id.empty()
                ? MakeStableId(L"collection:" + entry.targetPath + L":" + entry.name)
                : entry.id;
            item->name = entry.name.empty()
                ? std::wstring(UiText(L"合集")) : entry.name;
            item->targetPath = entry.targetPath;
            item->resolvedPath = entry.targetPath;
            item->collectionIsFolder = entry.collectionIsFolder;
            item->collectionColors = entry.collectionColors;
            item->collectionEntries = entry.collectionItems;
            item->plate = entry.plate;
            auto& plate = item->plate;
            if (plate.top.empty() || (plate.customBottom && plate.top == L"#26324A"
                                      && plate.bottom == L"#1A2336"))
            {
                plate.top = DefaultCollectionPlate().top;
                plate.bottom.clear();
                plate.customBottom = false;
            }
            item->iconSource = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::Collection);
            item->scale = 1.0f;
            item->scaleSpring.Reset(1.0f);
            item->bounceSpring.Reset(0.0f);
            RefreshCollectionPreview(*item, true);
            items_.push_back(std::move(item));
            continue;
        }
        auto item = std::make_unique<DockItem>();
        item->kind = DockItemKind::Pinned;

        item->id = entry.id;
        item->name = entry.name;
        item->targetPath = entry.targetPath;
        item->resolvedPath = entry.resolvedPath;
        item->arguments = entry.arguments;
        item->processName = entry.processName;
        item->appUserModelId = entry.appUserModelId;
        item->iconFile = entry.iconFile;
        item->plate = entry.plate;

        if (item->id.empty())
        {
            item->id = MakeStableId(item->targetPath);
        }

        if (item->resolvedPath.empty())
        {
            item->resolvedPath = item->targetPath;
        }

        // Repair path-only pins created by earlier versions. The original
        // icon/name/plate is kept; the saved AUMID survives MSIX updates.
        if (item->appUserModelId.empty()
            && AppLauncher::IsPackagedApplicationPath(item->resolvedPath))
        {
            item->appUserModelId =
                AppLauncher::ResolvePackagedAppId(item->resolvedPath);
            migratedPackagedPins |= !item->appUserModelId.empty();
        }

        // Icon cache first: never re-parse every executable on startup.
        const std::wstring cacheFile = cacheDirectory + L"\\" + item->iconFile;
        item->iconSource = icons_.LoadFromCache(cacheFile);

        if (!item->iconSource && FileExists(item->resolvedPath))
        {
            AppInfo info = icons_.Inspect(item->resolvedPath, 256);
            if (info.icon)
            {
                item->iconSource = info.icon;
                icons_.SaveToCache(info.icon.Get(), cacheFile);
            }
        }

        item->scale = 1.0f;
        item->scaleSpring.Reset(1.0f);
        item->bounceSpring.Reset(0.0f);

        items_.push_back(std::move(item));
    }

    if (!config_.settings.dockAppsInitialized)
    {
        if (!HasBuiltInDockItem(DockItemKind::StartButton))
        {
            items_.insert(items_.begin(),
                          CreateBuiltInDockItem(DockItemKind::StartButton));
        }
        if (!HasBuiltInDockItem(DockItemKind::SearchButton))
        {
            auto startIt = std::find_if(items_.begin(), items_.end(),
                [](const std::unique_ptr<DockItem>& existing)
                {
                    return existing->kind == DockItemKind::StartButton;
                });
            auto insertPos = (startIt != items_.end())
                ? std::next(startIt) : items_.begin();
            items_.insert(insertPos,
                          CreateBuiltInDockItem(DockItemKind::SearchButton));
        }
        if (!HasBuiltInDockItem(DockItemKind::ClockWidget))
        {
            items_.push_back(CreateBuiltInDockItem(DockItemKind::ClockWidget));
        }

        config_.settings.dockAppsInitialized = true;
        migratedPackagedPins = true;
    }

    if (!config_.settings.trashAppInitialized)
    {
        if (!HasBuiltInDockItem(DockItemKind::TrashWidget))
        {
            items_.push_back(CreateBuiltInDockItem(DockItemKind::TrashWidget));
        }

        config_.settings.trashAppInitialized = true;
        migratedPackagedPins = true;
    }

    if (!config_.settings.builtInPlatesInitialized)
    {
        config_.settings.builtInPlatesInitialized = true;
        migratedPackagedPins = true;
    }

    RebuildItemPointers();
    if (migratedPackagedPins)
    {
        SaveConfiguration();
    }
}

void App::RebuildItemPointers()
{

    // Preserve manual ordering within the launcher and running groups.
    std::stable_sort(items_.begin(), items_.end(), [](const auto& a, const auto& b) {
        if (a->group() != b->group()) return a->group() < b->group();
        return a->IsDownloads() && b->kind == DockItemKind::TrashWidget;
    });
    pointers_.clear();
    pointers_.reserve(items_.size());

    for (auto& item : items_)
    {
        pointers_.push_back(item.get());
    }
}

void App::SaveConfiguration() const
{
    DockConfig snapshot;
    snapshot.settings = config_.settings;
    snapshot.search = config_.search;
    snapshot.launcherPins = config_.launcherPins;
    snapshot.launcherHidden = config_.launcherHidden;
    snapshot.apps.reserve(items_.size());

    for (const auto& item : items_)
    {
        if (!IsPersistentDockKind(item->kind)
            || item->id == kExternalDragPreviewId)
        {
            continue;
        }

        AppEntry entry;
        entry.id = item->id;
        entry.name = item->name;
        entry.targetPath = item->targetPath;
        entry.resolvedPath = item->resolvedPath;
        entry.arguments = item->arguments;
        entry.processName = item->processName;
        entry.appUserModelId = item->appUserModelId;
        entry.iconFile = item->iconFile;
        entry.plate = item->plate;
        if (item->kind == DockItemKind::Collection)
        {
            entry.isCollection = true;
            entry.collectionIsFolder = item->collectionIsFolder;
            entry.collectionColors = item->collectionColors;
            entry.collectionItems = item->collectionEntries;
        }

        snapshot.apps.push_back(std::move(entry));
    }

    Config::Save(snapshot);
}

void App::AddApplication(const std::wstring& path,
                         const std::wstring& appUserModelId)
{
    if (path.empty())
    {
        return;
    }

    const std::wstring id = MakeStableId(path);
    AppInfo info = icons_.Inspect(path, 256);
    if (info.resolvedPath.empty())
    {
        info.resolvedPath = path;
    }

    std::wstring packagedAppId;
    if (AppLauncher::IsPackagedApplicationPath(info.resolvedPath))
    {
        // Pinning from the transient running section gives us the exact
        // Windows identity, even if the package exposes multiple apps.
        if (AppLauncher::MatchesPackagedAppId(
                info.resolvedPath, appUserModelId))
        {
            packagedAppId = appUserModelId;
        }

        if (packagedAppId.empty())
        {
            for (const auto& existing : items_)
            {
                if (existing->kind == DockItemKind::RunningTransient
                    && EqualsIgnoreCase(existing->resolvedPath,
                                        info.resolvedPath)
                    && AppLauncher::MatchesPackagedAppId(
                        info.resolvedPath, existing->runtimeAppUserModelId))
                {
                    packagedAppId = existing->runtimeAppUserModelId;
                    break;
                }
            }
        }

        if (packagedAppId.empty())
        {
            packagedAppId = AppLauncher::ResolvePackagedAppId(
                info.resolvedPath);
        }
    }

    for (const auto& existing : items_)
    {
        if (existing->kind != DockItemKind::Pinned)
        {
            continue;
        }

        const bool samePackageApp = !packagedAppId.empty()
            && (EqualsIgnoreCase(
                    existing->appUserModelId, packagedAppId)
                || (existing->appUserModelId.empty()
                    && AppLauncher::MatchesPackagedAppId(
                        existing->resolvedPath, packagedAppId)));
        if (samePackageApp && existing->appUserModelId.empty())
        {
            // Old versioned EXE path still identifies the same app.
            existing->appUserModelId = packagedAppId;
            SaveConfiguration();
        }
        if (existing->id == id || samePackageApp)
        {
            return; // already pinned; do not duplicate after MSIX updates
        }
    }

    if (info.processName.empty())
    {
        info.processName = GetFileName(info.resolvedPath);
    }

    if (info.name.empty())
    {
        info.name = GetFileStem(info.resolvedPath);
    }

    // A shortcut already carries its own arguments; passing them again would
    // duplicate them.
    if (GetFileExtension(path) == L".lnk")
    {
        info.arguments.clear();
    }

    auto item = std::make_unique<DockItem>();
    item->kind = DockItemKind::Pinned;
    item->id = id;
    item->name = info.name;
    item->targetPath = path;
    item->resolvedPath = info.resolvedPath;
    item->arguments = info.arguments;
    item->processName = info.processName;
    item->appUserModelId = packagedAppId;

    // Readable cache name so the icons directory can be browsed: the
    // executable's stem plus a short stable suffix, e.g.
    // "explorer_3f2a1b0c.png". Characters outside the safe ASCII set
    // (Chinese names and the like) collapse to underscores; a stem made of
    // nothing else falls back to "app" so the name never turns into hash
    // soup.
    std::wstring readable;
    for (wchar_t ch : GetFileStem(info.resolvedPath))
    {
        const bool safe = (ch >= L'0' && ch <= L'9')
            || (ch >= L'A' && ch <= L'Z')
            || (ch >= L'a' && ch <= L'z')
            || ch == L'-' || ch == L'_';

        readable.push_back(safe ? ch : L'_');
    }

    if (readable.find_first_not_of(L'_') == std::wstring::npos)
    {
        readable = L"app";
    }

    item->iconFile = readable.substr(0, 24) + L"_" + id.substr(0, 8) + L".png";
    item->iconSource = info.icon;

    if (item->iconSource)
    {
        // Choose a useful first-run appearance from the alpha silhouette.
        // Pure circles can occupy the full slot cleanly without a plate;
        // everything else gets a rounded plate with the global fill ratio.
        const bool circular = icons_.IsCircularIcon(item->iconSource.Get());
        item->plate.enabled = !circular;

        icons_.SaveToCache(item->iconSource.Get(),
                           GetIconCacheDir() + L"\\" + item->iconFile);
    }

    item->scale = 1.0f;
    item->scaleSpring.Reset(1.0f);
    item->bounceSpring.Reset(0.0f);

    // If this app is currently represented by a temporary running icon,
    // pinning it moves it into the persistent launcher section instead of
    // leaving a duplicate on the right.
    items_.erase(
        std::remove_if(items_.begin(), items_.end(),
            [&](const std::unique_ptr<DockItem>& existing)
            {
                return existing->kind == DockItemKind::RunningTransient
                    && (EqualsIgnoreCase(existing->resolvedPath,
                                         info.resolvedPath)
                        || EqualsIgnoreCase(existing->targetPath,
                                            info.resolvedPath)
                        || (!packagedAppId.empty()
                            && EqualsIgnoreCase(
                                existing->runtimeAppUserModelId,
                                packagedAppId)));
            }),
        items_.end());

    auto transientBegin = std::find_if(
        items_.begin(), items_.end(),
        [](const std::unique_ptr<DockItem>& existing)
        {
            return existing->kind == DockItemKind::RunningTransient;
        });
    items_.insert(transientBegin, std::move(item));
    RebuildItemPointers();

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::RemoveApplication(size_t index)
{
    if (index >= items_.size()
        || !IsPersistentDockKind(items_[index]->kind))
    {
        return;
    }

    const DockItemKind removedKind = items_[index]->kind;
    const std::wstring iconFile = items_[index]->iconFile;
    std::vector<CollectionEntry> removedCollectionEntries;
    if (removedKind == DockItemKind::Collection
        && !items_[index]->collectionIsFolder)
    {
        removedCollectionEntries = items_[index]->collectionEntries;
    }

    items_.erase(items_.begin() + static_cast<ptrdiff_t>(index));
    RebuildItemPointers();

    if (removedKind == DockItemKind::Pinned && !iconFile.empty())
    {
        DeleteFileIfExists(GetIconCacheDir() + L"\\" + iconFile);
    }
    for (const CollectionEntry& sub : removedCollectionEntries)
    {
        if (!sub.iconFile.empty())
        {
            DeleteFileIfExists(GetIconCacheDir() + L"\\" + sub.iconFile);
        }
    }

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::LaunchApplication(size_t index, bool forceNewInstance)
{
    if (index >= items_.size())
    {
        return;
    }

    DockItem& item = *items_[index];
    if (item.hasAttention)
    {
        ClearItemAttention(item);
    }

    auto triggerBounce = [&]()
    {
        item.launching = true;
        item.launchElapsed = 0.0;
        item.launchBouncesRemaining = 1;
        item.bounceTimer = 0.0f;
        item.bounceSpring.Reset(0.0f);
        WakeAnimation();
    };
    triggerBounce();

    // Windows 11 never lets its Start menu / search flyout be moved next to
    // the Dock, so both buttons open LightDock's own launcher instead. It
    // lists the same apps (shell:AppsFolder) and points at the icon.
    if (item.kind == DockItemKind::StartButton)
    {
        ToggleLauncher(Launcher::Mode::Start, index);
        return;
    }

    if (item.kind == DockItemKind::SearchButton)
    {
        ToggleLauncher(Launcher::Mode::Search, index);
        return;
    }

    if (item.kind == DockItemKind::ClockWidget)
    {
        HINSTANCE res = ShellExecuteW(
            nullptr, L"open", L"ms-clock:", nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<intptr_t>(res) <= 32)
        {
            ShellExecuteW(nullptr, L"open", L"ms-settings:dateandtime",
                          nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }

    if (item.kind == DockItemKind::TrashWidget)
    {
        ShellExecuteW(nullptr, L"open", L"explorer.exe",
                      L"shell:RecycleBinFolder", nullptr, SW_SHOWNORMAL);
        return;
    }

    if (item.kind == DockItemKind::SystemTray)
    {
        ToggleSystemTrayPeek();
        return;
    }

    if (item.kind == DockItemKind::SystemSettings)
    {
        if (!forceNewInstance && !item.windows.empty()
            && AppLauncher::ActivateWindow(item.windows.front().hwnd))
        {
            return;
        }
        ShellExecuteW(nullptr, L"open", L"ms-settings:",
                      nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }

    if (item.kind == DockItemKind::Collection || item.IsDownloads())
    {
        OpenCollectionMenu(index);
        return;
    }

    // Check before the cached taskbar list: it may only contain a second
    // Weixin login window while the signed-in main window is in the tray.
    if (!forceNewInstance)
    {
        const auto& executable = item.resolvedPath.empty()
            ? item.targetPath : item.resolvedPath;
        if (HWND main = AppLauncher::FindWeChatMainWindow(executable))
        {
            AppLauncher::ActivateWindow(main);
            return;
        }
    }

    if (item.kind == DockItemKind::RunningTransient)
    {
        if (!forceNewInstance
            && !item.windows.empty()
            && AppLauncher::ActivateWindow(item.windows.front().hwnd))
        {
            return;
        }

        const std::wstring& path = item.resolvedPath.empty()
            ? item.targetPath : item.resolvedPath;
        if (AppLauncher::IsPackagedApplicationPath(path))
        {
            const std::wstring appId = AppLauncher::MatchesPackagedAppId(
                path, item.runtimeAppUserModelId)
                ? item.runtimeAppUserModelId
                : AppLauncher::ResolvePackagedAppId(path);
            if (!appId.empty())
            {
                AppLauncher::LaunchPackagedApp(appId, {});
            }
        }
        else
        {
            const std::wstring args =
                (forceNewInstance
                 && EqualsIgnoreCase(GetFileName(path), L"Code.exe"))
                ? L"--new-window" : L"";
            AppLauncher::Launch(path, args);
        }
        return;
    }

    if (!forceNewInstance)
    {
        if (!item.windows.empty()
            && AppLauncher::ActivateWindow(item.windows.front().hwnd))
        {
            return;
        }

        if (item.running
            && AppLauncher::ActivateRunningWindow(item.processName))
        {
            return;
        }
    }

    const std::wstring& launchPath = item.resolvedPath.empty()
        ? item.targetPath : item.resolvedPath;
    const std::wstring effectiveArgs = !item.arguments.empty()
        ? item.arguments
        : ((forceNewInstance
            && EqualsIgnoreCase(item.processName, L"Code.exe"))
           ? std::wstring(L"--new-window") : std::wstring());
    bool launched = false;
    if (AppLauncher::IsPackagedApplicationPath(launchPath))
    {
        if (!AppLauncher::MatchesPackagedAppId(
                launchPath, item.appUserModelId))
        {
            item.appUserModelId =
                AppLauncher::ResolvePackagedAppId(launchPath);
            if (!item.appUserModelId.empty())
            {
                SaveConfiguration();
            }
        }

        if (!item.appUserModelId.empty())
        {
            launched = AppLauncher::LaunchPackagedApp(
                item.appUserModelId, effectiveArgs);
        }

        if (!launched)
        {
            // Never attempt ShellExecute on an MSIX WindowsApps EXE: Windows
            // denies access because app activation belongs to the package.
            ShowAlert(UiText(L"无法打开应用"),
                UiText(L"无法启动该 Windows 打包应用。请确认应用仍已安装；"
                       L"若此程序来自旧版本，可先运行应用，再从 Dock 重新固定。"),
                L"好", nullptr);
        }
    }
    else
    {
        launched = AppLauncher::Launch(item.targetPath, effectiveArgs);
    }

    if (!launched)
    {
        item.launching = false;
        item.launchBouncesRemaining = 0;
        item.bounceSpring.Reset(0.0f);
    }

    WakeAnimation();
}

void App::RefreshCollectionPreview(DockItem& item, bool forceFolderRescan)
{
    if (item.kind != DockItemKind::Collection)
    {
        return;
    }

    const std::wstring cacheDir = GetIconCacheDir();
    if (item.collectionIsFolder)
    {
        const ULONGLONG stamp = FolderWriteStamp(item.targetPath);
        if (!forceFolderRescan && stamp != 0 && stamp == item.collectionFolderStamp
            && !item.collectionEntries.empty())
        {
            return;
        }
        item.collectionFolderStamp = stamp;
        item.collectionEntries = EnumerateFolderCollectionEntries(item.targetPath);

        for (size_t i = 0; i < 4; ++i)
        {
            item.collectionPreviewSources[i].Reset();
            if (i < item.collectionEntries.size())
            {
                AppInfo info = icons_.Inspect(item.collectionEntries[i].path, 128);
                item.collectionPreviewSources[i] = std::move(info.icon);
            }
        }
    }
    else
    {
        for (size_t i = 0; i < 4; ++i)
        {
            item.collectionPreviewSources[i].Reset();
            if (i >= item.collectionEntries.size())
            {
                continue;
            }
            CollectionEntry& entry = item.collectionEntries[i];
            ComPtr<IWICBitmap> bmp;
            if (!entry.iconFile.empty())
            {
                bmp = icons_.LoadFromCache(cacheDir + L"\\" + entry.iconFile);
            }
            if (!bmp)
            {
                const std::wstring& inspectPath = !entry.path.empty()
                    ? entry.path : entry.resolvedPath;
                if (!inspectPath.empty())
                {
                    bmp = icons_.Inspect(inspectPath, 128).icon;
                    if (bmp)
                    {
                        if (entry.iconFile.empty())
                        {
                            entry.iconFile = MakeCollectionIconFile(inspectPath);
                        }
                        icons_.SaveToCache(bmp.Get(),
                                           cacheDir + L"\\" + entry.iconFile);
                    }
                }
            }
            item.collectionPreviewSources[i] = std::move(bmp);
        }
    }

    item.ResetCollectionBitmaps();
    needsRender_ = true;
}

std::wstring App::NextCollectionName() const
{
    std::wstring base = UiText(L"新建合集");
    std::wstring defaultName = base;
    int suffix = 2;
    auto existsName = [&](const std::wstring& test)
    {
        return std::any_of(items_.begin(), items_.end(),
            [&](const std::unique_ptr<DockItem>& existing)
            {
                return existing->kind == DockItemKind::Collection
                    && EqualsIgnoreCase(existing->name, test);
            });
    };
    while (existsName(defaultName))
    {
        defaultName = base + L" " + std::to_wstring(suffix++);
    }
    return defaultName;
}

bool App::ShowCreateCollectionDialog()
{
    if (!window_.Handle())
    {
        return false;
    }

    const std::wstring defaultName = NextCollectionName();

    struct DraftEntry
    {
        CollectionEntry entry;
        ComPtr<IWICBitmap> icon;
        bool iconDirty = false;
    };

    std::wstring name = defaultName;
    std::wstring folderPath;
    int mode = 0; // 0 = custom, 1 = folder
    bool userEditedName = false;
    bool closed = false;
    bool created = false;
    std::vector<DraftEntry> customEntries;
    std::vector<DraftEntry> folderPreviewEntries;

    ComPtr<IWICBitmap> headerGlyph = CreateSystemDockGlyph(
        icons_.Factory(), SystemDockGlyph::Collection);

    auto cleanSubtitlePath = [](const std::wstring& filePath) -> std::wstring
    {
        std::wstring parent = GetParentDirectory(filePath);
        while (parent.size() > 3
               && (parent.back() == L'\\' || parent.back() == L'/'))
        {
            parent.pop_back();
        }
        return parent;
    };

    auto loadFolderPreview = [&](const std::wstring& dir)
    {
        folderPreviewEntries.clear();
        if (!IsDirectoryPath(dir))
        {
            return;
        }
        std::vector<CollectionEntry> scanned =
            EnumerateFolderCollectionEntries(dir);
        const size_t limit = (std::min)(
            scanned.size(), static_cast<size_t>(30));
        folderPreviewEntries.reserve(limit);
        for (size_t i = 0; i < limit; ++i)
        {
            DraftEntry d;
            d.entry = std::move(scanned[i]);
            d.icon = icons_.Inspect(d.entry.path, 48).icon;
            folderPreviewEntries.push_back(std::move(d));
        }
    };

    auto addDraftPaths = [&](const std::vector<std::wstring>& paths)
    {
        for (const std::wstring& rawPath : paths)
        {
            if (rawPath.empty())
            {
                continue;
            }
            const bool isDir = IsDirectoryPath(rawPath);
            const std::wstring normalized = isDir
                ? NormalizeFolderPath(rawPath) : rawPath;

            const bool duplicate = std::any_of(
                customEntries.begin(), customEntries.end(),
                [&](const DraftEntry& existing)
                {
                    return EqualsIgnoreCase(existing.entry.path, normalized);
                });
            if (duplicate)
            {
                continue;
            }

            DraftEntry draft;
            draft.entry.path = normalized;
            if (isDir)
            {
                draft.entry.resolvedPath = normalized;
                draft.entry.name = GetFileName(normalized);
                if (draft.entry.name.empty())
                {
                    draft.entry.name = GetShellDisplayName(normalized);
                }
                if (draft.entry.name.empty())
                {
                    draft.entry.name = normalized;
                }
                draft.icon = icons_.Inspect(normalized, 128).icon;
            }
            else
            {
                AppInfo info = icons_.Inspect(normalized, 128);
                draft.entry.resolvedPath = info.resolvedPath.empty()
                    ? normalized : info.resolvedPath;
                draft.entry.arguments = GetFileExtension(normalized) == L".lnk"
                    ? std::wstring() : info.arguments;
                draft.entry.name = info.name;
                if (draft.entry.name.empty())
                {
                    draft.entry.name = FriendlyCollectionItemName(
                        GetFileName(normalized), false);
                }
                draft.icon = std::move(info.icon);
            }
            customEntries.push_back(std::move(draft));
        }
    };

    ui::Form form;
    form.AddPage(UiText(L"合集"));
    form.AddSection();
    form.AddHeader(
        [&]() -> IWICBitmapSource* { return headerGlyph.Get(); },
        [&]() { return name.empty() ? std::wstring(UiText(L"新建合集")) : name; },
        [&]() -> std::wstring
        {
            if (mode == 1)
            {
                return folderPath.empty()
                    ? std::wstring(UiText(L"文件夹合集（未选择目录）"))
                    : folderPath;
            }
            return std::wstring(UiText(L"自定义合集 · "))
                + std::to_wstring(customEntries.size())
                + UiText(L" 项");
        },
        48.0f);

    form.AddSection(UiText(L"合集设置"));
    ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &name);
    ui::Form::Control& typeChoice = form.AddChoice(
        UiText(L"合集类型"), &mode,
        {
            UiText(L"自定义合集（多来源手动添加）"),
            UiText(L"监控文件夹（自动同步目录变化）"),
        });

    ui::Form::Control* pathControl = nullptr;
    pathControl = &form.AddEdit(
        UiText(L"监控文件夹"), &folderPath, UiText(L"浏览…"),
        [&]()
        {
            const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
            if (picked.empty())
            {
                return;
            }
            const std::wstring norm = NormalizeFolderPath(picked);
            form.SetText(*pathControl, norm);
            if (!userEditedName || name.empty())
            {
                const std::wstring leaf = GetFileName(norm);
                if (!leaf.empty())
                {
                    form.SetText(nameField, leaf);
                }
            }
            loadFolderPreview(norm);
            form.Refresh();
        });
    pathControl->enabled = [&]() { return mode == 1; };

    form.AddSection(
        UiText(L"添加条目"),
        UiText(L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”"));
    form.AddAction(
        UiText(L"添加文件"), UiText(L"添加文件…"),
        [&]()
        {
            const std::vector<std::wstring> files = PickCollectionFiles();
            if (!files.empty())
            {
                addDraftPaths(files);
                form.Refresh();
            }
        }).enabled = [&]() { return mode == 0; };

    form.AddSection(UiText(L"合集内容"));
    ui::Form::Control& listCtrl = form.AddItemList(
        UiText(L"暂无条目：可拖入文件到这里"),
        [&]()
        {
            std::vector<ui::Form::ListItem> out;
            const std::vector<DraftEntry>& src =
                (mode == 1) ? folderPreviewEntries : customEntries;
            out.reserve(src.size());
            for (const DraftEntry& d : src)
            {
                ui::Form::ListItem li;
                li.title = d.entry.name;
                li.subtitle = cleanSubtitlePath(d.entry.path);
                li.icon = AsBitmapSource(d.icon.Get());
                out.push_back(std::move(li));
            }
            return out;
        },
        [&](size_t idx)
        {
            if (mode == 0 && idx < customEntries.size())
            {
                customEntries.erase(
                    customEntries.begin() + static_cast<ptrdiff_t>(idx));
            }
        });
    listCtrl.dynamicEmptyText = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"暂无目录：可选择或拖入文件夹到这里"))
            : std::wstring(UiText(L"暂无条目：可拖入文件到这里"));
    };
    listCtrl.dynamicEmptySubtext = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"此模式自动监控整个文件夹内容并实时同步，不是批量导入"))
            : std::wstring(UiText(L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」"));
    };
    listCtrl.dynamicDropFooter = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"拖入其他文件夹可切换监控目录"))
            : std::wstring(UiText(L"可继续拖入文件到这里添加"));
    };
    listCtrl.listEditable = [&]() { return mode == 0; };
    listCtrl.editButtonText = UiText(L"编辑");
    listCtrl.onListReorder = [&](size_t from, size_t to)
    {
        if (mode != 0 || from >= customEntries.size()
            || to >= customEntries.size() || from == to)
        {
            return;
        }
        if (from < to)
        {
            std::rotate(customEntries.begin() + static_cast<ptrdiff_t>(from),
                        customEntries.begin() + static_cast<ptrdiff_t>(from + 1),
                        customEntries.begin() + static_cast<ptrdiff_t>(to + 1));
        }
        else
        {
            std::rotate(customEntries.begin() + static_cast<ptrdiff_t>(to),
                        customEntries.begin() + static_cast<ptrdiff_t>(from),
                        customEntries.begin() + static_cast<ptrdiff_t>(from + 1));
        }
    };
    listCtrl.onListEdit = [&](size_t idx)
    {
        if (mode == 0 && idx < customEntries.size())
        {
            ShowEditCollectionEntryDialog(
                form.Handle(),
                customEntries[idx].entry,
                customEntries[idx].icon,
                customEntries[idx].iconDirty);
        }
    };

    form.onDropFiles = [&](const std::vector<std::wstring>& dropped)
    {
        if (mode == 1)
        {
            std::wstring chosenDir;
            std::wstring chosenLeaf;
            for (const std::wstring& raw : dropped)
            {
                if (IsDirectoryPath(raw))
                {
                    chosenDir = NormalizeFolderPath(raw);
                    break;
                }
                if (GetFileExtension(raw) == L".lnk")
                {
                    std::wstring resolved;
                    std::wstring args;
                    if (ResolveShortcut(raw, resolved, args)
                        && IsDirectoryPath(resolved))
                    {
                        chosenDir = NormalizeFolderPath(resolved);
                        chosenLeaf = GetFileStem(raw);
                        break;
                    }
                }
            }
            if (!chosenDir.empty())
            {
                form.SetText(*pathControl, chosenDir);
                if (!userEditedName || name.empty())
                {
                    const std::wstring label = !chosenLeaf.empty()
                        ? chosenLeaf : GetFileName(chosenDir);
                    if (!label.empty())
                    {
                        form.SetText(nameField, label);
                    }
                }
                loadFolderPreview(chosenDir);
            }
        }
        else
        {
            addDraftPaths(dropped);
        }
    };

    constexpr int kBtnCreate = 1;
    constexpr int kBtnCancel = 2;
    constexpr int kBtnClear = 3;

    form.AddButton(kBtnClear, UiText(L"清空列表"), ui::ButtonRole::Normal, true);
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnCreate, UiText(L"创建合集"), ui::ButtonRole::Primary);

    form.onChange = [&](ui::Form::Control& c)
    {
        if (&c == &nameField)
        {
            userEditedName = true;
        }
        else if (&c == &typeChoice)
        {
            if (mode == 1 && !folderPath.empty())
            {
                loadFolderPreview(NormalizeFolderPath(folderPath));
            }
            form.Refresh();
        }
        else if (&c == pathControl && mode == 1)
        {
            loadFolderPreview(NormalizeFolderPath(folderPath));
            form.Refresh();
        }
    };
    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnClear)
        {
            if (mode == 0)
            {
                customEntries.clear();
                form.Refresh();
            }
            return;
        }
        if (id == kBtnCreate)
        {
            if (mode == 1)
            {
                const std::wstring norm = NormalizeFolderPath(folderPath);
                if (!IsDirectoryPath(norm))
                {
                    ShowAlert(UiText(L"请选择有效文件夹"),
                              UiText(L"文件夹合集需要指定一个存在的本地目录。"),
                              L"好", nullptr);
                    return;
                }
                std::wstring finalName = name;
                if (finalName.empty())
                {
                    finalName = GetFileName(norm);
                }
                AddFolderCollection(norm, finalName);
                created = true;
                closed = true;
                return;
            }

            std::wstring finalName = name;
            if (finalName.empty())
            {
                finalName = defaultName;
            }

            const std::wstring seed = L"custom_collection_"
                + std::to_wstring(GetTickCount64()) + L"_" + finalName;
            const std::wstring cacheDir = GetIconCacheDir();

            auto item = std::make_unique<DockItem>();
            item->kind = DockItemKind::Collection;
            item->id = MakeStableId(seed);
            item->name = finalName;
            item->collectionIsFolder = false;
            item->plate = DefaultCollectionPlate();
            item->iconSource = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::Collection);
            item->scale = 1.0f;
            item->scaleSpring.Reset(1.0f);
            item->bounceSpring.Reset(0.0f);
            item->bounceSpring.AddImpulse(-8.0f * dockScale_);

            for (DraftEntry& draft : customEntries)
            {
                if (draft.icon)
                {
                    if (draft.iconDirty || draft.entry.iconFile.empty())
                    {
                        const std::wstring stamp = draft.iconDirty
                            ? (L"_" + std::to_wstring(GetTickCount64()))
                            : std::wstring();
                        draft.entry.iconFile =
                            MakeCollectionIconFile(draft.entry.path + stamp);
                    }
                    icons_.SaveToCache(
                        draft.icon.Get(),
                        cacheDir + L"\\" + draft.entry.iconFile);
                }
                item->collectionEntries.push_back(std::move(draft.entry));
            }
            RefreshCollectionPreview(*item, false);

            auto transientBegin = std::find_if(
                items_.begin(), items_.end(),
                [](const std::unique_ptr<DockItem>& existing)
                {
                    return existing->kind == DockItemKind::RunningTransient;
                });
            items_.insert(transientBegin, std::move(item));
            RebuildItemPointers();

            SaveConfiguration();
            UpdateSurfaceAndGeometry();
            RepositionWindow();
            WakeAnimation();

            created = true;
            closed = true;
        }
    };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"添加合集");
    options.width = 560.0f;
    options.height = 580.0f;
    options.navigation = ui::Navigation::None;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        return false;
    }

    RunModal(form.Handle(), closed);
    form.Destroy();
    return created;
}

bool App::ShowEditCollectionEntryDialog(HWND parentOwner,
                                        CollectionEntry& entry,
                                        ComPtr<IWICBitmap>& icon,
                                        bool& iconDirty)
{
    HWND owner = (parentOwner && IsWindow(parentOwner))
        ? parentOwner : window_.Handle();
    if (!owner)
    {
        return false;
    }

    std::wstring name = entry.name;
    ComPtr<IWICBitmap> draftIcon = icon;
    bool localIconDirty = false;
    std::wstring iconLabel = draftIcon
        ? std::wstring(UiText(L"当前图标"))
        : std::wstring(UiText(L"默认图标"));
    bool saved = false;
    bool closed = false;

    ui::Form form;
    form.AddPage(UiText(L"编辑条目"));
    form.AddSection();
    form.AddHeader(
        [&]() -> IWICBitmapSource* { return draftIcon.Get(); },
        [&]() { return name.empty() ? entry.name : name; },
        [&]() { return entry.path; },
        44.0f);

    form.AddSection(UiText(L"条目设置"));
    form.AddEdit(UiText(L"名称"), &name);

    ui::Form::Control* iconControl = nullptr;
    iconControl = &form.AddEdit(
        UiText(L"图标"), &iconLabel, UiText(L"浏览…"),
        [&]()
        {
        const COMDLG_FILTERSPEC filters[] =
        {
            {L"图片或程序 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif; *.exe; *.lnk)",
             L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.exe;*.lnk"},
            {L"图片或 ICO (*.png; *.ico; *.jpg; *.bmp)",
             L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
            {L"所有文件 (*.*)", L"*.*"},
        };
        const std::wstring path = PickFile(
            UiText(L"选择图标"), filters, ARRAYSIZE(filters));
        if (path.empty())
        {
            return;
        }

        ComPtr<IWICBitmap> chosen;
        const std::wstring ext = GetFileExtension(path);
        if (EqualsIgnoreCase(ext, L".png")
            || EqualsIgnoreCase(ext, L".ico")
            || EqualsIgnoreCase(ext, L".jpg")
            || EqualsIgnoreCase(ext, L".jpeg")
            || EqualsIgnoreCase(ext, L".bmp")
            || EqualsIgnoreCase(ext, L".webp")
            || EqualsIgnoreCase(ext, L".gif"))
        {
            chosen = icons_.LoadImageFile(path, 256);
        }
        if (!chosen)
        {
            chosen = icons_.Inspect(path, 256).icon;
        }

        if (chosen)
        {
            draftIcon = std::move(chosen);
            localIconDirty = true;
            form.SetText(*iconControl, GetFileName(path));
            form.Refresh();
        }
    });
    iconControl->readOnly = true;
    iconControl->secondaryButtonText = UiText(L"从图标库选择");
    iconControl->onSecondaryButton = [&]()
    {
        ComPtr<IWICBitmap> chosen;
        std::wstring label;
        if (ShowIconLibraryPicker(form.Handle(), chosen, label) && chosen)
        {
            draftIcon = std::move(chosen);
            localIconDirty = true;
            form.SetText(*iconControl,
                         std::wstring(UiText(L"图标库：")) + label);
            form.Refresh();
        }
    };

    constexpr int kBtnOk = 1;
    constexpr int kBtnCancel = 2;
    constexpr int kBtnResetIcon = 3;

    form.AddButton(kBtnResetIcon, UiText(L"恢复默认图标"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnOk, UiText(L"确定"), ui::ButtonRole::Primary);

    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnResetIcon)
        {
            draftIcon = icons_.Inspect(entry.path, 128).icon;
            localIconDirty = true;
            form.SetText(*iconControl, UiText(L"默认图标"));
            form.Refresh();
            return;
        }
        if (id == kBtnOk)
        {
            if (!name.empty())
            {
                entry.name = name;
            }
            if (localIconDirty)
            {
                icon = std::move(draftIcon);
                iconDirty = true;
            }
            saved = true;
            closed = true;
        }
    };

    ui::Form::Options options;
    options.owner = owner;
    options.instance = instance_;
    options.title = UiText(L"编辑合集条目");
    options.width = 520.0f;
    options.height = 300.0f;
    options.navigation = ui::Navigation::None;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        return false;
    }

    const bool hadParentEnabled =
        (parentOwner && IsWindow(parentOwner))
            ? (EnableWindow(parentOwner, FALSE) == FALSE)
            : false;
    RunModal(form.Handle(), closed);
    if (parentOwner && IsWindow(parentOwner))
    {
        EnableWindow(parentOwner, hadParentEnabled ? TRUE : FALSE);
        SetForegroundWindow(parentOwner);
    }
    form.Destroy();
    return saved;
}

void App::AddFolderCollection(const std::wstring& folderPath,
                              const std::wstring& customName,
                              int insertIndex)
{
    const std::wstring normalized = NormalizeFolderPath(folderPath);
    if (!IsDirectoryPath(normalized))
    {
        return;
    }

    for (const auto& existing : items_)
    {
        if (existing->kind == DockItemKind::Collection
            && existing->collectionIsFolder
            && EqualsIgnoreCase(existing->targetPath, normalized))
        {
            existing->bounceSpring.AddImpulse(-8.0f * dockScale_);
            WakeAnimation();
            return;
        }
    }

    std::wstring label = customName;
    if (label.empty())
    {
        label = GetFileName(normalized);
        if (label.empty())
        {
            label = GetShellDisplayName(normalized);
        }
        if (label.empty())
        {
            label = normalized;
        }
    }

    auto item = std::make_unique<DockItem>();
    item->kind = DockItemKind::Collection;
    item->id = MakeStableId(L"folder_collection:" + normalized);
    item->name = label;
    item->targetPath = normalized;
    item->resolvedPath = normalized;
    item->collectionIsFolder = true;
    item->plate = DefaultCollectionPlate();
    item->iconSource = CreateSystemDockGlyph(
        icons_.Factory(), SystemDockGlyph::Collection);
    item->scale = 1.0f;
    item->scaleSpring.Reset(1.0f);
    item->bounceSpring.Reset(0.0f);
    item->bounceSpring.AddImpulse(-8.0f * dockScale_);
    RefreshCollectionPreview(*item, true);

    auto transientBegin = std::find_if(
        items_.begin(), items_.end(),
        [](const std::unique_ptr<DockItem>& existing)
        {
            return existing->kind == DockItemKind::RunningTransient;
        });
    const int maxInsert = static_cast<int>(
        std::distance(items_.begin(), transientBegin));
    auto insertPos = (insertIndex >= 0)
        ? items_.begin() + std::clamp(insertIndex, 0, maxInsert)
        : transientBegin;
    items_.insert(insertPos, std::move(item));
    RebuildItemPointers();

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::AddPathsToCollection(size_t collectionIndex,
                               const std::vector<std::wstring>& paths)
{
    if (collectionIndex >= items_.size()
        || items_[collectionIndex]->kind != DockItemKind::Collection
        || items_[collectionIndex]->collectionIsFolder
        || paths.empty())
    {
        return;
    }

    DockItem& collection = *items_[collectionIndex];
    const std::wstring cacheDir = GetIconCacheDir();
    bool addedAny = false;

    for (const std::wstring& rawPath : paths)
    {
        if (rawPath.empty())
        {
            continue;
        }

        const bool isDir = IsDirectoryPath(rawPath);
        const std::wstring normalized = isDir
            ? NormalizeFolderPath(rawPath) : rawPath;

        const bool duplicate = std::any_of(
            collection.collectionEntries.begin(),
            collection.collectionEntries.end(),
            [&](const CollectionEntry& existing)
            {
                return EqualsIgnoreCase(existing.path, normalized);
            });
        if (duplicate)
        {
            continue;
        }

        CollectionEntry entry;
        entry.path = normalized;

        if (isDir)
        {
            entry.resolvedPath = normalized;
            entry.name = GetFileName(normalized);
            if (entry.name.empty())
            {
                entry.name = GetShellDisplayName(normalized);
            }
            if (entry.name.empty())
            {
                entry.name = normalized;
            }
            AppInfo info = icons_.Inspect(normalized, 128);
            if (info.icon)
            {
                entry.iconFile = MakeCollectionIconFile(normalized);
                icons_.SaveToCache(info.icon.Get(),
                                   cacheDir + L"\\" + entry.iconFile);
            }
        }
        else
        {
            AppInfo info = icons_.Inspect(normalized, 128);
            entry.resolvedPath = info.resolvedPath.empty()
                ? normalized : info.resolvedPath;
            entry.arguments = GetFileExtension(normalized) == L".lnk"
                ? std::wstring() : info.arguments;
            entry.name = info.name;
            if (entry.name.empty())
            {
                entry.name = FriendlyCollectionItemName(
                    GetFileName(normalized), false);
            }
            if (info.icon)
            {
                entry.iconFile = MakeCollectionIconFile(normalized);
                icons_.SaveToCache(info.icon.Get(),
                                   cacheDir + L"\\" + entry.iconFile);
            }
        }

        collection.collectionEntries.push_back(std::move(entry));
        addedAny = true;
    }

    if (addedAny)
    {
        RefreshCollectionPreview(collection, false);
        collection.bounceSpring.AddImpulse(-8.0f * dockScale_);
        SaveConfiguration();
        needsRender_ = true;
        WakeAnimation();
    }
}

CollectionEntry App::MakePinnedEntry(const DockItem& pinned)
{
    const std::wstring entryPath = !pinned.targetPath.empty()
        ? pinned.targetPath : pinned.resolvedPath;
    CollectionEntry entry;
    entry.name = pinned.name;
    entry.path = entryPath;
    entry.resolvedPath = pinned.resolvedPath.empty()
        ? entryPath : pinned.resolvedPath;
    entry.arguments = pinned.arguments;
    if (!pinned.iconFile.empty()
        && FileExists(GetIconCacheDir() + L"\\" + pinned.iconFile))
    {
        entry.iconFile = pinned.iconFile;
    }
    else if (pinned.iconSource)
    {
        entry.iconFile = MakeCollectionIconFile(entryPath);
        icons_.SaveToCache(pinned.iconSource.Get(),
                           GetIconCacheDir() + L"\\" + entry.iconFile);
    }
    return entry;
}

void App::MovePinnedItemIntoCollection(size_t pinnedIndex,
                                       size_t collectionIndex)
{
    if (pinnedIndex >= items_.size()
        || collectionIndex >= items_.size()
        || pinnedIndex == collectionIndex
        || items_[pinnedIndex]->kind != DockItemKind::Pinned
        || (items_[collectionIndex]->kind != DockItemKind::Collection
            && items_[collectionIndex]->kind != DockItemKind::Pinned)
        || items_[collectionIndex]->collectionIsFolder)
    {
        return;
    }

    DockItem& pinned = *items_[pinnedIndex];
    const bool create = items_[collectionIndex]->kind == DockItemKind::Pinned;
    if (create)
    {
        auto group = std::make_unique<DockItem>();
        group->kind = DockItemKind::Collection;
        group->name = NextCollectionName();
        group->id = MakeStableId(L"custom_collection_"
            + std::to_wstring(GetTickCount64()) + L"_" + group->name);
        group->plate = DefaultCollectionPlate();
        group->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Collection);
        group->scaleSpring.Reset(1.0f);
        // Carry the highlight through the drop so the new tile grows into place.
        group->dropFeedback = items_[collectionIndex]->dropFeedback;
        group->showDropRing = true;
        group->collectionEntries.push_back(MakePinnedEntry(*items_[collectionIndex]));
        items_[collectionIndex] = std::move(group);
    }
    DockItem& collection = *items_[collectionIndex];
    const std::wstring targetId = collection.id;

    const std::wstring entryPath = !pinned.targetPath.empty()
        ? pinned.targetPath : pinned.resolvedPath;
    const bool duplicate = !create && std::any_of(
        collection.collectionEntries.begin(),
        collection.collectionEntries.end(),
        [&](const CollectionEntry& existing)
        {
            return EqualsIgnoreCase(existing.path, entryPath)
                || (!pinned.resolvedPath.empty()
                    && EqualsIgnoreCase(existing.resolvedPath,
                                        pinned.resolvedPath));
        });

    if (!duplicate)
    {
        collection.collectionEntries.push_back(MakePinnedEntry(pinned));
    }
    else if (!pinned.iconFile.empty())
    {
        DeleteFileIfExists(GetIconCacheDir() + L"\\" + pinned.iconFile);
        pinned.iconFile.clear();
    }

    items_.erase(items_.begin() + static_cast<ptrdiff_t>(pinnedIndex));
    RebuildItemPointers();

    for (auto& candidate : items_)
    {
        if (candidate->id == targetId)
        {
            RefreshCollectionPreview(*candidate, false);
            candidate->bounceSpring.AddImpulse(-8.0f * dockScale_);
            break;
        }
    }

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::RemoveEntryFromCollection(size_t collectionIndex, size_t entryIndex)
{
    if (collectionIndex >= items_.size()
        || items_[collectionIndex]->kind != DockItemKind::Collection
        || items_[collectionIndex]->collectionIsFolder)
    {
        return;
    }

    DockItem& collection = *items_[collectionIndex];
    if (entryIndex >= collection.collectionEntries.size())
    {
        return;
    }

    const std::wstring iconFile = collection.collectionEntries[entryIndex].iconFile;
    collection.collectionEntries.erase(
        collection.collectionEntries.begin() + static_cast<ptrdiff_t>(entryIndex));

    if (!iconFile.empty())
    {
        const bool stillReferenced = std::any_of(
            collection.collectionEntries.begin(),
            collection.collectionEntries.end(),
            [&](const CollectionEntry& other)
            {
                return EqualsIgnoreCase(other.iconFile, iconFile);
            });
        if (!stillReferenced)
        {
            DeleteFileIfExists(GetIconCacheDir() + L"\\" + iconFile);
        }
    }

    RefreshCollectionPreview(collection, false);
    SaveConfiguration();
    needsRender_ = true;
    WakeAnimation();
}

void App::LaunchCollectionEntry(const CollectionEntry& entry)
{
    if (entry.path.empty())
    {
        return;
    }

    if (IsDirectoryPath(entry.path))
    {
        AppLauncher::Open(entry.path);
        return;
    }

    const std::wstring& resolved = entry.resolvedPath.empty()
        ? entry.path : entry.resolvedPath;
    if (AppLauncher::IsPackagedApplicationPath(resolved))
    {
        const std::wstring appId = AppLauncher::ResolvePackagedAppId(resolved);
        if (!appId.empty()
            && AppLauncher::LaunchPackagedApp(appId, entry.arguments))
        {
            return;
        }
    }

    if (!entry.arguments.empty())
    {
        AppLauncher::Launch(entry.path, entry.arguments);
    }
    else
    {
        AppLauncher::Open(entry.path);
    }
}

void App::AddMenuColorControls(ui::Form& form, bool& custom, COLORREF& color)
{
    form.AddSwitch(UiText(L"自定义菜单背景色"), &custom);
    form.AddColor(UiText(L"菜单背景色"), &color, [this, &custom, &color]()
    {
        return custom ? HexOf(color) : std::wstring(UiText(L"跟随图标底板"));
    }).enabled = [&custom]() { return custom; };
}

void App::OpenCollectionMenu(size_t index)
{
    if (index >= items_.size()
        || (items_[index]->kind != DockItemKind::Collection && !items_[index]->IsDownloads()))
    {
        return;
    }

    DockItem& item = *items_[index];
    const std::wstring itemId = item.id;

    if (GetTickCount64() - lastCollectionMenuClosedAt_ < 180
        && lastCollectionMenuId_ == itemId)
    {
        return;
    }

    if (item.collectionIsFolder)
    {
        RefreshCollectionPreview(item, true);
    }

    std::vector<CollectionEntry> entries = item.collectionEntries;
    const bool isFolder = item.collectionIsFolder;
    const std::wstring folderPath = item.targetPath;
    const auto sources = item.IsDownloads() ? config_.settings.downloadFolders
                                             : std::vector<std::wstring>{};
    constexpr UINT openSourceBase = 1000;

    ui::MenuOptions options;

    options.minWidth = static_cast<int>(std::lround(210.0f * dpiScale_));
    const DockEdge edge = config_.settings.dockEdge;
    const bool vertical = edge == DockEdge::Left || edge == DockEdge::Right;
    const float scale = kNameBubbleVisualBaseline * config_.settings.tooltipScale;
    const float unit = dockScale_ * ClampF(scale, 0.5f, 2.0f);
    options.bubbleEdge = edge;
    options.bubbleBottomPadding = 10.0f;
    options.bubbleTail = (vertical ? 9.0f : 8.0f) * unit;
    options.bubbleRadius = config_.settings.tooltipCornerRadius * dockScale_ * scale;
    options.bubbleStroke = dockScale_;
    const float gap = vertical ? 14.0f * unit : kBubbleGap * dockScale_;
    options.bubbleTip = [this, itemId, edge, gap]()
    {
        const int current = FindItemIndex(items_, itemId.c_str());
        if (current < 0) return POINT{};
        const auto& tile = *items_[current];
        const float y = edge == DockEdge::Bottom
            ? tile.baselineBottom - tile.size - gap : tile.baselineBottom + gap;
        const auto tip = dockTransform_.ToPhysical(tile.centerX, y);
        const RECT bounds = window_.GetBounds();
        return POINT{bounds.left + std::lround(tip.x), bounds.top + std::lround(tip.y)};
    };

    using ui::MenuItem;
    std::vector<MenuItem> menu;
    if (!item.IsDownloads()) menu.push_back(MenuItem::Header(item.name));


    const std::wstring cacheDir = GetIconCacheDir();
    const POINT tip = options.bubbleTip();
    const HMONITOR monitor = MonitorFromPoint(tip, MONITOR_DEFAULTTONEAREST);
    const float dpi = ui::MonitorDpi(monitor) / 96.0f;
    options.dockIconSize = metrics_.iconSize / dpi;
    const unsigned int sourceSize = (std::max)(96u,
        static_cast<unsigned int>(std::ceil(metrics_.iconSize * 1.5f)));
    auto iconForEntry = [&](const CollectionEntry& entry) -> ComPtr<IWICBitmap>
    {
        if (item.IsDownloads())
        {
            if (auto preview = icons_.LoadMediaThumbnail(entry.path, sourceSize))
                return preview;
        }
        if (!isFolder && !entry.iconFile.empty())
        {
            if (ComPtr<IWICBitmap> cached =
                    icons_.LoadFromCache(cacheDir + L"\\" + entry.iconFile))
            {
                return cached;
            }
        }
        return icons_.Inspect(entry.path, sourceSize).icon;
    };
    auto fileRow = [&](size_t index)
    {
        auto row = MenuItem::Command(kMenuCollectionItemBase + static_cast<UINT>(index),
                                     entries[index].name);
        auto bmp = iconForEntry(entries[index]);
        row.icon = AsBitmapSource(bmp.Get());
        return row;
    };

    MONITORINFO info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(monitor, &info);
    const RECT screen = info.rcMonitor;

    float available = static_cast<float>(screen.bottom - screen.top);
    if (!vertical)
    {
        available = (edge == DockEdge::Bottom ? tip.y - screen.top : screen.bottom - tip.y)
            - options.bubbleTail - (std::max)(0.0f, metrics_.iconSize * metrics_.magnification - item.size);
    }
    const float rowHeight = options.RowHeight();
    if (item.IsDownloads())
    {
        // Rank across all sources first, then group the winning rows for display.
        constexpr int maxFiles = 12;
        const float reserved = 12.f + options.bubbleBottomPadding + 35.f * sources.size();
        const int capacity = std::clamp(static_cast<int>((available / dpi - reserved)
            / options.RowHeight()), 0, maxFiles);
        struct Candidate { size_t source; CollectionEntry file; };
        std::vector<Candidate> candidates;
        for (size_t i = 0; i < sources.size(); ++i)
            for (auto& file : EnumerateFolderCollectionEntries(sources[i], true, maxFiles))
                candidates.push_back({i, std::move(file)});
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return CompareFileTime(&a.file.created, &b.file.created) > 0;
        });
        auto ticks = [](FILETIME t) {
            return (static_cast<ULONGLONG>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        };
        constexpr ULONGLONG window = 14ULL * 86400 * 10000000;
        const auto newest = candidates.empty() ? 0ULL : ticks(candidates.front().file.created);
        std::vector<std::vector<CollectionEntry>> groups(sources.size());
        std::vector<size_t> order;
        int remaining = capacity;
        for (auto& candidate : candidates)
        {
            if (!remaining || newest - ticks(candidate.file.created) > window) break;
            auto& group = groups[candidate.source];
            if (group.empty()) order.push_back(candidate.source);
            group.push_back(std::move(candidate.file));
            --remaining;
        }
        for (size_t i = 0; i < groups.size(); ++i)
            if (groups[i].empty()) order.push_back(i);

        for (size_t i : order)
        {
            if (!menu.empty()) menu.push_back(MenuItem::Separator());
            auto name = GetFileName(sources[i]);
            if (name.empty()) name = sources[i];
            auto open = MenuItem::Command(openSourceBase + static_cast<UINT>(i), name);
            open.folderAction = UiText(L"查看更多");
            menu.push_back(std::move(open));
            for (auto& entry : groups[i])
            {
                entries.push_back(std::move(entry));
                menu.push_back(fileRow(entries.size() - 1));
            }
        }
    }
    else if (entries.empty())

    {
        menu.push_back(MenuItem::Command(
            kMenuCollectionItemBase,
            UiText(isFolder ? L"文件夹为空" : L"合集为空（可拖入文件或图标）"),
            false));
    }
    else
    {
        // Reserve the pointer and optional folder action before splitting
        // long lists. Keep the original command IDs across overflow pages.


        const float reserved = 12.f + options.bubbleBottomPadding
            + 22.f // header
            + (isFolder ? rowHeight + 9.f : 0.f); // folder command and separator
        const int slots = static_cast<int>((available / dpi - reserved) / rowHeight);
        const bool needsMore = static_cast<int>(entries.size()) > slots;
        const size_t page = static_cast<size_t>(std::clamp(slots - (needsMore ? 1 : 0), 1, 24));
        const size_t limit = (std::min)(entries.size(), size_t{100});
        std::vector<MenuItem> more;
        for (size_t first = ((limit - 1) / page) * page; ; first -= page)
        {
            std::vector<MenuItem> rows;
            for (size_t i = first; i < (std::min)(limit, first + page); ++i)
            {
                rows.push_back(fileRow(i));
            }
            if (!more.empty())
            {
                rows.push_back(MenuItem::Submenu(UiText(L"更多项目"), std::move(more)));
            }
            if (first == 0)
            {
                for (auto& row : rows) menu.push_back(std::move(row));
                break;
            }
            more = std::move(rows);
        }
    }

    if (isFolder)
    {
        menu.push_back(MenuItem::Separator());
        std::wstring openLabel = UiText(L"在资源管理器中打开");
        if (entries.size() > 100)
        {
            openLabel = config_.settings.englishLanguage
                ? L"Open in Explorer ("
                    + std::to_wstring(entries.size() - 100) + L" more)..."
                : L"在资源管理器中打开（还有 "
                    + std::to_wstring(entries.size() - 100) + L" 项）…";
        }
        menu.push_back(MenuItem::Command(kMenuCollectionOpenFolder, openLabel));
    }


    // Resolve the plate on every open, keeping inherited gradients live.
    const auto& plate = item.plate;
    auto top = PlateColor(plate.top, kDefaultPlateTop);
    auto bottom = plate.customBottom ? PlateColor(plate.bottom, top) : top;
    if (!item.collectionColors.menu.empty())
    {
        top = bottom = PlateColor(item.collectionColors.menu, top);
    }
    top.a = bottom.a = item.collectionColors.menuOpacity;
    options.bubbleTop = top;
    options.bubbleBottom = bottom;

    if (!isFolder && !item.IsDownloads() && entries.size() > 1)
    {
        options.reorderIdMin = kMenuCollectionItemBase;
        options.reorderIdMax = kMenuCollectionItemBase
            + static_cast<UINT>(entries.size() - 1);
        options.onReorder = [this, itemId, &entries](UINT fromId, UINT toId)
        {
            const size_t fromIdx = static_cast<size_t>(fromId - kMenuCollectionItemBase);
            const size_t toIdx = static_cast<size_t>(toId - kMenuCollectionItemBase);
            auto moveEntry = [](auto& list, size_t from, size_t to)
            {
                if (from >= list.size() || to >= list.size() || from == to)
                {
                    return;
                }
                if (from < to)
                {
                    std::rotate(list.begin() + static_cast<ptrdiff_t>(from),
                                list.begin() + static_cast<ptrdiff_t>(from + 1),
                                list.begin() + static_cast<ptrdiff_t>(to + 1));
                }
                else
                {
                    std::rotate(list.begin() + static_cast<ptrdiff_t>(to),
                                list.begin() + static_cast<ptrdiff_t>(from),
                                list.begin() + static_cast<ptrdiff_t>(from + 1));
                }
            };
            moveEntry(entries, fromIdx, toIdx);
            const int current = FindItemIndex(items_, itemId.c_str());
            if (current >= 0)
            {
                DockItem& collection = *items_[current];
                moveEntry(collection.collectionEntries, fromIdx, toIdx);
                RefreshCollectionPreview(collection, true);
                Render();
                SaveConfiguration();
            }
        };
    }

    if (!entries.empty())
    {
        options.contextIdMin = kMenuCollectionItemBase;
        options.contextIdMax = kMenuCollectionItemBase
            + static_cast<UINT>(entries.size() - 1);
        options.onRightClick = [this, &entries](UINT itemId, POINT screenPos) -> bool
        {
            const size_t entryIndex =
                static_cast<size_t>(itemId - kMenuCollectionItemBase);
            if (entryIndex >= entries.size())
            {
                return false;
            }
            const CollectionEntry& entry = entries[entryIndex];
            if (entry.path.empty())
            {
                return false;
            }

            std::vector<MenuItem> ctx;
            ctx.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开新窗口")));
            ctx.push_back(MenuItem::Command(kMenuOpenFolder,
                                            UiText(L"打开所在文件夹")));

            const UINT ctxCmd = RunMenu(ctx, screenPos);
            if (ctxCmd == kMenuOpen)
            {
                LaunchCollectionEntry(entry);
                return true;
            }
            if (ctxCmd == kMenuOpenFolder)
            {
                const std::wstring& path = entry.resolvedPath.empty()
                    ? entry.path : entry.resolvedPath;
                AppLauncher::RevealInExplorer(path);
                return true;
            }
            return false;
        };
    }

    collectionMenuOpen_ = true;
    Render();
    const UINT cmd = RunMenu(menu, options.bubbleTip(), options);
    collectionMenuOpen_ = false;
    WakeAnimation();
    lastCollectionMenuClosedAt_ = GetTickCount64();
    lastCollectionMenuId_ = itemId;

    if (cmd == 0)
    {
        return;
    }

    if (cmd >= openSourceBase && cmd < kMenuCollectionItemBase
        && cmd - openSourceBase < sources.size())
    {
        AppLauncher::Open(sources[cmd - openSourceBase]);
    }
    else if (cmd == kMenuCollectionOpenFolder)
    {
        AppLauncher::Open(folderPath);
    }
    else if (cmd >= kMenuCollectionItemBase)
    {
        const size_t entryIndex = static_cast<size_t>(cmd - kMenuCollectionItemBase);
        if (entryIndex < entries.size())
        {
            LaunchCollectionEntry(entries[entryIndex]);
        }
    }
}

void App::QuitApplication(size_t index)
{
    if (index >= items_.size() || IsBuiltInDockKind(items_[index]->kind))
    {
        return;
    }

    DockItem& item = *items_[index];
    if (item.hasAttention)
    {
        ClearItemAttention(item);
    }

    std::vector<HWND> targetWindows;
    targetWindows.reserve(item.windows.size() + 1);
    for (const DockWindowEntry& entry : item.windows)
    {
        if (entry.hwnd && IsWindow(entry.hwnd))
        {
            targetWindows.push_back(entry.hwnd);
        }
    }
    if (item.windowHandle && IsWindow(item.windowHandle)
        && std::find(targetWindows.begin(), targetWindows.end(),
                     item.windowHandle) == targetWindows.end())
    {
        targetWindows.push_back(item.windowHandle);
    }

    const std::wstring fallbackPath = !item.resolvedPath.empty()
        ? item.resolvedPath : item.targetPath;
    const std::wstring procName = !item.processName.empty()
        ? item.processName : GetFileName(fallbackPath);

    AppLauncher::QuitApplication(targetWindows, procName);
}

RECT App::ItemScreenRect(const DockItem& item) const
{
    const float bottom = item.baselineBottom + item.bounceOffset;
    const D2D1_RECT_F logical = D2D1::RectF(
        item.centerX - item.width * 0.5f, bottom - item.size,
        item.centerX + item.width * 0.5f, bottom);
    const D2D1_RECT_F physical = dockTransform_.ToPhysical(logical);
    const RECT bounds = window_.GetBounds();
    return RECT{
        bounds.left + static_cast<LONG>(std::lround(physical.left)),
        bounds.top + static_cast<LONG>(std::lround(physical.top)),
        bounds.left + static_cast<LONG>(std::lround(physical.right)),
        bounds.top + static_cast<LONG>(std::lround(physical.bottom))};
}

void App::ToggleLauncher(Launcher::Mode mode, size_t index)
{
    if (index >= items_.size())
    {
        return;
    }

    // Clicking the icon of an open launcher closes it. The click itself may
    // already have deactivated (and hidden) the popup a moment ago.
    const bool justClosed = !launcher_.Visible()
        && GetTickCount64() - launcher_.HiddenAt() < 300
        && launcher_.CurrentMode() == mode;
    if (launcher_.Visible() && launcher_.CurrentMode() == mode)
    {
        launcher_.Hide();
        return;
    }
    if (justClosed)
    {
        return;
    }

    launcher_.Show(mode, ItemScreenRect(*items_[index]),
                   config_.settings.dockEdge);
}

const wchar_t* App::LauncherText(const wchar_t* chinese) const
{
    return UiText(chinese);
}

void App::OnLauncherPin(const std::wstring& path)
{
    AddApplication(path);
}

std::vector<std::wstring> App::LauncherPins() const
{
    return config_.launcherPins;
}

void App::SetLauncherPins(const std::vector<std::wstring>& pins)
{
    config_.launcherPins = pins;
    SaveConfiguration();
}

std::vector<std::wstring> App::LauncherHidden() const
{
    return config_.launcherHidden;
}

void App::SetLauncherHidden(const std::vector<std::wstring>& hidden)
{
    config_.launcherHidden = hidden;
    SaveConfiguration();
}

void App::OnLauncherSystemStart()
{
    BeginShellPopupPlacement(false, mousePhysicalX_, mousePhysicalY_);
}

void App::OnLauncherVisibilityChanged(bool visible)
{
    // Keep an auto-hiding Dock up while its popup is open.
    if (visible)
    {
        autoHideHidePending_ = false;
        if (!fullscreenActive_)
        {
            SetFullscreenVisibilityTarget(1.0f);
        }
    }
    needsRender_ = true;
    WakeAnimation();
}

void App::BeginShellPopupPlacement(bool search,
                                   float physicalX,
                                   float physicalY)
{
    if (!window_.Handle())
    {
        return;
    }

    const RECT dockBounds = window_.GetBounds();
    shellPopupAnchorScreen_.x = dockBounds.left
        + static_cast<LONG>(std::lround(physicalX));
    shellPopupAnchorScreen_.y = dockBounds.top
        + static_cast<LONG>(std::lround(physicalY));

    shellPopupSearch_ = search;
    shellPopupPlacementPending_ = true;
    shellPopupPlacementStarted_ = std::chrono::steady_clock::now();

    SendShellShortcut(search);

    // Start/Search also raises Explorer's taskbar. Keep LightDock above it
    // immediately; the normal pointer loop continues to maintain topmost
    // while overlay mode is visible.
    window_.EnsureTopmost();
}

void App::UpdateShellPopupPlacement()
{
    if (!shellPopupPlacementPending_)
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - shellPopupPlacementStarted_);

    // Explorer raises its taskbar while Start/Search animate in. Reassert
    // LightDock's z-order throughout that transition.
    window_.EnsureTopmost();

    if (elapsed > std::chrono::milliseconds(1800))
    {
        shellPopupPlacementPending_ = false;
        // Stop reserving the native taskbar band once the shell transition is
        // over. This also snaps an auto-hidden Dock back to its true monitor
        // edge if Explorer happened to leave its taskbar visible briefly.
        UpdateDockWindowPosition();
        return;
    }

    // On Windows 11 the visible Start/Search surfaces are composition-owned;
    // moving the hosting HWND is ignored or immediately undone by the shell.
    // Keep the relocation experiment only on Windows 10.
    if (IsWindows11OrLater())
    {
        return;
    }

    if (elapsed > std::chrono::milliseconds(1000))
    {
        return;
    }

    const HMONITOR monitor = MonitorFromPoint(
        shellPopupAnchorScreen_, MONITOR_DEFAULTTONEAREST);

    ShellPopupWindowSearch search;
    search.search = shellPopupSearch_;
    search.monitor = monitor;
    search.foreground = GetForegroundWindow();
    EnumWindows(FindShellPopupWindow,
                reinterpret_cast<LPARAM>(&search));

    if (!search.best)
    {
        return;
    }

    RECT popupRect{};
    if (!GetWindowRect(search.best, &popupRect))
    {
        return;
    }

    const LONG popupWidth = popupRect.right - popupRect.left;
    const LONG popupHeight = popupRect.bottom - popupRect.top;
    if (popupWidth <= 0 || popupHeight <= 0)
    {
        return;
    }

    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo))
    {
        return;
    }

    const RECT& screen = monitorInfo.rcMonitor;
    const LONG gap = (std::max)(
        4L, static_cast<LONG>(std::lround(8.0f * dpiScale_)));

    LONG x = popupRect.left;
    LONG y = popupRect.top;

    switch (config_.settings.dockEdge)
    {
    case DockEdge::Top:
        x = shellPopupAnchorScreen_.x - popupWidth / 2;
        y = shellPopupAnchorScreen_.y + gap;
        break;

    case DockEdge::Left:
        x = shellPopupAnchorScreen_.x + gap;
        y = shellPopupAnchorScreen_.y - popupHeight / 2;
        break;

    case DockEdge::Right:
        x = shellPopupAnchorScreen_.x - popupWidth - gap;
        y = shellPopupAnchorScreen_.y - popupHeight / 2;
        break;

    case DockEdge::Bottom:
    default:
        x = shellPopupAnchorScreen_.x - popupWidth / 2;
        y = shellPopupAnchorScreen_.y - popupHeight - gap;
        break;
    }

    const LONG maxX = (std::max)(
        screen.left, screen.right - popupWidth);
    const LONG maxY = (std::max)(
        screen.top, screen.bottom - popupHeight);
    x = (std::clamp)(x, screen.left, maxX);
    y = (std::clamp)(y, screen.top, maxY);

    SetWindowPos(
        search.best, nullptr,
        x, y, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
            | SWP_NOOWNERZORDER);
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

void App::RebuildMetrics()
{
    dpiScale_ = static_cast<float>(window_.GetDpi()) / 96.0f;
    if (dpiScale_ < 1.0f)
    {
        dpiScale_ = 1.0f;
    }

    dockScale_ = dpiScale_ * ClampF(config_.settings.overallScale, 0.5f, 1.5f);
    metrics_ = MakeMetrics(config_.settings, dockScale_);

    UpdateSurfaceAndGeometry();
    RepositionWindow();
}

void App::UpdateSurfaceAndGeometry()
{
    int dividerCount = 0;
    for (size_t i = 1; i < items_.size(); ++i)
        if (items_[i - 1]->group() != items_[i]->group()) ++dividerCount;
    int slots = static_cast<int>(items_.size());
    for (auto& item : items_)
    {
        item->wideClock = item->kind == DockItemKind::ClockWidget
            && config_.settings.clockWide && !config_.settings.clockAnalog
            && config_.settings.dockEdge != DockEdge::Left
            && config_.settings.dockEdge != DockEdge::Right;
        if (item->wideClock) ++slots;
    }
    geometry_ = ComputeGeometry(slots, metrics_,
                                config_.settings.dockEdge, dividerCount);
    dockTransform_ = DockTransform(config_.settings.dockEdge,
        static_cast<float>(geometry_.surfaceWidth),
        static_cast<float>(geometry_.surfaceHeight));
    renderer_.SetOrientation(config_.settings.dockEdge,
        static_cast<float>(geometry_.surfaceWidth),
        static_cast<float>(geometry_.surfaceHeight));

    const int physicalWidth = config_.settings.dockEdge == DockEdge::Left
            || config_.settings.dockEdge == DockEdge::Right
        ? geometry_.surfaceHeight : geometry_.surfaceWidth;
    const int physicalHeight = config_.settings.dockEdge == DockEdge::Left
            || config_.settings.dockEdge == DockEdge::Right
        ? geometry_.surfaceWidth : geometry_.surfaceHeight;
    if (!renderer_.Resize(physicalWidth, physicalHeight))
    {
        return;
    }

    // The render target was rebuilt: every cached D2D bitmap is stale.
    for (auto& item : items_)
    {
        item->icon.Reset();
        item->ResetCollectionBitmaps();
    }

    renderer_.SetPanelStyle(
        geometry_.maxPanelWidth,
        geometry_.panelHeight,
        metrics_.cornerRadius,
        config_.settings.shadowOpacity,
        14.0f * dockScale_,
        5.0f * dockScale_);

    // Seed base positions so the first magnification pass has sane centres.
    if (config_.settings.panelMode == PanelMode::Fixed)
    {
        panelWidth_.Reset(geometry_.basePanelWidth);
        frame_ = ApplyLayout(pointers_, geometry_,
                             panelWidth_.value, mouseX_, hoverPresence_,
                             metrics_);
    }
    else
    {
        frame_ = ApplyLayout(pointers_, geometry_,
                             0.0f, mouseX_, hoverPresence_, metrics_);
    }

    RepositionWindow();
}

void App::RepositionWindow(bool forceAppBarPositionUpdate)
{
    // The window is always sized from the geometry, never measured from the
    // current HWND rect: on first run the window is still 1x1 and measuring
    // it would place the dock's top left corner at the screen centre.
    const int width = geometry_.surfaceWidth;
    const int height = geometry_.surfaceHeight;

    if (width <= 0 || height <= 0)
    {
        return;
    }

    const int gap = static_cast<int>(std::round(kBottomGap * dockScale_));
    if (config_.settings.autoHide || exitRequested_)
    {
        window_.RemoveAppBarReservation();
    }
    else if (monitorIndex_ >= 0
             && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        const int reservation = static_cast<int>(
            std::round(geometry_.panelHeight)) + gap;
        window_.SetAppBarReservation(
            monitors_[static_cast<size_t>(monitorIndex_)].rect,
            config_.settings.dockEdge, reservation,
            forceAppBarPositionUpdate);
    }
    UpdateDockWindowPosition();
}

void App::UpdateDockWindowPosition()
{
    const bool vertical = config_.settings.dockEdge == DockEdge::Left
        || config_.settings.dockEdge == DockEdge::Right;
    const int width = vertical ? geometry_.surfaceHeight
                               : geometry_.surfaceWidth;
    const int height = vertical ? geometry_.surfaceWidth
                                : geometry_.surfaceHeight;
    if (width <= 0 || height <= 0)
    {
        return;
    }

    const RECT work = CurrentWorkArea();
    lastWorkArea_ = work;

    RECT monitorRect = work;
    if (monitorIndex_ >= 0 && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        monitorRect = monitors_[static_cast<size_t>(monitorIndex_)].rect;
    }

    const LONG monitorWidth = monitorRect.right - monitorRect.left;
    const LONG monitorHeight = monitorRect.bottom - monitorRect.top;
    if (monitorWidth <= 0 || monitorHeight <= 0)
    {
        return;
    }

    // A work-area rectangle is not necessarily trustworthy immediately
    // after RDP connect/disconnect. It can temporarily reflect the old
    // display or an invalid AppBar reservation (sometimes near the TOP
    // even though the bottom edge was selected).
    const bool validWork =
        work.left >= monitorRect.left && work.top >= monitorRect.top
        && work.right <= monitorRect.right
        && work.bottom <= monitorRect.bottom
        && work.right - work.left > monitorWidth / 2
        && work.bottom - work.top > monitorHeight / 2;
    RECT anchorRect = (!config_.settings.autoHide && validWork)
        ? work : monitorRect;

    if (!config_.settings.autoHide)
    {
        // The physical Dock panel occupies our AppBar reservation.
        // Use the RECT that Explorer *approved* in ABM_SETPOS, not rcWork:
        // rcWork may be stale during RDP transitions and incorrectly place
        // a bottom Dock against the TOP of the remote desktop.
        RECT approved{};
        bool validAppBar = window_.GetAppBarReservationBounds(approved);
        if (validAppBar)
        {
            const LONG midX = monitorRect.left + monitorWidth / 2;
            const LONG midY = monitorRect.top + monitorHeight / 2;
            validAppBar =
                approved.left >= monitorRect.left
                && approved.top >= monitorRect.top
                && approved.right <= monitorRect.right
                && approved.bottom <= monitorRect.bottom;
            if (validAppBar)
            {
                switch (config_.settings.dockEdge)
                {
                case DockEdge::Bottom:
                    validAppBar = approved.top >= midY;
                    break;
                case DockEdge::Top:
                    validAppBar = approved.bottom <= midY;
                    break;
                case DockEdge::Left:
                    validAppBar = approved.right <= midX;
                    break;
                case DockEdge::Right:
                    validAppBar = approved.left >= midX;
                    break;
                }
            }
        }

        const LONG reservation = static_cast<LONG>(
            std::lround(geometry_.panelHeight + kBottomGap * dockScale_));
        // If Explorer did not provide a usable reservation, fall back to a
        // monitor-relative edge position. This is transient and does not
        // alter the user's configured monitor or dock edge.
        switch (config_.settings.dockEdge)
        {
        case DockEdge::Bottom:
            anchorRect.bottom = validAppBar ? approved.top
                : monitorRect.bottom - reservation;
            break;
        case DockEdge::Top:
            anchorRect.top = validAppBar ? approved.bottom
                : monitorRect.top + reservation;
            break;
        case DockEdge::Left:
            anchorRect.left = validAppBar ? approved.right
                : monitorRect.left + reservation;
            break;
        case DockEdge::Right:
            anchorRect.right = validAppBar ? approved.left
                : monitorRect.right - reservation;
            break;
        }
    }

    // Overlay/auto-hide mode normally hugs the physical monitor edge. If
    // Explorer temporarily reveals its own taskbar (notably when Start/Search
    // opens), move LightDock just inside that visible taskbar instead of
    // letting two shell surfaces fight for the same topmost screen strip.

    // Only yield to Explorer's revealed taskbar while LightDock itself
    // intentionally opened Start/Search. A normal edge reveal often wakes
    // the auto-hidden Windows taskbar too; treating that as permanent inset
    // made LightDock pop up floating above the taskbar instead of from the
    // physical screen edge.
    const bool shellUiOpen = shellPopupPlacementPending_;
    const int visibleTaskbarInset =
        config_.settings.autoHide && shellUiOpen
        ? VisibleTaskbarInset(monitorRect, config_.settings.dockEdge)
        : 0;
    lastVisibleTaskbarInset_ = visibleTaskbarInset;

    if (visibleTaskbarInset > 0)
    {
        switch (config_.settings.dockEdge)
        {
        case DockEdge::Top:
            anchorRect.top += visibleTaskbarInset;
            break;
        case DockEdge::Left:
            anchorRect.left += visibleTaskbarInset;
            break;
        case DockEdge::Right:
            anchorRect.right -= visibleTaskbarInset;
            break;
        case DockEdge::Bottom:
        default:
            anchorRect.bottom -= visibleTaskbarInset;
            break;
        }
    }

    const int gap = static_cast<int>(std::round(kBottomGap * dockScale_));
    int x = anchorRect.left
        + ((anchorRect.right - anchorRect.left) - width) / 2;
    int y = anchorRect.bottom
        - static_cast<int>(std::round(geometry_.panelY));

    switch (config_.settings.dockEdge)
    {
    case DockEdge::Top:
        y = config_.settings.autoHide
            ? anchorRect.top + gap
                - static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.top - static_cast<int>(std::round(
                geometry_.panelY + geometry_.panelHeight));
        break;
    case DockEdge::Left:
        x = config_.settings.autoHide
            ? anchorRect.left + gap
                - static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.left - static_cast<int>(std::round(
                geometry_.panelY + geometry_.panelHeight));
        y = anchorRect.top
            + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        break;
    case DockEdge::Right:
        x = config_.settings.autoHide
            ? anchorRect.right - gap - width
                + static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.right - width
                + static_cast<int>(std::round(geometry_.panelY
                                               + geometry_.panelHeight));
        y = anchorRect.top
            + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        break;
    case DockEdge::Bottom:
    default:
        if (config_.settings.autoHide)
        {
            const int panelBottom = static_cast<int>(
                std::round(geometry_.panelY + geometry_.panelHeight));
            y = anchorRect.bottom - gap - panelBottom;
        }
        break;
    }
    const float hiddenProgress =
        1.0f - ClampF(fullscreenVisibility_.value, 0.0f, 1.0f);
    int hiddenX = x;
    int hiddenY = y;
    switch (config_.settings.dockEdge)
    {
    case DockEdge::Top: hiddenY = monitorRect.top - height; break;
    case DockEdge::Left: hiddenX = monitorRect.left - width; break;
    case DockEdge::Right: hiddenX = monitorRect.right; break;
    case DockEdge::Bottom:
    default: hiddenY = monitorRect.bottom; break;
    }
    x += static_cast<int>(std::lround((hiddenX - x) * hiddenProgress));
    y += static_cast<int>(std::lround((hiddenY - y) * hiddenProgress));

    window_.SetBounds(x, y, width, height);
}

void App::OnAppBarChanged()
{
    if (!exitRequested_)
    {
        // ABN_POSCHANGED explicitly requires ABM_QUERYPOS / ABM_SETPOS.
        // An unchanged monitor/edge/thickness is NOT evidence that Explorer
        // kept its prior AppBar allocation (especially across RDP).
        RepositionWindow(true);
    }
}

void App::SetFullscreenVisibilityTarget(float target)
{
    target = ClampF(target, 0.0f, 1.0f);
    if (std::fabs(fullscreenVisibility_.target - target) < 0.0001f)
    {
        return;
    }

    hideAnimationStart_ = fullscreenVisibility_.value;
    hideAnimationTarget_ = target;
    hideAnimationElapsed_ = 0.0;
    hideAnimationActive_ = true;
    fullscreenVisibility_.target = target;
}

void App::CheckFullscreen()
{
    if (exitRequested_)
    {
        return;
    }

    bool fullscreenCandidate = false;

    if (monitorIndex_ >= 0
        && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        const MonitorTarget& target =
            monitors_[static_cast<size_t>(monitorIndex_)];
        HWND foreground = GetForegroundWindow();
        HWND root = foreground ? GetAncestor(foreground, GA_ROOT) : nullptr;

        if (root && root != window_.Handle() && root != GetShellWindow()
            && IsWindowVisible(root) && !IsIconic(root)
            && !IsWindowsShellUiWindow(root)
            && MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST)
                == target.handle)
        {
            wchar_t className[128]{};
            GetClassNameW(root, className, ARRAYSIZE(className));
            const bool shellSurface = wcscmp(className, L"Progman") == 0
                || wcscmp(className, L"WorkerW") == 0
                || wcscmp(className, L"Shell_TrayWnd") == 0
                || wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;

            if (!shellSurface)
            {
                MONITORINFO monitorInfo{};
                monitorInfo.cbSize = sizeof(monitorInfo);

                RECT visibleBounds{};
                if (GetMonitorInfoW(target.handle, &monitorInfo)
                    && GetVisibleWindowBounds(root, visibleBounds))
                {
                    // GetWindowRect includes invisible resize borders on
                    // maximized Chromium/Win32 windows. DWM's extended frame
                    // bounds describe what is actually visible on screen.
                    constexpr LONG kFullscreenTolerance = 1;
                    const bool coversMonitor = RectCovers(
                        visibleBounds, monitorInfo.rcMonitor,
                        kFullscreenTolerance);

                    // A regular maximized desktop window is not fullscreen,
                    // even on an auto-hidden taskbar setup where rcWork can
                    // nearly equal rcMonitor.
                    fullscreenCandidate =
                        coversMonitor && !IsOrdinaryMaximizedWindow(root);
                }
            }
        }
    }

    // Require two consecutive positive samples (the checker runs every
    // 250 ms) before entering fullscreen. Leaving fullscreen is immediate.
    // This filters transient maximize/DWM state changes without making the
    // dock feel sticky after the foreground app exits fullscreen.
    if (fullscreenCandidate)
    {
        fullscreenCandidateChecks_ =
            (std::min)(fullscreenCandidateChecks_ + 1, 2);
    }
    else
    {
        fullscreenCandidateChecks_ = 0;
    }

    const bool fullscreen = fullscreenActive_
        ? fullscreenCandidate
        : fullscreenCandidateChecks_ >= 2;

    const auto now = std::chrono::steady_clock::now();
    if (fullscreen != fullscreenActive_)
    {
        fullscreenActive_ = fullscreen;

        if (fullscreen)
        {
            const int delay = (std::clamp)(
                config_.settings.autoHideDelayMs, 0, 5000);
            hideDeadline_ = now + std::chrono::milliseconds(delay);
            mouseActive_ = false;
        }
        else
        {
            // Leaving fullscreen does not reveal an auto-hidden dock by
            // itself. The edge-reveal policy below decides when to show it.
            autoHideHidePending_ = false;
            if (!config_.settings.autoHide)
            {
                SetFullscreenVisibilityTarget(1.0f);
            }
        }

        WakeAnimation();
    }

    // Fullscreen hiding is mandatory. autoHide only controls whether the
    // dock reserves work-area space; it never disables this transition.
    if (fullscreen && fullscreenVisibility_.target > 0.0f
        && now >= hideDeadline_)
    {
        SetFullscreenVisibilityTarget(0.0f);
        WakeAnimation();
    }

    if (config_.settings.blockBottomTaskbar)
    {
        UpdateBottomTaskbarBlocking();
    }
}

bool App::RefreshMonitors()
{
    std::vector<MonitorTarget> refreshed;
    const BOOL enumerated = EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR monitor, HDC, LPRECT rect, LPARAM data) -> BOOL
        {
            auto* targets = reinterpret_cast<std::vector<MonitorTarget>*>(data);

            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);

            MonitorTarget target;
            target.handle = monitor;
            if (GetMonitorInfoW(monitor, &info))
            {
                target.device = info.szDevice;
                target.rect = info.rcMonitor;
                target.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            }
            else if (rect)
            {
                target.rect = *rect;
            }
            else
            {
                return TRUE;
            }

            targets->push_back(std::move(target));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&refreshed));

    // Ignore an incomplete RDP/driver transition instead of discarding our
    // last valid monitor information and jumping to a bogus (0, 0) position.
    if (!enumerated || refreshed.empty())
    {
        return false;
    }

    // A temporary RDP monitor must never overwrite the user's saved display
    // choice. Prefer it if present; otherwise fall back to the current primary
    // monitor, and automatically return when that device reappears.
    int selected = -1;
    if (!config_.settings.monitor.empty())
    {
        for (size_t i = 0; i < refreshed.size(); ++i)
        {
            if (refreshed[i].device == config_.settings.monitor)
            {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0)
    {
        for (size_t i = 0; i < refreshed.size(); ++i)
        {
            if (refreshed[i].primary)
            {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0)
    {
        selected = 0;
    }

    // Even if the monitor count and work area match, RDP may have changed
    // its device/handle, actual boundaries or which monitor is primary.
    bool changed = monitorIndex_ != selected
        || monitors_.size() != refreshed.size();
    if (!changed)
    {
        for (size_t i = 0; i < refreshed.size(); ++i)
        {
            if (monitors_[i].handle != refreshed[i].handle
                || monitors_[i].device != refreshed[i].device
                || monitors_[i].primary != refreshed[i].primary
                || !EqualRect(&monitors_[i].rect, &refreshed[i].rect))
            {
                changed = true;
                break;
            }
        }
    }

    monitors_ = std::move(refreshed);
    monitorIndex_ = selected;
    return changed;
}

RECT App::CurrentWorkArea() const
{
    if (monitorIndex_ >= 0 && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        MONITORINFO info{};
        info.cbSize = sizeof(info);

        if (GetMonitorInfoW(monitors_[static_cast<size_t>(monitorIndex_)].handle,
                            &info))
        {
            return info.rcWork;
        }
    }

    MONITORINFO fallback{};
    fallback.cbSize = sizeof(fallback);

    if (GetMonitorInfoW(MonitorFromWindow(window_.Handle(),
                                          MONITOR_DEFAULTTOPRIMARY),
                        &fallback))
    {
        return fallback.rcWork;
    }

    return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

void App::SelectMonitor(int index)
{
    if (index < 0 || index >= static_cast<int>(monitors_.size()))
    {
        return;
    }

    monitorIndex_ = index;
    config_.settings.monitor = monitors_[static_cast<size_t>(index)].device;
    DetectRefreshRate();

    // Query the destination display before moving the window there.
    window_.SetDpi(DockWindow::QueryMonitorDpi(
        monitors_[static_cast<size_t>(index)].handle, window_.Handle()));
    UpdateBottomTaskbarBlocking();
    RebuildMetrics();
    WakeAnimation();

    SaveConfiguration();
}

void App::AppendMonitorMenu(std::vector<ui::MenuItem>& menu)
{
    if (monitors_.size() < 2)
    {
        return;
    }

    std::vector<ui::MenuItem> displays;
    for (size_t i = 0; i < monitors_.size(); ++i)
    {
        const MonitorTarget& target = monitors_[i];

        const long width = target.rect.right - target.rect.left;
        const long height = target.rect.bottom - target.rect.top;

        wchar_t label[128];
        swprintf(label, 128, L"%ls %zu  (%ld × %ld)%ls",
                 UiText(L"显示器"), i + 1, width, height,
                 target.primary ? UiText(L"  · 主显示器") : L"");

        displays.push_back(ui::MenuItem::Command(
            kMenuMonitorBase + static_cast<UINT>(i), label, true,
            static_cast<int>(i) == monitorIndex_));
    }

    menu.push_back(ui::MenuItem::Submenu(UiText(L"显示器"),
                                         std::move(displays)));
}

void App::CheckDisplayChange()
{
    // Enumerate every time: the monitor count can remain unchanged across
    // RDP connect/disconnect, while resolution, bounds or identity changes.
    const bool topologyChanged = RefreshMonitors();
    if (monitorIndex_ < 0
        || monitorIndex_ >= static_cast<int>(monitors_.size()))
    {
        return;
    }

    const RECT work = CurrentWorkArea();
    const bool workChanged = !EqualRect(&work, &lastWorkArea_);
    const int monitorDpi = DockWindow::QueryMonitorDpi(
        monitors_[static_cast<size_t>(monitorIndex_)].handle,
        window_.Handle());
    const bool dpiChanged = monitorDpi != window_.GetDpi();

    // WM_DISPLAYCHANGE and session notifications also mean Explorer may have
    // forgotten the AppBar, even if screen geometry is unchanged.
    const bool forceResync = displayResyncPending_;
    displayResyncPending_ = false;
    if (topologyChanged || forceResync)
    {
        DetectRefreshRate();
    }

    // A one-time startup repair is needed for users upgrading from builds
    // whose update script force-killed the process before ABM_REMOVE.
    // Fold it into the regular topology/DPI refresh: RDP might also switch
    // scaling while the delayed repair is pending.
    bool startupAppBarRecovery = false;
    if (initialAppBarRecoveryPending_
        && std::chrono::steady_clock::now() >= initialAppBarRecoveryAt_)
    {
        initialAppBarRecoveryPending_ = false;
        if (!config_.settings.autoHide && !exitRequested_)
        {
            // Removing a healthy AppBar forces Explorer and maximized windows
            // to reflow twice. Repair only a missing or mismatched reservation.
            RECT slot{};
            bool aligned = false;
            if (window_.GetAppBarReservationBounds(slot))
            {
                switch (config_.settings.dockEdge)
                {
                case DockEdge::Bottom: aligned = work.bottom == slot.top; break;
                case DockEdge::Top:    aligned = work.top == slot.bottom; break;
                case DockEdge::Left:   aligned = work.left == slot.right; break;
                case DockEdge::Right:  aligned = work.right == slot.left; break;
                }
            }
            startupAppBarRecovery = !aligned;
        }
    }

    if (topologyChanged || dpiChanged || forceResync
        || startupAppBarRecovery)
    {
        window_.RemoveAppBarReservation();
        if (dpiChanged)
        {
            window_.SetDpi(monitorDpi);
            RebuildMetrics();
        }
        else
        {
            RepositionWindow();
        }
        WakeAnimation();
    }
    else if (workChanged)
    {
        // Another AppBar or the Windows taskbar may have changed the work
        // area while our cached reservation dimensions stayed the same.
        RepositionWindow(true);
    }
    else if (!config_.settings.autoHide && !exitRequested_)
    {
        RECT approved{};
        if (!window_.GetAppBarReservationBounds(approved))
        {
            // ABM_NEW/SETPOS can temporarily fail while Explorer restarts.
            // Retry on the existing 1Hz monitor check, not each frame.
            RepositionWindow();
        }
    }

    if (config_.settings.blockBottomTaskbar)
    {
        UpdateBottomTaskbarBlocking();
    }
}

void App::RestoreBottomTaskbar()
{
    trayPeekActive_ = false;
    trayPeekHovered_ = false;
    trayPeekLeaving_ = false;
    trayHotzoneTracking_ = false;

    for (HWND hwnd : hiddenTaskbars_)
    {
        if (hwnd && IsWindow(hwnd))
        {
            ShowWindow(hwnd, SW_SHOWNA);
        }
    }
    hiddenTaskbars_.clear();

    if (weEnabledTaskbarAutoHide_)
    {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (abd.hWnd)
        {
            abd.lParam = static_cast<LPARAM>(originalTaskbarState_);
            SHAppBarMessage(ABM_SETSTATE, &abd);
        }
        weEnabledTaskbarAutoHide_ = false;
        if (!exitRequested_)
        {
            displayResyncPending_ = true;
        }
    }
}

void App::UpdateBottomTaskbarBlocking()
{
    if (!config_.settings.blockBottomTaskbar || exitRequested_)
    {
        RestoreBottomTaskbar();
        return;
    }

    if (trayPeekActive_)
    {
        return;
    }

    HMONITOR targetMonitor = (monitorIndex_ >= 0
        && monitorIndex_ < static_cast<int>(monitors_.size()))
        ? monitors_[static_cast<size_t>(monitorIndex_)].handle
        : MonitorFromWindow(window_.Handle(), MONITOR_DEFAULTTOPRIMARY);

    if (!weEnabledTaskbarAutoHide_)
    {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (abd.hWnd)
        {
            const UINT_PTR state = SHAppBarMessage(ABM_GETSTATE, &abd);
            if ((state & ABS_AUTOHIDE) == 0)
            {
                originalTaskbarState_ = state;
                abd.lParam = static_cast<LPARAM>(state | ABS_AUTOHIDE);
                SHAppBarMessage(ABM_SETSTATE, &abd);
                weEnabledTaskbarAutoHide_ = true;
                displayResyncPending_ = true;
            }
        }
    }

    const std::vector<HWND> targets = FindBottomTaskbarsOnMonitor(targetMonitor);

    for (HWND oldHwnd : hiddenTaskbars_)
    {
        if (std::find(targets.begin(), targets.end(), oldHwnd) == targets.end())
        {
            if (oldHwnd && IsWindow(oldHwnd))
            {
                ShowWindow(oldHwnd, SW_SHOWNA);
            }
        }
    }

    std::vector<HWND> nextHidden;
    nextHidden.reserve(targets.size());
    for (HWND hwnd : targets)
    {
        if (IsWindowVisible(hwnd))
        {
            ShowWindow(hwnd, SW_HIDE);
        }
        nextHidden.push_back(hwnd);
    }
    hiddenTaskbars_ = std::move(nextHidden);
}

void App::BeginSystemTrayPeek(bool focusTray)
{
    if (!config_.settings.blockBottomTaskbar)
    {
        if (focusTray)
        {
            SendWinKeyCombo('B');
        }
        return;
    }

    HMONITOR targetMonitor = (monitorIndex_ >= 0
        && monitorIndex_ < static_cast<int>(monitors_.size()))
        ? monitors_[static_cast<size_t>(monitorIndex_)].handle
        : MonitorFromWindow(window_.Handle(), MONITOR_DEFAULTTOPRIMARY);

    if (hiddenTaskbars_.empty())
    {
        hiddenTaskbars_ = FindBottomTaskbarsOnMonitor(targetMonitor);
    }

    trayPeekActive_ = true;
    trayPeekHovered_ = false;
    trayPeekLeaving_ = false;
    trayPeekStartedAt_ = std::chrono::steady_clock::now();
    trayHotzoneTracking_ = false;

    for (HWND hwnd : hiddenTaskbars_)
    {
        if (hwnd && IsWindow(hwnd))
        {
            ShowWindow(hwnd, SW_SHOWNA);
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    if (focusTray)
    {
        SendWinKeyCombo('B');
    }

    if (config_.settings.dockEdge == DockEdge::Bottom && !fullscreenActive_)
    {
        autoHideHidePending_ = false;
        SetFullscreenVisibilityTarget(0.0f);
        WakeAnimation();
    }
}

void App::EndSystemTrayPeek()
{
    if (!trayPeekActive_)
    {
        return;
    }

    trayPeekActive_ = false;
    trayPeekHovered_ = false;
    trayPeekLeaving_ = false;
    UpdateBottomTaskbarBlocking();

    if (config_.settings.dockEdge == DockEdge::Bottom
        && !fullscreenActive_ && !config_.settings.autoHide)
    {
        SetFullscreenVisibilityTarget(1.0f);
        WakeAnimation();
    }
}

void App::ToggleSystemTrayPeek()
{
    if (trayPeekActive_)
    {
        EndSystemTrayPeek();
    }
    else
    {
        BeginSystemTrayPeek(true);
    }
}

void App::UpdateSystemTrayPeek()
{
    const RECT monitorRect = monitorIndex_ >= 0
            && monitorIndex_ < static_cast<int>(monitors_.size())
        ? monitors_[static_cast<size_t>(monitorIndex_)].rect
        : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
               GetSystemMetrics(SM_CYSCREEN)};

    POINT cursor{};
    if (!GetCursorPos(&cursor))
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    if (!trayPeekActive_)
    {
        if (config_.settings.blockBottomTaskbar
            && config_.settings.trayCornerHotzone
            && !fullscreenActive_ && !modal_ && !settingsWindowOpen_
            && !launcher_.Visible())
        {
            const bool mouseButtonDown =
                (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
            const LONG hotW = (std::max)(12L, static_cast<LONG>(
                std::lround(24.0f * dpiScale_)));
            const LONG hotH = (std::max)(4L, static_cast<LONG>(
                std::lround(8.0f * dpiScale_)));
            const bool inHotzone = !mouseButtonDown
                && cursor.x >= monitorRect.right - hotW
                && cursor.x <= monitorRect.right
                && cursor.y >= monitorRect.bottom - hotH
                && cursor.y <= monitorRect.bottom;

            if (inHotzone)
            {
                if (!trayHotzoneTracking_)
                {
                    trayHotzoneTracking_ = true;
                    trayHotzoneSince_ = now;
                }
                else if (std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - trayHotzoneSince_).count() >= 220)
                {
                    trayHotzoneTracking_ = false;
                    BeginSystemTrayPeek(true);
                }
            }
            else
            {
                trayHotzoneTracking_ = false;
            }
        }
        else
        {
            trayHotzoneTracking_ = false;
        }
        return;
    }

    if (!config_.settings.blockBottomTaskbar || exitRequested_)
    {
        EndSystemTrayPeek();
        return;
    }

    bool overTaskbar = PtInRect(&monitorRect, cursor) != FALSE
        && cursor.y >= monitorRect.bottom
            - static_cast<LONG>(std::lround(68.0f * dpiScale_));
    if (!overTaskbar)
    {
        for (HWND hwnd : hiddenTaskbars_)
        {
            if (hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd))
            {
                RECT rc{};
                if (GetWindowRect(hwnd, &rc) && PtInRect(&rc, cursor))
                {
                    overTaskbar = true;
                    break;
                }
            }
        }
    }

    if (overTaskbar)
    {
        trayPeekHovered_ = true;
        trayPeekLeaving_ = false;
        return;
    }

    if (IsSystemTrayPopupOpen())
    {
        trayPeekLeaving_ = false;
        return;
    }

    const HWND fg = GetForegroundWindow();
    const bool fgIsShell = IsTrayShellWindowClass(fg);
    const auto sinceStartMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            now - trayPeekStartedAt_).count();

    if (!trayPeekHovered_ && fgIsShell && sinceStartMs < 2500)
    {
        trayPeekLeaving_ = false;
        return;
    }

    if (!trayPeekLeaving_)
    {
        trayPeekLeaving_ = true;
        trayPeekLeaveSince_ = now;
        return;
    }

    const int rehideDelayMs = fgIsShell ? 900 : 450;
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            now - trayPeekLeaveSince_).count() >= rehideDelayMs)
    {
        EndSystemTrayPeek();
    }
}

void App::DetectRefreshRate()
{
    const wchar_t* device = nullptr;
    if (monitorIndex_ >= 0 && monitorIndex_ < static_cast<int>(monitors_.size())
        && !monitors_[monitorIndex_].device.empty())
    {
        device = monitors_[monitorIndex_].device.c_str();
    }
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    int hertz = 60;
    if (EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode)
        && mode.dmDisplayFrequency >= 30 && mode.dmDisplayFrequency <= 500)
    {
        hertz = static_cast<int>(mode.dmDisplayFrequency);
    }
    framePeriod_ = std::chrono::nanoseconds(1000000000LL / hertz);
    frameIntervalMs_ = (1000 + hertz / 2) / hertz;
}

float App::HoverStrength() const
{
    if (!mouseActive_)
    {
        return 0.0f;
    }

    // Fixed mode deliberately treats the whole expanded panel as the hover
    // surface. Using the base icon row here would make the panel collapse
    // as soon as the cursor crossed into either side of its reserved space,
    // even though HitTest still considered that space part of the dock.
    if (config_.settings.panelMode == PanelMode::Fixed
        && frame_.panelWidth > 0.0f)
    {
        const float left = frame_.panelX - metrics_.hitMargin;
        const float right = frame_.panelX + frame_.panelWidth
            + metrics_.hitMargin;

        if (mouseX_ >= left && mouseX_ <= right)
        {
            return 1.0f;
        }

        const float fadeDistance = metrics_.paddingX;
        return RowInfluenceFade(mouseX_, left, right, fadeDistance);
    }
    float coreLeft = 0.0f;
    float coreRight = 0.0f;
    float fadeDistance = 0.0f;
    RowInfluenceBounds(geometry_, items_.size(), metrics_,
                       coreLeft, coreRight, fadeDistance);
    // Keep the end icons active all the way to their visible outer edges.
    if (!items_.empty())
    {
        coreLeft = (std::min)(coreLeft, items_.front()->x);
        coreRight = (std::max)(coreRight, items_.back()->x + items_.back()->width);
    }
    return RowInfluenceFade(mouseX_, coreLeft, coreRight, fadeDistance);
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

void App::Tick(double dt)
{
    // How much the pointer drives the dock this frame. Engaging is instant;
    // releasing glides down so the icons never snap back, whatever way the
    // cursor leaves (past the end of the row, upwards, or off the window).
    const float wanted = HoverStrength();
    // Never integrate an idle wait as motion towards a newly sampled cursor.
    const double hoverDt = (std::min)(dt, (std::max)(1.0 / 60.0,
        std::chrono::duration<double>(framePeriod_).count()));

    // Lift the dragged icon smoothly above the dock while it is held.
    const float wantedLift = draggingIndex_ >= 0 ? 1.0f : 0.0f;
    const float liftStep = ClampF(static_cast<float>(dt) * 14.0f,
                                  0.0f, 1.0f);
    dragLift_ += (wantedLift - dragLift_) * liftStep;

    if (wanted >= hoverPresence_)
    {
        hoverPresence_ = wanted;
    }
    else
    {
        hoverPresence_ = wanted
            + (hoverPresence_ - wanted)
              * static_cast<float>(std::exp(-hoverDt / kReleaseSeconds));

        if (hoverPresence_ - wanted < kReleaseCutoff)
        {
            hoverPresence_ = wanted;
        }
    }

    // Follow the cursor while it still drives the dock; hold the last
    // influential position through the release so the geometry has a stable
    // shape to fade out from.
    if (wanted > 0.0f)
    {
        anchorX_ = mouseX_;
    }

    const float expansion = config_.settings.panelMode == PanelMode::Fixed
        ? (std::max)(0.0f, panelWidth_.value - geometry_.basePanelWidth) : 0.0f;
    UpdateScaleTargets(pointers_, anchorX_, hoverPresence_, metrics_, expansion);

    // Only the release tail keeps the loop alive; a settled hover stays
    // idle so a resting dock costs nothing.
    bool moving = hoverPresence_ != wanted
        || std::fabs(dragLift_ - wantedLift) > 0.001f;

    const float bounceDir = metrics_.anchorIconsAtTop ? 1.0f : -1.0f;

    for (auto& item : items_)
    {
        if (config_.settings.panelMode == PanelMode::Static)
        {
            item->scaleSpring.Reset(1.0f);
            item->scale = 1.0f;
        }
        else
        {
            item->scaleSpring.Update(hoverDt, kScaleSpring);
            item->scale = ClampF(item->scaleSpring.value,
                                 0.5f, metrics_.magnification + 0.1f);
            if (!item->scaleSpring.Settled(kScaleSpring))
            {
                moving = true;
            }
        }

        if (item->launching)
        {
            item->launchElapsed += dt;
            item->bounceTimer -= static_cast<float>(dt);

            if (item->bounceTimer <= 0.0f && item->launchBouncesRemaining > 0)
            {
                item->bounceSpring.AddImpulse(bounceDir * kBounce.impulse * dockScale_);
                --item->launchBouncesRemaining;
                if (item->launchBouncesRemaining > 0)
                {
                    item->bounceTimer = kBounce.interval;
                }
                else
                {
                    item->launching = false;
                }
            }
            else if (item->launchBouncesRemaining <= 0)
            {
                item->launching = false;
            }
        }

        item->bounceSpring.Update(dt, kBounce.spring);
        item->bounceOffset = item->bounceSpring.value;

        if (item->launching
            || !item->bounceSpring.Settled(kBounce.spring))
        {
            moving = true;
        }

        if (item->attentionBounceActive)
        {
            if (item->launching)
            {
                item->attentionBounceActive = false;
                item->attentionBounceElapsed = 0.0;
            }
            else
            {
                item->attentionBounceElapsed += dt;
                if (item->attentionBounceElapsed >= kAttentionBounceDuration)
                {
                    item->attentionBounceActive = false;
                    item->attentionBounceElapsed = 0.0;
                }
                else
                {
                    item->bounceOffset = bounceDir
                        * AttentionBounceHeight(item->attentionBounceElapsed)
                        * dockScale_;
                }
                moving = true;
            }
        }

        const float badgeTarget =
            (item->hasAttention && config_.settings.notifyAttention) ? 1.0f : 0.0f;
        if (std::fabs(item->attentionBadgePresence - badgeTarget) > 0.005f)
        {
            const float speed =
                badgeTarget > item->attentionBadgePresence ? 9.0f : 11.0f;
            item->attentionBadgePresence = badgeTarget
                + (item->attentionBadgePresence - badgeTarget)
                  * static_cast<float>(std::exp(-dt * speed));
            if (std::fabs(item->attentionBadgePresence - badgeTarget) <= 0.005f)
            {
                item->attentionBadgePresence = badgeTarget;
            }
            moving = true;
        }
        else
        {
            item->attentionBadgePresence = badgeTarget;
        }
    }

    if (config_.settings.panelMode == PanelMode::Fixed)
    {
        // Expand once on entry, collapse on exit: the width is not a function
        // of the current scales, so the icons always stay inside the panel.
        // Driven by the same eased presence value as the icons, so leaving
        // the dock never pops.
        // Fixed-panel expansion stays independent of the magnification
        // setting. The extra width is based only on unscaled icon dimensions.
        constexpr float kFixedPanelStretchPerIcon = 0.42f;
        const float fixedStretch = static_cast<float>(items_.size())
            * metrics_.iconSize * kFixedPanelStretchPerIcon;
        panelWidth_.target = geometry_.basePanelWidth
            + fixedStretch * hoverPresence_;

        panelWidth_.Update(hoverDt, kPanelSpring);

        if (!panelWidth_.Settled(kPanelSpring))
        {
            moving = true;
        }

        frame_ = ApplyLayout(pointers_, geometry_, panelWidth_.value,
                             anchorX_, hoverPresence_, metrics_);
    }
    else
    {
        frame_ = ApplyLayout(pointers_, geometry_, 0.0f,
                             anchorX_, hoverPresence_, metrics_);
    }

    // Keep a live insertion slot under the dragged icon. The row is laid out
    // normally first, then the neighbours are shifted by one icon cell so a
    // visible gap opens where the dragged item will be dropped.
    if (draggingIndex_ >= 0
        && draggingIndex_ < static_cast<int>(items_.size()))
    {
        const int from = draggingIndex_;
        int firstPinned = -1;
        int pinnedCount = 0;
        int beforePointer = 0;

        for (int i = 0; i < static_cast<int>(items_.size()); ++i)
        {
            if (items_[static_cast<size_t>(i)]->group() != DockItem::Group::Launchers)
            {
                continue;
            }

            if (firstPinned < 0)
            {
                firstPinned = i;
            }

            if (i != from
                && mouseX_ > items_[static_cast<size_t>(i)]->centerX)
            {
                ++beforePointer;
            }
            ++pinnedCount;
        }

        int target = from;
        dragCollectionTargetIndex_ = CollectionTargetAt(mouseX_, mouseY_);

        if (dragCollectionTargetIndex_ >= 0)
        {
            target = from;
            dragVisualTargetIndex_ = from;
        }
        else if (firstPinned >= 0 && pinnedCount > 0)
        {
            target = firstPinned + beforePointer;
            target = std::clamp(
                target, firstPinned, firstPinned + pinnedCount - 1);
        }

        dragTargetIndex_ = target;
        if (target != from)
        {
            // Keep the last slot alive while the pointer crosses the
            // original position, so displaced neighbours ease back home.
            dragVisualTargetIndex_ = target;
        }

        const float desired = target == from ? 0.0f : 1.0f;
        const float placeholderStep = ClampF(
            static_cast<float>(dt) * 16.0f, 0.0f, 1.0f);
        dragPlaceholderAmount_ +=
            (desired - dragPlaceholderAmount_) * placeholderStep;

        if (std::fabs(dragPlaceholderAmount_ - desired) > 0.001f)
        {
            moving = true;
        }

        const int visualTarget = dragVisualTargetIndex_;
        if (dragCollectionTargetIndex_ < 0
            && visualTarget >= 0
            && visualTarget != from
            && dragPlaceholderAmount_ > 0.001f)
        {
            const float slot = items_[static_cast<size_t>(from)]->width
                + metrics_.spacing;

            if (visualTarget > from)
            {
                for (int i = from + 1; i <= visualTarget; ++i)
                {
                    DockItem& item = *items_[static_cast<size_t>(i)];
                    item.x -= slot * dragPlaceholderAmount_;
                    item.centerX -= slot * dragPlaceholderAmount_;
                }
            }
            else
            {
                for (int i = visualTarget; i < from; ++i)
                {
                    DockItem& item = *items_[static_cast<size_t>(i)];
                    item.x += slot * dragPlaceholderAmount_;
                    item.centerX += slot * dragPlaceholderAmount_;
                }
            }
        }
    }
    else
    {
        dragCollectionTargetIndex_ = -1;
    }

    // Keep visual easing independent of the live drop hit test. Each previous
    // target can settle back even when the pointer crosses directly to another.
    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
    {
        auto& tile = *items_[i];
        const bool target = i == dragCollectionTargetIndex_;
        const bool source = i == draggingIndex_;
        if (target || source)
        {
            tile.showDropRing = target;
        }
        auto& feedback = tile.dropFeedback;
        feedback.target = target || (source && dragCollectionTargetIndex_ >= 0) ? 1.0f : 0.0f;
        if (feedback.value != feedback.target || feedback.velocity != 0.0f)
        {
            feedback.Update((std::min)(dt, 1.0 / 30.0), kDropFeedback);
            if (!feedback.Settled(kDropFeedback))
            {
                moving = true;
            }
        }
    }

    int tooltipIndex = -1;
    // During an auto-hide reveal, the dock moves underneath a stationary
    // pointer. A transient hit on an icon must not start a tooltip/menu that
    // will immediately fade when the moving dock clears the pointer.
    const bool dockReadyForTooltip = !config_.settings.autoHide
        || (fullscreenVisibility_.target >= 0.999f
            && fullscreenVisibility_.value >= 0.98f);
    const bool pointerOnWindowMenu =
        PointInWindowMenu(mousePhysicalX_, mousePhysicalY_);

    if (draggingIndex_ < 0 && mouseActive_ && dockReadyForTooltip
        && !pointerOnWindowMenu)
    {
        tooltipIndex = IndexAtPoint(mouseX_, mouseY_);
    }

    DockItem* hoveredItem = tooltipIndex >= 0
        && tooltipIndex < static_cast<int>(items_.size())
        ? items_[static_cast<size_t>(tooltipIndex)].get()
        : nullptr;

    const bool canExpandWindows =
        hoveredItem && hoveredItem->running;

    if (draggingIndex_ >= 0 || !dockReadyForTooltip)
    {
        windowMenuVisible_ = false;
        windowMenuLeaveElapsed_ = 0.0f;
        windowMenuHoveredRow_ = -1;
        windowMenuPressedRow_ = -1;
        windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
    }
    else if (canExpandWindows)
    {
        if (windowMenuItemId_ != hoveredItem->id)
        {
            windowMenuItemId_ = hoveredItem->id;
            windowMenuHoveredRow_ = -1;
            windowMenuPressedRow_ = -1;
            windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
        }

        // Preview menu replaces the ordinary tooltip bubble, so it follows
        // the same immediate hover semantics instead of maintaining its own
        // Windows-taskbar-style delay setting.
        if (!windowMenuVisible_)
        {
            windowMenuVisible_ = true;
            needsRender_ = true;
        }

        windowMenuLeaveElapsed_ = 0.0f;
    }
    else if (windowMenuVisible_)
    {
        if (pointerOnWindowMenu)
        {
            windowMenuLeaveElapsed_ = 0.0f;
        }
        else
        {
            // Keep only the small icon-to-bubble crossing grace period.
            constexpr float kWindowMenuLeaveDelay = 0.18f;
            windowMenuLeaveElapsed_ += static_cast<float>(dt);
            moving = true;

            if (windowMenuLeaveElapsed_ >= kWindowMenuLeaveDelay)
            {
                windowMenuVisible_ = false;
                windowMenuLeaveElapsed_ = 0.0f;
                windowMenuHoveredRow_ = -1;
                windowMenuPressedRow_ = -1;
                windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
                needsRender_ = true;
            }
        }
    }
    else
    {
        windowMenuLeaveElapsed_ = 0.0f;
    }

    // The represented app may have closed its last previewable window.
    // Never leave a stale preview bubble alive.
    if (windowMenuVisible_)
    {
        const auto menuItem = std::find_if(
            items_.begin(), items_.end(), [this](const auto& item)
            {
                return item->id == windowMenuItemId_;
            });

        if (menuItem == items_.end() || !(*menuItem)->running)
        {
            windowMenuVisible_ = false;
            windowMenuHoveredRow_ = -1;
            windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
            needsRender_ = true;
        }
    }

    if (tooltipIndex >= 0
        && tooltipIndex < static_cast<int>(items_.size())
        && !canExpandWindows)
    {
        tooltipItemId_ = items_[static_cast<size_t>(tooltipIndex)]->id;
    }

    // A previewable running app *is* the tooltip bubble. Kill the ordinary
    // name bubble immediately so the two never overlap or cross-fade.
    const bool suppressTooltip =
        canExpandWindows
        || (windowMenuVisible_ && pointerOnWindowMenu);

    if (suppressTooltip)
    {
        tooltipPresence_ = 0.0f;
        tooltipOpacity_ = 0.0f;
    }
    else
    {
        const float tooltipTarget = tooltipIndex >= 0 ? 1.0f : 0.0f;
        const float fadeSeconds = ClampF(
            config_.settings.tooltipFadeSeconds, 0.05f, 1.0f);
        const float tooltipStep = 1.0f - static_cast<float>(
            std::exp(-dt / (static_cast<double>(fadeSeconds) * 0.35)));
        tooltipPresence_ += (tooltipTarget - tooltipPresence_) * tooltipStep;
        if (std::fabs(tooltipPresence_ - tooltipTarget) < 0.003f)
        {
            tooltipPresence_ = tooltipTarget;
        }
        tooltipOpacity_ =
            ClampF(config_.settings.tooltipOpacity, 0.0f, 1.0f)
            * tooltipPresence_;
        if (tooltipPresence_ != tooltipTarget)
        {
            moving = true;
        }
    }

    SpringParams fullscreenSpring = kFullscreenSlideSpring;
    const float previousFullscreenVisibility = fullscreenVisibility_.value;
    if (hideAnimationActive_)
    {
        hideAnimationElapsed_ += dt;
        const int durationMs = std::clamp(
            config_.settings.autoHideAnimationMs, 0, 1000);
        if (durationMs == 0)
        {
            fullscreenVisibility_.value = hideAnimationTarget_;
            hideAnimationActive_ = false;
        }
        else
        {
            const double duration = durationMs / 1000.0;
            const float t = static_cast<float>(std::clamp(
                hideAnimationElapsed_ / duration, 0.0, 1.0));
            // Ease in/out so both reveal and retract remain visibly smooth.
            const float eased = t * t * (3.0f - 2.0f * t);
            fullscreenVisibility_.value = hideAnimationStart_
                + (hideAnimationTarget_ - hideAnimationStart_) * eased;
            if (t >= 1.0f)
            {
                fullscreenVisibility_.value = hideAnimationTarget_;
                hideAnimationActive_ = false;
            }
        }
        fullscreenVisibility_.target = hideAnimationTarget_;
    }
    else
    {
        fullscreenVisibility_.Update(dt, fullscreenSpring);
    }
    if (std::fabs(fullscreenVisibility_.value - previousFullscreenVisibility)
        > 0.0001f)
    {
        UpdateDockWindowPosition();
    }
    if (hideAnimationActive_ || !fullscreenVisibility_.Settled(fullscreenSpring))
    {
        moving = true;
    }

    const bool indicatorAllowed = config_.settings.autoHide
        && !fullscreenActive_ && !exitRequested_ && !settingsWindowOpen_
        && !launcher_.Visible();
    // Drive the status indicator from the dock's own progress. Independent
    // springs made the bar appear/disappear a beat before the dock moved.
    hideIndicatorVisibility_.target = indicatorAllowed
        ? 1.0f - ClampF(fullscreenVisibility_.value, 0.0f, 1.0f)
        : 0.0f;
    hideIndicatorVisibility_.value = hideIndicatorVisibility_.target;

    if (hideIndicatorVisibility_.value > 0.001f)
    {
        const RECT dockBounds = window_.GetBounds();
        RECT indicatorRect = CurrentWorkArea();
        if (monitorIndex_ >= 0
            && monitorIndex_ < static_cast<int>(monitors_.size()))
        {
            indicatorRect =
                monitors_[static_cast<size_t>(monitorIndex_)].rect;
        }

        const int indicatorHeight = (std::max)(
            1, static_cast<int>(std::lround(5.0f * dockScale_)));
        const int fullIndicatorWidth = (std::max)(
            1, static_cast<int>(std::lround(frame_.panelWidth)));
        const float indicatorStretch = 0.88f
            + 0.12f * ClampF(hideIndicatorVisibility_.value, 0.0f, 1.0f);
        const int indicatorLength = (std::max)(
            1, static_cast<int>(std::lround(
                fullIndicatorWidth * indicatorStretch)));
        int indicatorX = dockBounds.left
            + static_cast<int>(std::lround(frame_.panelX
                + (fullIndicatorWidth - indicatorLength) * 0.5f));
        int indicatorY = indicatorRect.bottom - indicatorHeight;
        int indicatorWidth = indicatorLength;
        int actualIndicatorHeight = indicatorHeight;
        if (config_.settings.dockEdge == DockEdge::Top)
        {
            indicatorY = indicatorRect.top;
        }
        else if (config_.settings.dockEdge == DockEdge::Left
                 || config_.settings.dockEdge == DockEdge::Right)
        {
            indicatorWidth = indicatorHeight;
            actualIndicatorHeight = indicatorLength;
            indicatorX = config_.settings.dockEdge == DockEdge::Left
                ? indicatorRect.left : indicatorRect.right - indicatorWidth;
            indicatorY = dockBounds.top + static_cast<int>(std::lround(
                frame_.panelX + (fullIndicatorWidth - indicatorLength) * 0.5f));
        }

        float red = 1.0f, green = 1.0f, blue = 1.0f, colorAlpha = 1.0f;
        const std::wstring& edgeColor =
            config_.settings.backgroundBottom.empty()
                ? config_.settings.backgroundTop
                : config_.settings.backgroundBottom;
        ParseHexColor(edgeColor, red, green, blue, colorAlpha);
        const COLORREF indicatorColor = RGB(
            static_cast<BYTE>(std::lround(ClampF(red, 0.0f, 1.0f) * 255.0f)),
            static_cast<BYTE>(std::lround(ClampF(green, 0.0f, 1.0f) * 255.0f)),
            static_cast<BYTE>(std::lround(ClampF(blue, 0.0f, 1.0f) * 255.0f)));
        const BYTE indicatorOpacity = static_cast<BYTE>(std::lround(
            255.0f * ClampF(config_.settings.backgroundOpacity, 0.0f, 1.0f)
            * ClampF(colorAlpha, 0.0f, 1.0f)
            * ClampF(hideIndicatorVisibility_.value, 0.0f, 1.0f)));
        window_.UpdateHideIndicator(
            true, indicatorX, indicatorY, indicatorWidth,
            actualIndicatorHeight,
            indicatorOpacity, indicatorColor);
    }
    else
    {
        window_.UpdateHideIndicator(false, 0, 0, 0, 0, 0, RGB(255, 255, 255));
    }

    Render();

    if (exitRequested_ && !hideAnimationActive_
        && fullscreenVisibility_.Settled(fullscreenSpring))
    {
        // Finish the slide before destroying the layered window and
        // releasing its work-area reservation.
        window_.Destroy();
        return;
    }

    animating_ = moving;
}

void App::Render()
{
    // Update the panel brushes before BeginDraw() builds the brush cache.
    // Settings dialogs call Render() synchronously while the main loop is
    // modal; doing this after BeginDraw() makes a newly picked colour wait
    // for an unrelated later frame (often the next mouse move).
    {
        float tr = 0.0f, tg = 0.0f, tb = 0.0f, ta = 0.0f;
        float br = 0.0f, bg = 0.0f, bb = 0.0f, ba = 0.0f;

        const bool hasTop = ParseHexColor(config_.settings.backgroundTop,
                                          tr, tg, tb, ta);
        const bool hasBottom = ParseHexColor(config_.settings.backgroundBottom,
                                             br, bg, bb, ba);

        // A single top colour is a deliberate solid-colour panel. The
        // bottom stop is only needed when the user enables the gradient.
        const bool usePanelColour = hasTop;
        const D2D1_COLOR_F solidOrTop = hasTop
            ? D2D1::ColorF(tr, tg, tb)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f);

        renderer_.SetPanelBackground(
            solidOrTop,
            hasBottom ? D2D1::ColorF(br, bg, bb) : solidOrTop,
            usePanelColour);
    }

    if (!renderer_.BeginDraw())
    {
        return;
    }

    renderer_.DrawShadow(frame_.panelX, geometry_.panelY, frame_.panelWidth);

    renderer_.DrawBackground(frame_.panelX,
                             geometry_.panelY,
                             frame_.panelWidth,
                             config_.settings.backgroundOpacity,
                             config_.settings.borderOpacity);

    for (size_t i = 1; i < items_.size(); ++i)
    {
        const DockItem& left = *items_[i - 1];
        const DockItem& right = *items_[i];
        if (left.group() == right.group()) continue;
        // Centre the line in the visible empty gap, even when the two
        // neighbouring icons have different animated magnification.
        const float dividerX = (left.x + left.width + right.x) * 0.5f;
        const float inset = metrics_.paddingY * 0.7f;
        renderer_.DrawDivider(
            dividerX,
            geometry_.panelY + inset,
            geometry_.panelY + geometry_.panelHeight - inset);
    }

    // Keep the uploaded mip close to the largest on-screen icon size.
    // D2D1's DC render target only offers bilinear bitmap filtering; feeding
    // it a bitmap that is ~2x larger than the final icon forces another
    // heavy minification pass and produces visible stair-stepping on 1080p
    // displays. WIC performs the expensive high-quality downscale once, then
    // D2D only has to resize within a narrow range while hover animation runs.
    // 1.25 leaves headroom for spring overshoot and the 8% drag lift without
    // making the normal-size icon a tiny sample of an oversized bitmap.
    constexpr float kIconMipHeadroom = 1.25f;
    const unsigned int displaySize = static_cast<unsigned int>(
        std::ceil(metrics_.iconSize * metrics_.magnification
                  * kIconMipHeadroom));


    const IconBackdrop& backdrop = config_.settings.backdrop;

    // Temporarily move the dragged item for this frame only. The layout
    // remains unchanged, so the normal row can still be used to calculate
    // the eventual insertion point on release.
    DockItem* draggedVisual = nullptr;
    float savedDragCenterX = 0.0f;
    float savedDragSize = 0.0f;
    float savedDragBaselineBottom = 0.0f;

    if (draggingIndex_ >= 0
        && draggingIndex_ < static_cast<int>(items_.size()))
    {
        draggedVisual = items_[static_cast<size_t>(draggingIndex_)].get();
        savedDragCenterX = draggedVisual->centerX;
        savedDragSize = draggedVisual->size;
        savedDragBaselineBottom = draggedVisual->baselineBottom;

        const float visualSize = savedDragSize
            * (1.0f + 0.08f * dragLift_);
        const float visualCenterX = mouseX_ - dragGrabX_;
        const float visualCenterY = mouseY_ - dragGrabY_
            - 8.0f * dockScale_ * dragLift_;

        draggedVisual->centerX = visualCenterX;
        draggedVisual->size = visualSize;
        draggedVisual->baselineBottom = visualCenterY + visualSize * 0.5f;
    }


    // Paint the floating icon above its neighbours in both drag directions.
    for (size_t i = 0; i < items_.size(); ++i)
    {
        size_t index = i;
        if (draggedVisual && i >= static_cast<size_t>(draggingIndex_))
        {
            index = i + 1 < items_.size() ? i + 1 : static_cast<size_t>(draggingIndex_);
        }
        auto& item = items_[index];
        const PlateStyle& own = item->plate;

        const bool plateOn = own.enabled;

        // How much of the plate the icon itself occupies. A zero stored
        // ratio means "follow the global default".
        const float iconFill = plateOn
            ? ClampF(own.iconScale > 0.0f ? own.iconScale : backdrop.iconScale,
                     0.4f, 1.5f)
            : (item->kind == DockItemKind::TrashWidget ? 0.85f : 1.0f);

        // Clip against the plate, independent of the artwork's fill ratio.
        // The artwork itself stays unmasked so shrinking it does not shrink
        // the clipping boundary along with it.
        // Shrink both tiles around their centres without changing hit testing or the ring.
        const float dropScale = 1.0f - 0.20f * item->dropFeedback.value;
        const float visualScale = item->scale * dropScale;
        const float size = item->size * dropScale;
        const float bottom = item->baselineBottom + item->bounceOffset
            - (item->size - size) * 0.5f;
        const float baseRadius = backdrop.cornerRadius * dockScale_;

        if (item->kind == DockItemKind::ClockWidget)
        {
            const float plateWidth = (!config_.settings.clockAnalog && item->wideClock)
                ? (2.0f * size + metrics_.spacing * dropScale)
                : size;
            const D2D1_RECT_F plate = D2D1::RectF(
                item->centerX - plateWidth * 0.5f,
                bottom - size,
                item->centerX + plateWidth * 0.5f,
                bottom);

            const float clockFill = ClampF(
                own.iconScale > 0.0f ? own.iconScale : 1.0f,
                0.5f, 1.5f);
            const float faceSize = size * clockFill;
            const float faceWidth = item->wideClock
                ? (2.0f * size + metrics_.spacing * dropScale) * clockFill : faceSize;
            const float faceTop = plate.top + (size - faceSize) * 0.5f;
            const D2D1_RECT_F faceRect = D2D1::RectF(
                item->centerX - faceWidth * 0.5f,
                faceTop,
                item->centerX + faceWidth * 0.5f,
                faceTop + faceSize);

            const float plateOpacity = ClampF(
                own.opacity >= 0.0f ? own.opacity : backdrop.opacity,
                0.0f, 1.0f);
            const D2D1_COLOR_F top = PlateColor(own.top, kDefaultPlateTop);
            const D2D1_COLOR_F bottomColor = own.customBottom
                ? PlateColor(own.bottom, DerivedPlateBottom(top))
                : DerivedPlateBottom(top);

            if (plateOn)
            {
                renderer_.DrawIconBackdrop(
                    plate,
                    baseRadius * visualScale,
                    plateOpacity,
                    true,
                    top,
                    bottomColor,
                    own.gradientStyle);
            }

            const float topLuma =
                0.2126f * top.r + 0.7152f * top.g + 0.0722f * top.b;
            const float botLuma =
                0.2126f * bottomColor.r + 0.7152f * bottomColor.g
                + 0.0722f * bottomColor.b;
            const bool lightPlate =
                (0.5f * (topLuma + botLuma) > 0.58f) && (plateOpacity >= 0.35f);

            const bool clipped = plateOn && renderer_.PushRoundedClip(
                D2D1::RoundedRect(plate, baseRadius * visualScale,
                                  baseRadius * visualScale));
            if (!config_.settings.clockAnalog)
            {
                renderer_.DrawDigitalClock(faceRect, clockHour_, clockMinute_,
                                           config_.settings.digitalClockColors,
                                           plateOn);
            }
            else
            {
                renderer_.DrawAnalogClock(
                    faceRect,
                    clockHour_,
                    clockMinute_,
                    plateOn,
                    lightPlate);
            }
            if (clipped)
            {
                renderer_.PopClip();
            }

            if (plateOn)
            {
                renderer_.DrawPlateRim(
                    plate,
                    baseRadius * visualScale,
                    own.strokeOpacity >= 0.0f
                        ? own.strokeOpacity
                        : backdrop.strokeOpacity,
                    config_.settings.backdrop.strokeWidth
                        * dockScale_ * visualScale,
                    [&]()
                    {
                        float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                        if (ParseHexColor(own.strokeColor, r, g, b, a))
                        {
                            return D2D1::ColorF(r, g, b, a);
                        }
                        return D2D1::ColorF(1, 1, 1, 1);
                    }());
            }
            continue;
        }

        if (item->IsDownloads())
        {
            if (config_.settings.downloadDisplay && item->collectionPreviewSources[0])
            {
                item->EnsureCollectionBitmaps(renderer_.Target(), renderer_.Wic(), displaySize);
                ID2D1Bitmap* images[3]{};
                int count = 0;
                const int limit = config_.settings.downloadDisplay == 1 ? 1 : 3;
                while (count < limit && item->collectionPreviewBitmaps[count])
                {
                    images[count] = item->collectionPreviewBitmaps[count].Get();
                    ++count;
                }
                if (count)
                {
                    renderer_.DrawDownloadStack(images, count, D2D1::RectF(
                        item->centerX - size * 0.5f, bottom - size,
                        item->centerX + size * 0.5f, bottom));
                    continue;
                }
            }
            if (item->EnsureIconBitmap(renderer_.Target(), renderer_.Wic(), displaySize, 0.f, 1.f))
            {
                const float half = size * 0.5f * (own.iconScale > 0.f ? own.iconScale : 1.f);
                const float cy = bottom - size * 0.5f;
                renderer_.DrawIcon(item->icon.Get(), D2D1::RectF(
                    item->centerX - half, cy - half, item->centerX + half, cy + half));
            }
            continue;
        }

        if (item->kind == DockItemKind::Collection)
        {
            const D2D1_RECT_F plate = D2D1::RectF(
                item->centerX - size * 0.5f,
                bottom - size,
                item->centerX + size * 0.5f,
                bottom);

            const float plateOpacity = ClampF(
                own.opacity >= 0.0f ? own.opacity : backdrop.opacity,
                0.0f, 1.0f);
            const D2D1_COLOR_F top = PlateColor(own.top, kDefaultPlateTop);
            const D2D1_COLOR_F bottomColor = own.customBottom
                ? PlateColor(own.bottom, DerivedPlateBottom(top))
                : top;

            if (plateOn)
            {
                renderer_.DrawIconBackdrop(
                    plate,
                    baseRadius * visualScale,
                    plateOpacity,
                    own.customBottom,
                    top,
                    bottomColor);
            }

            const float gridFill = ClampF(
                own.iconScale > 0.0f ? own.iconScale : 1.0f,
                0.5f, 1.5f);
            const unsigned int miniSize = (std::max)(
                32u,
                static_cast<unsigned int>(std::ceil(displaySize * 0.44f)));
            item->EnsureCollectionBitmaps(
                renderer_.Target(), renderer_.Wic(), miniSize);

            ID2D1Bitmap* bitmaps[4] =
            {
                item->collectionPreviewBitmaps[0].Get(),
                item->collectionPreviewBitmaps[1].Get(),
                item->collectionPreviewBitmaps[2].Get(),
                item->collectionPreviewBitmaps[3].Get(),
            };

            const float gridSize = size * gridFill;
            const float gridTop = plate.top + (size - gridSize) * 0.5f;
            const D2D1_RECT_F gridRect = D2D1::RectF(
                item->centerX - gridSize * 0.5f,
                gridTop,
                item->centerX + gridSize * 0.5f,
                gridTop + gridSize);

            const float topLuma =
                0.2126f * top.r + 0.7152f * top.g + 0.0722f * top.b;
            const float botLuma =
                0.2126f * bottomColor.r + 0.7152f * bottomColor.g
                + 0.0722f * bottomColor.b;
            const bool lightPlate = plateOn
                ? ((0.5f * (topLuma + botLuma) > 0.58f) && (plateOpacity >= 0.35f))
                : false;

            const bool clipped = plateOn && renderer_.PushRoundedClip(
                D2D1::RoundedRect(plate, baseRadius * visualScale,
                                  baseRadius * visualScale));
            auto placeholder = PlateColor(item->collectionColors.placeholder,
                                          D2D1::ColorF(1.0f, 1.0f, 1.0f));
            placeholder.a = item->collectionColors.placeholderOpacity;
            renderer_.DrawCollectionIcon(gridRect, bitmaps, lightPlate, placeholder);
            if (clipped)
            {
                renderer_.PopClip();
            }

            if (plateOn)
            {
                renderer_.DrawPlateRim(
                    plate,
                    baseRadius * visualScale,
                    own.strokeOpacity >= 0.0f
                        ? own.strokeOpacity
                        : backdrop.strokeOpacity,
                    config_.settings.backdrop.strokeWidth
                        * dockScale_ * visualScale,
                    [&]()
                    {
                        float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                        if (ParseHexColor(own.strokeColor, r, g, b, a))
                        {
                            return D2D1::ColorF(r, g, b, a);
                        }
                        return D2D1::ColorF(1, 1, 1, 1);
                    }());
            }

            continue;
        }

        if (!item->EnsureIconBitmap(renderer_.Target(), renderer_.Wic(),
                                    displaySize, 0.0f, iconFill))
        {
            continue;
        }


        const D2D1_RECT_F plate = D2D1::RectF(
            item->centerX - size * 0.5f,
            bottom - size,
            item->centerX + size * 0.5f,
            bottom);

        const float plateOpacity = ClampF(
            own.opacity >= 0.0f ? own.opacity : backdrop.opacity,
            0.0f, 1.0f);

        // The plate is always a vertical blend: from the icon's colour, or
        // from an automatically darkened offset unless the user pinned a
        // second colour.
        const D2D1_COLOR_F top = PlateColor(own.top, kDefaultPlateTop);
        const D2D1_COLOR_F bottomColor = own.customBottom
            ? PlateColor(own.bottom, DerivedPlateBottom(top))
            : DerivedPlateBottom(top);

        if (plateOn)
        {
            renderer_.DrawIconBackdrop(
                plate,
                baseRadius * visualScale,
                plateOpacity,
                true,
                top,
                bottomColor,
                own.gradientStyle);
        }

        const float iconSize = size * iconFill;
        const float iconTop = plate.top + (size - iconSize) * 0.5f;
        if (!renderer_.PushRoundedClip(D2D1::RoundedRect(
            plate, baseRadius * visualScale,
            baseRadius * visualScale)))
        {
            continue;
        }
        renderer_.DrawIcon(item->icon.Get(),
            D2D1::RectF(item->centerX - iconSize * 0.5f,
                        iconTop,
                        item->centerX + iconSize * 0.5f,
                        iconTop + iconSize));
        renderer_.PopClip();

        // The rim belongs to the rounded plate. Turning the plate off
        // hides the rim too; users should not have to zero a separate opacity
        // control just to get a plain icon.
        if (plateOn)
        {
            renderer_.DrawPlateRim(plate,
                                   baseRadius * visualScale,
                                   item->plate.strokeOpacity >= 0.0f
                                       ? item->plate.strokeOpacity
                                       : backdrop.strokeOpacity,
                                   config_.settings.backdrop.strokeWidth
                                       * dockScale_ * visualScale,
                                   [&]()
                                   {
                                       float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                                       if (ParseHexColor(item->plate.strokeColor,
                                                         r, g, b, a))
                                       {
                                           return D2D1::ColorF(r, g, b, a);
                                       }
                                       return D2D1::ColorF(1, 1, 1, 1);
                                   }());
        }

        if (item->attentionBadgePresence > 0.005f)
        {
            renderer_.DrawAttentionBadge(
                plate, dockScale_, item->attentionBadgePresence);
        }
    }

    windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
    windowMenuVisibleRows_ = 0;
    windowMenuItemWidth_ = 0.0f;

    if (windowMenuVisible_ && !windowMenuItemId_.empty())
    {
        const auto menuItem = std::find_if(
            items_.begin(), items_.end(), [this](const auto& item)
            {
                return item->id == windowMenuItemId_;
            });

        if (menuItem != items_.end() && (*menuItem)->running)
        {
            const DockItem& item = **menuItem;

            // The preview menu is the running-app version of the name
            // bubble. It inherits the bubble's scale, corner radius, opacity
            // and triangular tail instead of maintaining a separate style.
            const float bubbleScale = ClampF(
                config_.settings.tooltipScale * kTooltipScaleBaseline,
                0.5f, 2.0f);
            const float uiScale = dpiScale_ * bubbleScale;

            // Compact horizontal cards. Each card frames the window title
            // above the live thumbnail; the application name is drawn once
            // beneath the whole strip inside the bubble body.
            // Preview cards are 10% larger than the previous compact
            // version so live content stays readable without changing the
            // bubble visual language.
            // Previous +10% was visually muted by the preview bubble's
            // 0.8 baseline scale. Increase the physical card/menu dimensions
            // another 10% so the change is clearly visible.
            const float itemWidth = 151.25f * uiScale;
            const float menuHeight = 152.0f * uiScale;
            const float tailLength = 8.0f * uiScale;
            const float tipGap = 12.0f * uiScale;

            // The rounded bubble is painted on the Dock surface; the
            // rectangular DWM preview window sits inside it, inset far
            // enough that its square corners stay within the rounded body.
            const float bubbleRadius = config_.settings.tooltipCornerRadius
                * uiScale;
            const float bodyInset = std::ceil(bubbleRadius * 0.3f
                                              + 2.0f * dpiScale_);
            const float tailReach = tailLength + bodyInset;
            const float margin = 8.0f * dpiScale_ + bodyInset;

            const float availableWidth = (std::max)(
                itemWidth,
                static_cast<float>(renderer_.Width()) - margin * 2.0f);
            const size_t maxVisibleByWidth = (std::max)(
                static_cast<size_t>(1),
                static_cast<size_t>(
                    std::floor(availableWidth / itemWidth)));
            constexpr size_t kMaxVisibleWindowItems = 8;
            const size_t previewCount = (std::max)(
                static_cast<size_t>(1), item.windows.size());
            const size_t rowCount = (std::min)(
                previewCount,
                (std::min)(kMaxVisibleWindowItems, maxVisibleByWidth));
            const float menuWidth =
                itemWidth * static_cast<float>(rowCount);

            const float bottom = item.baselineBottom + item.bounceOffset;
            const D2D1_RECT_F logicalIcon = D2D1::RectF(
                item.centerX - item.width * 0.5f,
                bottom - item.size,
                item.centerX + item.width * 0.5f,
                bottom);
            const D2D1_RECT_F iconRect =
                dockTransform_.ToPhysical(logicalIcon);

            D2D1_RECT_F menu{};
            D2D1_POINT_2F tailTip{};
            const float iconCenterX =
                (iconRect.left + iconRect.right) * 0.5f;
            const float iconCenterY =
                (iconRect.top + iconRect.bottom) * 0.5f;

            switch (config_.settings.dockEdge)
            {
            case DockEdge::Top:
                tailTip = D2D1::Point2F(
                    iconCenterX, iconRect.bottom + tipGap);
                menu.left = iconCenterX - menuWidth * 0.5f;
                menu.top = tailTip.y + tailReach;
                menu.right = menu.left + menuWidth;
                menu.bottom = menu.top + menuHeight;
                break;

            case DockEdge::Left:
                tailTip = D2D1::Point2F(
                    iconRect.right + tipGap, iconCenterY);
                menu.left = tailTip.x + tailReach;
                menu.top = iconCenterY - menuHeight * 0.5f;
                menu.right = menu.left + menuWidth;
                menu.bottom = menu.top + menuHeight;
                break;

            case DockEdge::Right:
                tailTip = D2D1::Point2F(
                    iconRect.left - tipGap, iconCenterY);
                menu.right = tailTip.x - tailReach;
                menu.left = menu.right - menuWidth;
                menu.top = iconCenterY - menuHeight * 0.5f;
                menu.bottom = menu.top + menuHeight;
                break;

            case DockEdge::Bottom:
            default:
                tailTip = D2D1::Point2F(
                    iconCenterX, iconRect.top - tipGap);
                menu.left = iconCenterX - menuWidth * 0.5f;
                menu.bottom = tailTip.y - tailReach;
                menu.right = menu.left + menuWidth;
                menu.top = menu.bottom - menuHeight;
                break;
            }

            const float surfaceWidth =
                static_cast<float>(renderer_.Width());
            const float surfaceHeight =
                static_cast<float>(renderer_.Height());

            if (menu.left < margin)
            {
                const float shift = margin - menu.left;
                menu.left += shift;
                menu.right += shift;
            }
            if (menu.right > surfaceWidth - margin)
            {
                const float shift = menu.right - (surfaceWidth - margin);
                menu.left -= shift;
                menu.right -= shift;
            }
            if (menu.top < margin)
            {
                const float shift = margin - menu.top;
                menu.top += shift;
                menu.bottom += shift;
            }
            if (menu.bottom > surfaceHeight - margin)
            {
                const float shift = menu.bottom - (surfaceHeight - margin);
                menu.top -= shift;
                menu.bottom -= shift;
            }

            windowMenuBounds_ = menu;
            windowMenuVisibleRows_ = static_cast<int>(rowCount);
            windowMenuItemWidth_ = itemWidth;

            std::vector<WindowPreview::Entry> previewEntries;
            previewEntries.reserve(rowCount);

            for (size_t i = 0; i < rowCount; ++i)
            {
                WindowPreview::Entry entry;
                if (i < item.windows.size())
                {
                    const DockWindowEntry& window = item.windows[i];
                    entry.hwnd = window.hwnd;
                    entry.title = window.title.empty()
                        ? item.name
                        : WindowTitleWithoutApplicationName(
                            window.title, item.name, item.processName);
                    entry.active = window.active;
                    entry.minimized = window.minimized;
                }
                else
                {
                    // A running-dot item must still own the preview bubble.
                    // Some launchers/background-hosted apps expose their HWND
                    // late (or through a shell host); keep a stable card until
                    // the next process poll resolves the real window.
                    entry.hwnd = nullptr;
                    entry.title = item.name;
                    entry.active = false;
                    entry.minimized = false;
                }
                previewEntries.push_back(std::move(entry));
            }

            // Body, outline and tail are one antialiased shape on the layered
            // Dock surface, so the corners are smooth and the tail has no seam.
            // The preview window covers exactly the rounded `menu` rect
            // (whole pixels, see screenMenu below); keep that part clear.
            renderer_.DrawPreviewBubble(
                D2D1::RectF(menu.left - bodyInset, menu.top - bodyInset,
                            menu.right + bodyInset, menu.bottom + bodyInset),
                D2D1::RectF(std::round(menu.left), std::round(menu.top),
                            std::round(menu.right), std::round(menu.bottom)),
                tailTip, config_.settings.dockEdge, uiScale,
                bubbleRadius);

            const RECT dockBounds = window_.GetBounds();
            const RECT screenMenu{
                dockBounds.left
                    + static_cast<LONG>(std::lround(menu.left)),
                dockBounds.top
                    + static_cast<LONG>(std::lround(menu.top)),
                dockBounds.left
                    + static_cast<LONG>(std::lround(menu.right)),
                dockBounds.top
                    + static_cast<LONG>(std::lround(menu.bottom))};

            const std::wstring& previewApplicationName =
                item.runtimeApplicationName.empty()
                ? item.name : item.runtimeApplicationName;

            windowPreview_.Show(
                screenMenu, previewApplicationName, previewEntries,
                windowMenuHoveredRow_, dpiScale_,
                bubbleScale,
                config_.settings.tooltipCornerRadius,
                config_.settings.tooltipOpacity);
        }
    }

    if (!windowMenuVisible_
        || windowMenuBounds_.right <= windowMenuBounds_.left
        || windowMenuBounds_.bottom <= windowMenuBounds_.top)
    {
        windowPreview_.Hide();
    }

    // The label is rendered in the same layered surface as the dock, so it
    // follows the icon's animated centre and size without a separate window.
    if (!collectionMenuOpen_ && !windowMenuVisible_ && !launcher_.Visible()
        && tooltipOpacity_ > 0.003f && !tooltipItemId_.empty())
    {
        const auto tooltipItem = std::find_if(
            items_.begin(), items_.end(), [this](const auto& item)
            {
                return item->id == tooltipItemId_;
            });
        if (tooltipItem != items_.end()
            && (draggingIndex_ < 0
                || tooltipItem->get() != draggedVisual))
        {
            const DockItem& item = **tooltipItem;
            const bool verticalDock = config_.settings.dockEdge == DockEdge::Left
                || config_.settings.dockEdge == DockEdge::Right;
            const bool topDock = config_.settings.dockEdge == DockEdge::Top;
            // Tooltip size must not inherit the icon's animated scale.
            // Previously this used item.scale, so Static mode rendered at
            // 1.0x while a magnified hover could jump to ~1.6x. That made the
            // same tooltip look tiny in one mode and oversized in another.
            // Give name bubbles one stable visual baseline and let only the
            // user's Tooltip Scale setting change it.
            const float nameBubbleScale =
                kNameBubbleVisualBaseline
                * config_.settings.tooltipScale;

            renderer_.DrawTooltip(
                item.name,
                item.centerX,
                verticalDock ? item.baselineBottom
                    : topDock ? item.baselineBottom + kBubbleGap * dockScale_
                    : item.baselineBottom - item.size - kBubbleGap * dockScale_,
                nameBubbleScale,
                dockScale_,
                config_.settings.tooltipCornerRadius * dockScale_
                    * nameBubbleScale,
                tooltipOpacity_, topDock);
        }
    }

    // Running indicator: keep it in the panel padding, tracking the growing
    // edge for top-anchored icons and the fixed baseline on other edges.
    const float dot = metrics_.indicatorHeight;

    for (const auto& item : items_)
    {
        if (!item->running || item.get() == draggedVisual)
        {
            continue;
        }

        const bool verticalDock = config_.settings.dockEdge == DockEdge::Left
            || config_.settings.dockEdge == DockEdge::Right;
        const float indicatorY = config_.settings.dockEdge == DockEdge::Top
            ? item->baselineBottom - item->size
                - metrics_.paddingY * 0.5f
            : verticalDock
                ? item->baselineBottom - item->size
                    - metrics_.paddingY * 0.5f
                : geometry_.indicatorCenterY;
        renderer_.DrawIndicator(item->centerX - dot * 0.5f,
                                indicatorY - dot * 0.5f, dot);
    }

    for (const auto& item : items_)
    {
        const auto& tile = *item;
        if (!tile.showDropRing || tile.dropFeedback.value <= 0.0f)
        {
            continue;
        }
        const float bottom = tile.baselineBottom + tile.bounceOffset;
        renderer_.DrawDropTargetRing(D2D1::RectF(
            tile.centerX - tile.size * 0.5f, bottom - tile.size,
            tile.centerX + tile.size * 0.5f, bottom),
            backdrop.cornerRadius * dockScale_ * tile.scale, dockScale_,
            tile.dropFeedback.value);
    }

    if (draggedVisual)
    {
        draggedVisual->centerX = savedDragCenterX;
        draggedVisual->size = savedDragSize;
        draggedVisual->baselineBottom = savedDragBaselineBottom;
    }

    if (!renderer_.EndDraw())
    {
        // The render target was lost; it has been recreated and will be drawn
        // again on the next frame.
        return;
    }

    if (window_.Present(renderer_.SurfaceDC(), renderer_.Width(), renderer_.Height()))
    {
        const auto& settings = config_.settings;
        const auto panel = dockTransform_.ToPhysical(D2D1::RectF(
            frame_.panelX, geometry_.panelY, frame_.panelX + frame_.panelWidth,
            geometry_.panelY + geometry_.panelHeight));
        window_.UpdateGlass(settings.frostedGlass && settings.backgroundOpacity < 1.0f,
                            fullscreenVisibility_.value > 0.0f, panel, metrics_.cornerRadius);
    }
}

void App::PollProcesses()
{
    RefreshClock();
    RefreshTrash();
    RefreshDownloadStack();
    for (auto& item : items_)
    {
        if (item->kind == DockItemKind::Collection && item->collectionIsFolder)
        {
            const ULONGLONG stamp = FolderWriteStamp(item->targetPath);
            if (stamp != 0 && stamp != item->collectionFolderStamp)
            {
                RefreshCollectionPreview(*item, true);
            }
        }
    }
    if (processQuery_.valid() || exitRequested_ || draggingIndex_ >= 0 || externalDragActive_)
    {
        return;
    }

    std::vector<std::wstring> names;
    for (const auto& item : items_)
    {
        if (item->kind == DockItemKind::Pinned)
        {
            names.push_back(item->processName);
        }
    }
    discardProcessQuery_ = false;
    processQuery_ = QueueShellQuery<ProcessSnapshot>(
        [dock = window_.Handle(), names = std::move(names)]() mutable
        {
            ProcessSnapshot snapshot;
            snapshot.names = std::move(names);
            snapshot.windows = FindRunningTaskbarWindows(dock);
            ProcessMonitor::Query(snapshot.names, snapshot.running);
            return snapshot;
        });
}

void App::ApplyProcessQuery()
{
    if (!processQuery_.valid() || exitRequested_)
    {
        return;
    }
    // A geometry rebuild during capture would cancel a drag. Discard stale
    // results instead of applying them after a long drag or synchronous refresh.
    if (draggingIndex_ >= 0 || pressedIndex_ >= 0 || externalDragActive_)
    {
        discardProcessQuery_ = true;
    }
    if (processQuery_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        return;
    }
    auto snapshot = processQuery_.get();
    if (discardProcessQuery_)
    {
        return;
    }

    size_t pin = 0;
    for (const auto& item : items_)
    {
        if (item->kind != DockItemKind::Pinned)
        {
            continue;
        }
        if (pin >= snapshot.names.size() || item->processName != snapshot.names[pin])
        {
            return;
        }
        ++pin;
    }
    if (pin != snapshot.names.size() || pin != snapshot.running.size())
    {
        return;
    }

    std::erase_if(snapshot.windows, [](const RunningWindowInfo& info)
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(info.hwnd, &pid);
        return pid != info.processId;
    });
    RefreshRunningApplications(snapshot.windows);

    const auto& running = snapshot.running;
    size_t nextPin = 0;
    for (auto& current : items_)
    {
        DockItem& item = *current;
        if (item.kind != DockItemKind::Pinned)
        {
            const bool isRunning = item.kind == DockItemKind::RunningTransient
                || (item.kind == DockItemKind::SystemSettings
                    && !item.windows.empty());
            if (isRunning != item.running)
            {
                item.running = isRunning;
                needsRender_ = true;
            }
            continue;
        }
        const size_t i = nextPin++;

        // Keep the black-dot contract useful: if the process scanner says an
        // app is running but the strict taskbar-window pass found nothing,
        // make one more pass for a normal visible top-level HWND. This gives
        // single-window/running pinned apps a DWM preview whenever Windows
        // exposes an actual window for them.
        if (running[i] && item.windows.empty())
        {
            if (HWND hwnd = AppLauncher::FindRunningWindow(item.processName))
            {
                wchar_t title[512]{};
                GetWindowTextW(hwnd, title, ARRAYSIZE(title));

                DockWindowEntry entry;
                entry.hwnd = hwnd;
                entry.title = title;
                entry.minimized = IsIconic(hwnd) != FALSE;
                entry.active = hwnd == GetForegroundWindow();
                item.windows.push_back(std::move(entry));
                item.runtimeApplicationName =
                    LocalizedApplicationNameFromWindow(hwnd);
            }
        }

        const bool isRunning = running[i] || !item.windows.empty();

        if (!isRunning && item.hasAttention)
        {
            ClearItemAttention(item);
        }

        if (isRunning != item.running)
        {
            item.running = isRunning;
            needsRender_ = true;
        }
    }

    HWND foreground = GetForegroundWindow();
    DockItem* activeItem = foreground ? FindItemForWindow(foreground) : nullptr;
    for (auto& item : items_)
    {
        if (!item->hasAttention)
        {
            continue;
        }

        const bool anyWindowActive = item.get() == activeItem
            || std::any_of(item->windows.begin(), item->windows.end(),
                           [](const DockWindowEntry& entry)
                           {
                               return entry.active;
                           });
        if (anyWindowActive)
        {
            ClearItemAttention(*item);
        }
    }
}

void App::RefreshRunningApplications(const std::vector<RunningWindowInfo>& windows)
{

    const HWND foreground = GetForegroundWindow();

    // First clear window lists on persistent launchers. They will be rebuilt
    // from the current taskbar-window snapshot below.
    for (auto& item : items_)
    {
        if (item->kind == DockItemKind::Pinned
            || item->kind == DockItemKind::SystemSettings)
        {
            item->windows.clear();
            item->runtimeApplicationName.clear();
            item->runtimeAppUserModelId.clear();
        }
    }

    bool restoredPinnedIdentity = false;
    auto pinnedForWindow = [&](const RunningWindowInfo& window) -> DockItem*
    {
        // AUMID is the primary key for packaged apps: their EXE locations
        // change after MSIX upgrades, whereas the package identity does not.
        if (!window.appUserModelId.empty())
        {
            if (StartsWithIgnoreCase(
                    window.appUserModelId,
                    L"windows.immersivecontrolpanel"))
            {
                for (auto& item : items_)
                {
                    if (item->kind == DockItemKind::SystemSettings)
                    {
                        return item.get();
                    }
                }
            }
            for (auto& item : items_)
            {
                if (item->kind == DockItemKind::Pinned
                    && !item->appUserModelId.empty()
                    && EqualsIgnoreCase(
                        item->appUserModelId, window.appUserModelId))
                {
                    return item.get();
                }
            }
        }

        const std::wstring id = MakeStableId(window.path);
        for (auto& item : items_)
        {
            if (item->kind != DockItemKind::Pinned)
            {
                continue;
            }

            const bool samePath = item->id == id
                || EqualsIgnoreCase(item->targetPath, window.path)
                || EqualsIgnoreCase(item->resolvedPath, window.path);
            const bool samePackageIdentity =
                !window.appUserModelId.empty()
                && AppLauncher::MatchesPackagedAppId(
                    item->resolvedPath, window.appUserModelId);

            if (!samePath && !samePackageIdentity)
            {
                continue;
            }

            // Distinct launchable apps can live inside the same package.
            if (samePackageIdentity && !item->appUserModelId.empty()
                && !EqualsIgnoreCase(
                    item->appUserModelId, window.appUserModelId))
            {
                continue;
            }

            if (samePackageIdentity && item->appUserModelId.empty())
            {
                item->appUserModelId = window.appUserModelId;
                restoredPinnedIdentity = true;
            }
            return item.get();
        }

        // Process name match (excluding shared shell hosts).
        const std::wstring procName = window.path.empty()
            ? std::wstring() : GetFileName(window.path);
        if (!procName.empty()
            && !EqualsIgnoreCase(procName, L"ApplicationFrameHost.exe")
            && !EqualsIgnoreCase(procName, L"explorer.exe"))
        {
            for (auto& item : items_)
            {
                if (item->kind != DockItemKind::Pinned)
                {
                    continue;
                }
                if (!item->appUserModelId.empty()
                    && !window.appUserModelId.empty()
                    && !EqualsIgnoreCase(
                        item->appUserModelId, window.appUserModelId))
                {
                    continue;
                }
                if (!item->processName.empty()
                    && EqualsIgnoreCase(item->processName, procName))
                {
                    return item.get();
                }
            }
        }

        // Launcher-wrapped apps (e.g. DingtalkLauncher.exe spawning
        // main\current\DingTalk.exe inside the same install folder).
        if (!window.path.empty())
        {
            for (auto& item : items_)
            {
                if (item->kind != DockItemKind::Pinned)
                {
                    continue;
                }
                if (!item->appUserModelId.empty()
                    && !window.appUserModelId.empty()
                    && !EqualsIgnoreCase(
                        item->appUserModelId, window.appUserModelId))
                {
                    continue;
                }
                const std::wstring& pinnedExe = !item->resolvedPath.empty()
                    ? item->resolvedPath : item->targetPath;
                const std::wstring folder = GetParentDirectory(pinnedExe);
                if (IsSpecificAppFolder(folder)
                    && StartsWithIgnoreCase(window.path, folder))
                {
                    return item.get();
                }
            }
        }
        return nullptr;
    };

    struct Group
    {
        std::wstring path;
        std::wstring appUserModelId;
        std::wstring applicationName;
        std::vector<DockWindowEntry> windows;
    };

    std::vector<Group> groups;
    for (const RunningWindowInfo& window : windows)
    {
        DockWindowEntry entry;
        entry.hwnd = window.hwnd;
        entry.title = window.title;
        entry.minimized = IsIconic(window.hwnd) != FALSE;
        entry.active = window.hwnd == foreground;

        if (DockItem* pinned = pinnedForWindow(window))
        {
            if (!window.applicationName.empty())
            {
                pinned->runtimeApplicationName = window.applicationName;
            }
            if (!window.appUserModelId.empty())
            {
                pinned->runtimeAppUserModelId = window.appUserModelId;
            }
            pinned->windows.push_back(std::move(entry));
            continue;
        }

        auto group = std::find_if(
            groups.begin(), groups.end(),
            [&](const Group& candidate)
            {
                if (!window.appUserModelId.empty()
                    && !candidate.appUserModelId.empty())
                {
                    return EqualsIgnoreCase(
                        candidate.appUserModelId,
                        window.appUserModelId);
                }

                return EqualsIgnoreCase(candidate.path, window.path);
            });

        if (group == groups.end())
        {
            Group created;
            created.path = window.path;
            created.appUserModelId = window.appUserModelId;
            created.applicationName = window.applicationName;
            created.windows.push_back(std::move(entry));
            groups.push_back(std::move(created));
        }
        else
        {
            if (group->applicationName.empty()
                && !window.applicationName.empty())
            {
                group->applicationName = window.applicationName;
            }
            if (group->appUserModelId.empty()
                && !window.appUserModelId.empty())
            {
                group->appUserModelId = window.appUserModelId;
            }
            group->windows.push_back(std::move(entry));
        }
    }

    std::vector<std::unique_ptr<DockItem>> persistent;
    std::vector<std::unique_ptr<DockItem>> previousTransient;
    persistent.reserve(items_.size());
    previousTransient.reserve(items_.size());

    for (auto& item : items_)
    {
        if (item->kind == DockItemKind::RunningTransient)
        {
            previousTransient.push_back(std::move(item));
        }
        else
        {
            persistent.push_back(std::move(item));
        }
    }

    std::vector<bool> matched(groups.size(), false);
    std::vector<std::unique_ptr<DockItem>> nextTransient;
    nextTransient.reserve(groups.size());

    bool geometryChanged = false;
    bool contentChanged = false;

    // Preserve application order in the transient section. Packaged/UWP apps
    // are matched by AUMID first because several of them can share
    // ApplicationFrameHost.exe as the outer taskbar-window process.
    for (auto& item : previousTransient)
    {
        if (!item)
        {
            continue;
        }

        const std::wstring itemPath = item->resolvedPath.empty()
            ? item->targetPath : item->resolvedPath;

        size_t match = groups.size();
        for (size_t i = 0; i < groups.size(); ++i)
        {
            if (matched[i])
            {
                continue;
            }

            const bool aumidMatch =
                !item->runtimeAppUserModelId.empty()
                && !groups[i].appUserModelId.empty()
                && EqualsIgnoreCase(
                    item->runtimeAppUserModelId,
                    groups[i].appUserModelId);

            const bool pathMatch =
                EqualsIgnoreCase(itemPath, groups[i].path);

            if (aumidMatch || pathMatch)
            {
                match = i;
                break;
            }
        }

        if (match >= groups.size())
        {
            geometryChanged = true;
            continue;
        }

        matched[match] = true;
        Group& group = groups[match];

        const bool identityChanged =
            !EqualsIgnoreCase(
                item->runtimeAppUserModelId,
                group.appUserModelId);
        const HWND previousWindowHandle = item->windowHandle;

        item->running = true;
        item->windows = group.windows;
        item->windowHandle = item->windows.empty()
            ? nullptr : item->windows.front().hwnd;
        item->windowTitle = item->windows.empty()
            ? std::wstring() : item->windows.front().title;
        item->runtimeAppUserModelId = group.appUserModelId;
        item->runtimeApplicationName = group.applicationName;

        if (!group.applicationName.empty())
        {
            item->name = group.applicationName;
        }

        const bool hostedShellApp =
            EqualsIgnoreCase(
                GetFileName(group.path),
                L"ApplicationFrameHost.exe");

        if (hostedShellApp
            && !item->windows.empty()
            && (identityChanged || !item->runtimeWindowIconLoaded))
        {
            // Only hosted Windows Shell/UWP frames need the taskbar HICON
            // workaround. Ordinary Win32 apps (DingTalk, Chrome, Adobe, etc.)
            // keep their high-resolution executable/resource icon instead of
            // being replaced by a 32/48 px window icon.
            if (ComPtr<IWICBitmap> windowIcon =
                    icons_.LoadWindowIcon(
                        item->windows.front().hwnd, 256))
            {
                item->iconSource = std::move(windowIcon);
                item->runtimeWindowIconLoaded = true;
                item->icon.Reset();
                item->iconBitmapScale = 0.0f;
                item->iconCornerFraction = -1.0f;
            }
            else if (identityChanged
                     && !group.appUserModelId.empty())
            {
                if (ComPtr<IWICBitmap> shellIcon =
                        icons_.LoadShellApplicationIcon(
                            group.appUserModelId, 256))
                {
                    item->iconSource = std::move(shellIcon);
                    item->runtimeWindowIconLoaded = false;
                    item->icon.Reset();
                    item->iconBitmapScale = 0.0f;
                    item->iconCornerFraction = -1.0f;
                }
            }
        }
        else if (!hostedShellApp)
        {
            // A per-window icon can identify an app hosted by a shared EXE,
            // such as a Tk window running under pythonw.exe. Only take an
            // explicit WM_SETICON override; inherited class icons leave the
            // high-resolution executable icon in place.
            if (!item->windows.empty()
                && (identityChanged
                    || previousWindowHandle != item->windowHandle
                    || !item->iconSource))
            {
                if (ComPtr<IWICBitmap> windowIcon =
                        icons_.LoadWindowIcon(
                            item->windowHandle, 256, true))
                {
                    item->iconSource = std::move(windowIcon);
                    item->runtimeWindowIconLoaded = true;
                    item->icon.Reset();
                    item->iconBitmapScale = 0.0f;
                    item->iconCornerFraction = -1.0f;
                }
                else if (item->runtimeWindowIconLoaded)
                {
                    item->runtimeWindowIconLoaded = false;
                    item->iconSource.Reset();
                }
            }
            if (!item->runtimeWindowIconLoaded
                && (identityChanged || !item->iconSource))
            {
                AppInfo refreshed = icons_.Inspect(group.path, 256);
                if (refreshed.icon)
                {
                    item->iconSource = refreshed.icon;
                    item->icon.Reset();
                    item->iconBitmapScale = 0.0f;
                    item->iconCornerFraction = -1.0f;
                }
            }
        }

        contentChanged = true;
        nextTransient.push_back(std::move(item));
    }

    for (size_t i = 0; i < groups.size(); ++i)
    {
        if (matched[i])
        {
            continue;
        }

        Group& group = groups[i];
        AppInfo info = icons_.Inspect(group.path, 256);

        auto item = std::make_unique<DockItem>();
        item->kind = DockItemKind::RunningTransient;

        const std::wstring identity = group.appUserModelId.empty()
            ? group.path : group.appUserModelId;
        item->id = L"__running_" + MakeStableId(identity);

        item->name = !group.applicationName.empty()
            ? group.applicationName
            : (info.name.empty()
                ? GetFileStem(group.path) : info.name);
        item->targetPath = group.path;
        item->resolvedPath =
            info.resolvedPath.empty() ? group.path : info.resolvedPath;
        item->processName = info.processName.empty()
            ? GetFileName(item->resolvedPath) : info.processName;

        const bool hostedShellApp =
            EqualsIgnoreCase(
                GetFileName(group.path),
                L"ApplicationFrameHost.exe");

        if (hostedShellApp && !group.windows.empty())
        {
            item->iconSource =
                icons_.LoadWindowIcon(
                    group.windows.front().hwnd, 256);
            item->runtimeWindowIconLoaded =
                static_cast<bool>(item->iconSource);
        }

        if (hostedShellApp
            && !item->iconSource
            && !group.appUserModelId.empty())
        {
            item->iconSource =
                icons_.LoadShellApplicationIcon(
                    group.appUserModelId, 256);
            item->runtimeWindowIconLoaded = false;
        }

        if (!hostedShellApp && !group.windows.empty())
        {
            item->iconSource = icons_.LoadWindowIcon(
                group.windows.front().hwnd, 256, true);
            item->runtimeWindowIconLoaded =
                static_cast<bool>(item->iconSource);
        }

        if (!item->iconSource)
        {
            // Inherited class icons use the high-resolution EXE resource.
            item->iconSource = info.icon;
            item->runtimeWindowIconLoaded = false;
        }

        item->running = true;
        item->windows = group.windows;
        item->windowHandle = item->windows.empty()
            ? nullptr : item->windows.front().hwnd;
        item->windowTitle = item->windows.empty()
            ? std::wstring() : item->windows.front().title;
        item->runtimeAppUserModelId = group.appUserModelId;
        item->runtimeApplicationName = group.applicationName;

        if (item->iconSource)
        {
            const bool circular =
                icons_.IsCircularIcon(item->iconSource.Get());
            item->plate.enabled = !circular;
        }

        item->scale = 1.0f;
        item->scaleSpring.Reset(1.0f);
        item->bounceSpring.Reset(0.0f);
        nextTransient.push_back(std::move(item));
        geometryChanged = true;
    }

    items_.clear();
    items_.reserve(persistent.size() + nextTransient.size());

    for (auto& item : persistent)
    {
        items_.push_back(std::move(item));
    }
    for (auto& item : nextTransient)
    {
        items_.push_back(std::move(item));
    }

    RebuildItemPointers();
    if (restoredPinnedIdentity)
    {
        SaveConfiguration();
    }

    if (geometryChanged)
    {
        pressedIndex_ = -1;
        // An external file drag keeps following its preview item.
        draggingIndex_ = externalDragActive_
            ? FindItemIndex(items_, kExternalDragPreviewId) : -1;
        if (externalDragActive_)
        {
            dragTargetIndex_ = std::clamp(
                dragTargetIndex_, 0,
                (std::max)(0, static_cast<int>(items_.size()) - 1));
            dragVisualTargetIndex_ = dragTargetIndex_;
        }
        UpdateSurfaceAndGeometry();
        RepositionWindow();
        WakeAnimation();
    }
    else
    {
        // Window titles, minimized state and the active window can all change
        // without changing the number of dock icons. Refresh once after each
        // 1 Hz window snapshot so an open hover stack never goes stale.
        (void)contentChanged;
        needsRender_ = true;
    }
}

void App::CheckPointer()
{
    if (exitRequested_)
    {
        mouseActive_ = false;
        return;
    }

    // TEMP-DIAG-BEGIN
    if (diagMouseX_ >= 0.0f)
    {
        mouseActive_ = true;
        mouseX_ = diagMouseX_;
        mouseY_ = geometry_.panelY + geometry_.panelHeight * 0.5f;
        return;
    }
    // TEMP-DIAG-END

    POINT cursor{};
    if (!GetCursorPos(&cursor))
    {
        return;
    }

    UpdateSystemTrayPeek();

    const RECT bounds = window_.GetBounds();
    cursorInDockBounds_ = PtInRect(&bounds, cursor) != FALSE;
    const float physicalX = static_cast<float>(cursor.x - bounds.left);
    const float physicalY = static_cast<float>(cursor.y - bounds.top);
    mousePhysicalX_ = physicalX;
    mousePhysicalY_ = physicalY;

    const bool overWindowMenu = PointInWindowMenu(physicalX, physicalY);
    const int polledWindowRow =
        WindowMenuRowAt(physicalX, physicalY);
    if (windowMenuVisible_)
    {
        const int nextHoveredRow =
            overWindowMenu ? polledWindowRow : -1;
        if (nextHoveredRow != windowMenuHoveredRow_)
        {
            windowMenuHoveredRow_ = nextHoveredRow;
            windowPreview_.SetHoveredRow(nextHoveredRow);
            needsRender_ = true;
        }
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(physicalX, physicalY);
    const float x = logical.x;
    const float y = logical.y;

    const bool inside = HitTest(physicalX, physicalY);
    const bool interactive = inside || externalDragActive_
        || draggingIndex_ >= 0 || pressedIndex_ >= 0 || windowMenuVisible_;
    window_.SetClickThrough(!interactive);

    if (config_.settings.autoHide
        && shellPopupPlacementPending_
        && monitorIndex_ >= 0
        && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        const int taskbarInset = VisibleTaskbarInset(
            monitors_[static_cast<size_t>(monitorIndex_)].rect,
            config_.settings.dockEdge);

        if (taskbarInset != lastVisibleTaskbarInset_)
        {
            UpdateDockWindowPosition();
        }
    }

    if (!fullscreenActive_)
    {
        const float previousTarget = fullscreenVisibility_.target;
        const auto now = std::chrono::steady_clock::now();

        if (trayPeekActive_ && config_.settings.dockEdge == DockEdge::Bottom)
        {
            autoHideHidePending_ = false;
            SetFullscreenVisibilityTarget(0.0f);
        }
        else if (settingsWindowOpen_ || launcher_.Visible()
            || (config_.settings.autoHide && now < attentionPeekUntil_))
        {
            autoHideHidePending_ = false;
            SetFullscreenVisibilityTarget(1.0f);
        }
        else if (config_.settings.autoHide)
        {
            const RECT monitorRect = monitorIndex_ >= 0
                    && monitorIndex_ < static_cast<int>(monitors_.size())
                ? monitors_[static_cast<size_t>(monitorIndex_)].rect
                : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
                       GetSystemMetrics(SM_CYSCREEN)};
            const LONG revealBand = (std::max)(2L, static_cast<LONG>(
                std::lround(4.0f * dockScale_)));
            const RECT dockBounds = window_.GetBounds();
            const bool verticalDock = config_.settings.dockEdge == DockEdge::Left
                || config_.settings.dockEdge == DockEdge::Right;
            const LONG dockSpanStart = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left)
                + frame_.panelX));
            const LONG dockSpanEnd = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left)
                + frame_.panelX + frame_.panelWidth));
            const bool alongDock = verticalDock
                ? cursor.y >= dockSpanStart && cursor.y < dockSpanEnd
                : cursor.x >= dockSpanStart && cursor.x < dockSpanEnd;
            bool atRevealEdge = false;
            switch (config_.settings.dockEdge)
            {
            case DockEdge::Top:
                atRevealEdge = alongDock
                    && cursor.y >= monitorRect.top
                    && cursor.y < monitorRect.top + revealBand;
                break;
            case DockEdge::Left:
                atRevealEdge = alongDock
                    && cursor.x >= monitorRect.left
                    && cursor.x < monitorRect.left + revealBand;
                break;
            case DockEdge::Right:
                atRevealEdge = alongDock
                    && cursor.x < monitorRect.right
                    && cursor.x >= monitorRect.right - revealBand;
                break;
            case DockEdge::Bottom:
            default:
                atRevealEdge = alongDock
                    && cursor.y >= monitorRect.bottom - revealBand
                    && cursor.y < monitorRect.bottom;
                break;
            }

            if (inside || atRevealEdge)
            {
                autoHideHidePending_ = false;
                SetFullscreenVisibilityTarget(1.0f);
            }
            else
            {
                if (!autoHideHidePending_)
                {
                    const int delay = (std::clamp)(
                        config_.settings.autoHideDelayMs, 0, 5000);
                    hideDeadline_ = now + std::chrono::milliseconds(delay);
                    autoHideHidePending_ = true;
                }

                if (now >= hideDeadline_)
                {
                    SetFullscreenVisibilityTarget(0.0f);
                    autoHideHidePending_ = false;
                }
            }
        }
        else
        {
            autoHideHidePending_ = false;
            SetFullscreenVisibilityTarget(1.0f);
        }

        if (fullscreenVisibility_.target != previousTarget)
        {
            WakeAnimation();
        }

        // Explorer's own auto-hidden taskbar can raise itself after our reveal
        // animation has already settled. While LightDock is intentionally
        // visible in overlay mode, periodically reassert its topmost band so
        // the system taskbar cannot cover it at the shared screen edge.
        if (config_.settings.autoHide
            && fullscreenVisibility_.target > 0.0f)
        {
            window_.EnsureTopmost();
        }
    }

    if (inside)
    {
        if (!mouseActive_)
        {
            mouseActive_ = true;
            if (!overWindowMenu)
            {
                mouseX_ = x;
                mouseY_ = y;
            }
            WakeAnimation();
        }
    }
    else if (mouseActive_)
    {
        mouseActive_ = false;
        WakeAnimation();
    }

    if (inside && !overWindowMenu)
    {
        mouseY_ = y;
    }
}

void App::WakeAnimation()
{
    animating_ = true;
    needsRender_ = true;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

bool App::HitTest(float x, float y)
{
    if (modal_ || fullscreenActive_ || exitRequested_)
    {
        return false;
    }

    // The hover window stack lives outside the panel itself but must remain
    // interactive so the pointer can travel from the icon into the menu.
    if (PointInWindowMenu(x, y))
    {
        return true;
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(x, y);
    x = logical.x;
    y = logical.y;

    // The dock only reacts over the icon row. The padding at either end and
    // the shadow margins stay transparent, so the magnified state releases
    // the moment the cursor leaves the icons instead of clinging to the
    // panel edges. The core bounds are widened by the fade band so that
    // release can be animated rather than cut.
    float coreLeft = 0.0f;
    float coreRight = 0.0f;
    float fadeDistance = 0.0f;
    RowInfluenceBounds(geometry_, items_.size(), metrics_,
                       coreLeft, coreRight, fadeDistance);

    // The gate must follow the row, not the resting slots: in Fixed mode the
    // panel widens and the icons spread into the extra space, and in Elastic
    // mode the row drifts sideways. Take the widest span of the two so the
    // detection region grows and shrinks with the panel.
    // In fixed mode the panel itself is the interaction surface. Do this
    // before the icon-row gate: the expanded side padding must remain live
    // while the pointer travels across it, otherwise WM_NCHITTEST switches
    // to HTTRANSPARENT and the panel collapses before the cursor reaches the
    // other icons.
    if (config_.settings.panelMode == PanelMode::Fixed
        && frame_.panelWidth > 0.0f)
    {
        const float left = frame_.panelX - metrics_.hitMargin;
        const float right = frame_.panelX + frame_.panelWidth
            + metrics_.hitMargin;
        const float top = geometry_.panelY;
        const float bottom = geometry_.panelY + geometry_.panelHeight
            + metrics_.hitMargin;

        if (x >= left && x <= right && y >= top && y <= bottom)
        {
            return true;
        }
    }

    if (!items_.empty())
    {
        float left = items_.front()->x;
        float right = items_.front()->x + items_.front()->width;

        for (const auto& item : items_)
        {
            left = (std::min)(left, item->x);
            right = (std::max)(right, item->x + item->width);
        }

        coreLeft = (std::min)(coreLeft, left - metrics_.hitMargin);
        coreRight = (std::max)(coreRight, right + metrics_.hitMargin);
    }

    if (x < coreLeft - fadeDistance || x > coreRight + fadeDistance)
    {
        return false;
    }

    if (HitTestDock(x, y, frame_, geometry_, metrics_))
    {
        return true;
    }

    for (const auto& item : items_)
    {
        if (item->size <= 0.0f)
        {
            continue;
        }

        const float bottom = item->baselineBottom + item->bounceOffset;
        const float half = item->width * 0.5f;

        if (x >= item->centerX - half && x <= item->centerX + half
            && y >= bottom - item->size && y <= bottom)
        {
            return true;
        }
    }

    return false;
}

int App::IndexAtPoint(float x, float y) const
{
    for (size_t i = 0; i < items_.size(); ++i)
    {
        const DockItem& item = *items_[i];

        if (item.size <= 0.0f)
        {
            continue;
        }

        const float bottom = item.baselineBottom + item.bounceOffset;
        const float half = item.width * 0.5f;

        if (x >= item.centerX - half && x <= item.centerX + half
            && y >= bottom - item.size && y <= bottom)
        {
            return static_cast<int>(i);
        }
    }

    return -1;
}

bool App::PointInWindowMenu(float physicalX, float physicalY) const
{
    if (!windowMenuVisible_
        || windowMenuBounds_.right <= windowMenuBounds_.left
        || windowMenuBounds_.bottom <= windowMenuBounds_.top)
    {
        return false;
    }

    // Slightly inflate the interaction region so the 10 px visual gap
    // between icon and menu is a safe hover corridor rather than a dead zone.
    const float safe = 12.0f * dockScale_;
    return physicalX >= windowMenuBounds_.left - safe
        && physicalX <= windowMenuBounds_.right + safe
        && physicalY >= windowMenuBounds_.top - safe
        && physicalY <= windowMenuBounds_.bottom + safe;
}

int App::WindowMenuRowAt(float physicalX, float physicalY) const
{
    if (!windowMenuVisible_
        || physicalX < windowMenuBounds_.left
        || physicalX > windowMenuBounds_.right
        || physicalY < windowMenuBounds_.top
        || physicalY > windowMenuBounds_.bottom
        || windowMenuItemWidth_ <= 0.0f
        || windowMenuVisibleRows_ <= 0)
    {
        return -1;
    }

    const int row = static_cast<int>(
        (physicalX - windowMenuBounds_.left) / windowMenuItemWidth_);
    return row >= 0 && row < windowMenuVisibleRows_ ? row : -1;
}

void App::OnMouseMove(float x, float y)
{
    if (modal_)
    {
        return;
    }

    mousePhysicalX_ = x;
    mousePhysicalY_ = y;

    const bool overWindowMenu = PointInWindowMenu(x, y);
    const int windowRow = WindowMenuRowAt(x, y);
    if (overWindowMenu)
    {
        if (windowMenuHoveredRow_ != windowRow)
        {
            windowMenuHoveredRow_ = windowRow;
            windowPreview_.SetHoveredRow(windowRow);
            needsRender_ = true;
        }

        mouseActive_ = true;
        WakeAnimation();
        return;
    }

    if (windowMenuHoveredRow_ != -1)
    {
        windowMenuHoveredRow_ = -1;
        windowPreview_.SetHoveredRow(-1);
        needsRender_ = true;
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(x, y);
    x = logical.x;
    y = logical.y;
    mouseX_ = x;
    mouseY_ = y;

    // A short movement threshold keeps an ordinary click from becoming a
    // reorder operation. Measure *real screen-pointer travel*, not the
    // pointer's logical position inside the animated dock. Hover growth,
    // launch bounce and dock repositioning can all move the icon/window under
    // a stationary mouse; those visual motions must never start a drag.
    if (pressedIndex_ >= 0 && draggingIndex_ < 0)
    {
        POINT cursor{};
        if (!GetCursorPos(&cursor))
        {
            const RECT bounds = window_.GetBounds();
            cursor.x = bounds.left
                + static_cast<LONG>(std::lround(mousePhysicalX_));
            cursor.y = bounds.top
                + static_cast<LONG>(std::lround(mousePhysicalY_));
        }

        const float dx = static_cast<float>(
            cursor.x - dragStartScreen_.x);
        const float dy = static_cast<float>(
            cursor.y - dragStartScreen_.y);
        const float threshold = 8.0f * dockScale_;

        if (dx * dx + dy * dy >= threshold * threshold
            && pressedIndex_ < static_cast<int>(items_.size())
            && items_[static_cast<size_t>(pressedIndex_)]->group() == DockItem::Group::Launchers)
        {
            draggingIndex_ = pressedIndex_;
            pressedIndex_ = -1;
            dragLift_ = 0.0f;
            dragPlaceholderAmount_ = 0.0f;
            dragTargetIndex_ = draggingIndex_;
            dragVisualTargetIndex_ = draggingIndex_;

            if (window_.Handle())
            {
                SetCapture(window_.Handle());
            }
        }
    }

    if (!mouseActive_)
    {
        mouseActive_ = true;
    }

    WakeAnimation();
}

void App::OnPreviewWindowActivated(int row)
{
    if (row < 0 || windowMenuItemId_.empty())
    {
        return;
    }

    const auto item = std::find_if(
        items_.begin(), items_.end(), [this](const auto& candidate)
        {
            return candidate->id == windowMenuItemId_;
        });

    if (item == items_.end()
        || row >= static_cast<int>((*item)->windows.size()))
    {
        return;
    }

    const HWND target =
        (*item)->windows[static_cast<size_t>(row)].hwnd;

    if ((*item)->hasAttention)
    {
        ClearItemAttention(**item);
    }

    // Close the menu state first so the preview popup cannot immediately
    // reappear on the next render while the activation request is in flight.
    windowMenuVisible_ = false;
    windowMenuHoveredRow_ = -1;
    windowMenuPressedRow_ = -1;
    windowMenuLeaveElapsed_ = 0.0f;
    windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
    windowPreview_.Hide();

    needsRender_ = true;
    WakeAnimation();

    AppLauncher::ActivateWindow(target);
}

void App::OnMouseButton(int button, bool down, float x, float y)
{
    if (modal_)
    {
        return;
    }

    mousePhysicalX_ = x;
    mousePhysicalY_ = y;

    const int windowRow = WindowMenuRowAt(x, y);
    if (button == 0 && down && windowRow >= 0)
    {
        windowMenuPressedRow_ = windowRow;
        if (window_.Handle())
        {
            SetCapture(window_.Handle());
        }
        return;
    }

    if (button == 0 && !down && windowMenuPressedRow_ >= 0)
    {
        const int pressedRow = windowMenuPressedRow_;
        windowMenuPressedRow_ = -1;

        if (GetCapture() == window_.Handle())
        {
            ReleaseCapture();
        }

        if (windowRow == pressedRow)
        {
            auto item = std::find_if(
                items_.begin(), items_.end(), [this](const auto& candidate)
                {
                    return candidate->id == windowMenuItemId_;
                });

            if (item != items_.end()
                && pressedRow < static_cast<int>((*item)->windows.size()))
            {
                AppLauncher::ActivateWindow(
                    (*item)->windows[static_cast<size_t>(pressedRow)].hwnd);
            }
        }

        windowMenuVisible_ = false;
        windowPreview_.Hide();
        windowMenuHoveredRow_ = -1;
        windowMenuLeaveElapsed_ = 0.0f;
        windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
        needsRender_ = true;
        WakeAnimation();
        return;
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(x, y);
    x = logical.x;
    y = logical.y;

    if (button == 0 && down)
    {
        pressedIndex_ = IndexAtPoint(x, y);
        dragStartX_ = x;
        dragStartY_ = y;

        if (!GetCursorPos(&dragStartScreen_))
        {
            const RECT bounds = window_.GetBounds();
            dragStartScreen_.x = bounds.left
                + static_cast<LONG>(std::lround(mousePhysicalX_));
            dragStartScreen_.y = bounds.top
                + static_cast<LONG>(std::lround(mousePhysicalY_));
        }

        if (pressedIndex_ >= 0)
        {
            const DockItem& item = *items_[static_cast<size_t>(pressedIndex_)];
            dragGrabX_ = x - item.centerX;
            dragGrabY_ = y - (item.baselineBottom - item.size * 0.5f);
        }

        if (pressedIndex_ >= 0 && window_.Handle())
        {
            // Capture from the press, not only after the threshold, so a
            // quick drag can leave the icon or panel without losing the
            // eventual mouse-up event.
            SetCapture(window_.Handle());
        }

        return;
    }

    if (button == 0 && !down)
    {
        if (draggingIndex_ >= 0)
        {
            if (GetCapture() == window_.Handle())
            {
                ReleaseCapture();
            }

            FinishIconDrag(x, y);

            draggingIndex_ = -1;
            pressedIndex_ = -1;
            dragLift_ = 0.0f;
            dragPlaceholderAmount_ = 0.0f;
            dragTargetIndex_ = -1;
            dragVisualTargetIndex_ = -1;
            WakeAnimation();
            return;
        }

        const int index = IndexAtPoint(x, y);
        const int pressed = pressedIndex_;

        // End the press/capture state *before* launching or activating the
        // target. ShellExecute/foreground activation may re-enter the message
        // queue on some Windows paths; leaving pressedIndex_ alive during that
        // window let a synthetic/moved WM_MOUSEMOVE promote the click into a
        // drag while the launch bounce had already started.
        if (GetCapture() == window_.Handle())
        {
            ReleaseCapture();
        }

        pressedIndex_ = -1;
        dragLift_ = 0.0f;
        dragPlaceholderAmount_ = 0.0f;
        dragTargetIndex_ = -1;
        dragVisualTargetIndex_ = -1;

        if (index >= 0 && index == pressed)
        {
            LaunchApplication(static_cast<size_t>(index));
        }

        return;
    }

    if (button == 1 && !down)
    {
        ShowContextMenu(IndexAtPoint(x, y), x, y);
    }
}

int App::CollectionTargetAt(float x, float y)
{
    if (draggingIndex_ < 0 || draggingIndex_ >= static_cast<int>(items_.size())
        || (!externalDragActive_ && items_[draggingIndex_]->kind != DockItemKind::Pinned))
    {
        return -1;
    }
    const auto physical = dockTransform_.ToPhysical(x, y);
    if (!HitTest(physical.x, physical.y))
    {
        return -1;
    }
    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
    {
        const auto& tile = *items_[i];
        const bool create = !externalDragActive_ && tile.kind == DockItemKind::Pinned;
        const bool append = tile.kind == DockItemKind::Collection && !tile.collectionIsFolder;
        if (i == draggingIndex_ || (!create && !append))
        {
            continue;
        }
        // Keep the edges free for reordering. Work in logical coordinates on all edges.
        const float centerY = tile.baselineBottom + tile.bounceOffset - tile.size * 0.5f;
        if (std::fabs(x - tile.centerX) <= tile.size * (create ? 0.30f : 0.38f)
            && (externalDragActive_ || std::fabs(y - centerY) <= tile.size * 0.45f))
        {
            return i;
        }
    }
    return -1;
}

void App::FinishIconDrag(float x, float y)
{
    const int from = draggingIndex_;
    if (from < 0 || from >= static_cast<int>(items_.size())
        || !IsPersistentDockKind(items_[static_cast<size_t>(from)]->kind))
    {
        dragCollectionTargetIndex_ = -1;
        return;
    }

    const int dropCollection = dragCollectionTargetIndex_;
    dragCollectionTargetIndex_ = -1;

    if (dropCollection >= 0 && dropCollection == CollectionTargetAt(x, y))
    {
        MovePinnedItemIntoCollection(
            static_cast<size_t>(from),
            static_cast<size_t>(dropCollection));
        return;
    }

    // A dragged icon released outside the dock is a request to remove it.
    // Ask every time, including an ordinary drag that simply leaves the
    // detection area, so an accidental flick cannot delete an entry.
    const D2D1_POINT_2F physical = dockTransform_.ToPhysical(x, y);
    if (!HitTest(physical.x, physical.y))
    {
        const std::wstring& name = items_[static_cast<size_t>(from)]->name;
        const std::wstring message = config_.settings.englishLanguage
            ? L"Remove \u201C" + name + L"\u201D from the Dock?"
            : L"确定要将“" + name + L"”移出 Dock 吗？";

        if (ShowAlert(UiText(L"移出 Dock"), message, L"移除", L"取消"))
        {
            RemoveApplication(static_cast<size_t>(from));
        }

        return;
    }

    // Count the centres to the left of the drop point, excluding the item
    // being dragged. This gives the insertion index directly for both
    // leftward and rightward moves.
    int firstPinned = -1;
    int pinnedCount = 0;
    int beforeDrop = 0;

    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
    {
        if (items_[static_cast<size_t>(i)]->group() != DockItem::Group::Launchers)
        {
            continue;
        }

        if (firstPinned < 0)
        {
            firstPinned = i;
        }

        if (i != from && x > items_[static_cast<size_t>(i)]->centerX)
        {
            ++beforeDrop;
        }
        ++pinnedCount;
    }

    if (firstPinned < 0 || pinnedCount <= 1)
    {
        return;
    }

    int target = firstPinned + beforeDrop;
    target = std::clamp(target, firstPinned,
                        firstPinned + pinnedCount - 1);

    if (target == from)
    {
        return;
    }

    auto moved = std::move(items_[static_cast<size_t>(from)]);
    items_.erase(items_.begin() + from);
    items_.insert(items_.begin() + target, std::move(moved));

    RebuildItemPointers();
    SaveConfiguration();
    UpdateSurfaceAndGeometry();
}

DockItem* App::FindItemForWindow(HWND hwnd) const
{
    if (!hwnd || hwnd == window_.Handle() || !IsWindow(hwnd))
    {
        return nullptr;
    }

    HWND root = GetAncestor(hwnd, GA_ROOTOWNER);
    if (!root)
    {
        root = hwnd;
    }

    auto eligible = [](const DockItem& item)
    {
        return !IsBuiltInDockKind(item.kind)
            && item.kind != DockItemKind::Collection;
    };

    // Pass 1: exact HWND match against tracked taskbar windows.
    for (const auto& item : items_)
    {
        if (!eligible(*item))
        {
            continue;
        }

        if (item->windowHandle == hwnd || item->windowHandle == root)
        {
            return item.get();
        }

        for (const DockWindowEntry& entry : item->windows)
        {
            if (entry.hwnd == hwnd || entry.hwnd == root)
            {
                return item.get();
            }
        }
    }

    // Pass 2: packaged/UWP AUMID match.
    const std::wstring aumid = ApplicationUserModelIdFromWindow(root);
    if (!aumid.empty())
    {
        for (const auto& item : items_)
        {
            if (!eligible(*item))
            {
                continue;
            }

            if ((!item->appUserModelId.empty()
                    && EqualsIgnoreCase(item->appUserModelId, aumid))
                || (!item->runtimeAppUserModelId.empty()
                    && EqualsIgnoreCase(item->runtimeAppUserModelId, aumid)))
            {
                return item.get();
            }
        }
    }

    // Pass 3: exact executable path match.
    const std::wstring path = WindowProcessPath(root);
    if (!path.empty())
    {
        for (const auto& item : items_)
        {
            if (!eligible(*item))
            {
                continue;
            }

            if (EqualsIgnoreCase(item->resolvedPath, path)
                || EqualsIgnoreCase(item->targetPath, path))
            {
                return item.get();
            }
        }
    }

    // Pass 4: process name match (excluding shared shell hosts).
    const std::wstring procName = path.empty()
        ? std::wstring() : GetFileName(path);
    if (!procName.empty()
        && !EqualsIgnoreCase(procName, L"ApplicationFrameHost.exe")
        && !EqualsIgnoreCase(procName, L"explorer.exe"))
    {
        for (const auto& item : items_)
        {
            if (!eligible(*item))
            {
                continue;
            }

            if (!item->processName.empty()
                && EqualsIgnoreCase(item->processName, procName))
            {
                return item.get();
            }
        }
    }

    // Pass 5: launcher-wrapped apps (e.g. DingtalkLauncher.exe spawning
    // main\current\DingTalk.exe inside the same install folder).
    if (!path.empty())
    {
        for (const auto& item : items_)
        {
            if (item->kind != DockItemKind::Pinned)
            {
                continue;
            }

            const std::wstring& pinnedExe = !item->resolvedPath.empty()
                ? item->resolvedPath : item->targetPath;
            const std::wstring folder = GetParentDirectory(pinnedExe);
            if (IsSpecificAppFolder(folder)
                && StartsWithIgnoreCase(path, folder))
            {
                return item.get();
            }
        }
    }

    return nullptr;
}

void App::ClearItemAttention(DockItem& item)
{
    const bool changed = item.hasAttention;
    item.hasAttention = false;

    if (changed || item.attentionBadgePresence > 0.0f)
    {
        needsRender_ = true;
        WakeAnimation();
    }
}

void App::OnWindowFlashed(HWND hwnd)
{
    if (!config_.settings.notifyAttention || !hwnd || hwnd == window_.Handle())
    {
        return;
    }

    HWND root = GetAncestor(hwnd, GA_ROOTOWNER);
    if (!root)
    {
        root = hwnd;
    }

    if (HWND fg = GetForegroundWindow())
    {
        HWND fgRoot = GetAncestor(fg, GA_ROOTOWNER);
        if (!fgRoot)
        {
            fgRoot = fg;
        }
        if (fg == hwnd || fg == root || fgRoot == root)
        {
            return;
        }
    }

    DockItem* item = FindItemForWindow(hwnd);
    if (!item)
    {
        discardProcessQuery_ = true;
        RefreshRunningApplications(FindRunningTaskbarWindows(window_.Handle()));
        item = FindItemForWindow(hwnd);
    }

    if (!item)
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const bool wasAttention = item->hasAttention;
    const bool hasPreviousFlash =
        item->lastFlashAt.time_since_epoch().count() != 0;
    const bool newFlashBurst = !hasPreviousFlash
        || (now - item->lastFlashAt) >= std::chrono::milliseconds(2500);
    const bool bounceCooldownReady =
        item->lastBounceStartedAt.time_since_epoch().count() == 0
        || (now - item->lastBounceStartedAt) >= std::chrono::milliseconds(4000);

    item->hasAttention = true;
    item->lastFlashAt = now;

    const bool shouldBounce = !item->launching
        && !item->attentionBounceActive
        && (!wasAttention || (newFlashBurst && bounceCooldownReady));

    if (shouldBounce)
    {
        item->attentionBounceActive = true;
        item->attentionBounceElapsed = 0.0;
        item->lastBounceStartedAt = now;

        if (config_.settings.autoHide && !fullscreenActive_)
        {
            attentionPeekUntil_ = now + std::chrono::milliseconds(1600);
            autoHideHidePending_ = false;
            SetFullscreenVisibilityTarget(1.0f);
        }
    }

    needsRender_ = true;
    WakeAnimation();

    if (config_.settings.blockBottomTaskbar)
    {
        UpdateBottomTaskbarBlocking();
    }
}

void App::OnWindowActivated(HWND hwnd)
{
    if (!hwnd)
    {
        return;
    }

    if (DockItem* item = FindItemForWindow(hwnd))
    {
        if (item->hasAttention)
        {
            ClearItemAttention(*item);
        }
    }
}

void App::OnDisplayConfigurationChanged()
{
    // Defer monitor enumeration / AppBar changes until after the window
    // message is dispatched. Polling will retry if Windows is still
    // rebuilding its display topology during an RDP transition.
    displayResyncPending_ = true;
    WakeAnimation();
}

void App::OnDpiChanged(int dpi)
{
    if (dpi <= 0)
    {
        return;
    }

    window_.SetDpi(dpi);
    displayResyncPending_ = true;
    RebuildMetrics();
    WakeAnimation();
}

void App::OnCommand(UINT id)
{
    HandleMenuCommand(id);
}

void App::OnTrayNotify(LPARAM lParam)
{
    switch (LOWORD(lParam))
    {
    case WM_RBUTTONUP:
    case WM_CONTEXTMENU:
        ShowTrayMenu();
        break;

    case WM_LBUTTONUP:
    default:
        break;
    }
}

void App::OnDropFiles(HDROP drop)
{
    if (!drop)
    {
        return;
    }

    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);

    if (!modal_)
    {
        for (UINT i = 0; i < count; ++i)
        {
            const UINT length = DragQueryFileW(drop, i, nullptr, 0);
            if (length == 0)
            {
                continue;
            }

            std::wstring path(length + 1, L'\0');
            DragQueryFileW(drop, i, path.data(), length + 1);
            path.resize(length);
            if (IsDirectoryPath(path))
            {
                AddFolderCollection(path);
            }
            else if (GetFileExtension(path) == L".lnk")
            {
                std::wstring resolved;
                std::wstring linkArgs;
                if (ResolveShortcut(path, resolved, linkArgs)
                    && IsDirectoryPath(resolved))
                {
                    AddFolderCollection(resolved, GetFileStem(path));
                }
                else
                {
                    AddApplication(path);
                }
            }
            else
            {
                AddApplication(path);
            }
        }
    }

    DragFinish(drop);
}

void App::OnExternalDragEnter(const std::vector<std::wstring>& paths,
                              float x, float y)
{
    if (modal_ || paths.empty())
    {
        return;
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(x, y);
    x = logical.x;
    y = logical.y;

    if (externalDragActive_)
    {
        FinishExternalDrag(false, x, y);
    }

    externalDragPaths_ = paths;

    const std::wstring& path = externalDragPaths_.front();
    AppInfo info = icons_.Inspect(path, 256);
    if (info.resolvedPath.empty())
    {
        info.resolvedPath = path;
    }

    if (info.name.empty())
    {
        info.name = GetFileStem(path);
    }

    auto preview = std::make_unique<DockItem>();
    preview->id = kExternalDragPreviewId;
    preview->name = info.name;
    preview->targetPath = path;
    preview->resolvedPath = info.resolvedPath;
    preview->arguments = info.arguments;
    preview->processName = info.processName;
    preview->iconSource = info.icon;
    if (preview->iconSource)
    {
        const bool circular = icons_.IsCircularIcon(preview->iconSource.Get());
        preview->plate.enabled = !circular;
    }
    preview->scale = 1.0f;
    preview->scaleSpring.Reset(1.0f);
    preview->bounceSpring.Reset(0.0f);

    items_.push_back(std::move(preview));
    RebuildItemPointers();

    externalDragActive_ = true;
    lastExternalDragFrame_ = std::chrono::steady_clock::now();
    draggingIndex_ = FindItemIndex(items_, kExternalDragPreviewId);
    pressedIndex_ = -1;
    dragLift_ = 0.0f;
    dragPlaceholderAmount_ = 0.0f;
    dragTargetIndex_ = draggingIndex_;
    dragVisualTargetIndex_ = draggingIndex_;
    dragGrabX_ = metrics_.iconSize * 0.5f;
    dragGrabY_ = metrics_.iconSize * 0.5f;
    mouseX_ = x;
    mouseY_ = y;
    mouseActive_ = true;
    UpdateSurfaceAndGeometry();
    SetTimer(window_.Handle(), 0x4C444B31u,
             static_cast<UINT>((std::max)(8, frameIntervalMs_)), nullptr);
    WakeAnimation();
    OnAnimationTimer();
}

void App::OnExternalDragMove(float x, float y)
{
    if (!externalDragActive_ || modal_)
    {
        return;
    }

    const D2D1_POINT_2F logical = dockTransform_.ToLogical(x, y);
    mouseX_ = logical.x;
    mouseY_ = logical.y;
    mouseActive_ = true;
    WakeAnimation();
    // Some OLE drag loops do not dispatch the dock window's timer messages
    // reliably. Advance immediately on every DragOver as a guaranteed
    // repaint path; the timer still fills the gaps when the pointer pauses.
    OnAnimationTimer();
}

void App::OnExternalDragLeave()
{
    if (externalDragActive_)
    {
        FinishExternalDrag(false, mouseX_, mouseY_);
    }
}

void App::OnExternalDrop(float x, float y)
{
    if (!externalDragActive_)
    {
        return;
    }

    OnExternalDragMove(x, y);
    FinishExternalDrag(true, mouseX_, mouseY_);
}

void App::FinishExternalDrag(bool commit, float x, float y)
{
    if (!externalDragActive_)
    {
        return;
    }

    mouseX_ = x;
    mouseY_ = y;

    // Find the preview by id, not by draggingIndex_: the 1 Hz running-app
    // refresh rebuilds items_ while a drag hovers the Dock, which used to
    // reset the index, leave the preview stuck in the Dock and eventually
    // save it to config.json as a real pin.
    int insertion = dragTargetIndex_;
    std::wstring targetCollectionId;
    if (dragCollectionTargetIndex_ >= 0
        && dragCollectionTargetIndex_ < static_cast<int>(items_.size()))
    {
        const DockItem& candidate =
            *items_[static_cast<size_t>(dragCollectionTargetIndex_)];
        if (candidate.kind == DockItemKind::Collection
            && !candidate.collectionIsFolder)
        {
            targetCollectionId = candidate.id;
        }
    }
    dragCollectionTargetIndex_ = -1;

    const int previewIndex = FindItemIndex(items_, kExternalDragPreviewId);
    if (previewIndex >= 0)
    {
        items_.erase(items_.begin() + previewIndex);
        RebuildItemPointers();
    }
    const int originalCount = static_cast<int>(items_.size());

    draggingIndex_ = -1;
    pressedIndex_ = -1;
    dragLift_ = 0.0f;
    dragPlaceholderAmount_ = 0.0f;
    dragTargetIndex_ = -1;
    dragVisualTargetIndex_ = -1;
    externalDragActive_ = false;
    KillTimer(window_.Handle(), 0x4C444B31u);

    if (commit && !externalDragPaths_.empty())
    {
        const int targetCollectionIndex = targetCollectionId.empty()
            ? -1 : FindItemIndex(items_, targetCollectionId.c_str());
        if (targetCollectionIndex >= 0)
        {
            AddPathsToCollection(
                static_cast<size_t>(targetCollectionIndex),
                externalDragPaths_);
            externalDragPaths_.clear();
            RebuildItemPointers();
            WakeAnimation();
            return;
        }

        insertion = std::clamp(insertion, 0, originalCount);

        for (size_t pathIndex = 0;
             pathIndex < externalDragPaths_.size(); ++pathIndex)
        {
            const std::wstring path = externalDragPaths_[pathIndex];
            const int desiredSlot = std::clamp(
                insertion + static_cast<int>(pathIndex),
                0, static_cast<int>(items_.size()));

            if (IsDirectoryPath(path))
            {
                AddFolderCollection(path, {}, desiredSlot);
                continue;
            }

            if (GetFileExtension(path) == L".lnk")
            {
                std::wstring resolved;
                std::wstring linkArgs;
                if (ResolveShortcut(path, resolved, linkArgs)
                    && IsDirectoryPath(resolved))
                {
                    AddFolderCollection(resolved, GetFileStem(path), desiredSlot);
                    continue;
                }
            }

            const std::wstring id = MakeStableId(path);
            AddApplication(path);

            auto found = std::find_if(
                items_.begin(), items_.end(),
                [&id](const std::unique_ptr<DockItem>& item)
                {
                    return item->id == id;
                });

            if (found != items_.end())
            {
                const int target = std::clamp(
                    insertion + static_cast<int>(pathIndex),
                    0, static_cast<int>(items_.size()) - 1);
                auto moved = std::move(*found);
                items_.erase(found);
                items_.insert(items_.begin() + target, std::move(moved));
                RebuildItemPointers();
            }
        }

        SaveConfiguration();
        UpdateSurfaceAndGeometry();
    }

    externalDragPaths_.clear();
    RebuildItemPointers();
    WakeAnimation();
}

void App::OnAnimationTimer()
{
    if (!externalDragActive_ || modal_ || !running_)
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(
        now - lastExternalDragFrame_).count();
    lastExternalDragFrame_ = now;
    dt = std::clamp(dt, 0.0, 0.05);

    if (animating_ || needsRender_)
    {
        needsRender_ = false;
        Tick(dt);
    }
}

HICON App::MakeTrayIcon(int size)
{
    if (size <= 0)
    {
        size = 16;
    }

    HDC screen = GetDC(nullptr);
    if (!screen)
    {
        return nullptr;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(
        screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);

    HICON result = nullptr;

    if (color)
    {
        HDC dc = CreateCompatibleDC(screen);

        if (dc)
        {
            HGDIOBJ previous = SelectObject(dc, color);

            if (bits)
            {
                std::memset(bits, 0, static_cast<size_t>(size) * size * 4);
            }

            // Rounded dark tray plate.
            HBRUSH plate = CreateSolidBrush(RGB(26, 27, 33));
            HPEN outline = CreatePen(PS_SOLID, 1, RGB(96, 100, 112));

            HGDIOBJ previousBrush = SelectObject(dc, plate);
            HGDIOBJ previousPen = SelectObject(dc, outline);

            const int inset = (std::max)(1, size / 16);
            const int radius = (std::max)(2, size / 4);

            RoundRect(dc, inset, inset, size - inset, size - inset,
                      radius, radius);

            // Three "docks" pinned to the bottom of the plate.
            HBRUSH dotBrush = CreateSolidBrush(RGB(140, 190, 255));
            HGDIOBJ previousDot = SelectObject(dc, dotBrush);

            const int dotRadius = (std::max)(1, size / 9);
            const int centerY = size * 5 / 8;
            const int spacing = dotRadius * 3;

            for (int i = -1; i <= 1; ++i)
            {
                const int cx = size / 2 + i * spacing;
                Ellipse(dc, cx - dotRadius, centerY - dotRadius,
                        cx + dotRadius, centerY + dotRadius);
            }

            SelectObject(dc, previousDot);
            DeleteObject(dotBrush);

            SelectObject(dc, previousBrush);
            SelectObject(dc, previousPen);
            SelectObject(dc, previous);

            DeleteObject(plate);
            DeleteObject(outline);

            HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);

            if (mask)
            {
                ICONINFO iconInfo{};
                iconInfo.fIcon = TRUE;
                iconInfo.hbmMask = mask;
                iconInfo.hbmColor = color;

                result = CreateIconIndirect(&iconInfo);
                DeleteObject(mask);
            }

            DeleteDC(dc);
        }

        DeleteObject(color);
    }

    ReleaseDC(nullptr, screen);

    return result;
}

void App::OnDestroy()
{
    RestoreBottomTaskbar();
    running_ = false;
    PostQuitMessage(0);
}

void App::OnCloseRequested()
{
    RequestExit();
}

void App::RequestExit()
{
    if (exitRequested_)
    {
        return;
    }

    exitRequested_ = true;
    RestoreBottomTaskbar();
    initialAppBarRecoveryPending_ = false;
    // Return the reserved desktop strip before the exit animation; when
    // rebuilding, Explorer must not keep an allocation owned by the old Dock.
    window_.RemoveAppBarReservation();
    mouseActive_ = false;
    tooltipItemId_.clear();
    tooltipPresence_ = 0.0f;
    autoHideHidePending_ = false;
    SetFullscreenVisibilityTarget(0.0f);
    if (settings_.form && settings_.form->Handle())
    {
        PostMessageW(settings_.form->Handle(), WM_CLOSE, 0, 0);
    }
    if (editor_.form && editor_.form->Handle())
    {
        PostMessageW(editor_.form->Handle(), WM_CLOSE, 0, 0);
    }
    WakeAnimation();
}

const wchar_t* App::UiText(const wchar_t* chinese) const
{
    if (!chinese || !config_.settings.englishLanguage)
    {
        return chinese;
    }

    struct Translation { const wchar_t* zh; const wchar_t* en; };
    static constexpr Translation translations[] =
    {
        {L"打开", L"Open"},
        {L"打开新窗口", L"Open new window"},
        {L"开始", L"Start"},
        {L"搜索", L"Search"},
        {L"固定到 Dock", L"Pin to Dock"},
        {L"图标配置…", L"Icon settings..."},
        {L"图标配置 — ", L"Icon settings — "},
        {L"从 Dock 移除", L"Remove from Dock"},
        {L"退出应用", L"Quit app"},
        {L"添加应用", L"Add application"},
        {L"没有可添加的运行应用", L"No running apps to add"},
        {L"添加正在运行的应用", L"Add running applications"},
        {L"添加Dock应用", L"Add Dock apps"},
        {L"开始（Win 图标）", L"Start (Win icon)"},
        {L"计算机管理", L"Computer Management"},
        {L"终端", L"Terminal"},
        {L"终端（管理员）", L"Terminal (Admin)"},
        {L"任务管理器", L"Task Manager"},
        {L"运行", L"Run"},
        {L"桌面", L"Desktop"},
        {L"数字时钟", L"Digital clock"},
        {L"回收站", L"Recycle Bin"},
        {L"打开回收站", L"Open Recycle Bin"},
        {L"清空回收站", L"Empty Recycle Bin"},
        {L"存储清理…", L"Storage cleanup..."},
        {L"回收站属性…", L"Recycle Bin properties..."},
        {L"系统托盘", L"System tray"},
        {L"系统设置", L"System Settings"},
        {L"呼出系统托盘", L"Show system tray"},
        {L"隐藏系统托盘", L"Hide system tray"},
        {L"快捷设置（网络/音量/蓝牙）", L"Quick settings (Network/Volume/Bluetooth)"},
        {L"通知中心", L"Notification Center"},
        {L"系统托盘设置…", L"System tray settings..."},
        {L"右下角呼出托盘", L"Bottom-right corner tray peek"},
        {L"阻止底部任务栏时，鼠标移至屏幕右下角自动临时显示托盘", L"When hiding the taskbar, move pointer to the bottom-right corner to peek the tray"},
        {L"Dock 设置…", L"Dock settings..."},
        {L"退出", L"Quit"},
        {L"显示器", L"Display"},
        {L"Chinese", L"Chinese"},
        {L"English", L"English"},
        {L"行为", L"Behavior"},
        {L"背景栏", L"Dock background"},
        {L"图标", L"Icons"},
        {L"气泡", L"Tooltips"},
        {L"关于", L"About"},
        {L"背景栏模式", L"Panel mode"},
        {L"固定宽度（进入时展开）", L"Fixed width (expand on hover)"},
        {L"弹性跟随图标", L"Elastic (follows icons)"},
        {L"无动画（名称气泡正常）", L"No animation (tooltips enabled)"},
        {L"停靠位置", L"Dock position"},
        {L"底部", L"Bottom"},
        {L"顶部", L"Top"},
        {L"左侧（竖排）", L"Left (vertical)"},
        {L"右侧（竖排）", L"Right (vertical)"},
        {L"图标大小", L"Icon size"},

        {L"放大倍率", L"Magnification"},
        {L"自动隐藏/覆盖模式（不占用桌面下方空间）", L"Auto-hide/overlay (does not reserve screen space)"},
        {L"自动隐藏/覆盖模式", L"Auto-hide/overlay mode"},
        {L"收回延迟", L"Hide delay"},
        {L"自动隐藏动画时长", L"Auto-hide animation duration"},
        {L"消息提醒", L"Message alerts"},
        {L"有新消息时图标弹跳 2 下并显示未读红点", L"Bounce icon twice and show unread dot on new messages"},
        {L"阻止底部任务栏浮现", L"Block bottom taskbar"},
        {L"隐藏当前屏幕底部的 Windows 任务栏，退出后自动恢复", L"Hide the bottom Windows taskbar on this display; restores on exit"},
        {L"整体大小", L"Overall size"},
        {L"背景栏外观", L"Dock background appearance"},
        {L"自定义背景渐变", L"Custom background gradient"},
        {L"毛玻璃", L"Frosted glass"},
        {L"背景栏不透明度", L"Background opacity"},
        {L"背景栏圆角", L"Background corner radius"},
        {L"顶部颜色", L"Top color"},
        {L"底部颜色", L"Bottom color"},
        {L"全局图标设置", L"Global icon settings"},
        {L"圆角半径", L"Corner radius"},
        {L"图标在底板内的比例", L"Icon scale inside plate"},
        {L"不透明度", L"Opacity"},
        {L"内描边粗细", L"Inner stroke width"},
        {L"描边不透明度", L"Stroke opacity"},
        {L"名称气泡", L"Name tooltip"},
        {L"气泡不透明度", L"Tooltip opacity"},
        {L"淡入淡出时长", L"Fade duration"},
        {L"气泡比例", L"Tooltip scale"},
        {L"气泡圆角", L"Tooltip corner radius"},
        {L"运行应用预览沿用这些设置", L"Running-app previews use these settings"},
        {L"保存", L"Save"},
        {L"取消", L"Cancel"},
        {L"固定宽度（进入时展开）", L"Fixed width (expand on hover)"},
        {L"弹性跟随图标", L"Elastic (follows icons)"},
        {L"无动画（名称气泡正常）", L"No animation (tooltips enabled)"},
        {L"底部", L"Bottom"},
        {L"顶部", L"Top"},
        {L"左侧（竖排）", L"Left (vertical)"},
        {L"右侧（竖排）", L"Right (vertical)"},
        {L"名称", L"Name"},
        {L"程序", L"Application"},
        {L"附加命令", L"Arguments"},
        {L"图标文件", L"Icon file"},
        {L"打开所在文件夹", L"Open file location"},
        {L"浏览…", L"Browse..."},
        {L"来自所选程序", L"From selected application"},
        {L"选择程序", L"Select application"},
        {L"选择图标", L"Select icon"},
        {L"作者：TerryXu 和 ChatGPT", L"Authors: TerryXu and ChatGPT"},
        {L"联系邮箱：851858419@.com", L"Contact: 851858419@.com"},
        {L"简介：LightDock 是一款轻量、可自定义的 Windows 桌面停靠栏，让常用应用触手可及。\n支持将停靠栏放置在屏幕的上、下、左、右侧，并可设置自动隐藏、展开动画和图标悬停效果。\n你还可以调整图标大小、间距、背景渐变、圆角和透明度，打造适合自己的桌面风格。", L"About: LightDock is a lightweight, customizable Windows desktop dock that keeps your favorite apps within easy reach.\nPlace it along any screen edge and tailor its auto-hide behavior, reveal animation, and icon hover effects.\nAdjust icon size and spacing, background gradients, corner radius, and opacity to make your desktop your own."},
        {L"语言", L"Language"},
        {L"Dock 设置", L"Dock settings"},
        {L"行为", L"Behavior"},
        {L"背景栏", L"Dock background"},
        {L"图标", L"Icons"},
        {L"气泡", L"Tooltips"},
        {L"无法启动该 Windows 打包应用。请确认应用仍已安装；若此程序来自旧版本，可先运行应用，再从 Dock 重新固定。",
         L"Could not activate this packaged Windows app. Check that it is still installed. Open it from Start, then pin it to the Dock again if needed."},
        {L"快捷方式", L"Shortcut"},
        {L"图标外观", L"Icon appearance"},
        {L"自动隐藏/覆盖", L"Auto-hide/overlay"},
        {L"自定义背景渐变", L"Custom background gradient"},
        {L"启用圆角底板", L"Enable rounded icon plate"},
        {L"自定义底板透明度", L"Custom plate opacity"},
        {L"底板透明度", L"Plate opacity"},
        {L"自定义第二颜色（渐变）", L"Custom second color (gradient)"},
        {L"自定义描边颜色", L"Custom stroke color"},
        {L"自定义描边透明度", L"Custom stroke opacity"},
        {L"浏览...", L"Browse..."},
        {L"恢复默认值", L"Restore defaults"},
        {L"自动隐藏/覆盖模式（不占用停靠边空间）", L"Auto-hide/overlay (does not reserve dock-edge space)"},
        {L"添加应用…", L"Add Application..."},
        {L"  · 主显示器", L"  · Primary"},
        {L"通用", L"General"},
        {L"自动隐藏", L"Auto-hide"},
        {L"不占用停靠边的屏幕空间", L"Doesn't reserve space along the docked edge"},
        {L"动画时长", L"Animation duration"},
        {L"外观", L"Appearance"},
        {L"圆角", L"Corner radius"},
        {L"颜色", L"Color"},
        {L"关闭渐变时，背景栏使用单一颜色。", L"With the gradient off, the dock background uses a single color."},
        {L"背景颜色", L"Background color"},
        {L"渐变", L"Gradient"},
        {L"渐变底部颜色", L"Gradient bottom color"},
        {L"渐变关闭", L"Gradient off"},
        {L"底板", L"Icon plate"},
        {L"这些是全部图标的默认值；可在图标右键菜单的“图标配置…”中单独调整。", L"Defaults for every icon. Fine-tune a single icon with \u201CIcon settings...\u201D in its context menu."},
        {L"图标比例", L"Icon scale"},
        {L"内描边", L"Inner stroke"},
        {L"粗细", L"Width"},
        {L"比例", L"Scale"},
        {L"作者", L"Authors"},
        {L"联系邮箱", L"Contact"},
        {L"轻量、可自定义的 Windows 桌面停靠栏", L"A lightweight, customizable dock for Windows"},
        {L"LightDock 让常用应用触手可及。停靠栏可以放在屏幕的上、下、左、右侧，"
         L"支持自动隐藏、展开动画和图标悬停放大；图标大小、间距、背景渐变、"
         L"圆角和透明度都可以按你的喜好调整。",
         L"LightDock keeps your favorite apps within easy reach. Place it along any screen edge, with auto-hide, reveal animation and hover magnification. Icon size, spacing, background gradient, corner radius and opacity can all be tuned to taste."},
        {L"应用", L"Application"},
        {L"自定义透明度", L"Custom opacity"},
        {L"透明度", L"Opacity"},
        {L"描边颜色", L"Stroke color"},
        {L"（自动）", L" (auto)"},
        {L"（默认）", L" (default)"},
        {L"无法打开应用", L"Couldn't open the app"},
        {L"移出 Dock", L"Remove from Dock"},
        {L"移除", L"Remove"},
        {L"好", L"OK"},
        {L"搜索引擎", L"Search engine"},
        {L"聚焦搜索设置…", L"Spotlight settings…"},
        {L"搜索结果", L"Search results"},
        {L"聚焦搜索", L"Spotlight"},
        {L"网页搜索", L"Web search"},
        {L"百度", L"Baidu"},
        {L"联网建议", L"Online suggestions"},
        {L"复制完整路径", L"Copy full path"},
        {L"开启联网建议后，输入停顿时会将关键词发送给所选引擎。关闭后仅在打开网页搜索时发送。",
         L"Online suggestions send your query to the selected engine after you pause typing. Otherwise, it is sent only when you open a web search."},
        {L"本机结果", L"Local results"},
        {L"搜索隐私", L"Search privacy"},
        {L"排除位置", L"Excluded locations"},
        {L"文件夹或磁盘", L"Folder or drive"},
        {L"添加…", L"Add…"},
        {L"选择文件夹或磁盘", L"Choose a folder or drive"},
        {L"拖入文件夹或磁盘", L"Drop folders or drives here"},
        {L"整个磁盘", L"Entire drive"},
        {L"拖入文件夹或磁盘即可排除整个目录。保存后在后台更新索引，移除条目可恢复搜索。",
         L"Drop folders or drives to exclude them and their contents. Save to update the index. Remove an entry to search it again."},
        {L"隐藏项目、系统属性项目及其他用户目录始终跳过。排除位置仅影响本机文件搜索。",
         L"Hidden items, system items and other user profiles are always skipped. Exclusions only apply to local file search."},
        {L"搜索应用", L"Search apps"},
        {L"搜索应用、文件和文件夹", L"Search apps, files and folders"},
        {L"正在搜索…", L"Searching…"},
        {L"正在建立文件索引，结果会自动更新", L"Indexing files. Results will update automatically."},
        {L"没有找到匹配项", L"No matches found"},
        {L"文件", L"File"},
        {L"PDF 文稿", L"PDF Documents"},
        {L"文稿", L"Documents"},
        {L"图像", L"Images"},
        {L"影音", L"Media"},
        {L"压缩包", L"Archives"},
        {L"其他文件", L"Other Files"},
        {L"所有应用", L"All apps"},
        {L"没有找到应用", L"No matching apps"},
        {L"打开系统开始菜单", L"Windows Start menu"},
        {L"以管理员身份运行", L"Run as administrator"},
        {L"锁定", L"Lock"},
        {L"注销", L"Sign out"},
        {L"重启", L"Restart"},
        {L"关机", L"Shut down"},
        {L"置顶", L"Pinned"},
        {L"取消置顶", L"Unpin"},
        {L"把应用拖到这里，或点击图标右上角的图钉来置顶", L"Drag apps here, or click the pin on an app's icon"},
        {L"未分组", L"Ungrouped"},
        {L"已隐藏", L"Hidden"},
        {L"隐藏", L"Hide"},
        {L"取消隐藏", L"Unhide"},
        {L"设置", L"Settings"},
        {L"电源", L"Power"},
        {L"内置 Dock 应用", L"Built-in Dock app"},
        {L"时钟显示", L"Clock display"},
        {L"显示样式", L"Display style"},
        {L"数字显示", L"Digital"},
        {L"双格数字", L"Wide digital"},
        {L"数字时钟配色", L"Digital clock colors"},
        {L"底色", L"Background color"},
        {L"底部光晕", L"Bottom glow"},
        {L"外边框", L"Outer border"},
        {L"分隔线", L"Divider"},
        {L"小时数字", L"Hour digits"},
        {L"分钟数字", L"Minute digits"},
        {L"表盘底板", L"Analog face background"},
        {L"表盘显示", L"Analog watch face"},
        {L"使用默认图标", L"Default built-in icon"},
        {L"合集", L"Collection"},
        {L"合集设置", L"Collection settings"},
        {L"边框", L"Border"},
        {L"缺省方块", L"Empty tiles"},
        {L"菜单", L"Menu"},
        {L"自定义菜单背景色", L"Custom menu background"},
        {L"菜单背景色", L"Menu background"},
        {L"跟随图标底板", L"Use icon background"},
        {L"添加合集", L"Add collection"},
        {L"新建自定义合集", L"New custom collection"},
        {L"下载", L"Downloads"},
        {L"最近下载", L"Recent downloads"},
        {L"下载图标", L"Downloads icon"},
        {L"系统图标", L"System icon"},
        {L"最新文件", L"Latest file"},
        {L"文件堆栈", L"File stack"},
        {L"添加下载文件夹…", L"Add download folder…"},
        {L"移除下载来源", L"Remove download source"},
        {L"添加文件夹合集…", L"Add folder collection..."},
        {L"新建合集", L"New Collection"},
        {L"打开菜单", L"Open menu"},
        {L"在资源管理器中打开", L"Open in Explorer"},
        {L"刷新预览", L"Refresh preview"},
        {L"添加文件…", L"Add files..."},
        {L"添加文件夹…", L"Add folder..."},
        {L"移除条目", L"Remove entry"},
        {L"文件夹为空", L"Folder is empty"},
        {L"合集为空（可拖入文件或图标）", L"Collection is empty (drag files or Dock icons here)"},
        {L"更多项目", L"More items"},
        {L"查看更多", L"View more"},
        {L"选择文件夹", L"Select folder"},
        {L"添加到合集", L"Add to collection"},
        {L"文件夹", L"Folder"},
        {L"类型", L"Type"},
        {L"自定义合集（支持拖入不同来源项目）", L"Custom collection (accepts dragged files or apps)"},
        {L"已收录条目", L"Items"},
        {L" 项", L" items"},
        {L"添加合集…", L"Add collection..."},
        {L"编辑合集…", L"Edit collection..."},
        {L"文件夹合集（未选择目录）", L"Folder collection (no directory chosen)"},
        {L"自定义合集 · ", L"Custom collection · "},
        {L"合集类型", L"Collection type"},
        {L"自定义合集（多来源汇总）", L"Custom collection (items from anywhere)"},
        {L"文件夹合集（自动同步目录）", L"Folder collection (mirrors folder)"},
        {L"绑定文件夹", L"Linked folder"},
        {L"添加条目", L"Add items"},
        {L"提示：也可以直接把文件、快捷方式或文件夹拖入此窗口", L"Tip: You can also drag files, shortcuts, or folders into this window"},
        {L"从文件添加", L"Add from files"},
        {L"从文件夹添加", L"Add from folder"},
        {L"合集内容", L"Collection items"},
        {L"暂无条目：点击上方按钮或直接把文件拖入此窗口", L"No items yet: click a button above or drag files here"},
        {L"清空列表", L"Clear list"},
        {L"创建合集", L"Create collection"},
        {L"请选择有效文件夹", L"Select a valid folder"},
        {L"文件夹合集需要指定一个存在的本地目录。", L"A folder collection requires an existing local directory."},
        {L"自定义合集（多来源手动添加）", L"Custom collection (add items manually)"},
        {L"监控文件夹（自动同步目录变化）", L"Monitored folder (auto-sync directory)"},
        {L"监控文件夹", L"Monitored folder"},
        {L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”", L"Edit each item's name and icon below, or switch type above to monitor an entire folder"},
        {L"添加文件", L"Add files"},
        {L"暂无目录：可选择或拖入文件夹到这里", L"No folder linked: browse or drop a folder here"},
        {L"暂无条目：可拖入文件到这里", L"No items yet: drag and drop files here"},
        {L"此模式自动监控整个文件夹内容并实时同步，不是批量导入", L"Automatically mirrors the folder contents in real time (not a batch import)"},
        {L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」", L"Drop apps, shortcuts, URLs, or files, or click \"Add files...\" above"},
        {L"拖入其他文件夹可切换监控目录", L"Drop another folder here to switch directory"},
        {L"可继续拖入文件到这里添加", L"Drop more files here to add"},
        {L"编辑", L"Edit"},
        {L"编辑条目", L"Edit item"},
        {L"编辑合集条目", L"Edit collection item"},
        {L"当前图标", L"Current icon"},
        {L"默认图标", L"Default icon"},
        {L"条目设置", L"Item settings"},
        {L"图标", L"Icon"},
        {L"恢复默认图标", L"Reset icon"},
        {L"确定", L"OK"},
        {L"图标库", L"Icon Library"},
        {L"自定义图标", L"Custom icons"},
        {L"内置 Emoji 图标", L"Built-in Emoji icons"},
        {L"添加图片 / ICO", L"Add image / ICO"},
        {L"图标库目录", L"Library folder"},
        {L"打开文件夹", L"Open folder"},
        {L"暂无自定义图标", L"No custom icons yet"},
        {L"点击上方「添加文件…」或直接将图片、ICO 拖入此处", L"Click \"Add files...\" above or drop image / ICO files here"},
        {L"暂无 Emoji 图标", L"No Emoji icons"},
        {L"打开图标库", L"Open library"},
        {L"支持 PNG、ICO、JPG、BMP、WebP，可直接拖入添加；悬停图标右上角可删除。", L"Supports PNG, ICO, JPG, BMP, WebP. Drop to add; hover top-right to remove."},
        {L"在任意应用、内置图标或合集条目的图标设置中，均可从图标库直接选用。", L"Available when picking an icon for any app, built-in item, or collection entry."},
        {L"内置图标库", L"Icon library"},
        {L"选择图标…", L"Choose icon..."},
        {L"更改图标", L"Change icon"},
        {L"从图标库选择", L"Choose from Icon Library"},
        {L"Emoji 图标", L"Emoji"},
        {L"点击选择 Emoji（双击立即应用）", L"Click an Emoji to select (double-click to apply)"},
        {L"搜集的图片与 ICO", L"Collected images & ICO files"},
        {L"使用所选图标", L"Use Selected"},
        {L"图标库：", L"Library: "},
        {L"添加图标到图标库", L"Add icons to library"},
    };

    for (const Translation& entry : translations)
    {
        if (wcscmp(chinese, entry.zh) == 0)
        {
            return entry.en;
        }
    }
    return chinese;
}

UINT App::RunMenu(const std::vector<ui::MenuItem>& items, POINT anchor,
                  ui::MenuOptions options)
{
    // Keep the dock's frame clock running while the menu owns the message
    // loop, so hover/launch animations finish smoothly underneath it.
    auto lastFrame = std::chrono::steady_clock::now();
    options.idle = [this, &lastFrame]()
    {
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(
            std::chrono::duration<double>(now - lastFrame).count(), 0.05);
        lastFrame = now;
        if (animating_ || needsRender_)
        {
            needsRender_ = false;
            Tick(dt);
        }
    };

    SetForegroundWindow(window_.Handle());
    return ui::TrackMenu(window_.Handle(), items, anchor, options);
}

void App::ShowContextMenu(int index, float x, float y)
{
    using ui::MenuItem;
    std::vector<MenuItem> menu;
    menuRunningCandidates_.clear();

    if (index >= 0)
    {
        const DockItem& item = *items_[static_cast<size_t>(index)];

        if (item.kind == DockItemKind::Pinned)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(item.running ? L"打开新窗口" : L"打开")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuOpenFolder,
                                             UiText(L"打开所在文件夹")));
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove,
                                             UiText(L"从 Dock 移除")));
            if (item.running)
            {
                menu.push_back(MenuItem::Separator());
                menu.push_back(MenuItem::Command(kMenuQuitApp,
                                                 UiText(L"退出应用")));
            }
        }
        else if (item.kind == DockItemKind::RunningTransient)
        {
            menu.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开新窗口")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuOpenFolder,
                                             UiText(L"打开所在文件夹")));
            menu.push_back(MenuItem::Command(kMenuPinRunning,
                                             UiText(L"固定到 Dock")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuQuitApp,
                                             UiText(L"退出应用")));
        }
        else if (item.kind == DockItemKind::Collection)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(L"打开菜单")));
            if (item.collectionIsFolder)
            {
                menu.push_back(MenuItem::Command(
                    kMenuCollectionOpenFolder, UiText(L"在资源管理器中打开")));
                menu.push_back(MenuItem::Command(
                    kMenuCollectionRefresh, UiText(L"刷新预览")));
            }
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuEditCollection, UiText(L"编辑合集…")));
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.IsDownloads())
        {
            menu.push_back(MenuItem::Command(kMenuOpen, UiText(L"最近下载")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuDownloadsSettings, UiText(L"下载图标设置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.kind == DockItemKind::TrashWidget)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen, UiText(L"打开回收站")));
            menu.push_back(MenuItem::Command(
                kMenuEmptyTrash, UiText(L"清空回收站"),
                trashItemCount_ > 0));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuTrashStorage, UiText(L"存储清理…")));
            menu.push_back(MenuItem::Command(
                kMenuTrashProperties, UiText(L"回收站属性…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else if (item.kind == DockItemKind::SystemTray)
        {
            menu.push_back(MenuItem::Command(
                kMenuOpen,
                UiText(trayPeekActive_ ? L"隐藏系统托盘" : L"呼出系统托盘")));
            menu.push_back(MenuItem::Command(
                kMenuTrayQuickSettings,
                UiText(L"快捷设置（网络/音量/蓝牙）")));
            menu.push_back(MenuItem::Command(
                kMenuTrayNotifications, UiText(L"通知中心")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuTraySettings, UiText(L"系统托盘设置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(
                kMenuRemove, UiText(L"从 Dock 移除")));
        }
        else
        {
            if (item.kind == DockItemKind::StartButton)
            {
                menu.push_back(MenuItem::Command(
                    kMenuComputerManagement, UiText(L"计算机管理")));
                menu.push_back(MenuItem::Command(kMenuTerminal, UiText(L"终端")));
                menu.push_back(MenuItem::Command(
                    kMenuTerminalAdmin, UiText(L"终端（管理员）")));
                menu.push_back(MenuItem::Command(
                    kMenuTaskManager, UiText(L"任务管理器")));
                menu.push_back(MenuItem::Command(kMenuRun, UiText(L"运行")));
                menu.push_back(MenuItem::Command(kMenuDesktop, UiText(L"桌面")));
                menu.push_back(MenuItem::Separator());
            }
            menu.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开")));
            if (item.kind == DockItemKind::SearchButton)
            {
                std::vector<MenuItem> engines;
                for (int i = 0; i < web::kEngines; ++i)
                    engines.push_back(MenuItem::Command(kMenuGoogle + i,
                        UiText(web::Name(i)), true, config_.search.engine == i));
                menu.push_back(MenuItem::Submenu(UiText(L"搜索引擎"), std::move(engines)));
                menu.push_back(MenuItem::Command(kMenuSpotlight, UiText(L"聚焦搜索设置…")));
                menu.push_back(MenuItem::Separator());
            }
            menu.push_back(MenuItem::Command(kMenuEdit, UiText(L"图标配置…")));
            menu.push_back(MenuItem::Separator());
            menu.push_back(MenuItem::Command(kMenuRemove,
                                             UiText(L"从 Dock 移除")));
        }
    }
    else
    {
        menu.push_back(MenuItem::Command(kMenuAdd, UiText(L"添加应用…")));

        std::vector<MenuItem> running;
        menuRunningCandidates_ = FindRunningTaskbarApplications();
        for (size_t i = 0; i < menuRunningCandidates_.size(); ++i)
        {
            const std::wstring& path = menuRunningCandidates_[i];
            AppInfo info = icons_.Inspect(path, 32);
            std::wstring label = info.name.empty()
                ? GetShellDisplayName(path) : info.name;
            if (label.empty())
            {
                label = path;
            }
            MenuItem entry = MenuItem::Command(
                kMenuAddRunningBase + static_cast<UINT>(i), label);
            entry.icon = AsBitmapSource(info.icon.Get());
            running.push_back(std::move(entry));
        }
        if (running.empty())
        {
            running.push_back(MenuItem::Command(
                kMenuAddRunningBase, UiText(L"没有可添加的运行应用"), false));
        }
        menu.push_back(MenuItem::Submenu(UiText(L"添加正在运行的应用"),
                                         std::move(running)));

        std::vector<MenuItem> dockApps;
        auto addBuiltInMenu = [&](UINT cmdId, const wchar_t* label,
                                  DockItemKind kind, SystemDockGlyph glyph)
        {
            MenuItem entry = MenuItem::Command(
                cmdId, UiText(label), true, HasBuiltInDockItem(kind));
            ComPtr<IWICBitmap> bmp = CreateSystemDockGlyph(
                icons_.Factory(), glyph);
            entry.icon = AsBitmapSource(bmp.Get());
            dockApps.push_back(std::move(entry));
        };
        addBuiltInMenu(kMenuToggleDockStart, L"开始（Win 图标）",
                       DockItemKind::StartButton, SystemDockGlyph::Start);
        addBuiltInMenu(kMenuToggleDockSearch, L"搜索",
                       DockItemKind::SearchButton, SystemDockGlyph::Search);
        addBuiltInMenu(kMenuToggleDockClock, L"数字时钟",
                       DockItemKind::ClockWidget, SystemDockGlyph::Clock);
        addBuiltInMenu(kMenuToggleDockSettings, L"系统设置",
                       DockItemKind::SystemSettings, SystemDockGlyph::Settings);
        {
            auto downloads = MenuItem::Command(kMenuToggleDownloads, UiText(L"下载"), true,
                HasBuiltInDockItem(DockItemKind::DownloadsWidget));
            auto icon = icons_.LoadDownloadsIcon(48);
            downloads.icon = AsBitmapSource(icon.Get());
            dockApps.push_back(std::move(downloads));
        }
        {
            MenuItem trashEntry = MenuItem::Command(
                kMenuToggleDockTrash, UiText(L"回收站"), true,
                HasBuiltInDockItem(DockItemKind::TrashWidget));
            ComPtr<IWICBitmap> trashBmp =
                (trashItemCount_ > 0 && trashFullIcon_)
                ? trashFullIcon_ : trashEmptyIcon_;
            trashEntry.icon = AsBitmapSource(trashBmp.Get());
            dockApps.push_back(std::move(trashEntry));
        }
        menu.push_back(MenuItem::Submenu(UiText(L"添加Dock应用"),
                                         std::move(dockApps)));

        {
            MenuItem addCol = MenuItem::Command(
                kMenuAddCollection, UiText(L"添加合集…"));
            ComPtr<IWICBitmap> colBmp = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::Collection);
            addCol.icon = AsBitmapSource(colBmp.Get());
            menu.push_back(std::move(addCol));
        }

        menu.push_back(MenuItem::Separator());
        {
            MenuItem trayCmd = MenuItem::Command(
                kMenuSystemTrayPeek,
                UiText(trayPeekActive_ ? L"隐藏系统托盘" : L"系统托盘"));
            ComPtr<IWICBitmap> trayBmp = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::SystemTray);
            trayCmd.icon = AsBitmapSource(trayBmp.Get());
            menu.push_back(std::move(trayCmd));
        }
        menu.push_back(MenuItem::Command(kMenuSettings, UiText(L"Dock 设置…")));
    }

    menuIndex_ = index;

    const RECT bounds = window_.GetBounds();
    const D2D1_POINT_2F physical = dockTransform_.ToPhysical(x, y);
    POINT screen{};
    screen.x = bounds.left + static_cast<LONG>(std::lround(physical.x));
    screen.y = bounds.top + static_cast<LONG>(std::lround(physical.y));

    const UINT command = RunMenu(menu, screen);
    if (command != 0)
    {
        HandleMenuCommand(command);
    }
    menuRunningCandidates_.clear();
}

void App::ShowTrayMenu()
{
    using ui::MenuItem;

    // Tray menu is the "home" for global actions: dock settings, picking a
    // display, language and quitting. Adding apps lives in the dock
    // blank-area menu and drag & drop.
    std::vector<MenuItem> menu;
    menu.push_back(MenuItem::Command(kMenuSettings, UiText(L"Dock 设置…")));
    AppendMonitorMenu(menu);
    menu.push_back(MenuItem::Submenu(UiText(L"语言"),
        {
            MenuItem::Command(kMenuLanguageChinese, L"简体中文", true,
                              !config_.settings.englishLanguage),
            MenuItem::Command(kMenuLanguageEnglish, L"English", true,
                              config_.settings.englishLanguage),
        }));
    menu.push_back(MenuItem::Separator());
    menu.push_back(MenuItem::Command(kMenuAbout, UiText(L"关于")));
    menu.push_back(MenuItem::Separator());
    menu.push_back(MenuItem::Command(kMenuExit, UiText(L"退出")));

    POINT cursor{};
    GetCursorPos(&cursor);

    ui::MenuOptions options;
    options.alignRight = true;
    options.alignBottom = true;
    const UINT command = RunMenu(menu, cursor, options);
    if (command != 0)
    {
        HandleMenuCommand(command);
    }
}

void App::HandleMenuCommand(UINT id)
{
    if (id >= kMenuAddRunningBase
        && id < kMenuCollectionRemoveEntryBase)
    {
        AddRunningApplication(static_cast<size_t>(id - kMenuAddRunningBase));
        menuRunningCandidates_.clear();
        menuIndex_ = -1;
        return;
    }

    if (id >= kMenuCollectionRemoveEntryBase
        && id < kMenuCollectionItemBase)
    {
        if (menuIndex_ >= 0)
        {
            RemoveEntryFromCollection(
                static_cast<size_t>(menuIndex_),
                static_cast<size_t>(id - kMenuCollectionRemoveEntryBase));
        }
        menuIndex_ = -1;
        return;
    }

    switch (id)
    {
    case kMenuOpen:
        if (menuIndex_ >= 0 && static_cast<size_t>(menuIndex_) < items_.size())
        {
            const size_t index = static_cast<size_t>(menuIndex_);
            const auto& item = *items_[index];
            // Only the explicit "Open new window" action bypasses reuse.
            LaunchApplication(index, item.running || item.kind == DockItemKind::RunningTransient);
        }

        break;

    case kMenuAddCollection:
        ShowCreateCollectionDialog();
        break;

    case kMenuEditCollection:
        if (menuIndex_ >= 0
            && EditItem(static_cast<size_t>(menuIndex_), 0))
        {
            SaveConfiguration();
            UpdateSurfaceAndGeometry();
            WakeAnimation();
        }
        break;

    case kMenuCollectionOpenFolder:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            AppLauncher::Open(
                items_[static_cast<size_t>(menuIndex_)]->targetPath);
        }
        break;

    case kMenuCollectionRefresh:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            RefreshCollectionPreview(
                *items_[static_cast<size_t>(menuIndex_)], true);
            SaveConfiguration();
            WakeAnimation();
        }
        break;

    case kMenuCollectionAddFiles:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const std::wstring targetId =
                items_[static_cast<size_t>(menuIndex_)]->id;
            const std::vector<std::wstring> files = PickCollectionFiles();
            const int resolvedIndex = FindItemIndex(items_, targetId.c_str());
            if (resolvedIndex >= 0 && !files.empty())
            {
                AddPathsToCollection(static_cast<size_t>(resolvedIndex), files);
            }
        }
        break;

    case kMenuCollectionAddFolderEntry:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const std::wstring targetId =
                items_[static_cast<size_t>(menuIndex_)]->id;
            const std::wstring folder = PickFolder(UiText(L"选择文件夹"));
            const int resolvedIndex = FindItemIndex(items_, targetId.c_str());
            if (resolvedIndex >= 0 && !folder.empty())
            {
                AddPathsToCollection(
                    static_cast<size_t>(resolvedIndex), {folder});
            }
        }
        break;

    case kMenuOpenFolder:
        if (menuIndex_ >= 0)
        {
            const DockItem& item =
                *items_[static_cast<size_t>(menuIndex_)];
            const std::wstring& path = item.resolvedPath.empty()
                ? item.targetPath : item.resolvedPath;
            AppLauncher::RevealInExplorer(path);
        }

        break;

    case kMenuPinRunning:
        if (menuIndex_ >= 0
            && menuIndex_ < static_cast<int>(items_.size()))
        {
            const DockItem& item =
                *items_[static_cast<size_t>(menuIndex_)];
            if (item.kind == DockItemKind::RunningTransient)
            {
                const std::wstring path = item.resolvedPath.empty()
                    ? item.targetPath : item.resolvedPath;
                AddApplication(path, item.runtimeAppUserModelId);
            }
        }

        break;

    case kMenuToggleDockStart:
        ToggleBuiltInDockApp(DockItemKind::StartButton);
        break;

    case kMenuComputerManagement:
        AppLauncher::Open(SystemToolPath(L"compmgmt.msc"));
        break;

    case kMenuTerminal:
    case kMenuTerminalAdmin:
        OpenSystemTerminal(window_.Handle(), id == kMenuTerminalAdmin);
        break;

    case kMenuTaskManager:
        AppLauncher::Open(SystemToolPath(L"Taskmgr.exe"));
        break;

    case kMenuRun:
        SendWinKeyCombo('R');
        break;

    case kMenuDesktop:
        SendWinKeyCombo('D');
        break;

    case kMenuToggleDockSearch:
        ToggleBuiltInDockApp(DockItemKind::SearchButton);
        break;

    case kMenuToggleDockClock:
        ToggleBuiltInDockApp(DockItemKind::ClockWidget);
        break;

    case kMenuToggleDownloads:
        ToggleBuiltInDockApp(DockItemKind::DownloadsWidget);
        previewFolders_.clear();
        RefreshDownloadStack();
        break;
    case kMenuDownloadsSettings:
        ShowDownloadsSettings();
        break;

    case kMenuToggleDockTrash:
        ToggleBuiltInDockApp(DockItemKind::TrashWidget);
        break;

    case kMenuToggleDockSettings:
        ToggleBuiltInDockApp(DockItemKind::SystemSettings);
        break;

    case kMenuSystemTrayPeek:
        ToggleSystemTrayPeek();
        break;

    case kMenuTrayQuickSettings:
        SendWinKeyCombo('A');
        break;

    case kMenuTrayNotifications:
        SendWinKeyCombo('N');
        break;

    case kMenuTraySettings:
        ShellExecuteW(nullptr, L"open", L"ms-settings:taskbar",
                      nullptr, nullptr, SW_SHOWNORMAL);
        break;

    case kMenuEmptyTrash:
        EmptyTrash();
        break;

    case kMenuTrashStorage:
        ShellExecuteW(nullptr, L"open", L"ms-settings:storagesense",
                      nullptr, nullptr, SW_SHOWNORMAL);
        break;

    case kMenuTrashProperties:
        OpenTrashProperties();
        break;

    case kMenuRemove:
        if (menuIndex_ >= 0)
        {
            RemoveApplication(static_cast<size_t>(menuIndex_));
        }

        break;

    case kMenuQuitApp:
        if (menuIndex_ >= 0)
        {
            QuitApplication(static_cast<size_t>(menuIndex_));
        }

        break;

    case kMenuEdit:
        if (menuIndex_ >= 0)
        {
            const int page = items_[static_cast<size_t>(menuIndex_)]->kind
                    == DockItemKind::Collection
                ? 1 : 0;
            if (EditItem(static_cast<size_t>(menuIndex_), page))
            {
                SaveConfiguration();
                UpdateSurfaceAndGeometry();
                WakeAnimation();
            }
        }

        break;

    case kMenuSpotlight:
        ShowSearchSettings();
        break;
    case kMenuGoogle:
    case kMenuBing:
    case kMenuBaidu:
        config_.search.engine = static_cast<int>(id - kMenuGoogle);
        launcher_.ConfigureSearch(config_.search);
        SaveConfiguration();
        break;

    case kMenuSettings:
        if (ShowSettings())
        {
            ApplySettings();
        }

        break;

    case kMenuLanguageChinese:
    case kMenuLanguageEnglish:
        config_.settings.englishLanguage = id == kMenuLanguageEnglish;
        for (auto& item : items_)
        {
            if (item->kind == DockItemKind::StartButton)
            {
                item->name = UiText(L"开始");
            }
            else if (item->kind == DockItemKind::SearchButton)
            {
                item->name = UiText(L"搜索");
            }
        }
        clockDay_ = -1;
        RefreshClock();
        RefreshTrash(true);
        SaveConfiguration();
        needsRender_ = true;
        break;

    case kMenuAbout:
        // "About" is the last page of the settings window.
        if (ShowSettings(kSettingsAboutPage))
        {
            ApplySettings();
        }

        break;

    case kMenuAdd:
    {
        const std::vector<std::wstring> paths = PickApplicationFiles();
        for (const std::wstring& path : paths)
        {
            AddApplication(path);
        }

        break;
    }

    case kMenuExit:
        if (window_.Handle())
        {
            PostMessageW(window_.Handle(), WM_CLOSE, 0, 0);
        }

        break;

    default:
        if (id >= kMenuMonitorBase)
        {
            SelectMonitor(static_cast<int>(id - kMenuMonitorBase));
        }

        break;
    }

    menuIndex_ = -1;
}

namespace
{

struct TaskbarWindowRecord
{
    HWND hwnd = nullptr;
    DWORD processId = 0;
    std::wstring path;
    std::wstring title;
};

struct TaskbarWindowContext
{
    HWND dock = nullptr;
    std::vector<TaskbarWindowRecord> windows;
};

bool IsShellUiProcess(const std::wstring& path)
{
    const std::wstring name = GetFileName(path);
    return EqualsIgnoreCase(name, L"SearchHost.exe")
        || EqualsIgnoreCase(name, L"SearchApp.exe")
        || EqualsIgnoreCase(name, L"StartMenuExperienceHost.exe")
        || EqualsIgnoreCase(name, L"ShellExperienceHost.exe")
        || EqualsIgnoreCase(name, L"TextInputHost.exe")
        || EqualsIgnoreCase(name, L"LockApp.exe");
}

BOOL CALLBACK CollectTaskbarWindow(HWND hwnd, LPARAM parameter)
{
    auto* context = reinterpret_cast<TaskbarWindowContext*>(parameter);
    if (!context || !IsWindowVisible(hwnd) || hwnd == context->dock)
    {
        return TRUE;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const HWND owner = GetWindow(hwnd, GW_OWNER);

    // Match normal taskbar eligibility more closely: owned windows are
    // normally secondary/tool surfaces unless WS_EX_APPWINDOW explicitly
    // asks for taskbar presence.
    if (owner != nullptr && (exStyle & WS_EX_APPWINDOW) == 0)
    {
        return TRUE;
    }
    if ((exStyle & WS_EX_TOOLWINDOW) != 0
        && (exStyle & WS_EX_APPWINDOW) == 0)
    {
        return TRUE;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(
            hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
        && cloaked != 0)
    {
        return TRUE;
    }

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == 0 || processId == GetCurrentProcessId())
    {
        return TRUE;
    }

    wchar_t title[512]{};
    const int titleLength = GetWindowTextW(hwnd, title, ARRAYSIZE(title));
    if (titleLength <= 0)
    {
        return TRUE;
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                 FALSE, processId);
    if (!process)
    {
        return TRUE;
    }

    wchar_t path[32768]{};
    DWORD pathLength = ARRAYSIZE(path);
    const BOOL gotPath = QueryFullProcessImageNameW(
        process, 0, path, &pathLength);
    CloseHandle(process);

    if (!gotPath || pathLength == 0)
    {
        return TRUE;
    }

    std::wstring candidate(path, pathLength);
    if (IsShellUiProcess(candidate))
    {
        return TRUE;
    }

    TaskbarWindowRecord record;
    record.hwnd = hwnd;
    record.processId = processId;
    record.path = std::move(candidate);
    record.title.assign(title, static_cast<size_t>(titleLength));
    context->windows.push_back(std::move(record));
    return TRUE;
}

} // namespace

std::vector<App::RunningWindowInfo> App::FindRunningTaskbarWindows(HWND dock)
{
    TaskbarWindowContext context;
    context.dock = dock;
    EnumWindows(CollectTaskbarWindow, reinterpret_cast<LPARAM>(&context));

    std::vector<RunningWindowInfo> result;
    result.reserve(context.windows.size());

    for (auto& record : context.windows)
    {
        RunningWindowInfo info;
        info.hwnd = record.hwnd;
        info.processId = record.processId;
        info.path = std::move(record.path);
        info.title = std::move(record.title);

        info.appUserModelId =
            ApplicationUserModelIdFromWindow(info.hwnd);
        if (!info.appUserModelId.empty())
        {
            info.applicationName =
                LocalizedApplicationNameFromAumid(
                    info.appUserModelId);
        }
        if (info.applicationName.empty())
        {
            info.applicationName =
                LocalizedApplicationNameFromWindow(info.hwnd, false);
        }

        result.push_back(std::move(info));
    }

    return result;
}


std::vector<std::wstring> App::FindRunningTaskbarApplications() const
{
    const std::vector<RunningWindowInfo> windows =
        FindRunningTaskbarWindows(window_.Handle());

    std::vector<std::wstring> filtered;
    for (const RunningWindowInfo& window : windows)
    {
        const std::wstring id = MakeStableId(window.path);
        const bool alreadyPinned = std::any_of(
            items_.begin(), items_.end(), [&](const auto& item)
            {
                return item->kind == DockItemKind::Pinned
                    && ((item->appUserModelId.empty()
                            && (item->id == id
                                || EqualsIgnoreCase(
                                    item->targetPath, window.path)
                                || EqualsIgnoreCase(
                                    item->resolvedPath, window.path)))
                        || (!window.appUserModelId.empty()
                            && EqualsIgnoreCase(
                                item->appUserModelId, window.appUserModelId))
                        || (item->appUserModelId.empty()
                            && !window.appUserModelId.empty()
                            && AppLauncher::MatchesPackagedAppId(
                                item->resolvedPath, window.appUserModelId)));
            });

        if (alreadyPinned)
        {
            continue;
        }

        const bool alreadyListed = std::any_of(
            filtered.begin(), filtered.end(),
            [&](const std::wstring& path)
            {
                return EqualsIgnoreCase(path, window.path);
            });

        if (!alreadyListed)
        {
            filtered.push_back(window.path);
        }
    }

    return filtered;
}

void App::AddRunningApplication(size_t index)
{
    if (index < menuRunningCandidates_.size())
    {
        AddApplication(menuRunningCandidates_[index]);
    }
}

std::wstring App::PickFile(const wchar_t* title,
                            const COMDLG_FILTERSPEC* filters,
                            UINT filterCount)
{
    const std::vector<std::wstring> paths =
        PickFiles(title, filters, filterCount, false);
    return paths.empty() ? std::wstring() : paths.front();
}

std::vector<std::wstring> App::PickFiles(
    const wchar_t* title, const COMDLG_FILTERSPEC* filters,
    UINT filterCount, bool allowMultiSelect,
    const std::wstring& initialDir)
{
    std::vector<std::wstring> paths;
    ComPtr<IFileOpenDialog> dialog;

    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(dialog.AddressOf()))))
    {
        return paths;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
    {
        dialog->SetOptions(options
                           | FOS_FORCEFILESYSTEM
                           | FOS_FILEMUSTEXIST
                           | FOS_PATHMUSTEXIST
                           | FOS_NOCHANGEDIR
                           | FOS_DONTADDTORECENT
                           | (allowMultiSelect
                                  ? static_cast<DWORD>(FOS_ALLOWMULTISELECT)
                                  : 0u));
    }

    dialog->SetFileTypes(filterCount, filters);
    dialog->SetFileTypeIndex(1);
    dialog->SetTitle(title);

    if (!initialDir.empty())
    {
        EnsureDirectoryExists(initialDir);
        ComPtr<IShellItem> folderItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(
                initialDir.c_str(), nullptr,
                IID_PPV_ARGS(folderItem.AddressOf())))
            && folderItem)
        {
            dialog->SetFolder(folderItem.Get());
        }
    }

    HWND owner = GetActiveWindow();
    if (!owner || !IsWindow(owner) || !IsWindowVisible(owner))
    {
        owner = window_.Handle();
    }

    if (FAILED(dialog->Show(owner)))
    {
        return paths;
    }

    ComPtr<IShellItemArray> results;
    if (FAILED(dialog->GetResults(results.AddressOf())))
    {
        return paths;
    }

    DWORD count = 0;
    if (FAILED(results->GetCount(&count)))
    {
        return paths;
    }

    paths.reserve(count);
    for (DWORD i = 0; i < count; ++i)
    {
        ComPtr<IShellItem> result;
        if (FAILED(results->GetItemAt(i, result.AddressOf())))
        {
            continue;
        }

        wchar_t* path = nullptr;
        if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path)
        {
            continue;
        }

        paths.emplace_back(path);
        CoTaskMemFree(path);
    }

    return paths;
}

std::vector<std::wstring> App::PickApplicationFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"应用程序 (*.exe; *.lnk)", L"*.exe;*.lnk"},
        {L"所有文件 (*.*)", L"*.*"},
    };

    return PickFiles(L"添加应用到 LightDock", filters,
                     ARRAYSIZE(filters), true);
}

std::wstring App::PickFolder(const wchar_t* title)
{
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(dialog.AddressOf()))))
    {
        return {};
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
    {
        dialog->SetOptions(options
                           | FOS_PICKFOLDERS
                           | FOS_FORCEFILESYSTEM
                           | FOS_PATHMUSTEXIST
                           | FOS_NOCHANGEDIR
                           | FOS_DONTADDTORECENT);
    }
    if (title)
    {
        dialog->SetTitle(title);
    }
    HWND owner = GetActiveWindow();
    if (!owner || !IsWindow(owner) || !IsWindowVisible(owner))
    {
        owner = window_.Handle();
    }

    if (FAILED(dialog->Show(owner)))
    {
        return {};
    }

    ComPtr<IShellItem> result;
    if (FAILED(dialog->GetResult(result.AddressOf())) || !result)
    {
        return {};
    }

    wchar_t* path = nullptr;
    std::wstring folder;
    if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
    {
        folder = path;
        CoTaskMemFree(path);
    }
    return folder;
}

std::vector<std::wstring> App::PickCollectionFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"所有文件 (*.*)", L"*.*"},
        {L"应用与快捷方式 (*.exe; *.lnk; *.url)", L"*.exe;*.lnk;*.url"},
    };

    return PickFiles(UiText(L"添加到合集"), filters, ARRAYSIZE(filters), true);
}

void App::EnsureEmojiLibraryLoaded()
{
    if (!emojiLibrary_.empty())
    {
        return;
    }

    struct EmojiSeed
    {
        const wchar_t* glyph;
        const wchar_t* label;
    };
    static constexpr EmojiSeed seeds[] =
    {
        {L"\U0001F4C1", L"文件夹"},
        {L"\U0001F4C2", L"打开文件夹"},
        {L"\U0001F4DD", L"笔记"},
        {L"\U0001F4CB", L"剪贴板"},
        {L"\U0001F4CA", L"统计"},
        {L"\U0001F4C8", L"趋势"},
        {L"\U0001F4C5", L"日历"},
        {L"\u23F0",     L"闹钟"},
        {L"\u2699\uFE0F", L"设置"},
        {L"\U0001F6E0\uFE0F", L"工具"},
        {L"\U0001F4BB", L"笔记本"},
        {L"\U0001F5A5\uFE0F", L"桌面电脑"},
        {L"\u2328\uFE0F", L"键盘"},
        {L"\U0001F310", L"网络"},
        {L"\U0001F50D", L"搜索"},
        {L"\U0001F512", L"安全锁"},
        {L"\U0001F511", L"密钥"},
        {L"\U0001F4E6", L"包裹"},
        {L"\U0001F9F0", L"工具箱"},
        {L"\U0001F4A1", L"灵感"},
        {L"\U0001F3AF", L"目标"},
        {L"\U0001F4CC", L"置顶"},
        {L"\U0001F680", L"启动"},
        {L"\u26A1",     L"闪电"},
        {L"\u2B50",     L"星标"},
        {L"\U0001F525", L"热门"},
        {L"\u2764\uFE0F", L"收藏"},
        {L"\U0001F4AC", L"聊天"},
        {L"\U0001F4E7", L"邮件"},
        {L"\U0001F4DE", L"电话"},
        {L"\U0001F514", L"通知"},
        {L"\U0001F3B5", L"音乐"},
        {L"\U0001F3A7", L"耳机"},
        {L"\U0001F3AC", L"视频"},
        {L"\U0001F4F7", L"相机"},
        {L"\U0001F3A8", L"调色盘"},
        {L"\U0001F58C\uFE0F", L"画笔"},
        {L"\U0001F3AE", L"游戏"},
        {L"\U0001F579\uFE0F", L"街机"},
        {L"\U0001F4FA", L"电视"},
        {L"\U0001F4D6", L"阅读"},
        {L"\U0001F4DA", L"书库"},
        {L"\U0001F3E0", L"主页"},
        {L"\U0001F6D2", L"购物"},
        {L"\u2708\uFE0F", L"出行"},
        {L"\U0001F697", L"汽车"},
        {L"\U0001F381", L"礼物"},
        {L"\U0001F3C6", L"成就"},
        {L"\U0001F48E", L"钻石"},
        {L"\U0001F9E0", L"思考"},
        {L"\U0001F916", L"机器人"},
        {L"\U0001F431", L"猫咪"},
        {L"\U0001F436", L"小狗"},
        {L"\U0001F340", L"四叶草"},
        {L"\u2600\uFE0F", L"晴天"},
        {L"\U0001F319", L"夜晚"},
        {L"\U0001F308", L"彩虹"},
        {L"\u2615",     L"咖啡"},
        {L"\U0001F34E", L"苹果"},
        {L"\U0001F9ED", L"指南针"},
        {L"\U0001F5C2\uFE0F", L"归档"},
        {L"\U0001F9E9", L"插件"},
        {L"\U0001F6E1\uFE0F", L"防护"},
        {L"\U0001F9F2", L"磁铁"},
    };

    for (const EmojiSeed& seed : seeds)
    {
        ComPtr<IWICBitmap> bmp = icons_.RenderEmojiIcon(seed.glyph, 256);
        if (bmp)
        {
            LibraryIconEntry entry;
            entry.label = seed.label;
            entry.emoji = seed.glyph;
            entry.icon = std::move(bmp);
            emojiLibrary_.push_back(std::move(entry));
        }
    }
}

void App::ReloadCustomIconLibrary()
{
    customIconLibrary_.clear();
    const std::wstring dir = GetIconLibraryDir();
    EnsureDirectoryExists(dir);

    struct FoundFile
    {
        std::wstring name;
        std::wstring fullPath;
        FILETIME writeTime{};
    };
    std::vector<FoundFile> found;

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
    {
        return;
    }

    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            continue;
        }
        const std::wstring ext = GetFileExtension(fd.cFileName);
        if (!EqualsIgnoreCase(ext, L".png")
            && !EqualsIgnoreCase(ext, L".ico")
            && !EqualsIgnoreCase(ext, L".jpg")
            && !EqualsIgnoreCase(ext, L".jpeg")
            && !EqualsIgnoreCase(ext, L".bmp")
            && !EqualsIgnoreCase(ext, L".webp")
            && !EqualsIgnoreCase(ext, L".gif"))
        {
            continue;
        }
        FoundFile item;
        item.name = fd.cFileName;
        item.fullPath = dir + L"\\" + fd.cFileName;
        item.writeTime = fd.ftLastWriteTime;
        found.push_back(std::move(item));
    }
    while (FindNextFileW(find, &fd));

    FindClose(find);

    std::sort(found.begin(), found.end(),
              [](const FoundFile& a, const FoundFile& b)
              {
                  const LONG cmp = CompareFileTime(&a.writeTime, &b.writeTime);
                  if (cmp != 0)
                  {
                      return cmp > 0;
                  }
                  return a.name < b.name;
              });

    for (const FoundFile& f : found)
    {
        ComPtr<IWICBitmap> bmp = icons_.LoadImageFile(f.fullPath, 256);
        if (bmp)
        {
            LibraryIconEntry entry;
            entry.label = GetFileStem(f.name);
            entry.filePath = f.fullPath;
            entry.icon = std::move(bmp);
            customIconLibrary_.push_back(std::move(entry));
        }
    }
}

int App::ImportFilesToIconLibrary(const std::vector<std::wstring>& paths)
{
    const std::wstring dir = GetIconLibraryDir();
    EnsureDirectoryExists(dir);

    int imported = 0;
    for (const std::wstring& path : paths)
    {
        if (path.empty() || !FileExists(path))
        {
            continue;
        }

        ComPtr<IWICBitmap> bmp = icons_.LoadImageFile(path, 256);
        if (!bmp)
        {
            bmp = icons_.Inspect(path, 256).icon;
        }
        if (!bmp)
        {
            continue;
        }

        std::wstring stem = GetFileStem(path);
        for (wchar_t& ch : stem)
        {
            if (wcschr(L"\\/:*?\"<>|", ch) != nullptr)
            {
                ch = L'_';
            }
        }
        if (stem.empty())
        {
            stem = L"icon";
        }

        std::wstring destPath = dir + L"\\" + stem + L".png";
        for (int suffix = 2; FileExists(destPath) && suffix < 1000; ++suffix)
        {
            destPath = dir + L"\\" + stem + L"_"
                + std::to_wstring(suffix) + L".png";
        }

        if (icons_.SaveToPng(bmp.Get(), destPath))
        {
            ++imported;
        }
    }

    if (imported > 0)
    {
        ReloadCustomIconLibrary();
    }
    return imported;
}

void App::RemoveCustomLibraryIcon(size_t index)
{
    if (index >= customIconLibrary_.size())
    {
        return;
    }
    DeleteFileIfExists(customIconLibrary_[index].filePath);
    ReloadCustomIconLibrary();
}

std::vector<std::wstring> App::PickIconLibraryFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"图标与图片 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif)",
         L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
        {L"ICO 图标 (*.ico)", L"*.ico"},
        {L"PNG 图片 (*.png)", L"*.png"},
        {L"所有文件 (*.*)", L"*.*"},
    };
    return PickFiles(UiText(L"添加图标到图标库"), filters,
                     ARRAYSIZE(filters), true, GetIconCacheDir());
}

bool App::ShowIconLibraryPicker(HWND parentOwner,
                                ComPtr<IWICBitmap>& outIcon,
                                std::wstring& outLabel)
{
    HWND owner = (parentOwner && IsWindow(parentOwner))
        ? parentOwner : window_.Handle();
    if (!owner)
    {
        return false;
    }

    EnsureEmojiLibraryLoaded();
    ReloadCustomIconLibrary();

    int selectedEmoji = -1;
    int selectedCustom = -1;
    int activeSource = 0; // 1 = emoji, 2 = custom
    bool confirmed = false;
    bool closed = false;

    ui::Form form;

    auto commitSelection = [&]() -> bool
    {
        if (activeSource == 1 && selectedEmoji >= 0
            && selectedEmoji < static_cast<int>(emojiLibrary_.size()))
        {
            outIcon = emojiLibrary_[static_cast<size_t>(selectedEmoji)].icon;
            outLabel = config_.settings.englishLanguage
                ? std::wstring(L"Emoji")
                : emojiLibrary_[static_cast<size_t>(selectedEmoji)].label;
            return static_cast<bool>(outIcon);
        }
        if (activeSource == 2 && selectedCustom >= 0
            && selectedCustom < static_cast<int>(customIconLibrary_.size()))
        {
            outIcon = customIconLibrary_[static_cast<size_t>(selectedCustom)].icon;
            outLabel = customIconLibrary_[static_cast<size_t>(selectedCustom)].label;
            return static_cast<bool>(outIcon);
        }
        return false;
    };

    // --- Page 0: Emoji ---------------------------------------------------
    auto toGridIcons = [](const std::vector<LibraryIconEntry>& entries,
                          bool removable)
    {
        std::vector<ui::Form::GridIcon> items;
        items.reserve(entries.size());
        for (const LibraryIconEntry& e : entries)
        {
            ui::Form::GridIcon item;
            item.label = e.label;
            if (e.icon)
            {
                e.icon->AddRef();
                item.icon.Reset(e.icon.Get());
            }
            item.removable = removable;
            items.push_back(std::move(item));
        }
        return items;
    };

    form.AddPage(UiText(L"Emoji 图标"));
    form.AddSection(UiText(L"点击选择 Emoji（双击立即应用）"));
    auto& emojiGrid = form.AddIconGrid(
        UiText(L"暂无 Emoji 图标"),
        [this, toGridIcons]()
        {
            return toGridIcons(emojiLibrary_, false);
        },
        [&](size_t)
        {
            selectedCustom = -1;
            activeSource = 1;
        });
    emojiGrid.selectedGridIndex = &selectedEmoji;
    emojiGrid.onGridActivate = [&](size_t idx)
    {
        selectedEmoji = static_cast<int>(idx);
        selectedCustom = -1;
        activeSource = 1;
        if (commitSelection())
        {
            confirmed = true;
            closed = true;
        }
    };

    // --- Page 1: Custom icons --------------------------------------------
    form.AddPage(UiText(L"自定义图标"));
    form.AddSection(UiText(L"搜集的图片与 ICO"));
    form.AddAction(
        UiText(L"添加图片 / ICO"), UiText(L"添加文件…"),
        [&]()
        {
            const auto picked = PickIconLibraryFiles();
            if (!picked.empty() && ImportFilesToIconLibrary(picked) > 0)
            {
                selectedCustom = customIconLibrary_.empty() ? -1 : 0;
                selectedEmoji = -1;
                activeSource = selectedCustom >= 0 ? 2 : 0;
                form.Refresh();
            }
        });
    auto& customGrid = form.AddIconGrid(
        UiText(L"暂无自定义图标"),
        [this, toGridIcons]()
        {
            return toGridIcons(customIconLibrary_, true);
        },
        [&](size_t)
        {
            selectedEmoji = -1;
            activeSource = 2;
        },
        [&](size_t idx)
        {
            RemoveCustomLibraryIcon(idx);
            if (selectedCustom >= static_cast<int>(customIconLibrary_.size()))
            {
                selectedCustom = -1;
                if (activeSource == 2)
                {
                    activeSource = 0;
                }
            }
        });
    customGrid.acceptDropHighlight = true;
    customGrid.selectedGridIndex = &selectedCustom;
    customGrid.dynamicEmptySubtext = [this]()
    {
        return std::wstring(UiText(
            L"点击上方「添加文件…」或直接将图片、ICO 拖入此处"));
    };
    customGrid.onGridActivate = [&](size_t idx)
    {
        selectedCustom = static_cast<int>(idx);
        selectedEmoji = -1;
        activeSource = 2;
        if (commitSelection())
        {
            confirmed = true;
            closed = true;
        }
    };

    form.canDropFiles = [&]() { return form.CurrentPage() == 1; };
    form.onDropFiles = [&](const std::vector<std::wstring>& dropped)
    {
        if (ImportFilesToIconLibrary(dropped) > 0)
        {
            selectedCustom = customIconLibrary_.empty() ? -1 : 0;
            selectedEmoji = -1;
            activeSource = selectedCustom >= 0 ? 2 : 0;
            form.Refresh();
        }
    };

    constexpr int kBtnUse = 1;
    constexpr int kBtnCancel = 2;
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnUse, UiText(L"使用所选图标"), ui::ButtonRole::Primary);

    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnUse)
        {
            if (commitSelection())
            {
                confirmed = true;
                closed = true;
            }
        }
    };

    ui::Form::Options options;
    options.owner = owner;
    options.instance = instance_;
    options.title = UiText(L"从图标库选择");
    options.width = 560.0f;
    options.height = 500.0f;
    options.navigation = ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        return false;
    }

    const bool hadParentEnabled =
        (parentOwner && IsWindow(parentOwner))
            ? (EnableWindow(parentOwner, FALSE) == FALSE)
            : false;
    RunModal(form.Handle(), closed);
    if (parentOwner && IsWindow(parentOwner))
    {
        EnableWindow(parentOwner, hadParentEnabled ? TRUE : FALSE);
        SetForegroundWindow(parentOwner);
    }
    form.Destroy();
    return confirmed;
}

// ---------------------------------------------------------------------------
// Dialogs (built on ui::Form, see MacUi.h)
// ---------------------------------------------------------------------------

namespace
{

/// The automatically derived gradient partner of a picked plate colour.
COLORREF DerivedColor(COLORREF top)
{
    return RGB(GetRValue(top) * 92 / 100,
               GetGValue(top) * 92 / 100,
               GetBValue(top) * 92 / 100);
}

int Percent(float value)
{
    return static_cast<int>(std::lround(value * 100.0f));
}

std::wstring FormatPercent(int value)
{
    return std::to_wstring(value) + L"%";
}

std::wstring FormatPixels(int value)
{
    return std::to_wstring(value) + L" px";
}

std::wstring FormatMillis(int value)
{
    return std::to_wstring(value) + L" ms";
}

enum : int
{
    kButtonSave = 1,
    kButtonCancel = 2,
    kButtonRestore = 3,
};

} // namespace

HICON App::AppIconHandle()
{
    if (!appIcon_)
    {
        appIcon_ = static_cast<HICON>(LoadImageW(
            instance_, L"IDI_LIGHTDOCK", IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    }
    return appIcon_;
}

IWICBitmapSource* App::AppIconBitmap()
{
    if (!appIconBitmap_ && icons_.Factory())
    {
        HICON icon = static_cast<HICON>(LoadImageW(
            instance_, L"IDI_LIGHTDOCK", IMAGE_ICON, 256, 256, 0));
        if (icon)
        {
            icons_.Factory()->CreateBitmapFromHICON(icon, &appIconBitmap_);
            DestroyIcon(icon);
        }
    }
    return appIconBitmap_.Get();
}

void App::RunModal(HWND window, const bool& closed)
{
    // Keep the dock non-interactive, but continue its frame clock while the
    // dialog owns the nested message loop. This lets the dock glide closed
    // instead of freezing in its hovered state.
    const bool previousModal = modal_;
    modal_ = true;
    mouseActive_ = false;
    WakeAnimation();

    MSG message{};
    auto lastModalFrame = std::chrono::steady_clock::now();
    while (!closed && running_ && IsWindow(window))
    {
        MsgWaitForMultipleObjectsEx(
            0, nullptr, static_cast<DWORD>(frameIntervalMs_),
            QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                running_ = false;
                break;
            }

            // ui::Form handles its own keyboard navigation.
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (!running_)
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(
            std::chrono::duration<double>(now - lastModalFrame).count(),
            0.05);
        lastModalFrame = now;

        // Continue recovering from RDP/display transitions even while a
        // settings or item-editor modal loop is open.
        if (displayResyncPending_
            || now - lastDisplayCheck_ >= std::chrono::seconds(1))
        {
            lastDisplayCheck_ = now;
            CheckDisplayChange();
        }

        if (animating_ || needsRender_)
        {
            needsRender_ = false;
            Tick(dt);
        }
    }

    modal_ = previousModal;
    needsRender_ = true;
}

void App::ApplySettings()
{
    SaveConfiguration();
    RebuildMetrics();
    WakeAnimation();
}

bool App::ShowAlert(const std::wstring& title, const std::wstring& message,
                    const wchar_t* confirm, const wchar_t* cancel)
{
    ui::Form form;
    bool closed = false;
    bool confirmed = false;

    form.AddSection();
    form.AddHeader([this]() { return AppIconBitmap(); },
                   [title]() { return title; }, {}, 44.0f);
    form.AddParagraph(message);
    if (cancel)
    {
        form.AddButton(kButtonCancel, UiText(cancel));
    }
    form.AddButton(kButtonSave, UiText(confirm), ui::ButtonRole::Primary);

    form.onButton = [&](int id)
    {
        confirmed = id == kButtonSave;
        closed = true;
    };
    form.onClose = [&]() { closed = true; };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = L"LightDock";
    options.width = 420.0f;
    options.height = 0.0f;
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        const int answer = MessageBoxW(
            window_.Handle(), message.c_str(), title.c_str(),
            cancel ? (MB_OKCANCEL | MB_ICONQUESTION) : MB_OK);
        return answer == IDOK;
    }

    RunModal(form.Handle(), closed);
    form.Destroy();
    return confirmed;
}

// --- Dock settings ------------------------------------------------------------

void App::LoadSettingsModel(const DockSettings& s)
{
    SettingsEditor& m = settings_;
    m.mode = s.panelMode == PanelMode::Fixed ? 0
        : s.panelMode == PanelMode::Elastic ? 1 : 2;
    m.edge = s.dockEdge == DockEdge::Top ? 1
        : s.dockEdge == DockEdge::Left ? 2
        : s.dockEdge == DockEdge::Right ? 3 : 0;
    m.overallScale = Percent(s.overallScale);
    m.downloadDisplay = s.downloadDisplay;

    m.magnify = static_cast<int>(std::lround(s.magnification * 10.0f));
    m.autoHide = s.autoHide;
    m.autoHideDelay = s.autoHideDelayMs;
    m.autoHideSpeed = s.autoHideAnimationMs;
    m.notifyAttention = s.notifyAttention;
    m.blockBottomTaskbar = s.blockBottomTaskbar;
    m.trayCornerHotzone = s.trayCornerHotzone;

    m.frostedGlass = s.frostedGlass;
    m.backgroundOpacity = Percent(s.backgroundOpacity);
    m.dockCorner = static_cast<int>(std::lround(s.cornerRadius));
    m.gradient = !s.backgroundBottom.empty();
    m.topColor = ColorRefOf(s.backgroundTop, RGB(255, 255, 255));
    m.bottomColor = ColorRefOf(s.backgroundBottom, RGB(255, 255, 255));

    m.plateCorner = static_cast<int>(std::lround(s.backdrop.cornerRadius));
    m.plateScale = Percent(s.backdrop.iconScale);
    m.plateOpacity = Percent(s.backdrop.opacity);
    m.strokeWidth = static_cast<int>(std::lround(s.backdrop.strokeWidth * 10.0f));
    m.strokeOpacity = Percent(s.backdrop.strokeOpacity);

    m.tooltipOpacity = Percent(s.tooltipOpacity);
    m.tooltipFade = static_cast<int>(std::lround(s.tooltipFadeSeconds * 1000.0f));
    m.tooltipScale = Percent(s.tooltipScale);
    m.tooltipCorner = static_cast<int>(std::lround(s.tooltipCornerRadius));
}

void App::PreviewSettings()
{
    const SettingsEditor& m = settings_;
    DockSettings& s = config_.settings;

    s.panelMode = m.mode == 1 ? PanelMode::Elastic
        : m.mode == 2 ? PanelMode::Static : PanelMode::Fixed;
    s.dockEdge = m.edge == 1 ? DockEdge::Top
        : m.edge == 2 ? DockEdge::Left
        : m.edge == 3 ? DockEdge::Right : DockEdge::Bottom;

    // Keep the legacy base icon size fixed. Overall size is the only
    // dock-wide sizing control exposed to users.
    s.iconSize = 50;

    s.overallScale = static_cast<float>(m.overallScale) / 100.0f;
    s.downloadDisplay = m.downloadDisplay;
    s.autoHide = m.autoHide;
    s.autoHideDelayMs = m.autoHideDelay;
    s.autoHideAnimationMs = m.autoHideSpeed;
    s.notifyAttention = m.notifyAttention;
    s.blockBottomTaskbar = m.blockBottomTaskbar;
    s.trayCornerHotzone = m.trayCornerHotzone;
    if (!s.notifyAttention)
    {
        for (auto& item : items_)
        {
            item->hasAttention = false;
            item->attentionBounceActive = false;
            item->attentionBounceElapsed = 0.0;
        }
    }
    s.magnification = static_cast<float>(m.magnify) / 10.0f;
    s.cornerRadius = static_cast<float>(m.dockCorner);
    s.tooltipScale = static_cast<float>(m.tooltipScale) / 100.0f;
    s.tooltipCornerRadius = static_cast<float>(m.tooltipCorner);

    IconBackdrop& backdrop = s.backdrop;
    backdrop.cornerRadius = static_cast<float>(m.plateCorner);
    backdrop.iconScale = static_cast<float>(m.plateScale) / 100.0f;
    backdrop.opacity = static_cast<float>(m.plateOpacity) / 100.0f;
    backdrop.strokeWidth = static_cast<float>(m.strokeWidth) / 10.0f;
    backdrop.strokeOpacity = static_cast<float>(m.strokeOpacity) / 100.0f;

    // The first colour is the solid panel colour even when the gradient
    // switch is off. Only the second stop is cleared in solid mode.
    s.backgroundTop = HexOf(m.topColor);
    s.backgroundBottom = m.gradient ? HexOf(m.bottomColor) : std::wstring();
    s.frostedGlass = m.frostedGlass;
    s.backgroundOpacity = static_cast<float>(m.backgroundOpacity) / 100.0f;
    s.tooltipOpacity = static_cast<float>(m.tooltipOpacity) / 100.0f;
    s.tooltipFadeSeconds = static_cast<float>(m.tooltipFade) / 1000.0f;

    UpdateBottomTaskbarBlocking();
    RebuildMetrics();
    CheckFullscreen();

    // The settings window runs its own modal loop; paint synchronously so
    // every change shows up on the dock immediately.
    Render();
    WakeAnimation();
}

void App::ShowSearchSettings()
{
    SearchOptions draft = config_.search;
    bool saved = false, closed = false;
    ui::Form form;
    form.AddPage(UiText(L"搜索结果"));
    form.AddSection(UiText(L"网页搜索"),
        UiText(L"开启联网建议后，输入停顿时会将关键词发送给所选引擎。关闭后仅在打开网页搜索时发送。"));
    form.AddChoice(UiText(L"搜索引擎"), &draft.engine, {L"Google", L"Bing", UiText(L"百度")});
    form.AddSwitch(UiText(L"网页搜索"), &draft.web);
    form.AddSwitch(UiText(L"联网建议"), &draft.suggestions);
    form.AddSection(UiText(L"本机结果"));
    form.AddSwitch(UiText(L"应用"), &draft.apps);
    for (size_t i = 0; i < kFileKinds; ++i)
        form.AddSwitch(UiText(GroupTitle(static_cast<FileKind>(i))), &draft.types[i]);

    const int privacy = form.AddPage(UiText(L"搜索隐私"));
    const auto add = [&](const std::wstring& path) {
        const auto dir = SearchDirectory(path);
        if (dir.empty() || !IsDirectoryPath(dir)) return;
        if (std::none_of(draft.excluded.begin(), draft.excluded.end(),
            [&](const auto& item) { return EqualsIgnoreCase(dir, item); }))
            draft.excluded.insert(draft.excluded.begin(), dir);
    };
    form.AddSection(UiText(L"排除位置"),
        UiText(L"拖入文件夹或磁盘即可排除整个目录。保存后在后台更新索引，移除条目可恢复搜索。"));
    form.AddAction(UiText(L"文件夹或磁盘"), UiText(L"添加…"), [&] {
        const auto picked = PickFolder(UiText(L"选择文件夹或磁盘"));
        if (!picked.empty()) { add(picked); form.Refresh(); }
    });
    form.canDropFiles = [&] { return form.CurrentPage() == privacy; };
    form.onDropFiles = [&](const std::vector<std::wstring>& paths) {
        if (form.CurrentPage() != privacy) return;
        for (const auto& path : paths) add(path);
        form.Refresh();
    };
    form.AddSection({}, UiText(L"隐藏项目、系统属性项目及其他用户目录始终跳过。排除位置仅影响本机文件搜索。"));
    form.AddItemList(UiText(L"拖入文件夹或磁盘"), [&] {
        std::vector<ui::Form::ListItem> rows;
        for (const auto& path : draft.excluded)
        {
            ui::Form::ListItem row;
            row.title = path.size() == 3 ? path : GetFileName(path);
            row.subtitle = path.size() == 3 ? UiText(L"整个磁盘") : path;
            rows.push_back(std::move(row));
        }
        return rows;
    }, [&](size_t i) {
        if (i < draft.excluded.size()) draft.excluded.erase(draft.excluded.begin() + i);
    });
    form.AddButton(kButtonRestore, UiText(L"恢复默认值"), ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);
    form.onClose = [&] { closed = true; };
    form.onButton = [&](int id) {
        if (id == kButtonRestore)
        {
            if (form.CurrentPage() == privacy) draft.excluded = SystemExclusions();
            else
            {
                auto keep = std::move(draft.excluded);
                draft = SearchOptions{};
                draft.excluded = std::move(keep);
            }
            form.Refresh();
            return;
        }
        saved = id == kButtonSave;
        closed = true;
    };
    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"聚焦搜索");
    options.width = 560;
    options.height = 680;
    options.navigation = ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();
    if (!form.Create(options)) return;
    RunModal(form.Handle(), closed);
    form.Destroy();
    if (saved)
    {
        config_.search = std::move(draft);
        SaveConfiguration();
        launcher_.ConfigureSearch(config_.search);
    }
}

void App::ShowDownloadsSettings()
{
    int draftDisplay = config_.settings.downloadDisplay;
    std::vector<std::wstring> draftFolders = config_.settings.downloadFolders;
    if (draftFolders.empty() && !DownloadsPath().empty())
    {
        draftFolders.push_back(DownloadsPath());
    }

    bool saved = false;
    bool closed = false;
    ui::Form form;
    form.AddPage(UiText(L"下载图标"));
    form.AddSection(UiText(L"图标样式"));
    form.AddChoice(UiText(L"显示方式"), &draftDisplay,
                   {UiText(L"系统图标"), UiText(L"最新文件"), UiText(L"文件堆栈")});

    const auto addFolder = [&](const std::wstring& rawPath)
    {
        const std::wstring path = NormalizeFolderPath(rawPath);
        if (path.empty() || !IsDirectoryPath(path))
        {
            return;
        }
        if (std::none_of(draftFolders.begin(), draftFolders.end(),
                         [&](const std::wstring& existing)
                         {
                             return EqualsIgnoreCase(existing, path);
                         }))
        {
            draftFolders.push_back(path);
        }
    };

    form.AddSection(UiText(L"监控文件夹"),
                    UiText(L"拖入文件夹或点击“添加…”即可加入下载来源；至少保留一个文件夹。"));
    form.AddAction(UiText(L"下载文件夹"), UiText(L"添加…"), [&]()
    {
        const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
        if (!picked.empty())
        {
            addFolder(picked);
            form.Refresh();
        }
    });
    form.canDropFiles = []() { return true; };
    form.onDropFiles = [&](const std::vector<std::wstring>& paths)
    {
        for (const std::wstring& path : paths)
        {
            addFolder(path);
        }
        form.Refresh();
    };
    form.AddItemList(UiText(L"拖入文件夹或点击“添加…”"), [&]()
    {
        std::vector<ui::Form::ListItem> rows;
        for (const std::wstring& path : draftFolders)
        {
            ui::Form::ListItem row;
            const std::wstring name = GetFileName(path);
            row.title = name.empty() ? path : name;
            row.subtitle = path;
            rows.push_back(std::move(row));
        }
        return rows;
    }, [&](size_t i)
    {
        if (draftFolders.size() > 1 && i < draftFolders.size())
        {
            draftFolders.erase(draftFolders.begin() + i);
            form.Refresh();
        }
    });

    form.AddButton(kButtonRestore, UiText(L"恢复默认值"), ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);
    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kButtonRestore)
        {
            draftDisplay = 2;
            draftFolders.clear();
            if (!DownloadsPath().empty())
            {
                draftFolders.push_back(DownloadsPath());
            }
            form.Refresh();
            return;
        }
        saved = id == kButtonSave;
        closed = true;
    };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"下载图标设置");
    options.width = 520.0f;
    options.height = 520.0f;
    options.navigation = ui::Navigation::None;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();
    if (!form.Create(options))
    {
        return;
    }
    RunModal(form.Handle(), closed);
    form.Destroy();
    if (saved)
    {
        config_.settings.downloadDisplay = draftDisplay;
        if (!draftFolders.empty())
        {
            config_.settings.downloadFolders = std::move(draftFolders);
        }
        previewFolders_.clear();
        RefreshDownloadStack();
        SaveConfiguration();
        Render();
    }
}

bool App::ShowSettings(int initialPage)
{
    EnsureEmojiLibraryLoaded();
    ReloadCustomIconLibrary();

    settings_ = SettingsEditor{};
    settings_.original = config_.settings;
    LoadSettingsModel(config_.settings);

    settings_.form = std::make_unique<ui::Form>();
    ui::Form& form = *settings_.form;
    SettingsEditor& m = settings_;

    // --- General ---------------------------------------------------------
    form.AddPage(UiText(L"通用"), 0xE713, D2D1::ColorF(0x8E8E93));
    form.AddSection(L"Dock");
    form.AddChoice(UiText(L"停靠位置"), &m.edge,
                   {UiText(L"底部"), UiText(L"顶部"),
                    UiText(L"左侧（竖排）"), UiText(L"右侧（竖排）")});
    form.AddChoice(UiText(L"背景栏模式"), &m.mode,
                   {UiText(L"固定宽度（进入时展开）"),
                    UiText(L"弹性跟随图标"),
                    UiText(L"无动画（名称气泡正常）")});
    form.AddSlider(UiText(L"整体大小"), &m.overallScale, 50, 150, FormatPercent);
    form.AddChoice(UiText(L"下载图标"), &m.downloadDisplay,
                   {UiText(L"系统图标"), UiText(L"最新文件"), UiText(L"文件堆栈")});

    form.AddSlider(UiText(L"放大倍率"), &m.magnify, 10, 25, [](int value)
    {
        wchar_t text[16];
        swprintf(text, 16, L"%.1f×", static_cast<double>(value) / 10.0);
        return std::wstring(text);
    });
    form.AddSwitch(UiText(L"消息提醒"), &m.notifyAttention,
                   UiText(L"有新消息时图标弹跳 2 下并显示未读红点"));
    form.AddSwitch(UiText(L"阻止底部任务栏浮现"), &m.blockBottomTaskbar,
                   UiText(L"隐藏当前屏幕底部的 Windows 任务栏，退出后自动恢复"));
    form.AddSwitch(UiText(L"右下角呼出托盘"), &m.trayCornerHotzone,
                   UiText(L"阻止底部任务栏时，鼠标移至屏幕右下角自动临时显示托盘"))
        .enabled = [this]() { return settings_.blockBottomTaskbar; };

    form.AddSection(UiText(L"自动隐藏"));
    form.AddSwitch(UiText(L"自动隐藏/覆盖模式"), &m.autoHide,
                   UiText(L"不占用停靠边的屏幕空间"));
    form.AddSlider(UiText(L"收回延迟"), &m.autoHideDelay, 0, 5000,
                   FormatMillis, 50);
    form.AddSlider(UiText(L"动画时长"), &m.autoHideSpeed, 0, 1000,
                   FormatMillis, 10);

    // --- Dock background ---------------------------------------------------
    form.AddPage(UiText(L"背景栏"), 0xE790, D2D1::ColorF(0x0A84FF));
    form.AddSection(UiText(L"外观"));
    form.AddSwitch(UiText(L"毛玻璃"), &m.frostedGlass);
    form.AddSlider(UiText(L"不透明度"), &m.backgroundOpacity, 10, 100,
                   FormatPercent);
    form.AddSlider(UiText(L"圆角"), &m.dockCorner, 0, 48, FormatPixels);

    form.AddSection(UiText(L"颜色"),
                    UiText(L"关闭渐变时，背景栏使用单一颜色。"));
    form.AddColor(UiText(L"背景颜色"), &m.topColor,
                  [this]() { return HexOf(settings_.topColor); });
    form.AddSwitch(UiText(L"渐变"), &m.gradient);
    form.AddColor(UiText(L"渐变底部颜色"), &m.bottomColor, [this]()
    {
        return settings_.gradient ? HexOf(settings_.bottomColor)
                                  : std::wstring(UiText(L"渐变关闭"));
    }).enabled = [this]() { return settings_.gradient; };

    // --- Icons -------------------------------------------------------------
    form.AddPage(UiText(L"图标"), 0xE71D, D2D1::ColorF(0xAF52DE));
    form.AddSection(UiText(L"底板"),
        UiText(L"这些是全部图标的默认值；可在图标右键菜单的“图标配置…”中单独调整。"));
    form.AddSlider(UiText(L"圆角半径"), &m.plateCorner, 0, 28, FormatPixels);
    form.AddSlider(UiText(L"图标比例"), &m.plateScale, 50, 150, FormatPercent);
    form.AddSlider(UiText(L"不透明度"), &m.plateOpacity, 0, 100, FormatPercent);

    form.AddSection(UiText(L"内描边"));
    form.AddSlider(UiText(L"粗细"), &m.strokeWidth, 0, 40, [](int value)
    {
        wchar_t text[16];
        swprintf(text, 16, L"%.1f px", static_cast<double>(value) / 10.0);
        return std::wstring(text);
    });
    form.AddSlider(UiText(L"不透明度"), &m.strokeOpacity, 0, 100, FormatPercent);

    // --- Icon Library ------------------------------------------------------
    form.AddPage(UiText(L"图标库"), 0xE8B9, D2D1::ColorF(0xFF9500));
    form.AddSection(
        UiText(L"自定义图标"),
        UiText(L"支持 PNG、ICO、JPG、BMP、WebP，可直接拖入添加；悬停图标右上角可删除。"));
    auto& libAddAction = form.AddAction(
        UiText(L"添加图片 / ICO"), UiText(L"添加文件…"),
        [this]()
        {
            const auto picked = PickIconLibraryFiles();
            if (!picked.empty() && ImportFilesToIconLibrary(picked) > 0
                && settings_.form)
            {
                settings_.form->Refresh();
            }
        });
    libAddAction.secondaryButtonText = UiText(L"打开图标库");
    libAddAction.onSecondaryButton = []()
    {
        const std::wstring dir = GetIconLibraryDir();
        EnsureDirectoryExists(dir);
        ShellExecuteW(nullptr, L"open", dir.c_str(),
                      nullptr, nullptr, SW_SHOWNORMAL);
    };
    auto toLibGrid = [](const std::vector<LibraryIconEntry>& entries,
                        bool removable)
    {
        std::vector<ui::Form::GridIcon> items;
        items.reserve(entries.size());
        for (const LibraryIconEntry& e : entries)
        {
            ui::Form::GridIcon item;
            item.label = e.label;
            if (e.icon)
            {
                e.icon->AddRef();
                item.icon.Reset(e.icon.Get());
            }
            item.removable = removable;
            items.push_back(std::move(item));
        }
        return items;
    };

    auto& customLibGrid = form.AddIconGrid(
        UiText(L"暂无自定义图标"),
        [this, toLibGrid]()
        {
            return toLibGrid(customIconLibrary_, true);
        },
        {},
        [this](size_t idx)
        {
            RemoveCustomLibraryIcon(idx);
        });
    customLibGrid.acceptDropHighlight = true;
    customLibGrid.dynamicEmptySubtext = [this]()
    {
        return std::wstring(UiText(
            L"点击上方「添加文件…」或直接将图片、ICO 拖入此处"));
    };

    form.AddSection(
        UiText(L"内置 Emoji 图标"),
        UiText(L"在任意应用、内置图标或合集条目的图标设置中，均可从图标库直接选用。"));
    form.AddIconGrid(
        UiText(L"暂无 Emoji 图标"),
        [this, toLibGrid]()
        {
            return toLibGrid(emojiLibrary_, false);
        });

    form.canDropFiles = [this]()
    {
        return settings_.form
            && settings_.form->CurrentPage() == kSettingsIconLibraryPage;
    };
    form.onDropFiles = [this](const std::vector<std::wstring>& dropped)
    {
        if (ImportFilesToIconLibrary(dropped) > 0 && settings_.form)
        {
            settings_.form->Refresh();
        }
    };

    // --- Tooltips ----------------------------------------------------------
    form.AddPage(UiText(L"名称气泡"), 0xE8BD, D2D1::ColorF(0x34C759));
    form.AddSection(UiText(L"外观"), UiText(L"运行应用预览沿用这些设置"));
    form.AddSlider(UiText(L"不透明度"), &m.tooltipOpacity, 10, 100,
                   FormatPercent);
    form.AddSlider(UiText(L"比例"), &m.tooltipScale, 50, 188, FormatPercent);
    form.AddSlider(UiText(L"圆角"), &m.tooltipCorner, 0, 40, FormatPixels);
    form.AddSlider(UiText(L"淡入淡出时长"), &m.tooltipFade, 50, 1000,
                   FormatMillis, 10);

    // --- About -------------------------------------------------------------
    form.AddPage(UiText(L"关于"), 0xE946, D2D1::ColorF(0x8E8E93));
    form.AddSection();
    form.AddHeader([this]() { return AppIconBitmap(); },
                   []() { return std::wstring(L"LightDock"); },
                   [this]() { return std::wstring(
                       UiText(L"轻量、可自定义的 Windows 桌面停靠栏")); },
                   64.0f);
    form.AddSection();
    form.AddInfo(UiText(L"作者"),
                 []() { return std::wstring(L"TerryXu & ChatGPT"); });
    form.AddInfo(UiText(L"联系邮箱"),
                 []() { return std::wstring(L"851858419@.com"); });
    form.AddSection();
    form.AddParagraph(UiText(
        L"LightDock 让常用应用触手可及。停靠栏可以放在屏幕的上、下、左、右侧，"
        L"支持自动隐藏、展开动画和图标悬停放大；图标大小、间距、背景渐变、"
        L"圆角和透明度都可以按你的喜好调整。"));

    // --- Footer --------------------------------------------------------------
    form.AddButton(kButtonRestore, UiText(L"恢复默认值"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);

    auto restore = [this]()
    {
        config_.settings = settings_.original;
        UpdateBottomTaskbarBlocking();
        RebuildMetrics();
        Render();
        WakeAnimation();
    };

    form.onChange = [this](ui::Form::Control&) { PreviewSettings(); };
    form.onClose = [this, restore]()
    {
        if (!settings_.saved)
        {
            restore();
        }
        settings_.closed = true;
    };
    form.onButton = [this, restore](int id)
    {
        switch (id)
        {
        case kButtonSave:
            PreviewSettings();
            settings_.saved = true;
            settings_.closed = true;
            break;

        case kButtonCancel:
            restore();
            settings_.closed = true;
            break;

        case kButtonRestore:
        {
            // Defaults for everything except language and display.
            DockSettings defaults;
            LoadSettingsModel(defaults);
            settings_.topColor = RGB(255, 255, 255);
            settings_.bottomColor = RGB(235, 235, 235);
            settings_.form->Refresh();
            PreviewSettings();
            break;
        }

        default:
            break;
        }
    };

    form.SelectPage(initialPage);

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"Dock 设置");
    options.width = 720.0f;
    options.height = 500.0f;
    options.navigation = ui::Navigation::Sidebar;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        settings_.form.reset();
        return false;
    }

    settingsWindowOpen_ = true;
    autoHideHidePending_ = false;
    if (!fullscreenActive_)
    {
        SetFullscreenVisibilityTarget(1.0f);
    }
    WakeAnimation();

    RunModal(form.Handle(), settings_.closed);

    if (!settings_.saved)
    {
        restore();
    }

    settingsWindowOpen_ = false;
    autoHideHidePending_ = false;
    WakeAnimation();

    settings_.form->Destroy();
    settings_.form.reset();
    return settings_.saved;
}

// --- Icon editor ----------------------------------------------------------------

void App::PreviewPlate()
{
    if (!editor_.item)
    {
        return;
    }

    ItemEditor& m = editor_;
    if (!m.customBottom)
    {
        m.bottomColor = DerivedColor(m.topColor);
    }

    if (m.item->kind == DockItemKind::ClockWidget)
    {
        config_.settings.clockAnalog = (m.clockStyle == 1);
        if (config_.settings.clockWide != (m.clockStyle == 2))
        {
            config_.settings.clockWide = m.clockStyle == 2;
            UpdateSurfaceAndGeometry();
        }
        config_.settings.digitalClockColors = m.digitalClockColors;
    }

    PlateStyle& plate = m.item->plate;
    plate.enabled = m.plateEnabled;
    plate.iconScale = static_cast<float>(m.iconScale) / 100.0f;
    plate.opacity = m.customOpacity
        ? static_cast<float>(m.opacity) / 100.0f : -1.0f;
    plate.customBottom = m.customBottom;
    plate.gradientStyle = m.gradientStyle;
    plate.top = HexOf(m.topColor);
    plate.bottom = HexOf(m.bottomColor);
    plate.strokeColor = m.customStroke ? HexOf(m.strokeColor) : std::wstring();
    plate.strokeOpacity = m.customStrokeOpacity
        ? static_cast<float>(m.strokeOpacity) / 100.0f : -1.0f;
    if (m.item->kind == DockItemKind::Collection)
    {
        if (!plate.customBottom)
            plate.bottom.clear();
        auto& colors = m.item->collectionColors;
        colors.placeholder = HexOf(m.placeholderColor);
        colors.placeholderOpacity = m.placeholderOpacity / 100.0f;
        colors.menu = m.customMenuColor ? HexOf(m.menuColor) : std::wstring{};
        colors.menuOpacity = m.menuOpacity / 100.0f;
    }

    Render();
}

bool App::EditItem(size_t index, int initialPage)
{
    if (index >= items_.size() || !window_.Handle())
    {
        return false;
    }

    editor_ = ItemEditor{};
    ItemEditor& m = editor_;
    m.item = items_[index].get();
    DockItem& item = *m.item;

    const bool isBuiltIn = IsBuiltInDockKind(item.kind);
    const bool isCollection = item.kind == DockItemKind::Collection;
    const bool isClock = item.kind == DockItemKind::ClockWidget;
    const bool allowCustomIconFile = item.kind == DockItemKind::StartButton
        || item.kind == DockItemKind::SearchButton
        || item.kind == DockItemKind::SystemTray
        || item.kind == DockItemKind::SystemSettings;

    // Snapshot for the live preview rollback on cancel.
    m.originalPlate = item.plate;
    m.originalIconSource = item.iconSource;
    m.originalClockAnalog = config_.settings.clockAnalog;
    m.originalClockWide = config_.settings.clockWide;
    m.originalDigitalClockColors = config_.settings.digitalClockColors;

    m.name = item.name;
    m.path = item.targetPath;
    m.arguments = item.arguments;
    m.iconLabel = isBuiltIn
        ? (item.iconFile.empty() ? std::wstring(UiText(L"使用默认图标"))
                                 : item.iconFile)
        : item.iconFile;
    m.clockStyle = m.originalClockAnalog ? 1 : (m.originalClockWide ? 2 : 0);
    m.digitalClockColors = m.originalDigitalClockColors;

    const PlateStyle& own = item.plate;
    const IconBackdrop& global = config_.settings.backdrop;
    m.plateEnabled = isClock ? true : own.enabled;
    m.iconScale = Percent(own.iconScale > 0.0f
        ? own.iconScale
        : ((isClock || isCollection) ? 1.0f : global.iconScale));
    m.customOpacity = own.opacity >= 0.0f;
    m.opacity = Percent(own.opacity >= 0.0f ? own.opacity : global.opacity);
    m.topColor = ColorRefOf(own.top, RGB(59, 66, 82));
    m.customBottom = own.customBottom;
    m.gradientStyle = own.gradientStyle;
    m.bottomColor = own.customBottom
        ? ColorRefOf(own.bottom, DerivedColor(m.topColor))
        : DerivedColor(m.topColor);
    m.customStroke = !own.strokeColor.empty();
    m.strokeColor = ColorRefOf(own.strokeColor, RGB(255, 255, 255));
    m.customStrokeOpacity = own.strokeOpacity >= 0.0f;
    m.strokeOpacity = Percent(own.strokeOpacity >= 0.0f ? own.strokeOpacity
                                                        : global.strokeOpacity);
    if (isCollection)
    {
        m.originalColors = item.collectionColors;
        m.customOpacity = m.customStroke = m.customStrokeOpacity = true;
        if (!own.enabled)
            m.opacity = m.strokeOpacity = 0;
        m.plateEnabled = true;
        m.placeholderColor = ColorRefOf(item.collectionColors.placeholder, RGB(255, 255, 255));
        m.placeholderOpacity = Percent(item.collectionColors.placeholderOpacity);
        m.customMenuColor = !item.collectionColors.menu.empty();
        m.menuColor = ColorRefOf(item.collectionColors.menu, m.topColor);
        m.menuOpacity = Percent(item.collectionColors.menuOpacity);
    }

    m.form = std::make_unique<ui::Form>();
    ui::Form& form = *m.form;

    ui::Form::Control* nameControl = nullptr;
    ui::Form::Control* pathControl = nullptr;
    ui::Form::Control* iconControl = nullptr;

    auto addIconPicker = [&](ui::Form& targetForm)
    {
        iconControl = &targetForm.AddEdit(UiText(L"图标文件"), &m.iconLabel,
            UiText(L"浏览…"),
            [this, &iconControl]()
            {
                const COMDLG_FILTERSPEC filters[] =
                {
                    {L"图片或程序 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif; *.exe; *.lnk)",
                     L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.exe;*.lnk"},
                    {L"图片或 ICO (*.png; *.ico; *.jpg; *.bmp)",
                     L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
                    {L"所有文件 (*.*)", L"*.*"},
                };
                const std::wstring path = PickFile(UiText(L"选择图标"), filters,
                                                   ARRAYSIZE(filters));
                if (path.empty())
                {
                    return;
                }

                ComPtr<IWICBitmap> icon;
                const std::wstring ext = GetFileExtension(path);
                if (EqualsIgnoreCase(ext, L".png")
                    || EqualsIgnoreCase(ext, L".ico")
                    || EqualsIgnoreCase(ext, L".jpg")
                    || EqualsIgnoreCase(ext, L".jpeg")
                    || EqualsIgnoreCase(ext, L".bmp")
                    || EqualsIgnoreCase(ext, L".webp")
                    || EqualsIgnoreCase(ext, L".gif"))
                {
                    icon = icons_.LoadImageFile(path, 256);
                }
                if (!icon)
                {
                    icon = icons_.Inspect(path, 256).icon;
                }

                if (icon)
                {
                    editor_.pendingIcon = icon;
                    editor_.pendingIconPath = path;
                    editor_.resetDefaultIcon = false;
                    editor_.form->SetText(*iconControl, GetFileName(path));
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    Render();
                }
            });
        iconControl->readOnly = true;
        iconControl->secondaryButtonText = UiText(L"从图标库选择");
        iconControl->onSecondaryButton = [this, &iconControl]()
        {
            ComPtr<IWICBitmap> chosen;
            std::wstring label;
            if (ShowIconLibraryPicker(editor_.form->Handle(), chosen, label)
                && chosen)
            {
                editor_.pendingIcon = chosen;
                editor_.pendingIconPath.clear();
                editor_.resetDefaultIcon = false;
                editor_.form->SetText(
                    *iconControl,
                    std::wstring(UiText(L"图标库：")) + label);
                editor_.item->iconSource = editor_.pendingIcon;
                editor_.item->icon.Reset();
                Render();
            }
        };
    };

    struct DraftColEntry
    {
        CollectionEntry entry;
        ComPtr<IWICBitmap> icon;
        bool iconDirty = false;
    };
    int colMode = item.collectionIsFolder ? 1 : 0;
    ui::Form::Control* colTypeChoice = nullptr;
    std::vector<DraftColEntry> draftColEntries;
    std::vector<DraftColEntry> folderPreviewColEntries;

    auto cleanColSubtitle = [](const std::wstring& filePath) -> std::wstring
    {
        std::wstring parent = GetParentDirectory(filePath);
        while (parent.size() > 3
               && (parent.back() == L'\\' || parent.back() == L'/'))
        {
            parent.pop_back();
        }
        return parent;
    };

    auto loadColFolderPreview = [&](const std::wstring& dir)
    {
        folderPreviewColEntries.clear();
        if (!IsDirectoryPath(dir))
        {
            return;
        }
        std::vector<CollectionEntry> scanned =
            EnumerateFolderCollectionEntries(dir);
        const size_t limit = (std::min)(
            scanned.size(), static_cast<size_t>(30));
        folderPreviewColEntries.reserve(limit);
        for (size_t i = 0; i < limit; ++i)
        {
            DraftColEntry d;
            d.entry = std::move(scanned[i]);
            d.icon = icons_.Inspect(d.entry.path, 48).icon;
            folderPreviewColEntries.push_back(std::move(d));
        }
    };

    auto addDraftColPaths = [&](const std::vector<std::wstring>& paths)
    {
        for (const std::wstring& rawPath : paths)
        {
            if (rawPath.empty())
            {
                continue;
            }
            const bool isDir = IsDirectoryPath(rawPath);
            const std::wstring normalized = isDir
                ? NormalizeFolderPath(rawPath) : rawPath;

            const bool duplicate = std::any_of(
                draftColEntries.begin(), draftColEntries.end(),
                [&](const DraftColEntry& existing)
                {
                    return EqualsIgnoreCase(existing.entry.path, normalized);
                });
            if (duplicate)
            {
                continue;
            }

            DraftColEntry draft;
            draft.entry.path = normalized;
            if (isDir)
            {
                draft.entry.resolvedPath = normalized;
                draft.entry.name = GetFileName(normalized);
                if (draft.entry.name.empty())
                {
                    draft.entry.name = GetShellDisplayName(normalized);
                }
                if (draft.entry.name.empty())
                {
                    draft.entry.name = normalized;
                }
                draft.icon = icons_.Inspect(normalized, 128).icon;
            }
            else
            {
                AppInfo info = icons_.Inspect(normalized, 128);
                draft.entry.resolvedPath = info.resolvedPath.empty()
                    ? normalized : info.resolvedPath;
                draft.entry.arguments = GetFileExtension(normalized) == L".lnk"
                    ? std::wstring() : info.arguments;
                draft.entry.name = info.name;
                if (draft.entry.name.empty())
                {
                    draft.entry.name = FriendlyCollectionItemName(
                        GetFileName(normalized), false);
                }
                draft.icon = std::move(info.icon);
            }
            draftColEntries.push_back(std::move(draft));
        }
    };

    if (isCollection)
    {
        if (item.collectionIsFolder)
        {
            loadColFolderPreview(item.targetPath);
        }
        else
        {
            const std::wstring cacheDir = GetIconCacheDir();
            draftColEntries.reserve(item.collectionEntries.size());
            for (const CollectionEntry& sub : item.collectionEntries)
            {
                DraftColEntry d;
                d.entry = sub;
                if (!sub.iconFile.empty())
                {
                    d.icon = icons_.LoadFromCache(cacheDir + L"\\" + sub.iconFile);
                }
                if (!d.icon && !sub.path.empty())
                {
                    d.icon = icons_.Inspect(sub.path, 128).icon;
                }
                draftColEntries.push_back(std::move(d));
            }
        }
    }

    if (isCollection)
    {
        // --- Collection page -------------------------------------------------
        form.AddPage(UiText(L"合集"));
        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [this]() { return editor_.name; },
            [this, &colMode, &draftColEntries]()
            {
                return colMode == 1
                    ? (editor_.path.empty()
                        ? std::wstring(UiText(L"文件夹合集（未选择目录）"))
                        : editor_.path)
                    : (std::wstring(UiText(L"自定义合集 · "))
                       + std::to_wstring(draftColEntries.size())
                       + UiText(L" 项"));
            },
            52.0f);

        form.AddSection(UiText(L"合集设置"));
        ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &m.name);
        nameControl = &nameField;

        colTypeChoice = &form.AddChoice(
            UiText(L"合集类型"), &colMode,
            {
                UiText(L"自定义合集（多来源手动添加）"),
                UiText(L"监控文件夹（自动同步目录变化）"),
            });

        pathControl = &form.AddEdit(
            UiText(L"监控文件夹"), &m.path, UiText(L"浏览…"),
            [this, &pathControl, &nameControl, &loadColFolderPreview]()
            {
                const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
                if (picked.empty())
                {
                    return;
                }
                const std::wstring norm = NormalizeFolderPath(picked);
                editor_.form->SetText(*pathControl, norm);
                if (editor_.name.empty())
                {
                    const std::wstring leaf = GetFileName(norm);
                    if (!leaf.empty())
                    {
                        editor_.form->SetText(*nameControl, leaf);
                    }
                }
                loadColFolderPreview(norm);
                editor_.form->Refresh();
            });
        pathControl->enabled = [&colMode]() { return colMode == 1; };

        form.AddSection(
            UiText(L"添加条目"),
            UiText(L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”"));
        form.AddAction(
            UiText(L"添加文件"), UiText(L"添加文件…"),
            [this, &addDraftColPaths]()
            {
                const std::vector<std::wstring> files = PickCollectionFiles();
                if (!files.empty())
                {
                    addDraftColPaths(files);
                    editor_.form->Refresh();
                }
            }).enabled = [&colMode]() { return colMode == 0; };

        form.AddSection(UiText(L"合集内容"));
        ui::Form::Control& listCtrl = form.AddItemList(
            UiText(L"暂无条目：可拖入文件到这里"),
            [&]()
            {
                std::vector<ui::Form::ListItem> out;
                const std::vector<DraftColEntry>& src =
                    (colMode == 1) ? folderPreviewColEntries : draftColEntries;
                out.reserve(src.size());
                for (const DraftColEntry& d : src)
                {
                    ui::Form::ListItem li;
                    li.title = d.entry.name;
                    li.subtitle = cleanColSubtitle(d.entry.path);
                    li.icon = AsBitmapSource(d.icon.Get());
                    out.push_back(std::move(li));
                }
                return out;
            },
            [&](size_t idx)
            {
                if (colMode == 0 && idx < draftColEntries.size())
                {
                    draftColEntries.erase(
                        draftColEntries.begin()
                        + static_cast<ptrdiff_t>(idx));
                }
            });
        listCtrl.dynamicEmptyText = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"暂无目录：可选择或拖入文件夹到这里"))
                : std::wstring(UiText(L"暂无条目：可拖入文件到这里"));
        };
        listCtrl.dynamicEmptySubtext = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"此模式自动监控整个文件夹内容并实时同步，不是批量导入"))
                : std::wstring(UiText(L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」"));
        };
        listCtrl.dynamicDropFooter = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"拖入其他文件夹可切换监控目录"))
                : std::wstring(UiText(L"可继续拖入文件到这里添加"));
        };
        listCtrl.listEditable = [&colMode]() { return colMode == 0; };
        listCtrl.editButtonText = UiText(L"编辑");
        listCtrl.onListReorder = [&colMode, &draftColEntries](size_t from, size_t to)
        {
            if (colMode != 0 || from >= draftColEntries.size()
                || to >= draftColEntries.size() || from == to)
            {
                return;
            }
            if (from < to)
            {
                std::rotate(draftColEntries.begin() + static_cast<ptrdiff_t>(from),
                            draftColEntries.begin() + static_cast<ptrdiff_t>(from + 1),
                            draftColEntries.begin() + static_cast<ptrdiff_t>(to + 1));
            }
            else
            {
                std::rotate(draftColEntries.begin() + static_cast<ptrdiff_t>(to),
                            draftColEntries.begin() + static_cast<ptrdiff_t>(from),
                            draftColEntries.begin() + static_cast<ptrdiff_t>(from + 1));
            }
        };
        listCtrl.onListEdit = [this, &colMode, &draftColEntries](size_t idx)
        {
            if (colMode == 0 && idx < draftColEntries.size())
            {
                ShowEditCollectionEntryDialog(
                    editor_.form->Handle(),
                    draftColEntries[idx].entry,
                    draftColEntries[idx].icon,
                    draftColEntries[idx].iconDirty);
            }
        };

        form.onDropFiles = [&, pathControl](const std::vector<std::wstring>& dropped)
        {
            if (colMode == 1)
            {
                for (const std::wstring& raw : dropped)
                {
                    std::wstring dir;
                    if (IsDirectoryPath(raw))
                    {
                        dir = NormalizeFolderPath(raw);
                    }
                    else if (GetFileExtension(raw) == L".lnk")
                    {
                        std::wstring resolved;
                        std::wstring args;
                        if (ResolveShortcut(raw, resolved, args)
                            && IsDirectoryPath(resolved))
                        {
                            dir = NormalizeFolderPath(resolved);
                        }
                    }
                    if (!dir.empty())
                    {
                        if (pathControl)
                        {
                            editor_.form->SetText(*pathControl, dir);
                        }
                        loadColFolderPreview(dir);
                        break;
                    }
                }
            }
            else
            {
                addDraftColPaths(dropped);
            }
        };
    }
    else if (!isBuiltIn)
    {
        // --- Shortcut page ---------------------------------------------------
        form.AddPage(UiText(L"快捷方式"));
        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [this]() { return editor_.name; },
            [this]() { return editor_.path; },
            52.0f);

        form.AddSection(UiText(L"应用"));
        ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &m.name);
        nameControl = &nameField;

        pathControl = &form.AddEdit(UiText(L"程序"), &m.path, UiText(L"浏览…"),
            [this, &pathControl, &nameControl, &iconControl]()
            {
                const COMDLG_FILTERSPEC filters[] =
                {
                    {L"应用程序 (*.exe; *.lnk)", L"*.exe;*.lnk"},
                    {L"所有文件 (*.*)", L"*.*"},
                };
                const std::wstring path = PickFile(UiText(L"选择程序"), filters,
                                                   ARRAYSIZE(filters));
                if (path.empty())
                {
                    return;
                }

                editor_.form->SetText(*pathControl, path);

                // Refresh name and icon from the new target, like a shortcut.
                AppInfo info = icons_.Inspect(path, 256);
                if (!info.name.empty())
                {
                    editor_.form->SetText(*nameControl, info.name);
                }
                if (info.icon)
                {
                    editor_.pendingIcon = info.icon;
                    editor_.pendingIconPath.clear();
                    editor_.form->SetText(*iconControl, UiText(L"来自所选程序"));
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    Render();
                }
            });

        form.AddEdit(UiText(L"附加命令"), &m.arguments);
        addIconPicker(form);
    }

    // --- Appearance page -----------------------------------------------------
    auto analogStyle = [this]() { return editor_.clockStyle == 1; };
    auto plateOn = [this]()
    {
        return editor_.plateEnabled;
    };

    form.AddPage(UiText(L"图标外观"));
    if (isClock)
    {
        form.AddSection(UiText(L"时钟显示"));
        form.AddChoice(UiText(L"显示样式"), &m.clockStyle,
                       {UiText(L"数字显示"), UiText(L"表盘显示"), UiText(L"双格数字")});
        form.AddSlider(UiText(L"图标比例"), &m.iconScale, 50, 150, FormatPercent);

        form.AddSection(UiText(L"数字时钟配色"));
        auto addClockColor = [&](const wchar_t* label, COLORREF& color)
        {
            form.AddColor(UiText(label), &color, [&color]() { return HexOf(color); })
                .enabled = [analogStyle]() { return !analogStyle(); };
        };
        addClockColor(L"分隔线", m.digitalClockColors.divider);
        addClockColor(L"小时数字", m.digitalClockColors.hours);
        addClockColor(L"分钟数字", m.digitalClockColors.minutes);

        form.AddPage(UiText(L"表盘底板"));
    }
    else if (isBuiltIn)
    {
        const std::wstring headerTitle = item.kind == DockItemKind::TrashWidget
            ? std::wstring(UiText(L"回收站")) : item.name;
        const std::wstring headerSubtitle = UiText(L"内置 Dock 应用");

        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [headerTitle]() { return headerTitle; },
            [headerSubtitle]() { return headerSubtitle; },
            48.0f);

        if (allowCustomIconFile)
        {
            form.AddSection(UiText(L"图标"));
            addIconPicker(form);
        }
    }

    if (isCollection)
    {
        auto addColorSection = [&](const wchar_t* title, COLORREF* color, int* opacity)
        {
            form.AddSection(UiText(title));
            form.AddColor(UiText(L"颜色"), color, [color]() { return HexOf(*color); });
            form.AddSlider(UiText(L"不透明度"), opacity, 0, 100, FormatPercent);
        };
        addColorSection(L"边框", &m.strokeColor, &m.strokeOpacity);
        addColorSection(L"底板", &m.topColor, &m.opacity);
        addColorSection(L"缺省方块", &m.placeholderColor, &m.placeholderOpacity);

        form.AddSection(UiText(L"菜单"));
        AddMenuColorControls(form, m.customMenuColor, m.menuColor);
        form.AddSlider(UiText(L"不透明度"), &m.menuOpacity, 0, 100, FormatPercent);
    }
    else
    {
        form.AddSection(UiText(L"底板"));
        if (!isClock)
        {
            form.AddSwitch(UiText(L"启用圆角底板"), &m.plateEnabled);
            form.AddSlider(UiText(L"图标比例"), &m.iconScale, 50, 150, FormatPercent)
                .enabled = plateOn;
        }
        form.AddSwitch(UiText(L"自定义透明度"), &m.customOpacity).enabled = plateOn;
        form.AddSlider(UiText(L"透明度"), &m.opacity, 0, 100, FormatPercent)
            .enabled = [this, plateOn]()
            {
                return plateOn() && editor_.customOpacity;
            };

        form.AddSection(UiText(L"颜色"));
        form.AddChoice(UiText(L"渐变样式"), &m.gradientStyle,
                       {UiText(L"垂直渐变"), UiText(L"水平渐变"), UiText(L"对角渐变"),
                        UiText(L"底部光晕"), UiText(L"中心光晕"), UiText(L"纯色")})
            .enabled = plateOn;
        form.AddColor(UiText(L"顶部颜色"), &m.topColor,
                      [this]() { return HexOf(editor_.topColor); })
            .enabled = plateOn;
        form.AddSwitch(UiText(L"自定义第二颜色（渐变）"), &m.customBottom)
            .enabled = [this, plateOn]()
            {
                return plateOn() && editor_.gradientStyle != 5;
            };
        form.AddColor(UiText(L"底部颜色"), &m.bottomColor, [this]()
        {
            return editor_.customBottom
                ? HexOf(editor_.bottomColor)
                : HexOf(DerivedColor(editor_.topColor)) + UiText(L"（自动）");
        }).enabled = [this, plateOn]()
        {
            return plateOn() && editor_.gradientStyle != 5 && editor_.customBottom;
        };

        form.AddSection(UiText(L"内描边"));
        form.AddSwitch(UiText(L"自定义描边颜色"), &m.customStroke).enabled = plateOn;
        form.AddColor(UiText(L"描边颜色"), &m.strokeColor, [this]()
        {
            return editor_.customStroke
                ? HexOf(editor_.strokeColor)
                : std::wstring(L"#FFFFFF") + UiText(L"（默认）");
        }).enabled = [this, plateOn]()
        {
            return plateOn() && editor_.customStroke;
        };
        form.AddSwitch(UiText(L"自定义描边透明度"), &m.customStrokeOpacity)
            .enabled = plateOn;
        form.AddSlider(UiText(L"描边不透明度"), &m.strokeOpacity, 0, 100,
                       FormatPercent)
            .enabled = [this, plateOn]()
            {
                return plateOn() && editor_.customStrokeOpacity;
            };
    }

    form.AddButton(kButtonRestore, UiText(L"恢复默认值"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);

    /// Puts back the plate and icon the entry had before the dialog opened.
    auto restorePlate = [this]()
    {
        if (editor_.item)
        {
            if (editor_.item->kind == DockItemKind::ClockWidget)
            {
                config_.settings.clockAnalog = editor_.originalClockAnalog;
                if (config_.settings.clockWide != editor_.originalClockWide)
                {
                    config_.settings.clockWide = editor_.originalClockWide;
                    UpdateSurfaceAndGeometry();
                }
                config_.settings.digitalClockColors = editor_.originalDigitalClockColors;
            }
            editor_.item->plate = editor_.originalPlate;
            if (editor_.item->kind == DockItemKind::Collection)
                editor_.item->collectionColors = editor_.originalColors;
            editor_.item->iconSource = editor_.originalIconSource;
            editor_.item->icon.Reset();
            Render();
        }
    };

    form.onChange = [this, isCollection, colTypeChoice, pathControl, &colMode,
                     &loadColFolderPreview](ui::Form::Control& control)
    {
        if (isCollection && &control == colTypeChoice)
        {
            if (colMode == 1 && !editor_.path.empty())
            {
                loadColFolderPreview(NormalizeFolderPath(editor_.path));
            }
            editor_.form->Refresh();
            return;
        }
        if (control.kind != ui::Form::Kind::Edit)
        {
            if (isCollection)
            {
                if (editor_.topColor != ColorRefOf(editor_.originalPlate.top, editor_.topColor))
                    editor_.customBottom = false;
                if (!editor_.customMenuColor)
                    editor_.menuColor = editor_.topColor;
            }
            PreviewPlate();
        }
        else if (isCollection && &control == pathControl && colMode == 1)
        {
            loadColFolderPreview(NormalizeFolderPath(editor_.path));
            editor_.form->Refresh();
        }
    };
    form.onClose = [this, restorePlate]()
    {
        if (!editor_.saved)
        {
            restorePlate();
        }
        editor_.closed = true;
    };
    form.onButton = [this, restorePlate, isBuiltIn, isCollection, isClock,
                     allowCustomIconFile, &iconControl, &colMode,
                     &draftColEntries](int id)
    {
        switch (id)
        {
        case kButtonCancel:
            restorePlate();
            editor_.closed = true;
            break;

        case kButtonRestore:
        {
            const IconBackdrop& backdrop = config_.settings.backdrop;
            if (isClock)
            {
                editor_.clockStyle = 0;
                editor_.digitalClockColors = DigitalClockColors{};
                editor_.plateEnabled = true;
                editor_.iconScale = 100;
                editor_.customOpacity = true;
                editor_.opacity = 82;
                editor_.customBottom = true;
                editor_.gradientStyle = 0;
                editor_.topColor = RGB(0x2B, 0x3B, 0x54);
                editor_.bottomColor = RGB(0x18, 0x22, 0x33);
                editor_.customStroke = false;
                editor_.strokeColor = RGB(255, 255, 255);
                editor_.customStrokeOpacity = true;
                editor_.strokeOpacity = 34;
            }
            else if (isCollection)
            {
                const auto plate = DefaultCollectionPlate();
                const CollectionColors colors;
                editor_.plateEnabled = true;
                editor_.iconScale = 100;
                editor_.opacity = Percent(plate.opacity);
                editor_.customBottom = false;
                editor_.topColor = ColorRefOf(plate.top, 0);
                editor_.strokeColor = RGB(255, 255, 255);
                editor_.strokeOpacity = Percent(plate.strokeOpacity);
                editor_.placeholderColor = ColorRefOf(colors.placeholder, 0);
                editor_.placeholderOpacity = Percent(colors.placeholderOpacity);
                editor_.customMenuColor = false;
                editor_.menuColor = editor_.topColor;
                editor_.menuOpacity = Percent(colors.menuOpacity);
            }
            else if (isBuiltIn)
            {
                editor_.plateEnabled = false;
                editor_.iconScale = Percent(backdrop.iconScale);
                editor_.customOpacity = false;
                editor_.opacity = Percent(backdrop.opacity);
                editor_.customBottom = false;
                editor_.gradientStyle = 0;
                editor_.customStroke = false;
                editor_.customStrokeOpacity = false;
                editor_.strokeOpacity = Percent(backdrop.strokeOpacity);
                editor_.topColor = RGB(255, 255, 255);
                editor_.bottomColor = RGB(235, 235, 235);
                editor_.strokeColor = RGB(255, 255, 255);

                if (allowCustomIconFile && editor_.item)
                {
                    editor_.resetDefaultIcon = true;
                    editor_.pendingIcon = CreateSystemDockGlyph(
                        icons_.Factory(),
                        editor_.item->kind == DockItemKind::StartButton
                            ? SystemDockGlyph::Start
                            : (editor_.item->kind == DockItemKind::SystemTray
                                   ? SystemDockGlyph::SystemTray
                                   : (editor_.item->kind == DockItemKind::SystemSettings
                                          ? SystemDockGlyph::Settings
                                          : SystemDockGlyph::Search)));
                    editor_.pendingIconPath.clear();
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    if (iconControl)
                    {
                        editor_.form->SetText(*iconControl,
                                              UiText(L"使用默认图标"));
                    }
                }
            }
            else
            {
                editor_.plateEnabled = true;
                editor_.iconScale = Percent(backdrop.iconScale);
                editor_.customOpacity = false;
                editor_.opacity = Percent(backdrop.opacity);
                editor_.customBottom = false;
                editor_.gradientStyle = 0;
                editor_.customStroke = false;
                editor_.customStrokeOpacity = false;
                editor_.strokeOpacity = Percent(backdrop.strokeOpacity);
                editor_.topColor = RGB(255, 255, 255);
                editor_.bottomColor = RGB(235, 235, 235);
                editor_.strokeColor = RGB(255, 255, 255);
            }
            editor_.form->Refresh();
            PreviewPlate();
            break;
        }

        case kButtonSave:
        {
            if (!editor_.item)
            {
                editor_.closed = true;
                break;
            }

            DockItem& target = *editor_.item;

            if (isCollection)
            {
                std::wstring colName = editor_.name;
                const std::wstring cacheDir = GetIconCacheDir();
                std::vector<std::wstring> oldIconFiles;
                if (!target.collectionIsFolder)
                {
                    for (const CollectionEntry& prev : target.collectionEntries)
                    {
                        if (!prev.iconFile.empty())
                        {
                            oldIconFiles.push_back(prev.iconFile);
                        }
                    }
                }

                if (colMode == 1)
                {
                    const std::wstring norm = NormalizeFolderPath(editor_.path);
                    if (!IsDirectoryPath(norm))
                    {
                        ShowAlert(UiText(L"请选择有效文件夹"),
                                  UiText(L"文件夹合集需要指定一个存在的本地目录。"),
                                  L"好", nullptr);
                        break;
                    }
                    target.collectionIsFolder = true;
                    target.targetPath = norm;
                    target.resolvedPath = norm;
                    target.collectionFolderStamp = 0;
                    for (const std::wstring& oldFile : oldIconFiles)
                    {
                        DeleteFileIfExists(cacheDir + L"\\" + oldFile);
                    }
                    RefreshCollectionPreview(target, true);
                    if (colName.empty())
                    {
                        colName = GetFileName(target.targetPath);
                    }
                }
                else
                {
                    target.collectionIsFolder = false;
                    target.targetPath.clear();
                    target.resolvedPath.clear();
                    target.collectionFolderStamp = 0;

                    target.collectionEntries.clear();
                    target.collectionEntries.reserve(draftColEntries.size());
                    for (DraftColEntry& draft : draftColEntries)
                    {
                        if (draft.icon)
                        {
                            if (draft.iconDirty || draft.entry.iconFile.empty())
                            {
                                const std::wstring stamp = draft.iconDirty
                                    ? (L"_" + std::to_wstring(GetTickCount64()))
                                    : std::wstring();
                                draft.entry.iconFile = MakeCollectionIconFile(
                                    draft.entry.path + stamp);
                            }
                            const std::wstring cachePath =
                                cacheDir + L"\\" + draft.entry.iconFile;
                            if (draft.iconDirty || !FileExists(cachePath))
                            {
                                icons_.SaveToCache(draft.icon.Get(), cachePath);
                            }
                        }
                        target.collectionEntries.push_back(
                            std::move(draft.entry));
                    }

                    for (const std::wstring& oldFile : oldIconFiles)
                    {
                        const bool kept = std::any_of(
                            target.collectionEntries.begin(),
                            target.collectionEntries.end(),
                            [&](const CollectionEntry& cur)
                            {
                                return EqualsIgnoreCase(cur.iconFile, oldFile);
                            });
                        if (!kept)
                        {
                            DeleteFileIfExists(cacheDir + L"\\" + oldFile);
                        }
                    }

                    RefreshCollectionPreview(target, false);
                }

                if (colName.empty())
                {
                    colName = UiText(L"合集");
                }
                target.name = colName;
                RebuildItemPointers();
                UpdateSurfaceAndGeometry();
                RepositionWindow();

                PreviewPlate();
                PlateStyle& plate = target.plate;
                const float chosen =
                    static_cast<float>(editor_.iconScale) / 100.0f;
                plate.iconScale =
                    std::abs(chosen - 1.0f) < 0.005f ? 0.0f : chosen;

                editor_.saved = true;
                editor_.closed = true;
                break;
            }

            if (isBuiltIn)
            {
                if (allowCustomIconFile)
                {
                    if (editor_.resetDefaultIcon)
                    {
                        if (!target.iconFile.empty())
                        {
                            DeleteFileIfExists(GetIconCacheDir() + L"\\"
                                               + target.iconFile);
                            target.iconFile.clear();
                        }
                        if (editor_.pendingIcon)
                        {
                            target.iconSource = editor_.pendingIcon;
                            target.icon.Reset();
                        }
                    }
                    else if (editor_.pendingIcon)
                    {
                        if (target.iconFile.empty())
                        {
                            target.iconFile = target.id + L".png";
                        }
                        target.iconSource = editor_.pendingIcon;
                        target.icon.Reset();
                        icons_.SaveToCache(
                            editor_.pendingIcon.Get(),
                            GetIconCacheDir() + L"\\" + target.iconFile);
                    }
                }

                PreviewPlate();
                PlateStyle& plate = target.plate;
                const float chosen =
                    static_cast<float>(editor_.iconScale) / 100.0f;
                const float baseScale = isClock
                    ? 1.0f : config_.settings.backdrop.iconScale;
                plate.iconScale =
                    std::abs(chosen - baseScale) < 0.005f ? 0.0f : chosen;

                editor_.saved = true;
                editor_.closed = true;
                break;
            }

            std::wstring name = editor_.name;
            const std::wstring path = editor_.path;
            std::wstring arguments = editor_.arguments;

            if (!path.empty() && path != target.targetPath)
            {
                AppInfo info = icons_.Inspect(path, 256);

                target.targetPath = path;
                target.resolvedPath =
                    info.resolvedPath.empty() ? path : info.resolvedPath;
                target.processName = GetFileName(target.resolvedPath);
                // Editing the target must not keep the previous app's identity.
                target.appUserModelId =
                    AppLauncher::ResolvePackagedAppId(target.resolvedPath);

                if (name.empty())
                {
                    name = info.name;
                }

                // A shortcut already carries its own arguments.
                if (GetFileExtension(path) == L".lnk")
                {
                    arguments.clear();
                }

                if (!editor_.pendingIcon && info.icon)
                {
                    editor_.pendingIcon = info.icon;
                }
            }

            if (name.empty())
            {
                name = GetFileStem(target.resolvedPath);
            }

            target.name = name;
            target.arguments = arguments;

            if (editor_.pendingIcon)
            {
                if (target.iconFile.empty())
                {
                    target.iconFile = target.id + L".png";
                }
                target.iconSource = editor_.pendingIcon;
                target.icon.Reset();

                // Persist every chosen icon into LightDock's own cache,
                // including custom PNGs. Otherwise a PNG previews correctly
                // for this session but the old cached icon returns after the
                // next launch.
                icons_.SaveToCache(
                    editor_.pendingIcon.Get(),
                    GetIconCacheDir() + L"\\" + target.iconFile);
            }

            // --- plate look --------------------------------------------------
            PreviewPlate();
            PlateStyle& plate = target.plate;

            // Pin the ratio only when it deviates from the global default;
            // matching values stay unpinned so global changes keep working.
            const float chosen = static_cast<float>(editor_.iconScale) / 100.0f;
            plate.iconScale =
                std::abs(chosen - config_.settings.backdrop.iconScale) < 0.005f
                ? 0.0f : chosen;

            editor_.saved = true;
            editor_.closed = true;
            break;
        }

        default:
            break;
        }
    };

    if (!isBuiltIn && initialPage > 0)
    {
        form.SelectPage(initialPage);
    }

    const std::wstring titleName = isClock
        ? std::wstring(UiText(L"数字时钟"))
        : (item.kind == DockItemKind::TrashWidget
            ? std::wstring(UiText(L"回收站")) : item.name);

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    // The title names the app being configured so the user always knows
    // which entry they are editing.
    options.title = std::wstring(UiText(L"图标配置 — ")) + titleName;
    options.width = 560.0f;
    options.height = 600.0f;
    options.navigation = isBuiltIn && !isClock
        ? ui::Navigation::None : ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        editor_ = ItemEditor{};
        return false;
    }

    // Modal: the dock keeps painting but stops reacting to the mouse.
    RunModal(form.Handle(), editor_.closed);

    if (!editor_.saved)
    {
        restorePlate();
    }

    const bool saved = editor_.saved;
    editor_.form->Destroy();
    editor_.form.reset();
    editor_.item = nullptr;
    return saved;
}

} // namespace ld
