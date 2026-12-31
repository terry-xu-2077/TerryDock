#include "AppInternal.h"

#include <d2d1.h>
#include <dwrite.h>
#include <exdisp.h>
#include <objectarray.h>
#include <shlwapi.h>
#include <shobjidl.h>

namespace ld
{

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

namespace
{

bool IsBrowserWindow(HWND hwnd)
{
    const std::wstring exeName = WindowProcessName(hwnd);
    if (exeName.empty())
    {
        return false;
    }

    static constexpr const wchar_t* kBrowserExecutables[] = {
        L"chrome.exe",
        L"msedge.exe",
        L"firefox.exe",
        L"brave.exe",
        L"opera.exe",
        L"vivaldi.exe",
        L"arc.exe",
        L"waterfox.exe",
        L"zen.exe",
        L"librewolf.exe",
        L"floorp.exe",
        L"thorium.exe",
        L"chromium.exe",
        L"360chrome.exe",
        L"360chromex.exe",
        L"360se.exe",
        L"qqbrowser.exe",
        L"sogouexplorer.exe",
        L"ucbrowser.exe",
        L"browser.exe",
        L"whale.exe",
    };

    for (const wchar_t* browser : kBrowserExecutables)
    {
        if (_wcsicmp(exeName.c_str(), browser) == 0)
        {
            return true;
        }
    }
    return false;
}

} // namespace

bool IsFullscreenWindow(HWND hwnd, const MONITORINFO& monitorInfo,
                        bool autoHide)
{
    // Exclusive D3D fullscreen (games/media players) is always fullscreen,
    // even if the window also happens to carry WS_MAXIMIZE or runs while
    // auto-hide is enabled.
    QUERY_USER_NOTIFICATION_STATE notificationState = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&notificationState))
        && notificationState == QUNS_RUNNING_D3D_FULL_SCREEN)
    {
        return true;
    }

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool hasThickFrame = (style & WS_THICKFRAME) != 0;

    // A window that still carries both a standard title bar and resize frame
    // is a normal desktop window rather than fullscreen (for example, normal
    // maximized Chrome/Electron/Win32 apps when rcWork nearly equals rcMonitor).
    if (hasCaption && hasThickFrame)
    {
        return false;
    }

    // Mainstream browsers keep WS_CAPTION | WS_THICKFRAME when normally
    // maximized and strip both when entering HTML5 video fullscreen or F11
    // fullscreen (while often retaining WS_MAXIMIZE). Recognize this in both
    // docked and auto-hide modes.
    if (!hasCaption && !hasThickFrame && IsBrowserWindow(hwnd))
    {
        return true;
    }

    // In auto-hide mode rcWork often equals rcMonitor, so frameless desktop
    // apps (e.g. DingTalk/Qt/WeChat) that maximize by sizing to rcWork without
    // WS_MAXIMIZE/WS_CAPTION/WS_THICKFRAME are geometrically identical to
    // borderless fullscreen. Since the dock is already hidden, only suppress
    // the indicator bar and edge-reveal for D3D fullscreen or browser
    // fullscreen handled above.
    if (autoHide)
    {
        return false;
    }

    // In docked mode, when rcWork is strictly smaller than rcMonitor (the
    // normal AppBar-reserved layout), ordinary maximized desktop windows are
    // constrained to rcWork and never cover rcMonitor. A window covering
    // rcMonitor without a full caption+thickframe is genuinely fullscreen,
    // even if it retains WS_MAXIMIZE (e.g. Chromium or video players).
    constexpr LONG kWorkTolerance = 2;
    const bool workCoversMonitor = RectCovers(
        monitorInfo.rcWork, monitorInfo.rcMonitor, kWorkTolerance);
    if (!workCoversMonitor)
    {
        return true;
    }

    // Fallback when rcWork happens to equal rcMonitor in docked mode:
    // reject zoomed windows to avoid misclassifying frameless maximized apps.
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    const bool maximized =
        IsZoomed(hwnd) != FALSE
        || (GetWindowPlacement(hwnd, &placement)
            && placement.showCmd == SW_SHOWMAXIMIZED);
    return !maximized;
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
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId())
        {
            return false;
        }
        // Check window geometry directly instead of SHAppBarMessage(ABM_GETTASKBARPOS),
        // which routes via FindWindowW("Shell_TrayWnd") and cannot share its
        // memory handle through our TrayService proxy window.
        RECT rc{};
        if (!GetWindowRect(hwnd, &rc))
        {
            return false;
        }
        const LONG width = rc.right - rc.left;
        const LONG height = rc.bottom - rc.top;
        return width >= height && rc.top >= midY;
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

std::wstring LocalizedApplicationNameFromWindow(HWND hwnd, bool lookupIdentity)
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
    if (deadline == steady_clock::time_point::max())
    {
        if (timer)
        {
            CancelWaitableTimer(timer);
        }
        MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        return;
    }

    const auto remaining = deadline - steady_clock::now();
    if (remaining <= steady_clock::duration::zero())
    {
        return;
    }

    // Coarse deadlines (such as the next clock minute boundary) do not need a
    // high-resolution kernel timer interrupt; let Windows coalesce them cleanly.
    if (remaining > milliseconds(100))
    {
        if (timer)
        {
            CancelWaitableTimer(timer);
        }
        const auto ms = ceil<milliseconds>(remaining).count();
        const DWORD timeout = ms > 0x7FFFFFFFLL ? 0x7FFFFFFFu : static_cast<DWORD>(ms);
        MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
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
DWORD WINAPI EmptyTrashWorker(LPVOID param)
{
    HWND dockHwnd = reinterpret_cast<HWND>(param);
    SHEmptyRecycleBinW(nullptr, nullptr, 0);
    if (dockHwnd && IsWindow(dockHwnd))
    {
        PostMessageW(dockHwnd, WM_APP + 9, 0, 0);
    }
    return 0;
}

// --- dialog appearance helpers --------------------------------------------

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

ComPtr<IWICBitmap> CreateSystemDockGlyph(IWICImagingFactory* wic,
                                         SystemDockGlyph glyph,
                                         COLORREF tint)
{
    if (!wic)
    {
        return {};
    }
    if (glyph == SystemDockGlyph::Ime)
    {
        return CreateImeDockGlyph(wic, L"\u4E2D", true);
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
                    blendOver(pr, pg, pb, pa, 62.0f, 66.0f, 74.0f, lensCov * 0.22f);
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
                    const float tr = static_cast<float>(GetRValue(tint));
                    const float tg = static_cast<float>(GetGValue(tint));
                    const float tb = static_cast<float>(GetBValue(tint));
                    const float shade = 1.04f - 0.12f * ty;
                    const float br = ClampF(tr * shade, 0.0f, 255.0f);
                    const float bg = ClampF(tg * shade, 0.0f, 255.0f);
                    const float bb = ClampF(tb * shade, 0.0f, 255.0f);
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
        // macOS Control Center icon: two stacked horizontal toggle switches
        // (top: outlined capsule with filled knob on the left;
        //  bottom: filled capsule with cut-out knob on the right).
        constexpr float cx = 128.0f;
        constexpr float pillHalfW = 86.0f;
        constexpr float pillR = 42.0f;
        constexpr float segHalf = pillHalfW - pillR; // 44.0f
        constexpr float cyTop = 76.0f;
        constexpr float cyBot = 180.0f;
        constexpr float strokeW = 14.0f;
        constexpr float topKnobR = 23.0f;
        constexpr float botHoleR = 27.5f;

        auto capsuleSdf = [&](float fx, float fy, float cy) -> float
        {
            const float dx = (std::max)(std::fabs(fx - cx) - segHalf, 0.0f);
            const float dy = fy - cy;
            return std::sqrt(dx * dx + dy * dy) - pillR;
        };

        const COLORREF resolved = (tint == CLR_INVALID) ? RGB(0x2D, 0x35, 0x40) : tint;
        const float baseR = static_cast<float>(GetRValue(resolved));
        const float baseG = static_cast<float>(GetGValue(resolved));
        const float baseB = static_cast<float>(GetBValue(resolved));

        for (int y = 24; y <= 232; ++y)
        {
            const float fy = static_cast<float>(y) + 0.5f;
            // Subtle vertical highlight-to-shade around the chosen glyph color.
            const float t = ClampF((fy - 34.0f) / 188.0f, 0.0f, 1.0f);
            const float delta = (0.5f - t) * 22.0f;
            const BYTE r = static_cast<BYTE>(std::lround(ClampF(baseR + delta, 0.0f, 255.0f)));
            const BYTE g = static_cast<BYTE>(std::lround(ClampF(baseG + delta, 0.0f, 255.0f)));
            const BYTE b = static_cast<BYTE>(std::lround(ClampF(baseB + delta, 0.0f, 255.0f)));

            for (int x = 32; x <= 224; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;

                // Top toggle: outlined capsule + solid left knob.
                const float dTopOuter = capsuleSdf(fx, fy, cyTop);
                const float dTopInner = dTopOuter + strokeW;
                const float aTopRing = ClampF(0.5f - dTopOuter, 0.0f, 1.0f)
                    * ClampF(dTopInner + 0.5f, 0.0f, 1.0f);

                const float kxTop = fx - (cx - segHalf);
                const float kyTop = fy - cyTop;
                const float dTopKnob = std::sqrt(kxTop * kxTop + kyTop * kyTop) - topKnobR;
                const float aTopKnob = ClampF(0.5f - dTopKnob, 0.0f, 1.0f);

                // Bottom toggle: solid filled capsule with circular cut-out on the right.
                const float dBotOuter = capsuleSdf(fx, fy, cyBot);
                const float kxBot = fx - (cx + segHalf);
                const float kyBot = fy - cyBot;
                const float dBotHole = std::sqrt(kxBot * kxBot + kyBot * kyBot) - botHoleR;
                const float aBot = ClampF(0.5f - dBotOuter, 0.0f, 1.0f)
                    * ClampF(dBotHole + 0.5f, 0.0f, 1.0f);

                const float alpha = (std::max)((std::max)(aTopRing, aTopKnob), aBot);
                if (alpha > 0.002f)
                {
                    writePixel(x, y, r, g, b, alpha);
                }
            }
        }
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
    else if (glyph == SystemDockGlyph::TrashEmpty || glyph == SystemDockGlyph::TrashFull)
    {
        // macOS-inspired frosted white tapered wastebasket (empty & full).
        const bool full = (glyph == SystemDockGlyph::TrashFull);
        constexpr float cx = 128.0f;
        constexpr float yTop = 44.0f;
        constexpr float yBot = 242.0f;
        constexpr float halfWTop = 98.0f;
        constexpr float halfWBot = 75.0f;
        constexpr float ryRim = 18.0f;
        constexpr float halfWIn = 88.5f;
        constexpr float ryIn = 12.5f;
        constexpr float botCornerR = 28.0f;

        auto sdRoundRect = [](float x, float y, float rcx, float rcy,
                              float hx, float hy, float r) -> float
        {
            const float qx = std::fabs(x - rcx) - (hx - r);
            const float qy = std::fabs(y - rcy) - (hy - r);
            const float ox = (std::max)(qx, 0.0f);
            const float oy = (std::max)(qy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.0f) - r;
        };

        auto blendOver = [](float& dr, float& dg, float& db, float& da,
                            float sr, float sg, float sb, float sa)
        {
            sa = ClampF(sa, 0.0f, 1.0f);
            const float outA = sa + da * (1.0f - sa);
            if (outA <= 0.0f) return;
            dr = (sr * sa + dr * da * (1.0f - sa)) / outA;
            dg = (sg * sa + dg * da * (1.0f - sa)) / outA;
            db = (sb * sa + db * da * (1.0f - sa)) / outA;
            da = outA;
        };

        // Tapered outer body SDF (from yTop to yBot with rounded bottom corners).
        auto sdBody = [&](float fx, float fy) -> float
        {
            const float t = ClampF((fy - yTop) / (yBot - yTop), 0.0f, 1.0f);
            const float hw = halfWTop + (halfWBot - halfWTop) * t;
            if (fy < yTop)
            {
                return sdRoundRect(fx, fy, cx, yTop, halfWTop, ryRim, ryRim);
            }
            const float bodyCy = (yTop + yBot) * 0.5f;
            const float bodyHy = (yBot - yTop) * 0.5f;
            if (fy > yBot - botCornerR)
            {
                const float r = botCornerR;
                const float innerHw = (std::max)(1.0f, halfWBot - r + (halfWTop - halfWBot) * (1.0f - t) * 0.6f);
                const float dx = std::fabs(fx - cx) - innerHw;
                const float dy = fy - (yBot - r);
                const float ox = (std::max)(dx, 0.0f);
                const float oy = (std::max)(dy, 0.0f);
                return std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(dx, dy), 0.0f) - r;
            }
            return (std::max)(std::fabs(fx - cx) - hw, std::fabs(fy - bodyCy) - bodyHy);
        };

        for (int y = 6; y < 254; ++y)
        {
            const float fy = static_cast<float>(y) + 0.5f;
            const float vt = ClampF((fy - yTop) / (yBot - yTop), 0.0f, 1.0f);
            const float hw = halfWTop + (halfWBot - halfWTop) * vt;

            for (int x = 12; x < 244; ++x)
            {
                const float fx = static_cast<float>(x) + 0.5f;
                const float u = ClampF((fx - cx) / (std::max)(1.0f, hw), -1.0f, 1.0f);

                float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;

                // Subtle soft drop shadow under the base.
                const float shDist = sdRoundRect(fx, fy, cx, yBot + 4.0f, halfWBot - 4.0f, 7.0f, 7.0f);
                if (shDist < 9.0f)
                {
                    const float shAlpha = ClampF((9.0f - shDist) / 14.0f, 0.0f, 1.0f) * 0.22f;
                    blendOver(pr, pg, pb, pa, 18.0f, 22.0f, 28.0f, shAlpha);
                }

                // 1. Back rim + inner concave cavity.
                const float rimOuterSdf = sdRoundRect(fx, fy, cx, yTop, halfWTop, ryRim, ryRim);
                const float rimInnerSdf = sdRoundRect(fx, fy, cx, yTop, halfWIn, ryIn, ryIn);
                const float rimOuterCov = ClampF(0.5f - rimOuterSdf, 0.0f, 1.0f);
                const float rimInnerCov = ClampF(0.5f - rimInnerSdf, 0.0f, 1.0f);

                if (rimOuterCov > 0.0f)
                {
                    // Back rim ring.
                    const float rimShade = 246.0f - 14.0f * (u * u);
                    blendOver(pr, pg, pb, pa, rimShade, rimShade + 1.0f, rimShade + 3.0f, rimOuterCov);
                }
                if (rimInnerCov > 0.0f)
                {
                    // Inner concave cavity (darker at back/top, lighter toward front).
                    const float cavT = ClampF((fy - (yTop - ryIn)) / (2.0f * ryIn), 0.0f, 1.0f);
                    const float cavBase = 152.0f + 50.0f * cavT - 16.0f * (u * u);
                    blendOver(pr, pg, pb, pa, cavBase, cavBase + 2.0f, cavBase + 5.0f, rimInnerCov);
                }

                // 2. Crumpled colorful papers peeking out the top (full state only).
                if (full && fy <= yTop + ryRim + 6.0f)
                {
                    // Helper: rotated rounded quad for a crumpled paper piece.
                    auto paperQuad = [&](float pcx, float pcy, float angle,
                                         float phx, float phy, float prRad,
                                         float& lx, float& ly) -> float
                    {
                        const float ca = std::cos(angle);
                        const float sa = std::sin(angle);
                        const float dx = fx - pcx;
                        const float dy = fy - pcy;
                        lx = dx * ca + dy * sa;
                        ly = -dx * sa + dy * ca;
                        // Subtle organic edge waviness for crumpled look.
                        const float wave = 2.2f * std::sin(lx * 0.16f + ly * 0.11f);
                        return sdRoundRect(lx, ly, 0.0f, 0.0f, phx, phy, prRad) + wave;
                    };

                    // Paper A (left): crumpled newspaper sheet with subtle ink lines.
                    {
                        float lx = 0.0f, ly = 0.0f;
                        const float d = paperQuad(78.0f, 34.0f, -0.34f, 27.0f, 21.0f, 6.0f, lx, ly);
                        const float cov = ClampF(0.5f - d, 0.0f, 1.0f);
                        if (cov > 0.0f)
                        {
                            const float fold = 0.5f + 0.5f * std::sin(lx * 0.14f - ly * 0.09f);
                            float g = 186.0f + 46.0f * fold - 18.0f * ClampF((ly + 18.0f) / 36.0f, 0.0f, 1.0f);
                            // Faint printed text stripes.
                            const float stripe = std::sin(ly * 1.15f);
                            if (stripe > 0.65f && std::fabs(lx) < 16.0f)
                            {
                                g -= 48.0f;
                            }
                            blendOver(pr, pg, pb, pa, g, g + 1.0f, g + 3.0f, cov);
                        }
                    }

                    // Paper B (center-left): golden-yellow crumpled sticky/sheet.
                    {
                        float lx = 0.0f, ly = 0.0f;
                        const float d = paperQuad(112.0f, 40.0f, 0.24f, 21.0f, 18.0f, 5.0f, lx, ly);
                        const float cov = ClampF(0.5f - d, 0.0f, 1.0f);
                        if (cov > 0.0f)
                        {
                            const float fold = 0.5f + 0.5f * std::sin(lx * 0.19f + ly * 0.12f);
                            const float r = 228.0f + 24.0f * fold;
                            const float g = 186.0f + 34.0f * fold;
                            const float b = 32.0f + 26.0f * fold;
                            blendOver(pr, pg, pb, pa, r, g, b, cov);
                        }
                    }

                    // Paper C (center-right): macOS rainbow-gradient photo card.
                    {
                        float lx = 0.0f, ly = 0.0f;
                        const float d = paperQuad(150.0f, 34.0f, 0.28f, 28.0f, 22.0f, 6.0f, lx, ly);
                        const float cov = ClampF(0.5f - d, 0.0f, 1.0f);
                        if (cov > 0.0f)
                        {
                            const bool border = d > -3.5f;
                            if (border)
                            {
                                blendOver(pr, pg, pb, pa, 245.0f, 247.0f, 250.0f, cov);
                            }
                            else
                            {
                                const float gx = ClampF((lx + 22.0f) / 44.0f, 0.0f, 1.0f);
                                const float gy = ClampF((ly + 18.0f) / 36.0f, 0.0f, 1.0f);
                                const float r = ClampF(72.0f + 183.0f * gy + 70.0f * gx, 0.0f, 255.0f);
                                const float g = ClampF(198.0f - 82.0f * gy + 48.0f * (1.0f - std::fabs(gx - 0.5f) * 2.0f), 0.0f, 255.0f);
                                const float b = ClampF(252.0f - 180.0f * gy, 0.0f, 255.0f);
                                blendOver(pr, pg, pb, pa, r, g, b, cov);
                            }
                        }
                    }

                    // Paper D (right): vibrant sky-blue crumpled paper.
                    {
                        float lx = 0.0f, ly = 0.0f;
                        const float d = paperQuad(186.0f, 36.0f, -0.22f, 21.0f, 21.0f, 6.0f, lx, ly);
                        const float cov = ClampF(0.5f - d, 0.0f, 1.0f);
                        if (cov > 0.0f)
                        {
                            const float fold = 0.5f + 0.5f * std::sin(lx * 0.22f - ly * 0.14f);
                            const float r = 34.0f + 46.0f * fold;
                            const float g = 148.0f + 48.0f * fold;
                            const float b = 224.0f + 26.0f * fold;
                            blendOver(pr, pg, pb, pa, r, g, b, cov);
                        }
                    }
                }

                // 3. Front frosted translucent wastebasket body (below top curve).
                const float bodySdf = sdBody(fx, fy);
                const float bodyCov = ClampF(0.5f - bodySdf, 0.0f, 1.0f);
                // Front wall begins at the front arc of the rim opening.
                const float rimFrontArcY = yTop + ryIn * std::sqrt((std::max)(0.0f, 1.0f - ClampF((fx - cx) / halfWIn, -1.0f, 1.0f) * ClampF((fx - cx) / halfWIn, -1.0f, 1.0f)));
                const float frontWallMask = ClampF(fy - (rimFrontArcY - 0.5f), 0.0f, 1.0f);
                const float frontBodyCov = bodyCov * frontWallMask;

                if (frontBodyCov > 0.0f)
                {
                    // Cylindrical pearl-white frosted shading.
                    const float edgeDark = std::pow(std::fabs(u), 2.4f) * 28.0f;
                    const float specBand = std::exp(-std::pow((u + 0.34f) / 0.34f, 2.0f)) * 18.0f;
                    const float rightRimGlow = std::exp(-std::pow((u - 0.84f) / 0.16f, 2.0f)) * 14.0f;
                    const float botFrostGlow = std::pow(vt, 3.0f) * 14.0f;
                    float fr = 220.0f - edgeDark + specBand + rightRimGlow + botFrostGlow - vt * 8.0f;
                    float fg = 222.0f - edgeDark + specBand + rightRimGlow + botFrostGlow - vt * 8.0f;
                    float fb = 226.0f - edgeDark + specBand + rightRimGlow + botFrostGlow - vt * 7.0f;

                    if (full)
                    {
                        // Soft diffused shadows & pastel tints of crumpled papers behind the frosted front wall.
                        auto softBlob = [&](float bx, float by, float br, float tintR, float tintG, float tintB, float strength)
                        {
                            const float d2 = (fx - bx) * (fx - bx) + (fy - by) * (fy - by);
                            const float w = std::exp(-d2 / (2.0f * br * br)) * strength;
                            fr = fr * (1.0f - w) + tintR * w;
                            fg = fg * (1.0f - w) + tintG * w;
                            fb = fb * (1.0f - w) + tintB * w;
                        };
                        softBlob(92.0f, 114.0f, 28.0f, 148.0f, 152.0f, 158.0f, 0.24f);
                        softBlob(124.0f, 108.0f, 24.0f, 224.0f, 198.0f, 118.0f, 0.18f);
                        softBlob(156.0f, 122.0f, 30.0f, 195.0f, 152.0f, 178.0f, 0.16f);
                        softBlob(174.0f, 104.0f, 24.0f, 118.0f, 174.0f, 226.0f, 0.16f);
                        softBlob(128.0f, 162.0f, 40.0f, 176.0f, 180.0f, 186.0f, 0.18f);
                    }

                    blendOver(pr, pg, pb, pa,
                              ClampF(fr, 0.0f, 255.0f),
                              ClampF(fg, 0.0f, 255.0f),
                              ClampF(fb, 0.0f, 255.0f),
                              frontBodyCov * 0.96f);
                }

                // 4. Front lip of the rim drawn on top of the papers so papers sit inside.
                if (fy >= yTop - 1.0f && rimOuterCov > 0.0f && rimInnerCov < 1.0f)
                {
                    const float lipCov = rimOuterCov * (1.0f - rimInnerCov);
                    if (lipCov > 0.0f)
                    {
                        const float lipBright = 250.0f - 10.0f * (u * u);
                        blendOver(pr, pg, pb, pa, lipBright, lipBright + 1.0f, lipBright + 2.0f, lipCov);
                    }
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

    return bitmap;
}

ComPtr<IWICBitmap> CreateImeDockGlyph(IWICImagingFactory* wic,
                                      const std::wstring& label,
                                      bool activeAccent)
{
    if (!wic)
    {
        return {};
    }

    const std::wstring text = label.empty() ? L"EN" : label;
    const std::wstring cacheKey = (activeAccent ? L"1:" : L"0:") + text;

    struct SharedImeGlyphResources
    {
        ComPtr<ID2D1Factory> d2dFactory;
        ComPtr<IDWriteFactory> dwriteFactory;
        ComPtr<IDWriteTextFormat> fmt1;
        ComPtr<IDWriteTextFormat> fmt2;
        ComPtr<IDWriteTextFormat> fmt3;
        std::vector<std::pair<std::wstring, ComPtr<IWICBitmap>>> cache;
    };
    static SharedImeGlyphResources shared;

    for (const auto& [k, bmp] : shared.cache)
    {
        if (k == cacheKey && bmp)
        {
            return bmp;
        }
    }

    constexpr UINT kSize = 256;
    ComPtr<IWICBitmap> bitmap;
    if (FAILED(wic->CreateBitmap(
            kSize, kSize, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad, bitmap.AddressOf())))
    {
        return {};
    }

    if (!shared.d2dFactory)
    {
        D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, shared.d2dFactory.AddressOf());
    }
    if (!shared.dwriteFactory)
    {
        DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(shared.dwriteFactory.AddressOf()));
    }
    if (!shared.d2dFactory || !shared.dwriteFactory)
    {
        return bitmap;
    }

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> target;
    if (FAILED(shared.d2dFactory->CreateWicBitmapRenderTarget(
            bitmap.Get(), &rtProps, target.AddressOf())))
    {
        return bitmap;
    }

    ComPtr<IDWriteTextFormat>& fmtSlot = text.size() <= 1 ? shared.fmt1
        : (text.size() == 2 ? shared.fmt2 : shared.fmt3);
    if (!fmtSlot)
    {
        const float fontSize = text.size() <= 1 ? 128.0f
            : (text.size() == 2 ? 96.0f : 72.0f);
        if (FAILED(shared.dwriteFactory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, fontSize, L"zh-CN",
                fmtSlot.AddressOf())))
        {
            return bitmap;
        }
        fmtSlot->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmtSlot->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmtSlot->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    constexpr float kMargin = 0.0f;
    constexpr float kRadius = 56.0f;
    const D2D1_ROUNDED_RECT tile = D2D1::RoundedRect(
        D2D1::RectF(kMargin, kMargin,
                    static_cast<float>(kSize) - kMargin,
                    static_cast<float>(kSize) - kMargin),
        kRadius, kRadius);

    D2D1_GRADIENT_STOP stops[2]{};
    if (activeAccent)
    {
        stops[0] = D2D1::GradientStop(0.0f, D2D1::ColorF(0x368BFF, 1.0f));
        stops[1] = D2D1::GradientStop(1.0f, D2D1::ColorF(0x1655C7, 1.0f));
    }
    else
    {
        stops[0] = D2D1::GradientStop(0.0f, D2D1::ColorF(0xF8FAFC, 1.0f));
        stops[1] = D2D1::GradientStop(1.0f, D2D1::ColorF(0xDCE3ED, 1.0f));
    }
    ComPtr<ID2D1GradientStopCollection> stopCollection;
    ComPtr<ID2D1LinearGradientBrush> bgBrush;
    if (SUCCEEDED(target->CreateGradientStopCollection(
            stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
            stopCollection.AddressOf()))
        && SUCCEEDED(target->CreateLinearGradientBrush(
               D2D1::LinearGradientBrushProperties(
                   D2D1::Point2F(0.0f, kMargin),
                   D2D1::Point2F(0.0f, static_cast<float>(kSize) - kMargin)),
               stopCollection.Get(), bgBrush.AddressOf())))
    {
        target->FillRoundedRectangle(tile, bgBrush.Get());
    }

    ComPtr<ID2D1SolidColorBrush> textBrush;
    const D2D1_COLOR_F textColor = activeAccent
        ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)
        : D2D1::ColorF(0x1E293B, 1.0f);
    if (SUCCEEDED(target->CreateSolidColorBrush(
            textColor, textBrush.AddressOf())))
    {
        const D2D1_RECT_F textRect = D2D1::RectF(
            0.0f, text.size() <= 1 ? -8.0f : -2.0f,
            static_cast<float>(kSize),
            static_cast<float>(kSize));
        target->DrawTextW(text.c_str(), static_cast<UINT32>(text.size()),
                          fmtSlot.Get(), textRect, textBrush.Get());
    }

    target->EndDraw();

    if (shared.cache.size() >= 32)
    {
        shared.cache.erase(shared.cache.begin());
    }
    shared.cache.emplace_back(cacheKey, bitmap);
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
    const std::wstring& folderPath, bool downloads, size_t limit)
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
        if (downloads && !isDir)
        {
            const auto ext = GetFileExtension(fileName);
            if (ext == L".crdownload" || ext == L".part" || ext == L".tmp"
                || ext == L".downloading" || ext == L".download" || ext == L".td"
                || ext == L".xltd" || ext == L".aria2" || ext == L".bc!") continue;
        }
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

HWND ActiveDialogOwner(HWND fallback)
{
    HWND active = GetActiveWindow();
    if (active && IsWindow(active) && IsWindowVisible(active))
    {
        return active;
    }
    return fallback;
}

bool SyncLaunchAtStartup(bool enabled)
{
    constexpr wchar_t kRunKey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    constexpr wchar_t kValueName[] = L"LightDock";

    HKEY key = nullptr;
    const LONG openStatus = RegOpenKeyExW(
        HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key);
    if (openStatus != ERROR_SUCCESS || !key)
    {
        return false;
    }

    bool ok = false;
    if (enabled)
    {
        wchar_t exePath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH)
        {
            const std::wstring command = std::wstring(L"\"") + exePath + L"\"";
            const DWORD bytes = static_cast<DWORD>(
                (command.size() + 1) * sizeof(wchar_t));
            ok = RegSetValueExW(
                key, kValueName, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(command.c_str()),
                bytes) == ERROR_SUCCESS;
        }
    }
    else
    {
        const LONG delStatus = RegDeleteValueW(key, kValueName);
        ok = (delStatus == ERROR_SUCCESS || delStatus == ERROR_FILE_NOT_FOUND);
    }

    RegCloseKey(key);
    return ok;
}

D2D1_COLOR_F ColorFOf(COLORREF color, float alpha)
{
    return D2D1::ColorF(
        static_cast<float>(GetRValue(color)) / 255.0f,
        static_cast<float>(GetGValue(color)) / 255.0f,
        static_cast<float>(GetBValue(color)) / 255.0f,
        alpha);
}

ClockTimeTheme EvaluateClockTheme(const std::array<ClockTimeTheme, 6>& themes,
                                  int hour, int minute)
{
    struct Anchor { int minuteOfDay; size_t index; };
    std::array<Anchor, 6> sorted{};
    for (size_t i = 0; i < 6; ++i)
    {
        sorted[i] = {std::clamp(themes[i].startMinute, 0, 1439), i};
    }
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const Anchor& a, const Anchor& b)
                     {
                         return a.minuteOfDay < b.minuteOfDay;
                     });

    // Build cyclic 24-hour anchor list by wrapping last before midnight and
    // first after midnight so any user-customized times interpolate smoothly.
    std::vector<Anchor> anchors;
    anchors.reserve(8);
    anchors.push_back({sorted.back().minuteOfDay - 1440, sorted.back().index});
    for (const Anchor& a : sorted)
    {
        anchors.push_back(a);
    }
    anchors.push_back({sorted.front().minuteOfDay + 1440, sorted.front().index});

    const int clampedHour = std::clamp(hour, 0, 23);
    const int clampedMin = std::clamp(minute, 0, 59);
    const int now = clampedHour * 60 + clampedMin;

    auto lerpByte = [](BYTE a, BYTE b, float t) -> BYTE
    {
        return static_cast<BYTE>(std::lround(
            static_cast<float>(a) + (static_cast<float>(b) - static_cast<float>(a)) * t));
    };
    auto lerpColor = [&](COLORREF a, COLORREF b, float t) -> COLORREF
    {
        return RGB(lerpByte(GetRValue(a), GetRValue(b), t),
                   lerpByte(GetGValue(a), GetGValue(b), t),
                   lerpByte(GetBValue(a), GetBValue(b), t));
    };
    auto effectiveMiddle = [&](const ClockTimeTheme& th) -> COLORREF
    {
        return th.useMiddle ? th.middle : lerpColor(th.top, th.bottom, 0.5f);
    };

    for (size_t i = 0; i + 1 < anchors.size(); ++i)
    {
        if (now >= anchors[i].minuteOfDay && now <= anchors[i + 1].minuteOfDay)
        {
            const float span = static_cast<float>(
                anchors[i + 1].minuteOfDay - anchors[i].minuteOfDay);
            const float t = span > 0.0f
                ? ClampF(static_cast<float>(now - anchors[i].minuteOfDay) / span, 0.0f, 1.0f)
                : 0.0f;
            const ClockTimeTheme& a = themes[anchors[i].index];
            const ClockTimeTheme& b = themes[anchors[i + 1].index];
            ClockTimeTheme out;
            out.startMinute = now;
            out.top = lerpColor(a.top, b.top, t);
            out.useMiddle = a.useMiddle || b.useMiddle;
            out.middle = lerpColor(effectiveMiddle(a), effectiveMiddle(b), t);
            out.bottom = lerpColor(a.bottom, b.bottom, t);
            out.text = lerpColor(a.text, b.text, t);
            out.border = lerpColor(a.border, b.border, t);
            return out;
        }
    }
    return themes[sorted.back().index];
}

std::wstring WindowsExplorerPath()
{
    wchar_t dir[MAX_PATH]{};
    const UINT len = GetWindowsDirectoryW(dir, ARRAYSIZE(dir));
    if (len == 0 || len >= ARRAYSIZE(dir))
    {
        return L"C:\\Windows\\explorer.exe";
    }
    std::wstring path(dir, len);
    if (!path.empty() && path.back() != L'\\')
    {
        path.push_back(L'\\');
    }
    path += L"explorer.exe";
    return path;
}

std::vector<std::wstring> QueryOpenExplorerFolders()
{
    std::vector<std::wstring> folders;
    ComPtr<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&shellWindows)))
        || !shellWindows)
    {
        return folders;
    }

    long count = 0;
    if (FAILED(shellWindows->get_Count(&count)) || count <= 0)
    {
        return folders;
    }

    for (long i = 0; i < count; ++i)
    {
        VARIANT index{};
        index.vt = VT_I4;
        index.lVal = i;

        ComPtr<IDispatch> disp;
        if (FAILED(shellWindows->Item(index, &disp)) || !disp)
        {
            continue;
        }

        ComPtr<IWebBrowserApp> browser;
        if (FAILED(disp->QueryInterface(IID_PPV_ARGS(&browser))) || !browser)
        {
            continue;
        }

        BSTR url = nullptr;
        if (FAILED(browser->get_LocationURL(&url)) || !url)
        {
            continue;
        }

        std::wstring urlStr(url, SysStringLen(url));
        SysFreeString(url);

        if (!StartsWithIgnoreCase(urlStr, L"file:"))
        {
            continue;
        }

        wchar_t pathBuf[4096]{};
        DWORD pathLen = ARRAYSIZE(pathBuf);
        if (SUCCEEDED(PathCreateFromUrlW(urlStr.c_str(), pathBuf, &pathLen, 0))
            && pathBuf[0] != L'\0')
        {
            std::wstring normalized = NormalizeFolderPath(pathBuf);
            if (!normalized.empty())
            {
                const bool exists = std::any_of(
                    folders.begin(), folders.end(),
                    [&](const std::wstring& existing)
                    {
                        return EqualsIgnoreCase(existing, normalized);
                    });
                if (!exists)
                {
                    folders.push_back(std::move(normalized));
                }
            }
        }
    }

    return folders;
}

std::vector<std::wstring> EnumerateRecentFolders(
    const std::vector<std::wstring>& trackedRecent, size_t limit)
{
    std::vector<std::wstring> result;
    if (limit == 0)
    {
        return result;
    }

    auto isUncPath = [](const std::wstring& p) -> bool
    {
        return p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\';
    };

    auto tryAdd = [&](std::wstring raw, bool allowUncWithoutStat)
    {
        if (result.size() >= limit || raw.empty())
        {
            return;
        }
        std::wstring normalized = NormalizeFolderPath(std::move(raw));
        if (normalized.empty())
        {
            return;
        }
        if (isUncPath(normalized))
        {
            if (!allowUncWithoutStat)
            {
                return;
            }
        }
        else if (!IsDirectoryPath(normalized))
        {
            return;
        }

        const bool dup = std::any_of(
            result.begin(), result.end(),
            [&](const std::wstring& existing)
            {
                return EqualsIgnoreCase(existing, normalized);
            });
        if (!dup)
        {
            result.push_back(std::move(normalized));
        }
    };

    // 1. Live currently open File Explorer windows.
    for (std::wstring& path : QueryOpenExplorerFolders())
    {
        tryAdd(std::move(path), true);
        if (result.size() >= limit) return result;
    }

    // 2. Recently observed/opened Explorer folders from this session.
    for (const std::wstring& path : trackedRecent)
    {
        tryAdd(path, true);
        if (result.size() >= limit) return result;
    }

    // 3. Windows Recent Items folder (*.lnk sorted by last write time desc).
    PWSTR recentDirRaw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Recent, 0, nullptr, &recentDirRaw))
        && recentDirRaw)
    {
        std::wstring recentDir = NormalizeFolderPath(recentDirRaw);
        CoTaskMemFree(recentDirRaw);

        struct RecentLnk
        {
            std::wstring filePath;
            ULONGLONG writeTime = 0;
        };
        std::vector<RecentLnk> links;

        std::wstring pattern = recentDir;
        if (!pattern.empty() && pattern.back() != L'\\')
        {
            pattern.push_back(L'\\');
        }
        pattern += L"*.lnk";

        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE)
        {
            do
            {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                {
                    continue;
                }
                ULARGE_INTEGER uli{};
                uli.LowPart = fd.ftLastWriteTime.dwLowDateTime;
                uli.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                std::wstring full = recentDir;
                if (!full.empty() && full.back() != L'\\')
                {
                    full.push_back(L'\\');
                }
                full += fd.cFileName;
                links.push_back({std::move(full), uli.QuadPart});
            }
            while (FindNextFileW(find, &fd));
            FindClose(find);
        }

        std::sort(links.begin(), links.end(),
                  [](const RecentLnk& a, const RecentLnk& b)
                  {
                      return a.writeTime > b.writeTime;
                  });

        ComPtr<IShellLinkW> shellLink;
        ComPtr<IPersistFile> persistFile;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr,
                                       CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&shellLink)))
            && shellLink
            && SUCCEEDED(shellLink->QueryInterface(IID_PPV_ARGS(&persistFile)))
            && persistFile)
        {
            const size_t maxScan = std::min<size_t>(links.size(), 60);
            for (size_t i = 0; i < maxScan && result.size() < limit; ++i)
            {
                if (FAILED(persistFile->Load(links[i].filePath.c_str(), STGM_READ)))
                {
                    continue;
                }
                wchar_t target[MAX_PATH]{};
                if (SUCCEEDED(shellLink->GetPath(target, ARRAYSIZE(target),
                                                 nullptr, SLGP_RAWPATH))
                    && target[0] != L'\0')
                {
                    tryAdd(target, false);
                }
                else
                {
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(shellLink->GetIDList(&pidl)) && pidl)
                    {
                        if (SHGetPathFromIDListW(pidl, target) && target[0] != L'\0')
                        {
                            tryAdd(target, false);
                        }
                        CoTaskMemFree(pidl);
                    }
                }
            }
        }
    }
    if (result.size() >= limit) return result;

    // 4. Windows Explorer Jump List via IApplicationDocumentLists (Recent, then Frequent).
    ComPtr<IApplicationDocumentLists> docLists;
    if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationDocumentLists, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&docLists)))
        && docLists)
    {
        if (SUCCEEDED(docLists->SetAppID(L"Microsoft.Windows.Explorer")))
        {
            const APPDOCLISTTYPE listTypes[2] = {ADLT_RECENT, ADLT_FREQUENT};
            for (APPDOCLISTTYPE listType : listTypes)
            {
                if (result.size() >= limit) break;
                ComPtr<IObjectArray> items;
                if (FAILED(docLists->GetList(listType, 16, IID_PPV_ARGS(&items)))
                    || !items)
                {
                    continue;
                }
                UINT count = 0;
                items->GetCount(&count);
                for (UINT i = 0; i < count && result.size() < limit; ++i)
                {
                    ComPtr<IShellItem> shellItem;
                    if (SUCCEEDED(items->GetAt(i, IID_PPV_ARGS(&shellItem)))
                        && shellItem)
                    {
                        PWSTR fsPath = nullptr;
                        if (SUCCEEDED(shellItem->GetDisplayName(
                                SIGDN_FILESYSPATH, &fsPath))
                            && fsPath)
                        {
                            tryAdd(fsPath, false);
                            CoTaskMemFree(fsPath);
                        }
                        continue;
                    }
                    ComPtr<IShellLinkW> link;
                    if (SUCCEEDED(items->GetAt(i, IID_PPV_ARGS(&link))) && link)
                    {
                        wchar_t target[MAX_PATH]{};
                        if (SUCCEEDED(link->GetPath(target, ARRAYSIZE(target),
                                                    nullptr, SLGP_RAWPATH))
                            && target[0] != L'\0')
                        {
                            tryAdd(target, false);
                        }
                    }
                }
            }
        }
    }
    if (result.size() >= limit) return result;

    // 5. Fallback: Windows Quick Access folders (non-default folders first).
    PIDLIST_ABSOLUTE qaPidl = nullptr;
    if (SUCCEEDED(SHParseDisplayName(
            L"shell:::{679f85cb-0220-4080-b29b-5540cc05aab6}",
            nullptr, &qaPidl, 0, nullptr))
        && qaPidl)
    {
        ComPtr<IShellFolder> desktop;
        ComPtr<IShellFolder> qaFolder;
        if (SUCCEEDED(SHGetDesktopFolder(&desktop)) && desktop
            && SUCCEEDED(desktop->BindToObject(qaPidl, nullptr,
                                               IID_PPV_ARGS(&qaFolder)))
            && qaFolder)
        {
            std::vector<std::wstring> defaultFolders;
            const KNOWNFOLDERID defaultIds[] = {
                FOLDERID_Desktop, FOLDERID_Downloads, FOLDERID_Documents,
                FOLDERID_Pictures, FOLDERID_Music, FOLDERID_Videos
            };
            for (const KNOWNFOLDERID& kf : defaultIds)
            {
                PWSTR p = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(kf, 0, nullptr, &p)) && p)
                {
                    defaultFolders.push_back(NormalizeFolderPath(p));
                    CoTaskMemFree(p);
                }
            }
            auto isDefaultFolder = [&](const std::wstring& p) -> bool
            {
                return std::any_of(
                    defaultFolders.begin(), defaultFolders.end(),
                    [&](const std::wstring& d) { return EqualsIgnoreCase(p, d); });
            };

            std::vector<std::wstring> nonDefaultQa;
            std::vector<std::wstring> defaultQa;
            ComPtr<IEnumIDList> enumerator;
            if (SUCCEEDED(qaFolder->EnumObjects(
                    nullptr, SHCONTF_FOLDERS, &enumerator))
                && enumerator)
            {
                PITEMID_CHILD child = nullptr;
                ULONG fetched = 0;
                while (enumerator->Next(1, &child, &fetched) == S_OK && fetched == 1)
                {
                    STRRET strret{};
                    wchar_t pathBuf[MAX_PATH]{};
                    if (SUCCEEDED(qaFolder->GetDisplayNameOf(
                            child, SHGDN_FORPARSING, &strret))
                        && SUCCEEDED(StrRetToBufW(
                            &strret, child, pathBuf, ARRAYSIZE(pathBuf)))
                        && pathBuf[0] != L'\0')
                    {
                        std::wstring norm = NormalizeFolderPath(pathBuf);
                        if (!norm.empty() && !isUncPath(norm) && IsDirectoryPath(norm))
                        {
                            if (isDefaultFolder(norm))
                            {
                                defaultQa.push_back(std::move(norm));
                            }
                            else
                            {
                                nonDefaultQa.push_back(std::move(norm));
                            }
                        }
                    }
                    CoTaskMemFree(child);
                }
            }

            for (std::wstring& p : nonDefaultQa)
            {
                tryAdd(std::move(p), false);
                if (result.size() >= limit) break;
            }
            for (std::wstring& p : defaultQa)
            {
                tryAdd(std::move(p), false);
                if (result.size() >= limit) break;
            }
        }
        CoTaskMemFree(qaPidl);
    }

    return result;
}

} // namespace ld
