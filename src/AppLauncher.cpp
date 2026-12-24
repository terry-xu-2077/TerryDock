#include "AppLauncher.h"

#include <dwmapi.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include "DockWindow.h"
#include "Utils.h"

#include <algorithm>
#include <vector>

namespace ld
{

namespace
{

struct WindowSearch
{
    std::wstring processName;
    HWND foreground = nullptr;
    HWND candidate = nullptr;
    HWND minimized = nullptr;
};

struct ActivationRequest
{
    HWND target = nullptr;
};

struct QuitRequest
{
    std::vector<HWND> windows;
    std::wstring processName;
};

struct VisiblePidWindowSearch
{
    const std::vector<DWORD>* pids = nullptr;
    bool found = false;
};

BOOL CALLBACK FindVisibleWindowForPids(HWND hwnd, LPARAM parameter)
{
    auto* search = reinterpret_cast<VisiblePidWindowSearch*>(parameter);
    if (!search || !search->pids || !IsWindowVisible(hwnd))
    {
        return TRUE;
    }

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
    {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0
        && std::find(search->pids->begin(), search->pids->end(), pid)
            != search->pids->end())
    {
        search->found = true;
        return FALSE;
    }

    return TRUE;
}

struct PostClosePidSearch
{
    const std::vector<DWORD>* pids = nullptr;
};

BOOL CALLBACK PostCloseToPidWindow(HWND hwnd, LPARAM parameter)
{
    auto* search = reinterpret_cast<PostClosePidSearch*>(parameter);
    if (!search || !search->pids || !IsWindowVisible(hwnd))
    {
        return TRUE;
    }

    if (GetWindow(hwnd, GW_OWNER) != nullptr)
    {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0
        && std::find(search->pids->begin(), search->pids->end(), pid)
            != search->pids->end())
    {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }

    return TRUE;
}

DWORD WINAPI QuitApplicationWorker(LPVOID parameter)
{
    auto* request = static_cast<QuitRequest*>(parameter);
    if (!request)
    {
        return 0;
    }

    const bool protectedShell =
        EqualsIgnoreCase(request->processName, L"explorer.exe")
        || EqualsIgnoreCase(request->processName, L"ApplicationFrameHost.exe");

    std::vector<DWORD> targetPids;
    const DWORD selfPid = GetCurrentProcessId();
    auto addPid = [&](DWORD pid)
    {
        if (pid != 0 && pid != selfPid
            && std::find(targetPids.begin(), targetPids.end(), pid)
                == targetPids.end())
        {
            targetPids.push_back(pid);
        }
    };

    bool postedAny = false;
    for (HWND hwnd : request->windows)
    {
        if (!hwnd || !IsWindow(hwnd))
        {
            continue;
        }

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        addPid(pid);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        postedAny = true;
    }

    if (protectedShell)
    {
        delete request;
        return 0;
    }

    if (!request->processName.empty())
    {
        const std::wstring targetName = GetFileName(request->processName);
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot != INVALID_HANDLE_VALUE)
        {
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry))
            {
                do
                {
                    if (EqualsIgnoreCase(entry.szExeFile, targetName))
                    {
                        addPid(entry.th32ProcessID);
                    }
                }
                while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);
        }
    }

    if (!postedAny && !targetPids.empty())
    {
        PostClosePidSearch closeSearch;
        closeSearch.pids = &targetPids;
        EnumWindows(PostCloseToPidWindow,
                    reinterpret_cast<LPARAM>(&closeSearch));
    }

    if (!targetPids.empty())
    {
        Sleep(800);

        VisiblePidWindowSearch visibleSearch;
        visibleSearch.pids = &targetPids;
        EnumWindows(FindVisibleWindowForPids,
                    reinterpret_cast<LPARAM>(&visibleSearch));

        if (!visibleSearch.found)
        {
            for (DWORD pid : targetPids)
            {
                HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
                if (process)
                {
                    TerminateProcess(process, 0);
                    CloseHandle(process);
                }
            }
        }
    }

    delete request;
    return 0;
}

size_t WindowsAppsPackageStart(const std::wstring& path)
{
    constexpr wchar_t kWindowsApps[] = L"\\WindowsApps\\";
    constexpr size_t markerSize = ARRAYSIZE(kWindowsApps) - 1;
    for (size_t i = 0; i + markerSize < path.size(); ++i)
    {
        if (_wcsnicmp(path.c_str() + i, kWindowsApps, markerSize) == 0)
        {
            return i + markerSize;
        }
    }
    return std::wstring::npos;
}

std::wstring PackageFamilyFromExecutable(const std::wstring& path)
{
    // The folder directly beneath WindowsApps is the MSIX package full name.
    // Let Windows convert that into a stable family name, without guessing
    // publisher IDs or a manifest Application.Id.
    const size_t packageStart = WindowsAppsPackageStart(path);
    if (packageStart == std::wstring::npos)
    {
        return {};
    }

    const size_t packageEnd = path.find(L'\\', packageStart);
    if (packageEnd == std::wstring::npos || packageEnd == packageStart)
    {
        return {};
    }

    using PackageFamilyFromFullNameFn = LONG (WINAPI*)(PCWSTR, UINT32*, PWSTR);
    static const auto familyFromFullName = []() -> PackageFamilyFromFullNameFn
    {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        return kernel
            ? reinterpret_cast<PackageFamilyFromFullNameFn>(
                  GetProcAddress(kernel, "PackageFamilyNameFromFullName"))
            : nullptr;
    }();
    if (!familyFromFullName)
    {
        return {};
    }

    const std::wstring fullName =
        path.substr(packageStart, packageEnd - packageStart);
    UINT32 length = 0;
    if (familyFromFullName(fullName.c_str(), &length, nullptr)
            != ERROR_INSUFFICIENT_BUFFER || length <= 1)
    {
        return {};
    }

    std::wstring family(length, L'\0');
    if (familyFromFullName(fullName.c_str(), &length, family.data())
        != ERROR_SUCCESS)
    {
        return {};
    }
    family.resize(wcslen(family.c_str()));
    return family;
}

bool IsIdFromPackageFamily(const std::wstring& family,
                           const std::wstring& appUserModelId)
{
    return !family.empty()
        && appUserModelId.size() > family.size() + 1
        && appUserModelId[family.size()] == L'!'
        && _wcsnicmp(appUserModelId.c_str(),
                      family.c_str(), family.size()) == 0;
}

std::wstring ShellApplicationId(IShellItem* item)
{
    if (!item)
    {
        return {};
    }

    static const PROPERTYKEY appUserModelIdKey =
    {
        {0x9F4C2855, 0x9F79, 0x4B39,
         {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
        5
    };
    ComPtr<IShellItem2> item2;
    if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(item2.AddressOf()))))
    {
        PWSTR identity = nullptr;
        if (SUCCEEDED(item2->GetString(appUserModelIdKey, &identity))
            && identity)
        {
            const std::wstring result(identity);
            CoTaskMemFree(identity);
            if (result.find(L'!') != std::wstring::npos)
            {
                return result;
            }
        }
        else if (identity)
        {
            CoTaskMemFree(identity);
        }
    }

    // Some AppsFolder providers expose the AUMID only as their parsing name.
    const SIGDN nameKinds[] = {
        SIGDN_PARENTRELATIVEPARSING,
        SIGDN_DESKTOPABSOLUTEPARSING,
    };
    for (SIGDN kind : nameKinds)
    {
        PWSTR parsingName = nullptr;
        if (FAILED(item->GetDisplayName(kind, &parsingName)) || !parsingName)
        {
            continue;
        }
        const std::wstring name(parsingName);
        CoTaskMemFree(parsingName);
        const size_t slash = name.find_last_of(L"\\/");
        const std::wstring candidate = slash == std::wstring::npos
            ? name : name.substr(slash + 1);
        if (candidate.find(L'!') != std::wstring::npos)
        {
            return candidate;
        }
    }
    return {};
}

ComPtr<IEnumShellItems> OpenAppsFolderEnumerator()
{
    static const GUID kAppsFolderId = {
        0x1e87508d, 0x89c2, 0x42f0,
        {0x8a, 0x7e, 0x64, 0x5a, 0x0f, 0x50, 0xca, 0x58}
    };
    ComPtr<IShellItem> folder;
    if (FAILED(SHGetKnownFolderItem(
            kAppsFolderId, KF_FLAG_DEFAULT, nullptr,
            IID_PPV_ARGS(folder.AddressOf())))
        || !folder)
    {
        if (FAILED(SHCreateItemFromParsingName(
                L"shell:AppsFolder", nullptr,
                IID_PPV_ARGS(folder.AddressOf())))
            || !folder)
        {
            return {};
        }
    }

    ComPtr<IEnumShellItems> enumerator;
    if (FAILED(folder->BindToHandler(
            nullptr, BHID_EnumItems, IID_PPV_ARGS(enumerator.AddressOf()))))
    {
        return {};
    }
    return enumerator;
}

std::wstring FindRegisteredPackageAppId(const std::wstring& family)
{
    if (family.empty())
    {
        return {};
    }

    ComPtr<IEnumShellItems> enumerator = OpenAppsFolderEnumerator();
    if (!enumerator)
    {
        return {};
    }

    std::wstring matched;
    for (;;)
    {
        ComPtr<IShellItem> item;
        ULONG fetched = 0;
        if (enumerator->Next(1, item.AddressOf(), &fetched) != S_OK
            || fetched != 1)
        {
            break;
        }

        const std::wstring candidate = ShellApplicationId(item.Get());
        if (!IsIdFromPackageFamily(family, candidate))
        {
            continue;
        }

        // A package may expose multiple applications. Do not silently choose
        // the wrong one when repairing a pre-existing path-only Dock pin.
        if (!matched.empty() && !EqualsIgnoreCase(matched, candidate))
        {
            return {};
        }
        matched = candidate;
    }
    return matched;
}

DWORD WINAPI ActivateWindowWorker(void* parameter)
{
    std::unique_ptr<ActivationRequest> request(
        static_cast<ActivationRequest*>(parameter));
    if (!request || !request->target || !IsWindow(request->target))
    {
        return 0;
    }

    const HWND target = request->target;

    // Queue visibility changes first. These calls never wait on the target
    // UI thread, so even a busy/hung application cannot stall LightDock.
    if (IsIconic(target))
    {
        ShowWindowAsync(target, SW_RESTORE);
    }
    else if (IsZoomed(target))
    {
        ShowWindowAsync(target, SW_SHOWMAXIMIZED);
    }
    else
    {
        ShowWindowAsync(target, SW_SHOW);
    }

    const HWND foreground = GetForegroundWindow();
    const DWORD currentThread = GetCurrentThreadId();
    const DWORD targetThread = GetWindowThreadProcessId(target, nullptr);
    const DWORD foregroundThread = foreground
        ? GetWindowThreadProcessId(foreground, nullptr) : 0;

    const bool attachForeground =
        foregroundThread != 0
        && foregroundThread != currentThread
        && AttachThreadInput(
            currentThread, foregroundThread, TRUE) != FALSE;

    const bool attachTarget =
        targetThread != 0
        && targetThread != currentThread
        && targetThread != foregroundThread
        && AttachThreadInput(
            currentThread, targetThread, TRUE) != FALSE;

    // This is the exact HWND represented by the clicked preview card.
    // Perform the stronger foreground sequence off LightDock's UI thread so
    // multi-window apps reliably switch to the requested window without
    // making the Dock depend on that application's responsiveness.
    BringWindowToTop(target);
    SetWindowPos(
        target, HWND_TOP,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW
            | SWP_ASYNCWINDOWPOS);
    SetForegroundWindow(target);
    SetActiveWindow(target);

    if (attachTarget)
    {
        AttachThreadInput(currentThread, targetThread, FALSE);
    }
    if (attachForeground)
    {
        AttachThreadInput(currentThread, foregroundThread, FALSE);
    }

    if (GetForegroundWindow() != target)
    {
        using SwitchToThisWindowFn = void (WINAPI*)(HWND, BOOL);
        static SwitchToThisWindowFn switchToThisWindow = []()
            -> SwitchToThisWindowFn
        {
            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            return user32
                ? reinterpret_cast<SwitchToThisWindowFn>(
                    GetProcAddress(user32, "SwitchToThisWindow"))
                : nullptr;
        }();

        if (switchToThisWindow)
        {
            switchToThisWindow(target, TRUE);
        }
        else
        {
            FLASHWINFO flash{};
            flash.cbSize = sizeof(flash);
            flash.hwnd = target;
            flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
            flash.uCount = 2;
            FlashWindowEx(&flash);
        }
    }

    // AttachThreadInput temporarily shares input state with the target
    // application. If that app happens to be busy during activation Windows
    // can leave its wait/app-starting cursor visible under the pointer even
    // though LightDock itself is responsive. Once the queues are detached,
    // explicitly restore the normal arrow; the foreground app can still set
    // its own cursor on the next real mouse move if appropriate.
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));

    return 0;
}

std::wstring WindowExecutable(HWND hwnd)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};

    wchar_t path[32768];
    DWORD length = ARRAYSIZE(path);
    const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    return ok ? std::wstring(path, length) : std::wstring{};
}

struct WeChatSearch
{
    const std::wstring& executable;
    HWND main = nullptr;
};

BOOL CALLBACK FindWeChatWindow(HWND hwnd, LPARAM parameter)
{
    auto& search = *reinterpret_cast<WeChatSearch*>(parameter);
    wchar_t name[128]{};
    GetClassNameW(hwnd, name, ARRAYSIZE(name));
    const std::wstring_view cls(name);
    const bool qt = cls.starts_with(L"Qt") && cls.ends_with(L"QWindowIcon");
    if ((!qt && cls != L"WeChatMainWndForPC") || GetWindow(hwnd, GW_OWNER)
        || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
    {
        return TRUE;
    }

    if (qt)
    {
        // Weixin 4 keeps its small login window alive in the same process
        // with the same Qt class. Check the normal size even when minimized.
        wchar_t title[64]{};
        GetWindowTextW(hwnd, title, ARRAYSIZE(title));
        if (wcscmp(title, L"微信") != 0 && !EqualsIgnoreCase(title, L"Weixin")
            && !EqualsIgnoreCase(title, L"WeChat"))
        {
            return TRUE;
        }

        WINDOWPLACEMENT placement{};
        placement.length = sizeof(placement);
        if (!GetWindowPlacement(hwnd, &placement)) return TRUE;

        const int dpi = DockWindow::QueryDpi(hwnd);
        const RECT& rect = placement.rcNormalPosition;
        if (rect.right - rect.left < MulDiv(420, dpi, 96)
            || rect.bottom - rect.top < MulDiv(320, dpi, 96))
        {
            return TRUE;
        }
    }

    if (!EqualsIgnoreCase(WindowExecutable(hwnd), search.executable)) return TRUE;

    // Preserve Z order among visible sessions, then try a tray-hidden main.
    const bool visible = IsWindowVisible(hwnd) != FALSE;
    if (!search.main || visible) search.main = hwnd;
    return !visible;
}

BOOL CALLBACK FindApplicationWindow(HWND hwnd, LPARAM parameter)
{
    auto* search = reinterpret_cast<WindowSearch*>(parameter);
    if (!search || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)
        || hwnd == GetShellWindow())
    {
        return TRUE;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0)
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

    wchar_t title[512]{};
    if (GetWindowTextW(hwnd, title, ARRAYSIZE(title)) <= 0)
    {
        return TRUE;
    }

    if (EqualsIgnoreCase(search->processName, L"explorer.exe"))
    {
        wchar_t className[128]{};
        GetClassNameW(hwnd, className, ARRAYSIZE(className));
        if (wcscmp(className, L"CabinetWClass") != 0
            && wcscmp(className, L"ExploreWClass") != 0)
        {
            return TRUE;
        }
    }

    if (!EqualsIgnoreCase(GetFileName(WindowExecutable(hwnd)), search->processName))
    {
        return TRUE;
    }

    if (hwnd == search->foreground)
    {
        search->candidate = hwnd;
        return FALSE;
    }

    if (IsIconic(hwnd))
    {
        search->minimized = hwnd;
    }
    else if (!search->candidate)
    {
        search->candidate = hwnd;
    }
    return TRUE;
}

} // namespace

bool AppLauncher::ActivateWindow(HWND target)
{
    if (!target || !IsWindow(target))
    {
        return false;
    }

    auto* request = new (std::nothrow) ActivationRequest{};
    if (!request)
    {
        return false;
    }
    request->target = target;

    // Use a system worker thread for exact-window activation. The old
    // fully-async foreground sequence returned immediately but was too weak
    // for minimized/multi-window applications; doing the robust sequence on
    // the Dock UI thread fixed activation but let a busy application freeze
    // the Dock. This keeps both properties.
    if (!QueueUserWorkItem(
            ActivateWindowWorker,
            request,
            WT_EXECUTELONGFUNCTION))
    {
        delete request;

        // Last-resort non-blocking fallback.
        if (IsIconic(target))
        {
            ShowWindowAsync(target, SW_RESTORE);
        }
        else
        {
            ShowWindowAsync(target, SW_SHOW);
        }
        SetForegroundWindow(target);
        return true;
    }

    return true;
}

HWND AppLauncher::FindWeChatMainWindow(const std::wstring& executable)
{
    const auto file = GetFileName(executable);
    if (!EqualsIgnoreCase(file, L"Weixin.exe") && !EqualsIgnoreCase(file, L"WeChat.exe"))
    {
        return nullptr;
    }

    WeChatSearch search{executable};
    EnumWindows(FindWeChatWindow, reinterpret_cast<LPARAM>(&search));
    return search.main;
}

HWND AppLauncher::FindRunningWindow(const std::wstring& processName)
{
    if (processName.empty())
    {
        return nullptr;
    }

    WindowSearch search;
    search.processName = GetFileName(processName);
    search.foreground = GetForegroundWindow();
    EnumWindows(FindApplicationWindow, reinterpret_cast<LPARAM>(&search));

    return search.minimized ? search.minimized : search.candidate;
}

bool AppLauncher::ActivateRunningWindow(const std::wstring& processName)
{
    return ActivateWindow(FindRunningWindow(processName));
}

bool AppLauncher::IsPackagedApplicationPath(const std::wstring& path)
{
    // Avoid launching a protected WindowsApps executable directly even when
    // package metadata is temporarily unavailable (update/uninstall race).
    return WindowsAppsPackageStart(path) != std::wstring::npos;
}

bool AppLauncher::IsApplicationFrameHostPath(const std::wstring& path)
{
    return EqualsIgnoreCase(GetFileName(path), L"ApplicationFrameHost.exe");
}

bool AppLauncher::MatchesPackagedAppId(const std::wstring& path,
                                       const std::wstring& appUserModelId)
{
    return IsIdFromPackageFamily(
        PackageFamilyFromExecutable(path), appUserModelId);
}

std::wstring AppLauncher::ResolvePackagedAppId(const std::wstring& path)
{
    return FindRegisteredPackageAppId(PackageFamilyFromExecutable(path));
}

std::wstring AppLauncher::ResolvePackagedAppIdByName(const std::wstring& displayName)
{
    if (displayName.empty())
    {
        return {};
    }

    ComPtr<IEnumShellItems> enumerator = OpenAppsFolderEnumerator();
    if (!enumerator)
    {
        return {};
    }

    for (;;)
    {
        ComPtr<IShellItem> item;
        ULONG fetched = 0;
        if (enumerator->Next(1, item.AddressOf(), &fetched) != S_OK
            || fetched != 1)
        {
            break;
        }

        PWSTR itemName = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &itemName))
            && itemName)
        {
            const bool matched = EqualsIgnoreCase(itemName, displayName);
            CoTaskMemFree(itemName);
            if (matched)
            {
                const std::wstring appId = ShellApplicationId(item.Get());
                if (!appId.empty())
                {
                    return appId;
                }
            }
        }
    }
    return {};
}

bool AppLauncher::LaunchPackagedApp(const std::wstring& appUserModelId,
                                    const std::wstring& arguments)
{
    if (appUserModelId.empty())
    {
        return false;
    }

    ComPtr<IApplicationActivationManager> manager;
    if (FAILED(CoCreateInstance(
            CLSID_ApplicationActivationManager, nullptr,
            CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(manager.AddressOf()))))
    {
        return false;
    }

    DWORD processId = 0;
    return SUCCEEDED(manager->ActivateApplication(
        appUserModelId.c_str(),
        arguments.empty() ? nullptr : arguments.c_str(),
        AO_NONE, &processId));
}

bool AppLauncher::Launch(const std::wstring& path, const std::wstring& arguments)
{
    if (path.empty())
    {
        return false;
    }

    const std::wstring workingDirectory = GetParentDirectory(path);

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    // Keep the shell UI enabled so Windows can explain missing file
    // associations or an unavailable script runtime to the user.
    // Allow the shell to complete activation/DDE work asynchronously.
    // SEE_MASK_NOASYNC can make the Dock wait behind a busy application.
    info.fMask = SEE_MASK_ASYNCOK | SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"open";
    info.lpFile = path.c_str();
    info.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    info.lpDirectory = workingDirectory.empty() ? nullptr : workingDirectory.c_str();
    info.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&info))
    {
        return false;
    }

    if (info.hProcess)
    {
        CloseHandle(info.hProcess);
    }

    return true;
}

bool AppLauncher::Open(const std::wstring& path)
{
    return Launch(path, std::wstring());
}

bool AppLauncher::RevealInExplorer(const std::wstring& path)
{
    if (path.empty())
    {
        return false;
    }

    PIDLIST_ABSOLUTE item = nullptr;
    SFGAOF attributes = 0;
    if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &item,
                                  0, &attributes))
        || !item)
    {
        return false;
    }

    PIDLIST_ABSOLUTE folder = ILClone(item);
    if (!folder)
    {
        CoTaskMemFree(item);
        return false;
    }

    PCUITEMID_CHILD child = ILFindLastID(item);
    if (!child || !ILRemoveLastID(folder))
    {
        CoTaskMemFree(folder);
        CoTaskMemFree(item);
        return false;
    }

    const HRESULT hr = SHOpenFolderAndSelectItems(folder, 1, &child, 0);

    CoTaskMemFree(folder);
    CoTaskMemFree(item);
    return SUCCEEDED(hr);
}

void AppLauncher::QuitApplication(const std::vector<HWND>& windows,
                                  const std::wstring& processName)
{
    auto* request = new (std::nothrow) QuitRequest{};
    if (!request)
    {
        return;
    }

    request->windows = windows;
    request->processName = processName;

    if (!QueueUserWorkItem(
            QuitApplicationWorker,
            request,
            WT_EXECUTELONGFUNCTION))
    {
        for (HWND hwnd : windows)
        {
            if (hwnd && IsWindow(hwnd))
            {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
        delete request;
    }
}

} // namespace ld
