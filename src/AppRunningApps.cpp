#include "AppInternal.h"
#include "GenieEffect.h"

namespace ld
{

void App::PollProcesses()
{
    RefreshClock();
    RefreshTrash();
    RefreshDownloadStack();
    if (config_.settings.genieMinimize && !exitRequested_)
    {
        HWND fg = GetForegroundWindow();
        if (fg && fg != window_.Handle())
        {
            GenieEffect::CaptureWindow(fg);
        }
    }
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
            snapshot.explorerFolders = QueryOpenExplorerFolders();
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

    for (auto it = snapshot.explorerFolders.rbegin();
         it != snapshot.explorerFolders.rend(); ++it)
    {
        RecordRecentExplorerFolder(*it);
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
                || ((item.kind == DockItemKind::SystemSettings
                     || item.kind == DockItemKind::FileExplorer)
                    && !item.windows.empty());
            if (isRunning != item.running)
            {
                item.running = isRunning;
                needsRender_ = true;
            }
            continue;
        }
        const size_t i = nextPin++;

        const bool sharedHost =
            AppLauncher::IsApplicationFrameHostPath(item.processName)
            || AppLauncher::IsApplicationFrameHostPath(item.resolvedPath);

        // Keep the black-dot contract useful: if the process scanner says an
        // app is running but the strict taskbar-window pass found nothing,
        // make one more pass for a normal visible top-level HWND. This gives
        // single-window/running pinned apps a DWM preview whenever Windows
        // exposes an actual window for them.
        // Shared UWP hosts (ApplicationFrameHost.exe) stay alive even after a
        // specific app is closed, so their running state must come strictly
        // from live uncloaked windows matched by AUMID.
        if (!sharedHost && running[i] && item.windows.empty())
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

        const bool isRunning = (!sharedHost && running[i]) || !item.windows.empty();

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
            || item->kind == DockItemKind::SystemSettings
            || item->kind == DockItemKind::FileExplorer)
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

        const std::wstring procNameForBuiltIn = window.path.empty()
            ? std::wstring() : GetFileName(window.path);
        if (EqualsIgnoreCase(procNameForBuiltIn, L"explorer.exe"))
        {
            for (auto& item : items_)
            {
                if (item->kind == DockItemKind::FileExplorer)
                {
                    return item.get();
                }
            }
        }

        const bool windowIsFrameHost =
            AppLauncher::IsApplicationFrameHostPath(window.path);
        const std::wstring id = MakeStableId(window.path);
        for (auto& item : items_)
        {
            if (item->kind != DockItemKind::Pinned)
            {
                continue;
            }

            const bool samePath = !windowIsFrameHost
                && (item->id == id
                    || EqualsIgnoreCase(item->targetPath, window.path)
                    || EqualsIgnoreCase(item->resolvedPath, window.path));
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

        const std::wstring exeName = GetFileName(group.path);
        const bool hostedShellApp =
            EqualsIgnoreCase(exeName, L"ApplicationFrameHost.exe");
        const bool sharedRuntimeHost =
            EqualsIgnoreCase(exeName, L"python.exe")
            || EqualsIgnoreCase(exeName, L"pythonw.exe")
            || EqualsIgnoreCase(exeName, L"java.exe")
            || EqualsIgnoreCase(exeName, L"javaw.exe")
            || EqualsIgnoreCase(exeName, L"javaws.exe")
            || EqualsIgnoreCase(exeName, L"wscript.exe")
            || EqualsIgnoreCase(exeName, L"cscript.exe")
            || EqualsIgnoreCase(exeName, L"mshta.exe")
            || EqualsIgnoreCase(exeName, L"electron.exe");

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
        else if (sharedRuntimeHost)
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
        else if (!hostedShellApp)
        {
            // Ordinary Win32 apps (e.g. Adobe Photoshop, Premiere, Chrome) often
            // set a 16x16 or 32x32 WM_SETICON on their window. Always prefer
            // the high-resolution EXE/Shell icon and only fall back to HICON.
            if (identityChanged || !item->iconSource || item->runtimeWindowIconLoaded)
            {
                AppInfo refreshed = icons_.Inspect(group.path, 256);
                if (refreshed.icon)
                {
                    item->iconSource = refreshed.icon;
                    item->runtimeWindowIconLoaded = false;
                    item->icon.Reset();
                    item->iconBitmapScale = 0.0f;
                    item->iconCornerFraction = -1.0f;
                }
                else if (!item->iconSource && !item->windows.empty())
                {
                    if (ComPtr<IWICBitmap> windowIcon =
                            icons_.LoadWindowIcon(item->windowHandle, 256))
                    {
                        item->iconSource = std::move(windowIcon);
                        item->runtimeWindowIconLoaded = true;
                        item->icon.Reset();
                        item->iconBitmapScale = 0.0f;
                        item->iconCornerFraction = -1.0f;
                    }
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

        const std::wstring exeName = GetFileName(group.path);
        const bool hostedShellApp =
            EqualsIgnoreCase(exeName, L"ApplicationFrameHost.exe");
        const bool sharedRuntimeHost =
            EqualsIgnoreCase(exeName, L"python.exe")
            || EqualsIgnoreCase(exeName, L"pythonw.exe")
            || EqualsIgnoreCase(exeName, L"java.exe")
            || EqualsIgnoreCase(exeName, L"javaw.exe")
            || EqualsIgnoreCase(exeName, L"javaws.exe")
            || EqualsIgnoreCase(exeName, L"wscript.exe")
            || EqualsIgnoreCase(exeName, L"cscript.exe")
            || EqualsIgnoreCase(exeName, L"mshta.exe")
            || EqualsIgnoreCase(exeName, L"electron.exe");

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

        if (sharedRuntimeHost && !group.windows.empty())
        {
            item->iconSource = icons_.LoadWindowIcon(
                group.windows.front().hwnd, 256, true);
            item->runtimeWindowIconLoaded =
                static_cast<bool>(item->iconSource);
        }

        if (!item->iconSource)
        {
            // Ordinary Win32 apps use the high-resolution EXE resource icon.
            item->iconSource = info.icon;
            item->runtimeWindowIconLoaded = false;
        }

        if (!item->iconSource && !hostedShellApp && !group.windows.empty())
        {
            item->iconSource = icons_.LoadWindowIcon(
                group.windows.front().hwnd, 256);
            item->runtimeWindowIconLoaded =
                static_cast<bool>(item->iconSource);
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

    auto parseUnreadCount = [](const std::wstring& title) -> int
    {
        if (title.empty())
        {
            return 0;
        }
        auto extractBracketed = [](const std::wstring& s, size_t openPos,
                                   wchar_t closeCh) -> int
        {
            size_t pos = openPos + 1;
            int val = 0;
            bool hasDigit = false;
            while (pos < s.size() && s[pos] >= L'0' && s[pos] <= L'9')
            {
                val = (std::min)(999, val * 10 + (s[pos] - L'0'));
                hasDigit = true;
                ++pos;
            }
            if (!hasDigit)
            {
                return 0;
            }
            if (pos < s.size() && s[pos] == L'+')
            {
                ++pos;
            }
            if (pos < s.size() && s[pos] == closeCh)
            {
                return val;
            }
            return 0;
        };

        // Leading "(3) ..." or "[5] ..." (Chrome, Gmail, Slack, Discord, Teams).
        size_t first = 0;
        while (first < title.size() && title[first] == L' ')
        {
            ++first;
        }
        if (first < title.size())
        {
            if (title[first] == L'(')
            {
                const int n = extractBracketed(title, first, L')');
                if (n > 0) return n;
            }
            else if (title[first] == L'[')
            {
                const int n = extractBracketed(title, first, L']');
                if (n > 0) return n;
            }
        }

        // Trailing "... (3)" or "...（5）" (WeChat, DingTalk, QQ, etc.).
        size_t end = title.size();
        while (end > 0 && title[end - 1] == L' ')
        {
            --end;
        }
        if (end >= 3)
        {
            const wchar_t last = title[end - 1];
            const wchar_t openCh = last == L')' ? L'('
                : (last == L'\uFF09' ? L'\uFF08' : L'\0');
            if (openCh != L'\0')
            {
                const size_t openPos = title.rfind(openCh, end - 2);
                if (openPos != std::wstring::npos && end - openPos <= 7)
                {
                    const int n = extractBracketed(title, openPos, last);
                    if (n > 0) return n;
                }
            }
        }
        return 0;
    };

    for (auto& item : items_)
    {
        int unread = 0;
        for (const DockWindowEntry& w : item->windows)
        {
            unread = (std::max)(unread, parseUnreadCount(w.title));
        }
        if (item->unreadCount != unread)
        {
            item->unreadCount = unread;
            contentChanged = true;
        }
    }

    RebuildItemPointers();
    if (restoredPinnedIdentity)
    {
        SaveConfiguration();
    }

    if (geometryChanged)
    {
        pressedIndex_ = -1;
        // An external file drag or collection drag-out keeps following its preview item.
        if (externalDragActive_)
        {
            draggingIndex_ = FindItemIndex(items_, kExternalDragPreviewId);
        }
        else if (collectionDragOutActive_)
        {
            draggingIndex_ = FindItemIndex(items_, kCollectionDragOutId);
        }
        else
        {
            draggingIndex_ = -1;
        }
        if (externalDragActive_ || collectionDragOutActive_)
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

    if (!wasAttention || shouldBounce)
    {
        needsRender_ = true;
        WakeAnimation();
    }

    if (config_.settings.blockBottomTaskbar && (!wasAttention || shouldBounce))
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

    if (config_.settings.genieMinimize && !exitRequested_
        && hwnd != window_.Handle())
    {
        GenieEffect::CaptureWindow(hwnd);
    }

    if (DockItem* item = FindItemForWindow(hwnd))
    {
        if (item->hasAttention)
        {
            ClearItemAttention(*item);
        }
    }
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
                if (item->kind == DockItemKind::FileExplorer
                    && EqualsIgnoreCase(GetFileName(window.path), L"explorer.exe"))
                {
                    return true;
                }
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

void App::RecordRecentExplorerFolder(const std::wstring& path)
{
    std::wstring normalized = NormalizeFolderPath(path);
    if (normalized.empty())
    {
        return;
    }

    std::erase_if(recentExplorerFolders_, [&](const std::wstring& existing)
    {
        return EqualsIgnoreCase(existing, normalized);
    });
    recentExplorerFolders_.insert(recentExplorerFolders_.begin(),
                                  std::move(normalized));
    if (recentExplorerFolders_.size() > 16)
    {
        recentExplorerFolders_.resize(16);
    }
}

void App::AddRunningApplication(size_t index)
{
    if (index < menuRunningCandidates_.size())
    {
        AddApplication(menuRunningCandidates_[index]);
    }
}


} // namespace ld
