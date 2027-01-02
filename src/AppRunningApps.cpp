#include "AppInternal.h"
#include "GenieEffect.h"
#include "NotificationBadges.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace ld
{

namespace
{

struct CachedWindowIdentity
{
    DWORD processId = 0;
    bool isShellUi = false;
    bool isFrameHost = false;
    std::wstring path;
    std::wstring appUserModelId;
    std::wstring applicationName;
};

std::mutex gWindowIdentityMutex;
std::unordered_map<HWND, CachedWindowIdentity> gWindowIdentityCache;

void EvictCachedWindowIdentity(HWND hwnd)
{
    if (!hwnd)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(gWindowIdentityMutex);
    gWindowIdentityCache.erase(hwnd);
}

std::wstring LocalNotificationsDir()
{
    DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (needed <= 1)
    {
        return {};
    }
    std::wstring buf(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(L"LOCALAPPDATA", buf.data(), needed);
    if (written == 0)
    {
        return {};
    }
    buf.resize(written);
    return buf + L"\\Microsoft\\Windows\\Notifications";
}

} // namespace

struct App::DirectoryWatchState
{
    std::wstring path;
    bool isToastDir = false;
    HWND notifyHwnd = nullptr;
    HANDLE changeHandle = INVALID_HANDLE_VALUE;
    PTP_WAIT wait = nullptr;
    std::atomic<bool> stopping{false};

    ~DirectoryWatchState()
    {
        Stop();
    }

    void Stop()
    {
        stopping.store(true, std::memory_order_release);
        if (wait)
        {
            SetThreadpoolWait(wait, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
            wait = nullptr;
        }
        if (changeHandle != INVALID_HANDLE_VALUE)
        {
            FindCloseChangeNotification(changeHandle);
            changeHandle = INVALID_HANDLE_VALUE;
        }
    }

    static VOID CALLBACK OnChanged(PTP_CALLBACK_INSTANCE,
                                   PVOID context,
                                   PTP_WAIT waitObj,
                                   TP_WAIT_RESULT)
    {
        auto* self = static_cast<DirectoryWatchState*>(context);
        if (!self || self->stopping.load(std::memory_order_acquire))
        {
            return;
        }
        if (self->changeHandle != INVALID_HANDLE_VALUE)
        {
            FindNextChangeNotification(self->changeHandle);
        }
        if (self->notifyHwnd && IsWindow(self->notifyHwnd))
        {
            PostMessageW(self->notifyHwnd, DockWindow::kDirectoryChanged,
                         self->isToastDir ? 1 : 0, 0);
        }
        if (!self->stopping.load(std::memory_order_acquire)
            && self->changeHandle != INVALID_HANDLE_VALUE)
        {
            SetThreadpoolWait(waitObj, self->changeHandle, nullptr);
        }
    }

    bool Start(const std::wstring& dirPath, bool toastDir, HWND targetHwnd)
    {
        path = NormalizeFolderPath(dirPath);
        isToastDir = toastDir;
        notifyHwnd = targetHwnd;
        if (path.empty() || !IsDirectoryPath(path))
        {
            return false;
        }

        const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME
            | FILE_NOTIFY_CHANGE_DIR_NAME
            | FILE_NOTIFY_CHANGE_LAST_WRITE
            | FILE_NOTIFY_CHANGE_SIZE;
        changeHandle = FindFirstChangeNotificationW(path.c_str(), FALSE, filter);
        if (changeHandle == INVALID_HANDLE_VALUE || !changeHandle)
        {
            changeHandle = INVALID_HANDLE_VALUE;
            return false;
        }

        wait = CreateThreadpoolWait(&DirectoryWatchState::OnChanged, this, nullptr);
        if (!wait)
        {
            FindCloseChangeNotification(changeHandle);
            changeHandle = INVALID_HANDLE_VALUE;
            return false;
        }
        SetThreadpoolWait(wait, changeHandle, nullptr);
        return true;
    }
};

struct App::PinnedProcessWatchState
{
    DWORD pid = 0;
    std::wstring lowerProcessName;
    HWND notifyHwnd = nullptr;
    HANDLE processHandle = nullptr;
    PTP_WAIT wait = nullptr;
    std::atomic<bool> stopping{false};

    ~PinnedProcessWatchState()
    {
        Stop();
    }

    void Stop()
    {
        stopping.store(true, std::memory_order_release);
        if (wait)
        {
            SetThreadpoolWait(wait, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
            wait = nullptr;
        }
        if (processHandle)
        {
            CloseHandle(processHandle);
            processHandle = nullptr;
        }
    }

    bool IsAlive() const
    {
        return processHandle
            && WaitForSingleObject(processHandle, 0) == WAIT_TIMEOUT;
    }

    static VOID CALLBACK OnExited(PTP_CALLBACK_INSTANCE,
                                  PVOID context,
                                  PTP_WAIT,
                                  TP_WAIT_RESULT)
    {
        auto* self = static_cast<PinnedProcessWatchState*>(context);
        if (!self || self->stopping.load(std::memory_order_acquire))
        {
            return;
        }
        if (self->notifyHwnd && IsWindow(self->notifyHwnd))
        {
            PostMessageW(self->notifyHwnd, DockWindow::kProcessExited, 0, 0);
        }
    }

    bool Start(DWORD targetPid, std::wstring lowerName, HWND targetHwnd)
    {
        pid = targetPid;
        lowerProcessName = std::move(lowerName);
        notifyHwnd = targetHwnd;
        processHandle = OpenProcess(SYNCHRONIZE, FALSE, targetPid);
        if (!processHandle)
        {
            return false;
        }
        if (WaitForSingleObject(processHandle, 0) != WAIT_TIMEOUT)
        {
            CloseHandle(processHandle);
            processHandle = nullptr;
            return false;
        }
        wait = CreateThreadpoolWait(&PinnedProcessWatchState::OnExited, this, nullptr);
        if (!wait)
        {
            CloseHandle(processHandle);
            processHandle = nullptr;
            return false;
        }
    SetThreadpoolWait(wait, processHandle, nullptr);
        return true;
    }
};

App::App() = default;
App::~App() = default;

void App::ClearDirectoryWatches()
{
    directoryWatches_.clear();
}

void App::SyncDirectoryWatches()
{
    if (exitRequested_ || !window_.Handle())
    {
        ClearDirectoryWatches();
        return;
    }

    struct WantedDir
    {
        std::wstring path;
        bool isToast = false;
    };
    std::vector<WantedDir> wanted;
    auto addUnique = [&](const std::wstring& raw, bool isToast)
    {
        const std::wstring norm = NormalizeFolderPath(raw);
        if (norm.empty() || !IsDirectoryPath(norm))
        {
            return;
        }
        for (auto& w : wanted)
        {
            if (EqualsIgnoreCase(w.path, norm))
            {
                w.isToast = w.isToast || isToast;
                return;
            }
        }
        wanted.push_back({norm, isToast});
    };

    if (config_.settings.showUnreadBadges)
    {
        const std::wstring toastDir = LocalNotificationsDir();
        if (!toastDir.empty())
        {
            addUnique(toastDir, true);
        }
    }

    if (HasBuiltInDockItem(DockItemKind::DownloadsWidget)
        && config_.settings.downloadDisplay != 0)
    {
        for (const std::wstring& dir : config_.settings.downloadFolders)
        {
            addUnique(dir, false);
        }
    }

    for (const auto& item : items_)
    {
        if (item->kind == DockItemKind::Collection && item->collectionIsFolder)
        {
            addUnique(item->targetPath, false);
        }
    }

    // Fast check if current watch set already matches `wanted`.
    if (directoryWatches_.size() == wanted.size())
    {
        bool allMatch = true;
        for (const auto& w : wanted)
        {
            const bool found = std::any_of(
                directoryWatches_.begin(), directoryWatches_.end(),
                [&](const std::unique_ptr<DirectoryWatchState>& existing)
                {
                    return existing && existing->isToastDir == w.isToast
                        && EqualsIgnoreCase(existing->path, w.path);
                });
            if (!found)
            {
                allMatch = false;
                break;
            }
        }
        if (allMatch)
        {
            return;
        }
    }

    ClearDirectoryWatches();
    directoryWatches_.reserve(wanted.size());
    for (const auto& w : wanted)
    {
        auto state = std::make_unique<DirectoryWatchState>();
        if (state->Start(w.path, w.isToast, window_.Handle()))
        {
            directoryWatches_.push_back(std::move(state));
        }
    }
}

void App::ClearPinnedProcessWatches()
{
    processWatches_.clear();
}

void App::SyncPinnedProcessWatches()
{
    if (exitRequested_ || !window_.Handle())
    {
        ClearPinnedProcessWatches();
        return;
    }

    // Prune dead watched processes.
    std::erase_if(processWatches_, [](const std::unique_ptr<PinnedProcessWatchState>& w)
    {
        return !w || !w->IsAlive();
    });

    // Ensure every visible window belonging to a Pinned item has its PID watched
    // so that even if it later hides to the system tray, we know in O(1) whether
    // its process is still alive and wake immediately when it exits.
    for (const auto& item : items_)
    {
        if (item->kind != DockItemKind::Pinned || item->processName.empty())
        {
            continue;
        }
        if (AppLauncher::IsApplicationFrameHostPath(item->processName)
            || EqualsIgnoreCase(item->processName, L"explorer.exe"))
        {
            continue;
        }
        const std::wstring lowerName = ToLower(item->processName);
        for (const DockWindowEntry& win : item->windows)
        {
            DWORD pid = 0;
            if (!win.hwnd || !GetWindowThreadProcessId(win.hwnd, &pid) || pid == 0)
            {
                continue;
            }
            const bool already = std::any_of(
                processWatches_.begin(), processWatches_.end(),
                [pid](const std::unique_ptr<PinnedProcessWatchState>& existing)
                {
                    return existing && existing->pid == pid;
                });
            if (!already && processWatches_.size() < 64)
            {
                auto state = std::make_unique<PinnedProcessWatchState>();
                if (state->Start(pid, lowerName, window_.Handle()))
                {
                    processWatches_.push_back(std::move(state));
                }
            }
        }
    }
}

void App::ScheduleWindowSync(int delayMs, bool needProcessCheck)
{
    if (exitRequested_)
    {
        return;
    }
    const auto target = std::chrono::steady_clock::now()
        + std::chrono::milliseconds((std::max)(0, delayMs));
    if (!windowSyncPending_ || target < windowSyncAt_)
    {
        windowSyncAt_ = target;
    }
    windowSyncPending_ = true;
    if (needProcessCheck)
    {
        windowSyncNeedProcessSnapshot_ = true;
    }
}

void App::PollProcesses(bool includeProcessSnapshot)
{
    RefreshClock();
    if (processQuery_.valid() || exitRequested_ || draggingIndex_ >= 0 || externalDragActive_)
    {
        if (includeProcessSnapshot)
        {
            windowSyncNeedProcessSnapshot_ = true;
        }
        return;
    }

    std::vector<std::wstring> names;
    std::vector<bool> knownAlive;
    for (const auto& item : items_)
    {
        if (item->kind == DockItemKind::Pinned)
        {
            names.push_back(item->processName);
            const std::wstring lower = ToLower(item->processName);
            const bool watchedAlive = !lower.empty() && std::any_of(
                processWatches_.begin(), processWatches_.end(),
                [&lower](const std::unique_ptr<PinnedProcessWatchState>& w)
                {
                    return w && w->lowerProcessName == lower && w->IsAlive();
                });
            knownAlive.push_back(watchedAlive);
        }
    }

    discardProcessQuery_ = false;
    const HWND notifyHwnd = window_.Handle();
    processQuery_ = QueueShellQuery<ProcessSnapshot>(
        [dock = notifyHwnd,
         names = std::move(names),
         knownAlive = std::move(knownAlive),
         includeProcessSnapshot]() mutable
        {
            ProcessSnapshot snapshot;
            snapshot.names = std::move(names);
            snapshot.windows = FindRunningTaskbarWindows(dock);

            if (includeProcessSnapshot)
            {
                ProcessMonitor::Query(snapshot.names, snapshot.running);
            }
            else
            {
                snapshot.running = std::move(knownAlive);
                for (const RunningWindowInfo& win : snapshot.windows)
                {
                    const std::wstring exe = GetFileName(win.path);
                    if (exe.empty() || EqualsIgnoreCase(exe, L"explorer.exe"))
                    {
                        continue;
                    }
                    for (size_t i = 0; i < snapshot.names.size(); ++i)
                    {
                        if (!snapshot.running[i]
                            && !snapshot.names[i].empty()
                            && EqualsIgnoreCase(snapshot.names[i], exe))
                        {
                            snapshot.running[i] = true;
                        }
                    }
                }
            }
            return snapshot;
        },
        notifyHwnd);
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
    SyncPinnedProcessWatches();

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

    // Snapshot the currently open preview menu's windows so we only repaint on
    // non-geometry refreshes if the visible preview cards actually changed.
    std::vector<DockWindowEntry> prevPreviewWindows;
    if (windowMenuVisible_ && !windowMenuItemId_.empty())
    {
        for (const auto& item : items_)
        {
            if (item->id == windowMenuItemId_)
            {
                prevPreviewWindows = item->windows;
                break;
            }
        }
    }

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

    UpdateUnreadBadges();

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
        (void)contentChanged;
        bool previewDirty = false;
        if (windowMenuVisible_ && !windowMenuItemId_.empty())
        {
            for (const auto& item : items_)
            {
                if (item->id == windowMenuItemId_)
                {
                    if (item->windows.size() != prevPreviewWindows.size())
                    {
                        previewDirty = true;
                    }
                    else
                    {
                        for (size_t k = 0; k < item->windows.size(); ++k)
                        {
                            if (item->windows[k].hwnd != prevPreviewWindows[k].hwnd
                                || item->windows[k].minimized != prevPreviewWindows[k].minimized
                                || item->windows[k].active != prevPreviewWindows[k].active
                                || item->windows[k].title != prevPreviewWindows[k].title)
                            {
                                previewDirty = true;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
        if (previewDirty)
        {
            needsRender_ = true;
        }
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
        return (!IsBuiltInDockKind(item.kind)
                || item.kind == DockItemKind::FileExplorer
                || item.kind == DockItemKind::SystemSettings)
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

    // Pass 2: check cached identity before touching cross-process properties.
    std::wstring aumid;
    std::wstring path;
    {
        std::lock_guard<std::mutex> lock(gWindowIdentityMutex);
        auto it = gWindowIdentityCache.find(root);
        if (it != gWindowIdentityCache.end())
        {
            aumid = it->second.appUserModelId;
            path = it->second.path;
        }
    }
    if (aumid.empty() && path.empty())
    {
        aumid = ApplicationUserModelIdFromWindow(root);
        path = WindowProcessPath(root);
    }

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
    if (path.empty())
    {
        path = WindowProcessPath(root);
    }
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

void App::PollToasts()
{
    if (toastQuery_.valid() || exitRequested_ || !config_.settings.showUnreadBadges)
    {
        return;
    }
    toastQuery_ = QueueShellQuery<std::vector<ToastRecord>>(
        []()
        {
            return QueryActionCenterToasts();
        },
        window_.Handle());
}

void App::ApplyToastQuery()
{
    if (!toastQuery_.valid() || exitRequested_)
    {
        return;
    }
    if (toastQuery_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    {
        return;
    }
    activeToasts_ = toastQuery_.get();
    UpdateUnreadBadges();
}

void App::UpdateUnreadBadges()
{
    if (!config_.settings.showUnreadBadges)
    {
        bool changed = false;
        for (auto& item : items_)
        {
            if (item->unreadCount != 0)
            {
                item->unreadCount = 0;
                changed = true;
            }
        }
        if (changed)
        {
            needsRender_ = true;
            WakeAnimation();
        }
        return;
    }

    if (!toastSeen_.IsLoaded())
    {
        toastSeen_.Load();
    }

    HWND fg = GetForegroundWindow();
    if (fg)
    {
        HWND fgRoot = GetAncestor(fg, GA_ROOTOWNER);
        if (fgRoot)
        {
            fg = fgRoot;
        }
    }

    bool changed = false;
    for (auto& item : items_)
    {
        int unread = 0;
        const bool isAppItem = item->kind == DockItemKind::Pinned
            || item->kind == DockItemKind::RunningTransient;
        if (isAppItem && !IsBrowserApp(item->processName, item->appUserModelId))
        {
            if (IsMessagingApp(item->processName, item->appUserModelId))
            {
                for (const DockWindowEntry& w : item->windows)
                {
                    unread = (std::max)(unread, ParseImUnreadCountFromTitle(w.title));
                }
            }

            if (!activeToasts_.empty())
            {
                const bool inFront = fg && std::any_of(
                    item->windows.begin(), item->windows.end(),
                    [fg](const DockWindowEntry& w)
                    {
                        HWND root = GetAncestor(w.hwnd, GA_ROOTOWNER);
                        return w.hwnd == fg || root == fg;
                    });

                int freshToasts = 0;
                std::vector<std::wstring> toMarkSeen;
                for (const ToastRecord& toast : activeToasts_)
                {
                    if (!ToastMatchesApp(toast.primaryId, item->processName,
                                         item->appUserModelId))
                    {
                        continue;
                    }
                    if (toast.arrivalTime > toastSeen_.SeenAt(toast.primaryId))
                    {
                        ++freshToasts;
                        if (inFront
                            && std::find(toMarkSeen.begin(), toMarkSeen.end(), toast.primaryId) == toMarkSeen.end())
                        {
                            toMarkSeen.push_back(toast.primaryId);
                        }
                    }
                }

                if (inFront && !toMarkSeen.empty())
                {
                    for (const std::wstring& id : toMarkSeen)
                    {
                        toastSeen_.MarkSeen(id);
                    }
                    freshToasts = 0;
                }

                unread = (std::max)(unread, freshToasts);
            }
        }

        if (item->unreadCount != unread)
        {
            item->unreadCount = unread;
            changed = true;
        }
    }

    if (changed)
    {
        needsRender_ = true;
        WakeAnimation();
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
        if (config_.settings.showUnreadBadges && !activeToasts_.empty())
        {
            UpdateUnreadBadges();
        }
    }
}


namespace
{

struct TaskbarWindowCandidate
{
    HWND hwnd = nullptr;
    DWORD processId = 0;
    std::wstring title;
};

struct TaskbarWindowContext
{
    HWND dock = nullptr;
    std::vector<TaskbarWindowCandidate> candidates;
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

    TaskbarWindowCandidate candidate;
    candidate.hwnd = hwnd;
    candidate.processId = processId;
    candidate.title.assign(title, static_cast<size_t>(titleLength));
    context->candidates.push_back(std::move(candidate));
    return TRUE;
}

} // namespace

std::vector<App::RunningWindowInfo> App::FindRunningTaskbarWindows(HWND dock)
{
    TaskbarWindowContext context;
    context.dock = dock;
    EnumWindows(CollectTaskbarWindow, reinterpret_cast<LPARAM>(&context));

    std::vector<RunningWindowInfo> result;
    result.reserve(context.candidates.size());

    std::unordered_set<HWND> aliveHwnds;
    aliveHwnds.reserve(context.candidates.size() * 2 + 1);

    for (auto& cand : context.candidates)
    {
        aliveHwnds.insert(cand.hwnd);

        CachedWindowIdentity cached{};
        bool foundInCache = false;
        {
            std::lock_guard<std::mutex> lock(gWindowIdentityMutex);
            auto it = gWindowIdentityCache.find(cand.hwnd);
            if (it != gWindowIdentityCache.end()
                && it->second.processId == cand.processId)
            {
                cached = it->second;
                foundInCache = true;
            }
        }

        bool cacheUpdated = false;
        if (!foundInCache)
        {
            cached.processId = cand.processId;
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                         FALSE, cand.processId);
            if (process)
            {
                wchar_t pathBuf[32768]{};
                DWORD pathLen = ARRAYSIZE(pathBuf);
                if (QueryFullProcessImageNameW(process, 0, pathBuf, &pathLen)
                    && pathLen > 0)
                {
                    cached.path.assign(pathBuf, pathLen);
                }
                CloseHandle(process);
            }

            if (cached.path.empty())
            {
                continue;
            }

            cached.isShellUi = IsShellUiProcess(cached.path);
            cached.isFrameHost = EqualsIgnoreCase(
                GetFileName(cached.path), L"ApplicationFrameHost.exe");
            if (!cached.isShellUi)
            {
                cached.appUserModelId = ApplicationUserModelIdFromWindow(cand.hwnd);
                if (!cached.appUserModelId.empty())
                {
                    cached.applicationName =
                        LocalizedApplicationNameFromAumid(cached.appUserModelId);
                }
                if (cached.applicationName.empty())
                {
                    cached.applicationName =
                        LocalizedApplicationNameFromWindow(cand.hwnd, false);
                }
            }
            cacheUpdated = true;
        }
        else if (!cached.isShellUi && cached.isFrameHost && cached.appUserModelId.empty())
        {
            // UWP CoreWindow child may attach shortly after outer frame creation.
            cached.appUserModelId = ApplicationUserModelIdFromWindow(cand.hwnd);
            if (!cached.appUserModelId.empty())
            {
                cached.applicationName =
                    LocalizedApplicationNameFromAumid(cached.appUserModelId);
                cacheUpdated = true;
            }
        }

        if (cacheUpdated)
        {
            std::lock_guard<std::mutex> lock(gWindowIdentityMutex);
            gWindowIdentityCache[cand.hwnd] = cached;
        }

        if (cached.isShellUi || cached.path.empty())
        {
            continue;
        }

        RunningWindowInfo info;
        info.hwnd = cand.hwnd;
        info.processId = cand.processId;
        info.path = std::move(cached.path);
        info.title = std::move(cand.title);
        info.appUserModelId = std::move(cached.appUserModelId);
        info.applicationName = std::move(cached.applicationName);
        result.push_back(std::move(info));
    }

    // Periodically prune stale HWNDs if cache grew beyond active window set.
    {
        std::lock_guard<std::mutex> lock(gWindowIdentityMutex);
        if (gWindowIdentityCache.size() > aliveHwnds.size() + 32)
        {
            std::erase_if(gWindowIdentityCache,
                          [&aliveHwnds](const auto& kv)
                          {
                              return !aliveHwnds.contains(kv.first)
                                  && !IsWindow(kv.first);
                          });
        }
    }

    return result;
}

void App::OnTopLevelWindowNameChanged(HWND hwnd)
{
    if (!hwnd || hwnd == window_.Handle() || exitRequested_)
    {
        return;
    }

    bool foundTracked = false;
    bool unreadCandidate = false;
    bool previewUpdated = false;

    wchar_t titleBuf[512]{};
    const int titleLen = GetWindowTextW(hwnd, titleBuf, ARRAYSIZE(titleBuf));
    std::wstring newTitle = titleLen > 0
        ? std::wstring(titleBuf, static_cast<size_t>(titleLen))
        : std::wstring();

    for (auto& item : items_)
    {
        for (DockWindowEntry& win : item->windows)
        {
            if (win.hwnd == hwnd)
            {
                foundTracked = true;
                if (win.title != newTitle)
                {
                    win.title = newTitle;
                    if (item->windowHandle == hwnd)
                    {
                        item->windowTitle = newTitle;
                    }
                    if (config_.settings.showUnreadBadges
                        && IsMessagingApp(item->processName, item->appUserModelId))
                    {
                        unreadCandidate = true;
                    }
                    if (windowMenuVisible_ && windowMenuItemId_ == item->id)
                    {
                        previewUpdated = true;
                    }
                }
                break;
            }
        }
        if (foundTracked)
        {
            break;
        }
    }

    if (unreadCandidate)
    {
        UpdateUnreadBadges();
    }
    if (previewUpdated)
    {
        needsRender_ = true;
        WakeAnimation();
    }

    // A newly created window often sets its non-empty title right after ShowWindow.
    if (!foundTracked && titleLen > 0 && IsWindowVisible(hwnd))
    {
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if ((style & WS_CHILD) == 0)
        {
            const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            const HWND owner = GetWindow(hwnd, GW_OWNER);
            if ((owner == nullptr || (exStyle & WS_EX_APPWINDOW) != 0)
                && ((exStyle & WS_EX_TOOLWINDOW) == 0 || (exStyle & WS_EX_APPWINDOW) != 0))
            {
                ScheduleWindowSync(45);
            }
        }
    }
}

void App::OnShellWindowCreated(HWND hwnd)
{
    if (!hwnd || hwnd == window_.Handle() || exitRequested_)
    {
        return;
    }
    ScheduleWindowSync(35);
}

void App::OnShellWindowDestroyed(HWND hwnd)
{
    if (!hwnd || exitRequested_)
    {
        return;
    }
    EvictCachedWindowIdentity(hwnd);
    GenieEffect::EvictWindow(hwnd);
    ScheduleWindowSync(35);
}

void App::OnShellWindowRedraw(HWND hwnd)
{
    if (!hwnd || hwnd == window_.Handle() || exitRequested_)
    {
        return;
    }
    OnTopLevelWindowNameChanged(hwnd);
    if (hwnd == currentForegroundRoot_ && !fullscreenLocationRecheckPending_)
    {
        fullscreenLocationRecheckPending_ = true;
        fullscreenLocationRecheckAt_ =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(120);
        WakeAnimation();
    }
}

void CALLBACK App::WindowWinEventProc(HWINEVENTHOOK,
                                      DWORD event,
                                      HWND hwnd,
                                      LONG idObject,
                                      LONG idChild,
                                      DWORD,
                                      DWORD)
{
    App* self = activeApp_;
    if (!self || !hwnd || self->exitRequested_)
    {
        return;
    }

    if (event == EVENT_SYSTEM_FOREGROUND)
    {
        self->OnForegroundWindowChanged(hwnd);
        return;
    }

    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF)
    {
        return;
    }

    if (event == EVENT_SYSTEM_MOVESIZEEND || event == EVENT_OBJECT_LOCATIONCHANGE)
    {
        if (hwnd == self->currentForegroundRoot_
            && !self->fullscreenLocationRecheckPending_)
        {
            self->fullscreenLocationRecheckPending_ = true;
            self->fullscreenLocationRecheckAt_ =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
            self->WakeAnimation();
        }
        return;
    }

    if (hwnd == self->window_.Handle())
    {
        return;
    }

    if (event == EVENT_OBJECT_CLOAKED || event == EVENT_OBJECT_UNCLOAKED)
    {
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if ((style & WS_CHILD) == 0)
        {
            self->ScheduleWindowSync(45);
        }
    }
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
