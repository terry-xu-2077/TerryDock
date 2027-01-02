#include "AppInternal.h"
#include "GenieEffect.h"

#include <imm.h>
#include <msctf.h>
#include <psapi.h>

namespace ld
{

namespace
{

/// Smooth critically-damped enter/exit envelope for hover presence so entering
/// and leaving the dock feels cushioned without a long viscous tail.
const SpringParams kHoverEnterSpring{10.5f, 1.0f, 0.001f, 0.02f};
const SpringParams kHoverExitSpring{8.5f, 1.0f, 0.001f, 0.02f};

/// Crisp first-order exponential tracking for horizontal cursor sweeps across
/// icons (zero second-order inertia lag once hovered).
constexpr double kScaleTrackTauSeconds = 0.020;
constexpr float kScaleSnapEpsilon = 0.0005f;
constexpr double kPanelTrackTauSeconds = 0.020;
constexpr float kPanelSnapEpsilon = 0.15f;

bool StepExponential(float& value, float target, double dt, double tau,
                     float epsilon)
{
    const float diff = target - value;
    if (std::fabs(diff) <= epsilon)
    {
        value = target;
        return false;
    }
    if (dt <= 0.0 || tau <= 0.0)
    {
        return true;
    }
    const float alpha = 1.0f - static_cast<float>(std::exp(-dt / tau));
    value += diff * alpha;
    if (std::fabs(target - value) <= epsilon)
    {
        value = target;
        return false;
    }
    return true;
}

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

const SpringParams kFullscreenSlideSpring{5.2f, 0.92f, 0.001f, 0.03f};
constexpr float kTooltipScaleBaseline = 0.8f;

/// Process polling period.
constexpr double kPollIntervalSeconds = 1.0;

/// Gap between the bottom of the dock and the bottom of the work area.
constexpr float kBottomGap = 4.0f;

/// Id of the temporary item shown while a file is dragged over the Dock.
/// It must never be saved: it only exists until the drop/leave.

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

    // High-resolution waitable timer used ONLY during active animation frames
    // or short coalesced deadlines (never holding global timeBeginPeriod(1)).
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
        const auto waitNow = std::chrono::steady_clock::now();
        const auto deadline = ComputeNextWakeDeadline(waitNow, nextFrame);
        WaitForInputOrFrame(timer, deadline);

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

        auto now = std::chrono::steady_clock::now();

        // Drain any completed async worker results immediately on wakeup.
        ApplyProcessQuery();
        ApplyToastQuery();
        if (trashQuery_.valid()
            && trashQuery_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            RefreshTrash(false);
        }
        if (downloadQuery_.valid()
            && downloadQuery_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            RefreshDownloadStack();
        }

        if (dirSyncPending_ && now >= dirSyncAt_)
        {
            dirSyncPending_ = false;
            if (toastDirDirty_)
            {
                toastDirDirty_ = false;
                PollToasts();
            }
            if (folderDirDirty_)
            {
                folderDirDirty_ = false;
                RefreshDownloadStack();
                for (auto& item : items_)
                {
                    if (item->kind == DockItemKind::Collection
                        && item->collectionIsFolder)
                    {
                        const ULONGLONG stamp = FolderWriteStamp(item->targetPath);
                        if (stamp != 0 && stamp != item->collectionFolderStamp)
                        {
                            RefreshCollectionPreview(*item, true);
                        }
                    }
                }
            }
        }

        if (windowSyncPending_ && now >= windowSyncAt_)
        {
            const bool needProc = windowSyncNeedProcessSnapshot_;
            windowSyncPending_ = false;
            windowSyncNeedProcessSnapshot_ = false;
            lastPoll_ = now;
            PollProcesses(needProc);
        }
        else if (nextFallbackProcessReconcileAt_.time_since_epoch().count() != 0
                 && now >= nextFallbackProcessReconcileAt_)
        {
            nextFallbackProcessReconcileAt_ = now + std::chrono::seconds(300);
            lastPoll_ = now;
            PollProcesses(true);
        }

        if (imeCheckPending_ && now >= imeCheckAt_)
        {
            imeCheckPending_ = false;
            RefreshImeSwitcher(false);
        }

        if (displayResyncPending_
            || (!config_.settings.autoHide && !config_.settings.floatingMode
                && now >= lastDisplayCheck_ + std::chrono::seconds(2)))
        {
            lastDisplayCheck_ = now;
            CheckDisplayChange();
        }

        if (fullscreenVerifyPending_ && now >= fullscreenVerifyAt_)
        {
            fullscreenVerifyPending_ = false;
            CheckFullscreen();
        }

        if (fullscreenLocationRecheckPending_ && now >= fullscreenLocationRecheckAt_)
        {
            fullscreenLocationRecheckPending_ = false;
            CheckFullscreen();
            if (config_.settings.genieMinimize && currentForegroundRoot_)
            {
                GenieEffect::NotifyForegroundWindow(currentForegroundRoot_);
            }
        }

        if (shellPopupPlacementPending_)
        {
            UpdateShellPopupPlacement();
        }

        const bool activeHoverWatch = !modal_ && !collectionMenuOpen_
            && !externalDragActive_ && draggingIndex_ < 0 && pressedIndex_ < 0
            && diagMouseX_ < 0.0f
            && (mouseActive_ || !window_.IsClickThrough() || windowMenuVisible_);
        const bool hoverWatchDue = activeHoverWatch
            && (lastHoverWatchCheck_.time_since_epoch().count() == 0
                || (now - lastHoverWatchCheck_) >= std::chrono::milliseconds(40));

        const bool pointerDeadlineFired =
            hoverWatchDue
            || (autoHideHidePending_ && now >= hideDeadline_)
            || (fullscreenEdgeDwellActive_
                && (now - fullscreenEdgeDwellStart_) >= std::chrono::milliseconds(350))
            || (trayHotzoneTracking_
                && (now - trayHotzoneSince_) >= std::chrono::milliseconds(220))
            || trayPeekActive_
            || (config_.settings.autoHide
                && attentionPeekUntil_.time_since_epoch().count() != 0
                && now >= attentionPeekUntil_);
        if (pointerDeadlineFired)
        {
            if (config_.settings.autoHide
                && attentionPeekUntil_.time_since_epoch().count() != 0
                && now >= attentionPeekUntil_)
            {
                attentionPeekUntil_ = {};
            }
            CheckPointer();
            lastHoverWatchCheck_ = now;
        }

        if (HasBuiltInDockItem(DockItemKind::ClockWidget))
        {
            RefreshClock();
        }

        now = std::chrono::steady_clock::now();
        // Input can wake the pump many times per refresh. Coalesce those
        // changes and advance the frame clock only when the frame is due.
        if ((animating_ || needsRender_) && now >= nextFrame)
        {
            // Verify live cursor bounds before integrating a hover frame so a
            // fast swipe across hitGate_ never latches a stale magnified state.
            if (activeHoverWatch && !pointerDeadlineFired)
            {
                CheckPointer();
                lastHoverWatchCheck_ = now;
            }
            // The first frame after idle belongs to the new animation.
            // Time spent asleep must not skip its fade, bounce or slide.
            const double maxStep = animating_ ? 0.05
                : std::chrono::duration<double>(framePeriod_).count();
            const double dt = (std::min)(maxStep,
                std::chrono::duration<double>(now - lastFrame_).count());
            lastFrame_ = now;
            // Preserve cadence across small timer jitter, drop missed frames
            // after a stall. The next deadline is at most one period away.
            nextFrame = (now - nextFrame < framePeriod_ ? nextFrame : now) + framePeriod_;
            needsRender_ = false;
            Tick(dt);
        }
    }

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

std::chrono::steady_clock::time_point App::ComputeNextWakeDeadline(
    std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::time_point nextFrame) const
{
    using namespace std::chrono;
    if (animating_ || needsRender_)
    {
        return nextFrame;
    }

    auto earliest = steady_clock::time_point::max();
    auto consider = [&](steady_clock::time_point t)
    {
        if (t < earliest)
        {
            earliest = t;
        }
    };

    if (displayResyncPending_)
    {
        return now;
    }
    if (shellPopupPlacementPending_)
    {
        consider(now + milliseconds(50));
    }
    if (trayPeekActive_)
    {
        consider(now + milliseconds(80));
    }
    if (!modal_ && !collectionMenuOpen_
        && !externalDragActive_ && draggingIndex_ < 0 && pressedIndex_ < 0
        && diagMouseX_ < 0.0f
        && (mouseActive_ || !window_.IsClickThrough() || windowMenuVisible_))
    {
        consider(lastHoverWatchCheck_.time_since_epoch().count() == 0
                     ? now + milliseconds(40)
                     : lastHoverWatchCheck_ + milliseconds(40));
    }
    if (!config_.settings.autoHide && !config_.settings.floatingMode)
    {
        consider(lastDisplayCheck_ + seconds(2));
    }
    if (dirSyncPending_)
    {
        consider(dirSyncAt_);
    }
    if (windowSyncPending_)
    {
        consider(windowSyncAt_);
    }
    if (imeCheckPending_)
    {
        consider(imeCheckAt_);
    }
    if (fullscreenVerifyPending_)
    {
        consider(fullscreenVerifyAt_);
    }
    if (fullscreenLocationRecheckPending_)
    {
        consider(fullscreenLocationRecheckAt_);
    }
    if (autoHideHidePending_)
    {
        consider(hideDeadline_);
    }
    if (fullscreenEdgeDwellActive_)
    {
        consider(fullscreenEdgeDwellStart_ + milliseconds(350));
    }
    if (trayHotzoneTracking_)
    {
        consider(trayHotzoneSince_ + milliseconds(220));
    }
    if (config_.settings.autoHide
        && attentionPeekUntil_.time_since_epoch().count() != 0)
    {
        consider(attentionPeekUntil_);
    }
    if (nextFallbackProcessReconcileAt_.time_since_epoch().count() != 0)
    {
        consider(nextFallbackProcessReconcileAt_);
    }
    if (HasBuiltInDockItem(DockItemKind::ClockWidget))
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        const bool perSecond = config_.settings.clockAnalog
            && config_.settings.analogClockColors.showSecondHand;
        const int msToNext = perSecond
            ? (1000 - static_cast<int>(st.wMilliseconds))
            : ((60 - static_cast<int>(st.wSecond)) * 1000
               - static_cast<int>(st.wMilliseconds));
        consider(now + milliseconds((std::max)(15, msToNext + 8)));
    }
    return earliest;
}

App* App::activeApp_ = nullptr;

bool App::Initialize(HINSTANCE instance)
{
    activeApp_ = this;
    instance_ = instance;

    config_ = Config::Load();
    SyncLaunchAtStartup(config_.settings.launchAtStartup);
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
    if (!renderer_.BindWindow(window_.Handle()))
    {
        window_.EnableLayeredFallback();
    }
    window_.SetClickThrough(true);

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
    RefreshDownloadStack();
    RebuildMetrics();
    UpdateBottomTaskbarBlocking();

    if (HWND fg = GetForegroundWindow())
    {
        currentForegroundRoot_ = GetAncestor(fg, GA_ROOT);
    }

    PollProcesses(true);
    nextFallbackProcessReconcileAt_ = std::chrono::steady_clock::now()
        + std::chrono::seconds(300);

    if (config_.settings.showUnreadBadges)
    {
        toastSeen_.Load();
        PollToasts();
    }

    window_.AddTrayIcon(MakeTrayIcon(GetSystemMetrics(SM_CXSMICON)), L"LightDock");
    trayService_.Initialize(instance_, icons_.Factory(), &icons_);

    constexpr DWORD kHookFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    minimizeHook_ = SetWinEventHook(
        EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND,
        nullptr, &App::MinimizeEventProc, 0, 0, kHookFlags);
    foregroundHook_ = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, &App::WindowWinEventProc, 0, 0, kHookFlags);
    WatchForegroundLocation();
    windowStateHook_ = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND,
        nullptr, &App::WindowWinEventProc, 0, 0, kHookFlags);
    windowCloakHook_ = SetWinEventHook(
        EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED,
        nullptr, &App::WindowWinEventProc, 0, 0, kHookFlags);

    if (config_.settings.genieMinimize)
    {
        GenieEffect::SetSystemMinimizeAnimation(false);
        GenieEffect::SetMinimizeInterceptHook(
            true, window_.Handle(), DockWindow::kGenieMinimizeRequest);
        if (currentForegroundRoot_)
        {
            GenieEffect::NotifyForegroundWindow(currentForegroundRoot_);
        }
    }
    GenieEffect::SetSearchHotkey(
        window_.Handle(), DockWindow::kSearchHotkeyRequest,
        config_.settings.searchHotkey);

    SyncImeRawInputRegistration();
    RefreshImeSwitcher(true);
    SyncDirectoryWatches();
    CheckFullscreen();

    // Paint frame 0 immediately and arm passive input sensors.
    Tick(0.0);
    needsRender_ = false;
    CheckPointer();
    SyncInputSensors();

    return true;
}

void App::Shutdown()
{
    auto unhook = [](HWINEVENTHOOK& h)
    {
        if (h)
        {
            UnhookWinEvent(h);
            h = nullptr;
        }
    };
    unhook(minimizeHook_);
    unhook(foregroundHook_);
    unhook(foregroundLocationHook_);
    foregroundLocationThread_ = 0;
    unhook(windowStateHook_);
    unhook(windowCloakHook_);

    ClearDirectoryWatches();
    ClearPinnedProcessWatches();
    GenieEffect::SetSearchHotkey(nullptr, 0, {});
    GenieEffect::SetMinimizeInterceptHook(false, nullptr, 0);
    GenieEffect::ClearCache();
    GenieEffect::RestoreSystemMinimizeAnimation();
    trayService_.Shutdown();
    RestoreBottomTaskbar();
    EnsureTaskbarShowHook(false);
    if (activeApp_ == this)
    {
        activeApp_ = nullptr;
    }
    window_.RemoveTrayIcon();

    items_.clear();
    pointers_.clear();
    cachedImeProfiles_.clear();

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
    plate.custom = true;
    plate.iconScale = 1.04f;
    plate.opacity = 1.0f;
    plate.customBottom = true;
    plate.top = L"#9D9D9D";
    plate.bottom = L"#303030";
    plate.gradientStyle = 1;
    plate.strokeColor = L"#FFFFFF";
    plate.strokeOpacity = 0.36f;
    return plate;
}

std::unique_ptr<DockItem> App::CreateBuiltInDockItem(DockItemKind kind)
{
    auto item = std::make_unique<DockItem>();
    item->kind = kind;
    item->plate.enabled = (kind != DockItemKind::DownloadsWidget
                           && kind != DockItemKind::TrashWidget);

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
            icons_.Factory(), SystemDockGlyph::Search,
            config_.settings.searchGlyphColor);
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
        if (!trashEmptyIcon_ || !trashFullIcon_)
        {
            ReloadTrashIcons();
        }
        item->iconSource = (trashItemCount_ > 0 && trashFullIcon_)
            ? trashFullIcon_ : trashEmptyIcon_;
        break;

    case DockItemKind::SystemTray:
        item->id = L"__lightdock_tray";
        item->name = UiText(L"控制中心");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::SystemTray,
            config_.settings.controlCenterGlyphColor);
        break;

    case DockItemKind::SystemSettings:
        item->id = L"__lightdock_settings";
        item->name = UiText(L"系统设置");
        item->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Settings);
        break;

    case DockItemKind::FileExplorer:
        item->id = L"__lightdock_explorer";
        item->name = UiText(L"文件浏览器");
        item->targetPath = WindowsExplorerPath();
        item->resolvedPath = item->targetPath;
        item->processName = L"explorer.exe";
        item->iconSource = icons_.Inspect(item->targetPath, 256).icon;
        break;

    case DockItemKind::ImeSwitcher:
    {
        item->id = L"__lightdock_ime";
        item->name = UiText(L"输入法");
        item->plate.enabled = true;
        item->plate.custom = true;
        item->plate.iconScale = 1.0f;
        item->iconSource = CreateImeDockGlyph(icons_.Factory(), L"\u4E2D", true);
        lastImeKey_.clear();
        lastImeLayout_ = nullptr;
        lastImeNative_ = -1;
        lastImeLabel_.clear();
        break;
    }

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

HWND App::TargetWindowForIme()
{
    HWND fg = GetForegroundWindow();
    if (fg && fg != window_.Handle())
    {
        lastExternalForeground_ = fg;
    }
    if (lastExternalForeground_ && IsWindow(lastExternalForeground_))
    {
        return lastExternalForeground_;
    }
    return fg;
}

void App::QueryImeStatus(HWND target, HKL& layout, std::wstring& label,
                         bool& isChineseIme, bool& nativeMode) const
{
    layout = nullptr;
    if (target && IsWindow(target))
    {
        const DWORD tid = GetWindowThreadProcessId(target, nullptr);
        if (tid != 0)
        {
            layout = GetKeyboardLayout(tid);
        }
    }
    if (!layout)
    {
        layout = GetKeyboardLayout(0);
    }

    const LANGID langId = LOWORD(reinterpret_cast<uintptr_t>(layout));
    const WORD primaryLang = PRIMARYLANGID(langId);
    isChineseIme = (primaryLang == LANG_CHINESE);
    nativeMode = isChineseIme;

    if (isChineseIme && target && IsWindow(target))
    {
        HWND imeWnd = ImmGetDefaultIMEWnd(target);
        if (imeWnd)
        {
            DWORD_PTR convMode = 0;
            constexpr WPARAM kImcGetConversionMode = 0x0001;
            if (SendMessageTimeoutW(imeWnd, WM_IME_CONTROL,
                                    kImcGetConversionMode, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG,
                                    15, &convMode))
            {
                nativeMode = (convMode & IME_CMODE_NATIVE) != 0;
            }
        }
        label = nativeMode ? L"\u4E2D" : L"\u82F1";
        return;
    }

    if (primaryLang == LANG_ENGLISH)
    {
        label = L"EN";
        return;
    }
    if (primaryLang == LANG_JAPANESE)
    {
        label = L"JP";
        return;
    }
    if (primaryLang == LANG_KOREAN)
    {
        label = L"KO";
        return;
    }

    wchar_t iso[16]{};
    const LCID lcid = MAKELCID(langId, SORT_DEFAULT);
    if (GetLocaleInfoW(lcid, LOCALE_SISO639LANGNAME, iso, ARRAYSIZE(iso)) > 0)
    {
        label = iso;
        for (wchar_t& ch : label)
        {
            ch = static_cast<wchar_t>(towupper(ch));
        }
        if (label.size() > 2)
        {
            label.resize(2);
        }
    }
    else
    {
        label = L"KB";
    }
}

namespace
{

constexpr DWORD kTfIppFlagActive = 0x00000001;
constexpr DWORD kTfIppFlagEnabled = 0x00000002;
constexpr GUID kGuidTfCatTipKeyboard = {
    0x34745c63, 0xb2f0, 0x4784,
    {0x8b, 0x67, 0x5e, 0x12, 0xc8, 0x70, 0x1a, 0x31}
};

std::wstring FormatGuidString(const GUID& g)
{
    wchar_t buf[64]{};
    StringFromGUID2(g, buf, ARRAYSIZE(buf));
    return buf;
}

ComPtr<IWICBitmap> LoadImeProfileIcon(IWICImagingFactory* wic,
                                      const CLSID& clsid,
                                      LANGID langid,
                                      const GUID& guidProfile)
{
    if (!wic)
    {
        return {};
    }

    const std::wstring cacheKey = FormatGuidString(clsid) + L"|"
        + std::to_wstring(static_cast<unsigned int>(langid)) + L"|"
        + FormatGuidString(guidProfile);
    static std::vector<std::pair<std::wstring, ComPtr<IWICBitmap>>> sIconCache;
    for (const auto& [k, bmp] : sIconCache)
    {
        if (k == cacheKey)
        {
            return bmp;
        }
    }

    wchar_t keyPath[256]{};
    swprintf(keyPath, ARRAYSIZE(keyPath),
             L"SOFTWARE\\Microsoft\\CTF\\TIP\\%s\\LanguageProfile\\0x%08X\\%s",
             FormatGuidString(clsid).c_str(),
             static_cast<unsigned int>(langid),
             FormatGuidString(guidProfile).c_str());

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath, 0, KEY_READ, &key)
        != ERROR_SUCCESS)
    {
        if (sIconCache.size() < 64)
        {
            sIconCache.emplace_back(cacheKey, ComPtr<IWICBitmap>{});
        }
        return {};
    }

    wchar_t iconFile[MAX_PATH * 2]{};
    DWORD fileSize = sizeof(iconFile);
    DWORD fileType = 0;
    const LONG fileRes = RegQueryValueExW(
        key, L"IconFile", nullptr, &fileType,
        reinterpret_cast<LPBYTE>(iconFile), &fileSize);

    DWORD iconIndexRaw = 0;
    DWORD idxSize = sizeof(iconIndexRaw);
    DWORD idxType = 0;
    RegQueryValueExW(key, L"IconIndex", nullptr, &idxType,
                     reinterpret_cast<LPBYTE>(&iconIndexRaw), &idxSize);
    RegCloseKey(key);

    if (fileRes != ERROR_SUCCESS || iconFile[0] == L'\0')
    {
        if (sIconCache.size() < 64)
        {
            sIconCache.emplace_back(cacheKey, ComPtr<IWICBitmap>{});
        }
        return {};
    }

    wchar_t expanded[MAX_PATH * 2]{};
    if (ExpandEnvironmentStringsW(iconFile, expanded, ARRAYSIZE(expanded)) == 0)
    {
        wcsncpy(expanded, iconFile, ARRAYSIZE(expanded) - 1);
    }

    HICON largeIcon = nullptr;
    HICON smallIcon = nullptr;
    const int iconIndex = static_cast<int>(static_cast<int32_t>(iconIndexRaw));
    ExtractIconExW(expanded, iconIndex, &largeIcon, &smallIcon, 1);
    HICON chosen = largeIcon ? largeIcon : smallIcon;
    ComPtr<IWICBitmap> result;
    if (chosen)
    {
        wic->CreateBitmapFromHICON(chosen, result.AddressOf());
    }
    if (largeIcon) DestroyIcon(largeIcon);
    if (smallIcon) DestroyIcon(smallIcon);
    if (sIconCache.size() >= 64)
    {
        sIconCache.erase(sIconCache.begin());
    }
    sIconCache.emplace_back(cacheKey, result);
    return result;
}

std::wstring LanguageDisplayName(LANGID langid)
{
    wchar_t display[128]{};
    const LCID lcid = MAKELCID(langid, SORT_DEFAULT);
    if (GetLocaleInfoW(lcid, LOCALE_SLOCALIZEDDISPLAYNAME,
                       display, ARRAYSIZE(display)) > 0)
    {
        return display;
    }
    if (GetLocaleInfoW(lcid, LOCALE_SENGLISHDISPLAYNAME,
                       display, ARRAYSIZE(display)) > 0)
    {
        return display;
    }
    swprintf(display, ARRAYSIZE(display), L"0x%04X", langid);
    return display;
}

std::wstring LanguageShortBadge(LANGID langid)
{
    const WORD primary = PRIMARYLANGID(langid);
    if (primary == LANG_CHINESE) return L"\u4E2D";
    if (primary == LANG_ENGLISH) return L"ENG";
    if (primary == LANG_JAPANESE) return L"JPN";
    if (primary == LANG_KOREAN) return L"KOR";

    wchar_t iso[16]{};
    const LCID lcid = MAKELCID(langid, SORT_DEFAULT);
    if (GetLocaleInfoW(lcid, LOCALE_SISO639LANGNAME, iso, ARRAYSIZE(iso)) > 0)
    {
        std::wstring out = iso;
        for (wchar_t& ch : out) ch = static_cast<wchar_t>(towupper(ch));
        if (out.size() > 3) out.resize(3);
        return out;
    }
    return L"KB";
}

bool SameTfProfile(const TF_INPUTPROCESSORPROFILE& a,
                   const TF_INPUTPROCESSORPROFILE& b)
{
    if (a.dwProfileType != b.dwProfileType || a.langid != b.langid)
    {
        return false;
    }
    if (a.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR)
    {
        return IsEqualCLSID(a.clsid, b.clsid)
            && IsEqualGUID(a.guidProfile, b.guidProfile);
    }
    return a.hkl == b.hkl;
}

} // namespace

std::vector<App::ImeProfileEntry> App::EnumerateImeProfiles() const
{
    std::vector<ImeProfileEntry> result;

    ComPtr<ITfInputProcessorProfiles> profiles;
    if (FAILED(CoCreateInstance(CLSID_TF_InputProcessorProfiles, nullptr,
                                CLSCTX_INPROC_SERVER,
                                IID_ITfInputProcessorProfiles,
                                reinterpret_cast<void**>(profiles.AddressOf()))))
    {
        return result;
    }

    ComPtr<ITfInputProcessorProfileMgr> mgr;
    if (FAILED(profiles->QueryInterface(
            IID_ITfInputProcessorProfileMgr,
            reinterpret_cast<void**>(mgr.AddressOf()))))
    {
        return result;
    }

    TF_INPUTPROCESSORPROFILE activeProfile{};
    const bool hasActive = SUCCEEDED(
        mgr->GetActiveProfile(kGuidTfCatTipKeyboard, &activeProfile));

    ComPtr<IEnumTfInputProcessorProfiles> enumerator;
    if (FAILED(mgr->EnumProfiles(0, enumerator.AddressOf())))
    {
        return result;
    }

    TF_INPUTPROCESSORPROFILE prof{};
    ULONG fetched = 0;
    while (enumerator->Next(1, &prof, &fetched) == S_OK && fetched == 1)
    {
        if ((prof.dwFlags & kTfIppFlagEnabled) == 0)
        {
            continue;
        }
        if (prof.dwProfileType != TF_PROFILETYPE_INPUTPROCESSOR
            && prof.dwProfileType != TF_PROFILETYPE_KEYBOARDLAYOUT)
        {
            continue;
        }
        if (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR
            && !IsEqualGUID(prof.catid, kGuidTfCatTipKeyboard))
        {
            continue;
        }

        ImeProfileEntry entry;
        entry.profileType = prof.dwProfileType;
        entry.langid = prof.langid;
        entry.clsid = prof.clsid;
        entry.guidProfile = prof.guidProfile;
        entry.hkl = prof.hkl;
        entry.languageName = LanguageDisplayName(prof.langid);
        entry.isChineseIme = (PRIMARYLANGID(prof.langid) == LANG_CHINESE)
            && (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR);
        entry.badge = LanguageShortBadge(prof.langid);
        entry.isActive = hasActive
            ? SameTfProfile(prof, activeProfile)
            : ((prof.dwFlags & kTfIppFlagActive) != 0);

        if (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR)
        {
            BSTR desc = nullptr;
            if (SUCCEEDED(profiles->GetLanguageProfileDescription(
                    prof.clsid, prof.langid, prof.guidProfile, &desc))
                && desc)
            {
                entry.profileName.assign(desc, SysStringLen(desc));
                SysFreeString(desc);
            }
            if (entry.profileName.empty())
            {
                entry.profileName = entry.languageName;
            }
            entry.icon = LoadImeProfileIcon(
                icons_.Factory(), prof.clsid, prof.langid, prof.guidProfile);
            if (!entry.icon)
            {
                entry.icon = CreateImeDockGlyph(
                    icons_.Factory(), entry.badge, entry.isChineseIme);
            }
        }
        else
        {
            if (PRIMARYLANGID(prof.langid) == LANG_ENGLISH
                && SUBLANGID(prof.langid) == SUBLANG_ENGLISH_US)
            {
                entry.profileName = UiText(L"美式键盘");
            }
            else
            {
                entry.profileName = entry.languageName;
            }
            entry.icon = CreateImeDockGlyph(
                icons_.Factory(), entry.badge, false);
        }

        result.push_back(std::move(entry));
    }

    return result;
}

void App::EnsureImeProfilesCached(bool forceReload)
{
    if (imeProfilesCached_ && !forceReload)
    {
        // Still update active flag if we have a known active profile.
        for (auto& p : cachedImeProfiles_)
        {
            if (!lastImeHasActiveProfile_)
            {
                break;
            }
            if (p.profileType == lastImeActiveType_ && p.langid == lastImeActiveLangId_)
            {
                p.isActive = (p.profileType == TF_PROFILETYPE_INPUTPROCESSOR)
                    ? (IsEqualCLSID(p.clsid, lastImeActiveClsid_)
                       && IsEqualGUID(p.guidProfile, lastImeActiveGuid_))
                    : (p.hkl == lastImeActiveHkl_);
            }
            else
            {
                p.isActive = false;
            }
        }
        return;
    }

    cachedImeProfiles_ = EnumerateImeProfiles();
    imeProfilesCached_ = true;
    for (const auto& p : cachedImeProfiles_)
    {
        if (p.isActive)
        {
            lastImeHasActiveProfile_ = true;
            lastImeActiveType_ = p.profileType;
            lastImeActiveLangId_ = p.langid;
            lastImeActiveClsid_ = p.clsid;
            lastImeActiveGuid_ = p.guidProfile;
            lastImeActiveHkl_ = p.hkl;
            break;
        }
    }
}

void App::SyncImeRawInputRegistration()
{
    window_.SetImeRawInputMonitoring(HasBuiltInDockItem(DockItemKind::ImeSwitcher));
}

void App::RefreshImeSwitcher(bool force)
{
    DockItem* imeItem = nullptr;
    for (const auto& item : items_)
    {
        if (item->kind == DockItemKind::ImeSwitcher)
        {
            imeItem = item.get();
            break;
        }
    }
    if (!imeItem)
    {
        return;
    }

    HWND target = TargetWindowForIme();
    HKL layout = nullptr;
    std::wstring label;
    bool isChinese = false;
    bool nativeMode = false;
    QueryImeStatus(target, layout, label, isChinese, nativeMode);
    const int nativeState = isChinese ? (nativeMode ? 1 : 0) : -1;

    EnsureImeProfilesCached(false);

    // Query TSF GetActiveProfile ONLY when HKL changed, a profile-switch key
    // combo was pressed, or force == true — never on idle or simple Shift
    // Chinese/English conversion toggles!
    if (force || imeProfileQueryNeeded_ || layout != lastImeLayout_)
    {
        imeProfileQueryNeeded_ = false;
        static ComPtr<ITfInputProcessorProfileMgr> sProfileMgr;
        if (!sProfileMgr)
        {
            ComPtr<ITfInputProcessorProfiles> profiles;
            if (SUCCEEDED(CoCreateInstance(
                    CLSID_TF_InputProcessorProfiles, nullptr,
                    CLSCTX_INPROC_SERVER,
                    IID_ITfInputProcessorProfiles,
                    reinterpret_cast<void**>(profiles.AddressOf())))
                && profiles)
            {
                profiles->QueryInterface(
                    IID_ITfInputProcessorProfileMgr,
                    reinterpret_cast<void**>(sProfileMgr.AddressOf()));
            }
        }

        TF_INPUTPROCESSORPROFILE activeProf{};
        if (sProfileMgr && SUCCEEDED(
                sProfileMgr->GetActiveProfile(kGuidTfCatTipKeyboard, &activeProf)))
        {
            lastImeHasActiveProfile_ = true;
            lastImeActiveType_ = activeProf.dwProfileType;
            lastImeActiveLangId_ = activeProf.langid;
            lastImeActiveClsid_ = activeProf.clsid;
            lastImeActiveGuid_ = activeProf.guidProfile;
            lastImeActiveHkl_ = activeProf.hkl;

            bool matchedExisting = false;
            for (auto& p : cachedImeProfiles_)
            {
                const bool same = (p.profileType == activeProf.dwProfileType
                    && p.langid == activeProf.langid)
                    && ((p.profileType == TF_PROFILETYPE_INPUTPROCESSOR)
                        ? (IsEqualCLSID(p.clsid, activeProf.clsid)
                           && IsEqualGUID(p.guidProfile, activeProf.guidProfile))
                        : (p.hkl == activeProf.hkl));
                p.isActive = same;
                if (same)
                {
                    matchedExisting = true;
                }
            }
            if (!matchedExisting)
            {
                EnsureImeProfilesCached(true);
            }
        }
    }

    const ImeProfileEntry* active = nullptr;
    for (const auto& p : cachedImeProfiles_)
    {
        if (p.isActive)
        {
            active = &p;
            break;
        }
    }

    std::wstring key = active
        ? (std::to_wstring(active->profileType) + L"|"
           + std::to_wstring(active->langid) + L"|"
           + FormatGuidString(active->clsid) + L"|"
           + FormatGuidString(active->guidProfile) + L"|"
           + std::to_wstring(reinterpret_cast<uintptr_t>(active->hkl)) + L"|"
           + std::to_wstring(nativeState))
        : (L"hkl|" + std::to_wstring(reinterpret_cast<uintptr_t>(layout))
           + L"|" + std::to_wstring(nativeState) + L"|" + label);

    if (!force && key == lastImeKey_)
    {
        lastImeLayout_ = layout;
        lastImeNative_ = nativeState;
        return;
    }

    lastImeKey_ = key;
    lastImeLayout_ = layout;
    lastImeNative_ = nativeState;
    lastImeLabel_ = active ? active->profileName : label;

    if (active)
    {
        if (imeItem->iconFile.empty())
        {
            if (active->isChineseIme && !nativeMode)
            {
                imeItem->iconSource = CreateImeDockGlyph(
                    icons_.Factory(), L"\u82F1", false);
            }
            else if (active->icon)
            {
                imeItem->iconSource = active->icon;
            }
            else
            {
                imeItem->iconSource = CreateImeDockGlyph(
                    icons_.Factory(), active->badge, active->isChineseIme);
            }
            imeItem->icon.Reset();
            imeItem->iconBitmapScale = 0.0f;
            imeItem->iconCornerFraction = -1.0f;
        }
        imeItem->name = active->profileName;
    }
    else
    {
        if (imeItem->iconFile.empty())
        {
            imeItem->iconSource = CreateImeDockGlyph(
                icons_.Factory(), label, isChinese && nativeMode);
            imeItem->icon.Reset();
            imeItem->iconBitmapScale = 0.0f;
            imeItem->iconCornerFraction = -1.0f;
        }
        imeItem->name = std::wstring(UiText(L"输入法")) + L" (" + label + L")";
    }
    needsRender_ = true;
    WakeAnimation();
}

void App::RefreshClock()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);

    const int hour = static_cast<int>(st.wHour);
    const int minute = static_cast<int>(st.wMinute);
    const int second = static_cast<int>(st.wSecond);
    const int day = static_cast<int>(st.wYear) * 10000
        + static_cast<int>(st.wMonth) * 100
        + static_cast<int>(st.wDay);

    const bool perSecondClock = config_.settings.clockAnalog
        && config_.settings.analogClockColors.showSecondHand;
    if (hour == clockHour_ && minute == clockMinute_ && day == clockDay_
        && (!perSecondClock || second == clockSecond_))
    {
        return;
    }

    clockHour_ = hour;
    clockMinute_ = minute;
    clockSecond_ = second;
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
    trashBurstDeadline_ = {};
    RefreshTrash(true);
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
    }, window_.Handle());
}

void App::ReloadTrashIcons()
{
    const std::wstring cacheDir = GetIconCacheDir();
    trashEmptyIcon_.Reset();
    trashFullIcon_.Reset();

    if (!config_.settings.trashEmptyIconFile.empty())
    {
        trashEmptyIcon_ = icons_.LoadFromCache(
            cacheDir + L"\\" + config_.settings.trashEmptyIconFile);
    }
    if (!trashEmptyIcon_)
    {
        trashEmptyIcon_ = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::TrashEmpty);
    }

    if (!config_.settings.trashFullIconFile.empty())
    {
        trashFullIcon_ = icons_.LoadFromCache(
            cacheDir + L"\\" + config_.settings.trashFullIconFile);
    }
    if (!trashFullIcon_)
    {
        trashFullIcon_ = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::TrashFull);
    }

    for (auto& item : items_)
    {
        if (item->kind == DockItemKind::TrashWidget)
        {
            item->iconSource = (trashItemCount_ > 0 && trashFullIcon_)
                ? trashFullIcon_ : trashEmptyIcon_;
            item->icon.Reset();
            item->iconBitmapScale = 0.0f;
            item->iconCornerFraction = -1.0f;
        }
    }
}

void App::RefreshTrash(bool force)
{
    if (!trashEmptyIcon_ || !trashFullIcon_)
    {
        ReloadTrashIcons();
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

    const bool needQuery = force || trashItemCount_ < 0
        || (nextTrashQuery_.time_since_epoch().count() != 0 && now >= nextTrashQuery_);
    if (!trashQuery_.valid() && needQuery)
    {
        nextTrashQuery_ = {};
        trashQuery_ = QueueShellQuery<std::pair<int64_t, int64_t>>([]() -> std::pair<int64_t, int64_t>
        {
            SHQUERYRBINFO info{};
            info.cbSize = sizeof(info);
            if (FAILED(SHQueryRecycleBinW(nullptr, &info)))
            {
                return {-1, -1};
            }
            return {info.i64NumItems, info.i64Size};
        }, window_.Handle());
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

    if (!QueueUserWorkItem(EmptyTrashWorker, window_.Handle(), WT_EXECUTELONGFUNCTION))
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
    else if (kind == DockItemKind::ImeSwitcher)
    {
        SyncImeRawInputRegistration();
        RefreshImeSwitcher(true);
    }

    SyncDirectoryWatches();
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
             || kind == DockItemKind::SystemSettings
             || kind == DockItemKind::FileExplorer
             || kind == DockItemKind::ImeSwitcher)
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
        if (entry.id == L"__lightdock_explorer")
        {
            addBuiltInFromEntry(DockItemKind::FileExplorer, entry);
            continue;
        }
        if (!entry.isCollection && entry.arguments.empty()
            && !HasBuiltInDockItem(DockItemKind::FileExplorer))
        {
            const std::wstring exeName = !entry.processName.empty()
                ? entry.processName
                : GetFileName(!entry.resolvedPath.empty()
                                  ? entry.resolvedPath : entry.targetPath);
            if (EqualsIgnoreCase(exeName, L"explorer.exe"))
            {
                addBuiltInFromEntry(DockItemKind::FileExplorer, entry);
                migratedPackagedPins = true;
                continue;
            }
        }
        if (entry.id == L"__lightdock_tray")
        {
            addBuiltInFromEntry(DockItemKind::SystemTray, entry);
            continue;
        }
        if (entry.id == L"__lightdock_ime")
        {
            addBuiltInFromEntry(DockItemKind::ImeSwitcher, entry);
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
        else if (item->appUserModelId.empty()
                 && AppLauncher::IsApplicationFrameHostPath(item->resolvedPath)
                 && !item->name.empty())
        {
            item->appUserModelId =
                AppLauncher::ResolvePackagedAppIdByName(item->name);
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
        size_t frontInsert = 0;
        const DockItemKind frontBuiltIns[] = {
            DockItemKind::StartButton,
            DockItemKind::SearchButton,
            DockItemKind::FileExplorer,
            DockItemKind::ClockWidget,
        };
        for (DockItemKind kind : frontBuiltIns)
        {
            if (!HasBuiltInDockItem(kind))
            {
                items_.insert(items_.begin() + static_cast<ptrdiff_t>(frontInsert),
                              CreateBuiltInDockItem(kind));
                ++frontInsert;
            }
            else
            {
                auto it = std::find_if(items_.begin(), items_.end(),
                    [kind](const std::unique_ptr<DockItem>& existing)
                    {
                        return existing->kind == kind;
                    });
                if (it != items_.end())
                {
                    const size_t pos = static_cast<size_t>(it - items_.begin()) + 1;
                    if (pos > frontInsert)
                    {
                        frontInsert = pos;
                    }
                }
            }
        }
        if (!HasBuiltInDockItem(DockItemKind::SystemSettings))
        {
            items_.push_back(CreateBuiltInDockItem(DockItemKind::SystemSettings));
        }
        if (!HasBuiltInDockItem(DockItemKind::SystemTray))
        {
            items_.push_back(CreateBuiltInDockItem(DockItemKind::SystemTray));
        }

        config_.settings.dockAppsInitialized = true;
        config_.settings.trayAppInitialized = true;
        migratedPackagedPins = true;
    }

    if (!config_.settings.downloadsInitialized)
    {
        if (!HasBuiltInDockItem(DockItemKind::DownloadsWidget))
        {
            items_.push_back(CreateBuiltInDockItem(DockItemKind::DownloadsWidget));
        }

        config_.settings.downloadsInitialized = true;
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
            || item->id == kExternalDragPreviewId
            || item->id == kCollectionDragOutId)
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

    std::wstring id = MakeStableId(path);
    AppInfo info = icons_.Inspect(path, 256);
    if (info.resolvedPath.empty())
    {
        info.resolvedPath = path;
    }

    if (appUserModelId.empty()
        && EqualsIgnoreCase(GetFileName(info.resolvedPath), L"explorer.exe"))
    {
        if (!HasBuiltInDockItem(DockItemKind::FileExplorer))
        {
            ToggleBuiltInDockApp(DockItemKind::FileExplorer);
        }
        return;
    }

    const bool isFrameHost =
        AppLauncher::IsApplicationFrameHostPath(info.resolvedPath);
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
    else if (isFrameHost || appUserModelId.find(L'!') != std::wstring::npos)
    {
        packagedAppId = appUserModelId;
        if (!packagedAppId.empty() && isFrameHost)
        {
            id = MakeStableId(L"aumid:" + packagedAppId);
            const std::wstring localized =
                LocalizedApplicationNameFromAumid(packagedAppId);
            if (!localized.empty())
            {
                info.name = localized;
            }
            if (ComPtr<IWICBitmap> shellIcon =
                    icons_.LoadShellApplicationIcon(packagedAppId, 256))
            {
                info.icon = std::move(shellIcon);
            }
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

    if (removedKind == DockItemKind::ImeSwitcher)
    {
        SyncImeRawInputRegistration();
    }
    if (removedKind == DockItemKind::DownloadsWidget
        || removedKind == DockItemKind::Collection)
    {
        SyncDirectoryWatches();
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
        if (config_.settings.startButtonSystemMenu)
        {
            BeginShellPopupPlacement(false, mousePhysicalX_, mousePhysicalY_);
        }
        else
        {
            ToggleLauncher(Launcher::Mode::Start, index);
        }
        return;
    }

    if (item.kind == DockItemKind::SearchButton)
    {
        ToggleLauncher(Launcher::Mode::Search, index);
        return;
    }

    if (item.kind == DockItemKind::ClockWidget)
    {
        QueueShellQuery<int>([]()
        {
            HINSTANCE res = ShellExecuteW(
                nullptr, L"open", L"ms-clock:", nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<intptr_t>(res) <= 32)
            {
                ShellExecuteW(nullptr, L"open", L"ms-settings:dateandtime",
                              nullptr, nullptr, SW_SHOWNORMAL);
            }
            return 0;
        });
        return;
    }

    if (item.kind == DockItemKind::TrashWidget)
    {
        QueueShellQuery<int>([]()
        {
            ShellExecuteW(nullptr, L"open", L"explorer.exe",
                          L"shell:RecycleBinFolder", nullptr, SW_SHOWNORMAL);
            return 0;
        });
        return;
    }

    if (item.kind == DockItemKind::SystemTray)
    {
        ToggleCustomTrayPopup(static_cast<int>(index));
        return;
    }

    if (item.kind == DockItemKind::ImeSwitcher)
    {
        ShowImeMenu(index);
        return;
    }

    auto pickWindowToActivate = [](const std::vector<DockWindowEntry>& windows) -> HWND
    {
        if (windows.empty())
        {
            return nullptr;
        }
        if (windows.size() > 1)
        {
            const HWND fg = GetForegroundWindow();
            for (size_t i = 0; i < windows.size(); ++i)
            {
                if (windows[i].hwnd == fg || windows[i].active)
                {
                    return windows[(i + 1) % windows.size()].hwnd;
                }
            }
        }
        return windows.front().hwnd;
    };

    if (item.kind == DockItemKind::SystemSettings)
    {
        if (!forceNewInstance && !item.windows.empty()
            && ActivateWindowWithGenie(item, pickWindowToActivate(item.windows)))
        {
            return;
        }
        QueueShellQuery<int>([]()
        {
            ShellExecuteW(nullptr, L"open", L"ms-settings:",
                          nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        });
        return;
    }

    if (item.kind == DockItemKind::FileExplorer)
    {
        if (!forceNewInstance && !item.windows.empty()
            && ActivateWindowWithGenie(item, pickWindowToActivate(item.windows)))
        {
            return;
        }
        QueueShellQuery<int>([]()
        {
            ShellExecuteW(nullptr, L"open", L"explorer.exe",
                          nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        });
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
            ActivateWindowWithGenie(item, main);
            return;
        }
    }

    if (item.kind == DockItemKind::RunningTransient)
    {
        if (!forceNewInstance
            && !item.windows.empty()
            && ActivateWindowWithGenie(item, pickWindowToActivate(item.windows)))
        {
            return;
        }

        const std::wstring path = item.resolvedPath.empty()
            ? item.targetPath : item.resolvedPath;
        const std::wstring runtimeAumid = item.runtimeAppUserModelId;
        const std::wstring transientName = item.name;
        QueueShellQuery<int>([path, runtimeAumid, transientName, forceNewInstance]()
        {
            if (AppLauncher::IsPackagedApplicationPath(path)
                || AppLauncher::IsApplicationFrameHostPath(path)
                || !runtimeAumid.empty())
            {
                std::wstring appId;
                if (AppLauncher::IsPackagedApplicationPath(path))
                {
                    appId = AppLauncher::MatchesPackagedAppId(path, runtimeAumid)
                        ? runtimeAumid
                        : AppLauncher::ResolvePackagedAppId(path);
                }
                else
                {
                    appId = !runtimeAumid.empty()
                        ? runtimeAumid
                        : AppLauncher::ResolvePackagedAppIdByName(transientName);
                }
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
            return 0;
        });
        return;
    }

    if (!forceNewInstance)
    {
        if (!item.windows.empty()
            && ActivateWindowWithGenie(item, pickWindowToActivate(item.windows)))
        {
            return;
        }

        if (item.running
            && !AppLauncher::IsApplicationFrameHostPath(item.processName)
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
    const bool isWindowsApps = AppLauncher::IsPackagedApplicationPath(launchPath);
    const bool isFrameHost = AppLauncher::IsApplicationFrameHostPath(launchPath);
    if (isWindowsApps || isFrameHost || !item.appUserModelId.empty())
    {
        if (isWindowsApps
            && !AppLauncher::MatchesPackagedAppId(
                launchPath, item.appUserModelId))
        {
            item.appUserModelId =
                AppLauncher::ResolvePackagedAppId(launchPath);
            if (!item.appUserModelId.empty())
            {
                SaveConfiguration();
            }
        }
        else if (isFrameHost && item.appUserModelId.empty())
        {
            item.appUserModelId =
                AppLauncher::ResolvePackagedAppIdByName(item.name);
            if (!item.appUserModelId.empty())
            {
                SaveConfiguration();
            }
        }

        if (!item.appUserModelId.empty())
        {
            const std::wstring appId = item.appUserModelId;
            QueueShellQuery<int>([appId, effectiveArgs]()
            {
                AppLauncher::LaunchPackagedApp(appId, effectiveArgs);
                return 0;
            });
            launched = true;
        }

        if (!launched)
        {
            // Never attempt ShellExecute on an MSIX WindowsApps EXE or
            // ApplicationFrameHost.exe: app activation belongs to the package.
            ShowAlert(UiText(L"无法打开应用"),
                UiText(L"无法启动该 Windows 打包应用。请确认应用仍已安装；"
                       L"若此程序来自旧版本，可先运行应用，再从 Dock 重新固定。"),
                L"好", nullptr);
        }
    }
    else
    {
        const std::wstring targetPath = item.targetPath;
        QueueShellQuery<int>([targetPath, effectiveArgs]()
        {
            AppLauncher::Launch(targetPath, effectiveArgs);
            return 0;
        });
        launched = true;
    }

    if (!launched)
    {
        item.launching = false;
        item.launchBouncesRemaining = 0;
        item.bounceSpring.Reset(0.0f);
    }

    WakeAnimation();
}


void App::QuitApplication(size_t index)
{
    if (index >= items_.size()
        || (IsBuiltInDockKind(items_[index]->kind)
            && items_[index]->kind != DockItemKind::FileExplorer
            && items_[index]->kind != DockItemKind::SystemSettings))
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

Launcher::DockStyle App::LauncherDockStyle() const
{
    Launcher::DockStyle style;
    float tr = 0.0f, tg = 0.0f, tb = 0.0f, ta = 0.0f;
    float br = 0.0f, bg = 0.0f, bb = 0.0f, ba = 0.0f;
    const bool hasTop = ParseHexColor(config_.settings.backgroundTop,
                                      tr, tg, tb, ta);
    const bool hasBottom = ParseHexColor(config_.settings.backgroundBottom,
                                         br, bg, bb, ba);
    style.top = hasTop
        ? D2D1::ColorF(tr, tg, tb, 1.0f)
        : D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    style.bottom = hasBottom
        ? D2D1::ColorF(br, bg, bb, 1.0f)
        : style.top;
    style.gradient = hasBottom;
    style.backgroundOpacity = ClampF(config_.settings.backgroundOpacity, 0.0f, 1.0f);
    style.borderOpacity = ClampF(config_.settings.borderOpacity, 0.0f, 1.0f);
    style.frostedGlass = config_.settings.frostedGlass;
    return style;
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

    // Restrict the main GPU composition swapchain strictly to the active Dock
    // bar + magnification + bounce + shadow band (excluding empty tooltip air).
    {
        const float scaleOverflow = (metrics_.magnification - 1.0f) * metrics_.iconSize;
        const float activeHeadroom = scaleOverflow + 52.0f * metrics_.dpiScale;
        const float shadowPad = 32.0f * metrics_.dpiScale;
        const bool expandDownInLogical = (config_.settings.dockEdge != DockEdge::Bottom);
        const float barLogicalTop = expandDownInLogical
            ? (std::max)(0.0f, geometry_.panelY - shadowPad)
            : (std::max)(0.0f, geometry_.panelY - activeHeadroom);
        const float barLogicalBottom = expandDownInLogical
            ? (std::min)(static_cast<float>(geometry_.surfaceHeight),
                         geometry_.panelY + geometry_.panelHeight + activeHeadroom)
            : (std::min)(static_cast<float>(geometry_.surfaceHeight),
                         geometry_.panelY + geometry_.panelHeight + shadowPad);
        const float halfMaxW = geometry_.maxPanelWidth * 0.5f + shadowPad + 24.0f * metrics_.dpiScale;
        const float centerLogicalX = static_cast<float>(geometry_.surfaceWidth) * 0.5f;
        const D2D1_RECT_F barLogical = D2D1::RectF(
            (std::max)(0.0f, centerLogicalX - halfMaxW),
            barLogicalTop,
            (std::min)(static_cast<float>(geometry_.surfaceWidth), centerLogicalX + halfMaxW),
            barLogicalBottom);
        const D2D1_RECT_F barPhysF = dockTransform_.ToPhysical(barLogical);
        const RECT barPhys{
            (std::max)(0L, static_cast<LONG>(std::floor(barPhysF.left))),
            (std::max)(0L, static_cast<LONG>(std::floor(barPhysF.top))),
            (std::min)(static_cast<LONG>(physicalWidth), static_cast<LONG>(std::ceil(barPhysF.right))),
            (std::min)(static_cast<LONG>(physicalHeight), static_cast<LONG>(std::ceil(barPhysF.bottom))),
        };
        renderer_.SetActiveBarRect(barPhys);
    }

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

    const bool overlayMode =
        config_.settings.autoHide || config_.settings.floatingMode;
    const int gap = static_cast<int>(std::round(kBottomGap * dockScale_));
    if (overlayMode || exitRequested_)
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
    const bool overlayMode =
        config_.settings.autoHide || config_.settings.floatingMode;
    RECT anchorRect = (!overlayMode && validWork)
        ? work : monitorRect;

    if (!overlayMode)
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
    const int extraGap = config_.settings.floatingMode
        ? static_cast<int>(std::round(
              std::clamp(config_.settings.dockEdgeOffset, 0, 160) * dockScale_))
        : 0;
    const int overlayGap = gap + extraGap;
    int x = anchorRect.left
        + ((anchorRect.right - anchorRect.left) - width) / 2;
    int y = anchorRect.bottom
        - static_cast<int>(std::round(geometry_.panelY));

    const float basePanelW = geometry_.basePanelWidth > 0.0f
        ? geometry_.basePanelWidth
        : static_cast<float>(vertical ? height : width);
    const float basePanelX =
        (static_cast<float>(geometry_.surfaceWidth) - basePanelW) * 0.5f;
    const float posT = ClampF(config_.settings.dockPosition, 0.0f, 1.0f);

    switch (config_.settings.dockEdge)
    {
    case DockEdge::Top:
        if (config_.settings.floatingMode)
        {
            const int minX = anchorRect.left
                - static_cast<int>(std::round(basePanelX));
            const int maxX = anchorRect.right
                - static_cast<int>(std::round(basePanelX + basePanelW));
            x = maxX >= minX
                ? minX + static_cast<int>(std::lround((maxX - minX) * posT))
                : anchorRect.left + ((anchorRect.right - anchorRect.left) - width) / 2;
        }
        y = overlayMode
            ? anchorRect.top + overlayGap
                - static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.top - static_cast<int>(std::round(
                geometry_.panelY + geometry_.panelHeight));
        break;
    case DockEdge::Left:
        x = overlayMode
            ? anchorRect.left + overlayGap
                - static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.left - static_cast<int>(std::round(
                geometry_.panelY + geometry_.panelHeight));
        if (config_.settings.floatingMode)
        {
            const int minY = anchorRect.top
                - static_cast<int>(std::round(basePanelX));
            const int maxY = anchorRect.bottom
                - static_cast<int>(std::round(basePanelX + basePanelW));
            y = maxY >= minY
                ? minY + static_cast<int>(std::lround((maxY - minY) * posT))
                : anchorRect.top + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        }
        else
        {
            y = anchorRect.top
                + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        }
        break;
    case DockEdge::Right:
        x = overlayMode
            ? anchorRect.right - overlayGap - width
                + static_cast<int>(std::round(geometry_.panelY))
            : anchorRect.right - width
                + static_cast<int>(std::round(geometry_.panelY
                                               + geometry_.panelHeight));
        if (config_.settings.floatingMode)
        {
            const int minY = anchorRect.top
                - static_cast<int>(std::round(basePanelX));
            const int maxY = anchorRect.bottom
                - static_cast<int>(std::round(basePanelX + basePanelW));
            y = maxY >= minY
                ? minY + static_cast<int>(std::lround((maxY - minY) * posT))
                : anchorRect.top + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        }
        else
        {
            y = anchorRect.top
                + ((anchorRect.bottom - anchorRect.top) - height) / 2;
        }
        break;
    case DockEdge::Bottom:
    default:
        if (config_.settings.floatingMode)
        {
            const int minX = anchorRect.left
                - static_cast<int>(std::round(basePanelX));
            const int maxX = anchorRect.right
                - static_cast<int>(std::round(basePanelX + basePanelW));
            x = maxX >= minX
                ? minX + static_cast<int>(std::lround((maxX - minX) * posT))
                : anchorRect.left + ((anchorRect.right - anchorRect.left) - width) / 2;
        }
        if (overlayMode)
        {
            const int panelBottom = static_cast<int>(
                std::round(geometry_.panelY + geometry_.panelHeight));
            y = anchorRect.bottom - overlayGap - panelBottom;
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

    window_.SetBounds(x, y, width, height,
                      (overlayMode || hiddenProgress > 0.0001f)
                          ? &monitorRect
                          : nullptr);
    if (renderer_.IsDirectComposition())
    {
        renderer_.PresentComposition(window_.SourceOrigin());
    }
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

namespace
{

bool IsFullscreenExcludedProcess(const std::wstring& exeName,
                                 const std::wstring& exclusions)
{
    if (exeName.empty() || exclusions.empty())
    {
        return false;
    }

    size_t start = 0;
    while (start < exclusions.size())
    {
        const size_t sep = exclusions.find_first_of(L",;\r\n", start);
        std::wstring token = (sep == std::wstring::npos)
            ? exclusions.substr(start)
            : exclusions.substr(start, sep - start);
        start = (sep == std::wstring::npos) ? exclusions.size() : sep + 1;

        while (!token.empty() && iswspace(token.front())) token.erase(token.begin());
        while (!token.empty() && iswspace(token.back())) token.pop_back();
        if (token.empty())
        {
            continue;
        }

        if (EqualsIgnoreCase(exeName, token))
        {
            return true;
        }
        if (token.find(L'.') == std::wstring::npos
            && EqualsIgnoreCase(exeName, token + L".exe"))
        {
            return true;
        }
    }
    return false;
}

} // namespace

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

            const bool excludedProcess = !shellSurface
                && IsFullscreenExcludedProcess(
                    WindowProcessName(root),
                    config_.settings.fullscreenExclusions);

            if (!shellSurface && !excludedProcess)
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

                    if (coversMonitor)
                    {
                        fullscreenCandidate = IsFullscreenWindow(
                            root, monitorInfo,
                            config_.settings.autoHide || config_.settings.floatingMode);
                    }
                }
            }
        }
    }

    // Require two positive samples before entering fullscreen. Schedule a
    // second check even if the foreground window stops sending events.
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

    const auto now = std::chrono::steady_clock::now();
    if (fullscreenCandidate && !fullscreenActive_ && fullscreenCandidateChecks_ < 2)
    {
        fullscreenVerifyPending_ = true;
        fullscreenVerifyAt_ = now + std::chrono::milliseconds(250);
    }
    else
    {
        fullscreenVerifyPending_ = false;
    }

    const bool fullscreen = fullscreenActive_
        ? fullscreenCandidate
        : fullscreenCandidateChecks_ >= 2;

    if (fullscreen != fullscreenActive_)
    {
        fullscreenActive_ = fullscreen;

        if (fullscreen)
        {
            const int delay = (std::clamp)(
                config_.settings.autoHideDelayMs, 0, 5000);
            autoHideHidePending_ = false;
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
    if (fullscreen && fullscreenVisibility_.target > 0.0f)
    {
        if (now < hideDeadline_)
        {
            // Recheck the actual foreground window when the delay expires.
            // Pointer handling alone cannot hide a fixed Dock.
            fullscreenVerifyPending_ = true;
            fullscreenVerifyAt_ = hideDeadline_;
        }
        else
        {
            SetFullscreenVisibilityTarget(0.0f);
            WakeAnimation();
        }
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

    if (monitorIndex_ != index)
    {
        window_.RemoveAppBarReservation();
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

    // Explorer may discard the reservation without a display notification.
    // Another bar can shrink rcWork further without invalidating our slot.
    bool lostReservation = false;
    if (!config_.settings.autoHide && !config_.settings.floatingMode && !exitRequested_)
    {
        RECT slot{};
        if (window_.GetAppBarReservationBounds(slot))
        {
            switch (config_.settings.dockEdge)
            {
            case DockEdge::Bottom: lostReservation = work.bottom > slot.top; break;
            case DockEdge::Top:    lostReservation = work.top < slot.bottom; break;
            case DockEdge::Left:   lostReservation = work.left < slot.right; break;
            case DockEdge::Right:  lostReservation = work.right > slot.left; break;
            }
        }
    }

    if (topologyChanged || dpiChanged || forceResync || lostReservation)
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
    else if (!config_.settings.autoHide && !config_.settings.floatingMode && !exitRequested_)
    {
        RECT approved{};
        if (!window_.GetAppBarReservationBounds(approved))
        {
            // ABM_NEW/SETPOS can temporarily fail while Explorer restarts.
            // Retry on the fixed-mode monitor check, not each frame.
            RepositionWindow();
        }
    }

    if (config_.settings.blockBottomTaskbar)
    {
        UpdateBottomTaskbarBlocking();
    }
}

void App::SuppressTaskbarWindow(HiddenTaskbarState& state)
{
    if (!state.hwnd || !IsWindow(state.hwnd))
    {
        return;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(state.hwnd, GWL_EXSTYLE);
    const LONG_PTR desiredExStyle = exStyle | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    if (desiredExStyle != exStyle)
    {
        SetWindowLongPtrW(state.hwnd, GWL_EXSTYLE, desiredExStyle);
    }

    BYTE alpha = 255;
    DWORD flags = 0;
    if (!GetLayeredWindowAttributes(state.hwnd, nullptr, &alpha, &flags)
        || (flags & LWA_ALPHA) == 0 || alpha != 0)
    {
        SetLayeredWindowAttributes(state.hwnd, 0, 0, LWA_ALPHA);
    }

    if (IsWindowVisible(state.hwnd))
    {
        ShowWindow(state.hwnd, SW_HIDE);
    }
}

void App::RestoreTaskbarWindow(const HiddenTaskbarState& state,
                               bool bringTopmost)
{
    if (!state.hwnd || !IsWindow(state.hwnd))
    {
        return;
    }

    const LONG_PTR exStyle = GetWindowLongPtrW(state.hwnd, GWL_EXSTYLE);
    LONG_PTR restoredExStyle = exStyle;
    const bool ghostInvisible = state.savedAlpha && state.originalAlpha == 0;
    if (state.addedLayered || ghostInvisible)
    {
        restoredExStyle &= ~WS_EX_LAYERED;
    }
    if (state.addedTransparent || ghostInvisible)
    {
        restoredExStyle &= ~WS_EX_TRANSPARENT;
    }
    if (restoredExStyle != exStyle)
    {
        SetWindowLongPtrW(state.hwnd, GWL_EXSTYLE, restoredExStyle);
    }
    if (!state.addedLayered && !ghostInvisible && (restoredExStyle & WS_EX_LAYERED) != 0)
    {
        if (state.savedAlpha)
        {
            SetLayeredWindowAttributes(state.hwnd, state.originalColorKey,
                                       state.originalAlpha,
                                       state.originalLayeredFlags);
        }
        else
        {
            SetLayeredWindowAttributes(state.hwnd, 0, 255, LWA_ALPHA);
        }
    }

    ShowWindow(state.hwnd, SW_SHOWNA);
    UINT swpFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED;
    if (!bringTopmost)
    {
        swpFlags |= SWP_NOZORDER;
    }
    SetWindowPos(state.hwnd, bringTopmost ? HWND_TOPMOST : nullptr,
                 0, 0, 0, 0, swpFlags);
}

void App::EnsureTaskbarShowHook(bool enable)
{
    if (enable)
    {
        if (!taskbarShowHook_)
        {
            DWORD explorerPid = 0;
            if (!hiddenTaskbars_.empty() && hiddenTaskbars_.front().hwnd)
            {
                GetWindowThreadProcessId(hiddenTaskbars_.front().hwnd, &explorerPid);
            }
            else if (HWND realTray = TrayService::RealExplorerTray())
            {
                GetWindowThreadProcessId(realTray, &explorerPid);
            }
            // Kernel-filter EVENT_OBJECT_SHOW strictly to explorer.exe PID so
            // other processes never wake LightDock's UI thread via WinEvent APCs.
            taskbarShowHook_ = SetWinEventHook(
                EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW,
                nullptr, &App::TaskbarShowEventProc,
                explorerPid, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        }
    }
    else if (taskbarShowHook_)
    {
        UnhookWinEvent(taskbarShowHook_);
        taskbarShowHook_ = nullptr;
    }
}

void CALLBACK App::TaskbarShowEventProc(HWINEVENTHOOK,
                                        DWORD event,
                                        HWND hwnd,
                                        LONG idObject,
                                        LONG idChild,
                                        DWORD,
                                        DWORD)
{
    App* self = activeApp_;
    if (!self || event != EVENT_OBJECT_SHOW || !hwnd
        || idObject != OBJID_WINDOW || idChild != CHILDID_SELF
        || self->trayPeekActive_ || !self->config_.settings.blockBottomTaskbar
        || self->exitRequested_)
    {
        return;
    }

    for (HiddenTaskbarState& state : self->hiddenTaskbars_)
    {
        if (state.hwnd == hwnd)
        {
            self->SuppressTaskbarWindow(state);
            break;
        }
    }
}

void App::RestoreBottomTaskbar()
{
    trayPeekActive_ = false;
    trayPeekHovered_ = false;
    trayPeekLeaving_ = false;
    trayHotzoneTracking_ = false;

    EnsureTaskbarShowHook(false);

    for (const HiddenTaskbarState& state : hiddenTaskbars_)
    {
        RestoreTaskbarWindow(state, true);
    }
    hiddenTaskbars_.clear();

    if (weEnabledTaskbarAutoHide_)
    {
        APPBARDATA abd{};
        abd.cbSize = sizeof(abd);
        abd.hWnd = TrayService::RealExplorerTray();
        if (abd.hWnd)
        {
            abd.lParam = static_cast<LPARAM>(originalTaskbarState_);
            TrayService::AppBarMessage(ABM_SETSTATE, &abd);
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
        abd.hWnd = TrayService::RealExplorerTray();
        if (abd.hWnd)
        {
            const UINT_PTR state = TrayService::AppBarMessage(ABM_GETSTATE, &abd);
            if ((state & ABS_AUTOHIDE) == 0)
            {
                originalTaskbarState_ = state;
                abd.lParam = static_cast<LPARAM>(state | ABS_AUTOHIDE);
                TrayService::AppBarMessage(ABM_SETSTATE, &abd);
                weEnabledTaskbarAutoHide_ = true;
                displayResyncPending_ = true;
            }
        }
    }

    const std::vector<HWND> targets = FindBottomTaskbarsOnMonitor(targetMonitor);

    for (const HiddenTaskbarState& oldState : hiddenTaskbars_)
    {
        if (std::find(targets.begin(), targets.end(), oldState.hwnd) == targets.end())
        {
            RestoreTaskbarWindow(oldState, true);
        }
    }

    std::vector<HiddenTaskbarState> nextHidden;
    nextHidden.reserve(targets.size());
    for (HWND hwnd : targets)
    {
        HiddenTaskbarState entry{};
        auto existing = std::find_if(
            hiddenTaskbars_.begin(), hiddenTaskbars_.end(),
            [hwnd](const HiddenTaskbarState& s) { return s.hwnd == hwnd; });
        if (existing != hiddenTaskbars_.end()
            && (existing->addedLayered || existing->addedTransparent
                || existing->savedAlpha))
        {
            entry = *existing;
        }
        else
        {
            entry.hwnd = hwnd;
            const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            entry.addedLayered = (exStyle & WS_EX_LAYERED) == 0;
            entry.addedTransparent = (exStyle & WS_EX_TRANSPARENT) == 0;
            if (!entry.addedLayered)
            {
                entry.savedAlpha = GetLayeredWindowAttributes(
                    hwnd, &entry.originalColorKey, &entry.originalAlpha,
                    &entry.originalLayeredFlags) != FALSE;
                // A previous crashed/killed LightDock instance can leave
                // Shell_TrayWnd layered with alpha=0 and click-through. Treat
                // that ghost state as ours so exiting always restores it.
                if (entry.savedAlpha && (entry.originalLayeredFlags & LWA_ALPHA) != 0
                    && entry.originalAlpha == 0)
                {
                    entry.addedLayered = true;
                    entry.addedTransparent = true;
                    entry.savedAlpha = false;
                }
            }
        }
        SuppressTaskbarWindow(entry);
        nextHidden.push_back(entry);
    }
    hiddenTaskbars_ = std::move(nextHidden);
    EnsureTaskbarShowHook(!hiddenTaskbars_.empty());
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
        for (HWND hwnd : FindBottomTaskbarsOnMonitor(targetMonitor))
        {
            HiddenTaskbarState entry{};
            entry.hwnd = hwnd;
            hiddenTaskbars_.push_back(entry);
        }
    }

    trayPeekActive_ = true;
    trayPeekHovered_ = false;
    trayPeekLeaving_ = false;
    trayPeekStartedAt_ = std::chrono::steady_clock::now();
    trayHotzoneTracking_ = false;

    EnsureTaskbarShowHook(false);

    for (HiddenTaskbarState& state : hiddenTaskbars_)
    {
        RestoreTaskbarWindow(state, true);
        state.addedLayered = false;
        state.addedTransparent = false;
        state.savedAlpha = false;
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

void App::ToggleCustomTrayPopup(int itemIndex)
{
    const DockEdge edge = config_.settings.dockEdge;
    const bool arrowAtBottom = (edge != DockEdge::Top);
    POINT anchor{};
    if (itemIndex >= 0 && static_cast<size_t>(itemIndex) < items_.size())
    {
        const DockItem& item = *items_[static_cast<size_t>(itemIndex)];
        const bool vertical = edge == DockEdge::Left || edge == DockEdge::Right;
        if (vertical)
        {
            const RECT rc = ItemScreenRect(item);
            anchor.x = (rc.left + rc.right) / 2;
            anchor.y = rc.top - static_cast<LONG>(std::lround(kBubbleGap * dockScale_));
        }
        else
        {
            const float y = edge == DockEdge::Top
                ? item.baselineBottom + kBubbleGap * dockScale_
                : item.baselineBottom - item.size - kBubbleGap * dockScale_;
            const auto tip = dockTransform_.ToPhysical(item.centerX, y);
            const RECT bounds = window_.GetBounds();
            anchor.x = bounds.left + std::lround(tip.x);
            anchor.y = bounds.top + std::lround(tip.y);
        }
    }
    else
    {
        GetCursorPos(&anchor);
    }

    trayService_.TogglePopup(
        window_.Handle(),
        anchor,
        CurrentWorkArea(),
        config_.settings.englishLanguage,
        []() { SendWinKeyCombo('A'); },
        []() { SendWinKeyCombo('N'); },
        arrowAtBottom);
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
        for (const HiddenTaskbarState& state : hiddenTaskbars_)
        {
            HWND hwnd = state.hwnd;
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

    // Smooth the enter/exit envelope with a fast critically-damped spring so
    // entering and leaving feels cushioned, while horizontal icon sweeps track
    // the cursor crisply via first-order smoothing without inertia lag.
    hoverPresenceSpring_.target = wanted;
    const SpringParams& presenceParams =
        wanted >= hoverPresenceSpring_.value ? kHoverEnterSpring : kHoverExitSpring;
    hoverPresenceSpring_.Update(hoverDt, presenceParams);
    hoverPresence_ = ClampF(hoverPresenceSpring_.value, 0.0f, 1.0f);

    // Follow the cursor while it still drives the dock; hold the last
    // influential position through the exit so the magnified wave shrinks
    // smoothly in place.
    if (wanted > 0.0f)
    {
        anchorX_ = mouseX_;
    }

    const float expansion = config_.settings.panelMode == PanelMode::Fixed
        ? (std::max)(0.0f, panelWidth_.value - geometry_.basePanelWidth) : 0.0f;
    UpdateScaleTargets(pointers_, anchorX_, hoverPresence_, metrics_, expansion);

    bool moving = !hoverPresenceSpring_.Settled(presenceParams)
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
            item->scaleSpring.velocity = 0.0f;
            if (StepExponential(item->scaleSpring.value,
                                item->scaleSpring.target,
                                hoverDt, kScaleTrackTauSeconds,
                                kScaleSnapEpsilon))
            {
                moving = true;
            }
            item->scale = ClampF(item->scaleSpring.value,
                                 0.5f, metrics_.magnification + 0.1f);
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

        const bool showUnread =
            config_.settings.showUnreadBadges && item->unreadCount > 0;
        const float badgeTarget =
            ((item->hasAttention && config_.settings.notifyAttention)
             || showUnread) ? 1.0f : 0.0f;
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
        // Expand once on entry, collapse on exit in lockstep with the icons.
        const float fixedStretch = (std::max)(
            0.0f, geometry_.maxPanelWidth - geometry_.basePanelWidth);
        panelWidth_.target = geometry_.basePanelWidth
            + fixedStretch * hoverPresence_;
        panelWidth_.velocity = 0.0f;
        if (StepExponential(panelWidth_.value, panelWidth_.target,
                            hoverDt, kPanelTrackTauSeconds, kPanelSnapEpsilon))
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
    const bool hadWindowMenu = windowMenuVisible_;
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

    // During the crossing grace period the preview keeps the dock interactive.
    // Its delayed close may be the last event before idle, with no mouse move
    // left to restore click-through and the passive input sensor.
    if (hadWindowMenu && !windowMenuVisible_ && !modal_ && !externalDragActive_
        && draggingIndex_ < 0 && pressedIndex_ < 0)
    {
        CheckPointer();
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
        if (renderer_.IsDirectComposition())
        {
            renderer_.PresentComposition(window_.SourceOrigin());
        }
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
        ParseHexColor(config_.settings.hideIndicatorColor,
                      red, green, blue, colorAlpha);
        const COLORREF indicatorColor = RGB(
            static_cast<BYTE>(std::lround(ClampF(red, 0.0f, 1.0f) * 255.0f)),
            static_cast<BYTE>(std::lround(ClampF(green, 0.0f, 1.0f) * 255.0f)),
            static_cast<BYTE>(std::lround(ClampF(blue, 0.0f, 1.0f) * 255.0f)));
        const float configuredOpacity =
            ClampF(config_.settings.hideIndicatorOpacity, 0.0f, 1.0f);
        const BYTE indicatorOpacity = configuredOpacity <= 0.001f
            ? 0
            : static_cast<BYTE>((std::max)(1L, std::lround(
                  255.0f * configuredOpacity
                  * ClampF(colorAlpha, 0.0f, 1.0f)
                  * ClampF(hideIndicatorVisibility_.value, 0.0f, 1.0f))));
        window_.UpdateHideIndicator(
            indicatorOpacity > 0, indicatorX, indicatorY, indicatorWidth,
            actualIndicatorHeight,
            indicatorOpacity, indicatorColor);
        if (indicatorOpacity > 0)
        {
            window_.EnsureHideIndicatorTopmost(
                fullscreenVisibility_.value > 0.01f);
        }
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
                             config_.settings.borderOpacity,
                             config_.settings.liquidGlassRim);

    for (size_t i = 1; i < items_.size(); ++i)
    {
        const DockItem& left = *items_[i - 1];
        const DockItem& right = *items_[i];
        if (left.group() == right.group()) continue;
        // Centre the line in the visible empty gap, even when the two
        // neighbouring icons have different animated magnification.
        const float dividerX = (left.x + left.width + right.x) * 0.5f;
        const float inset = metrics_.paddingY * 0.7f + 2.0f * dpiScale_;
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
        const bool useCustomPlate = own.custom;

        // How much of the plate the icon itself occupies. Non-custom icons
        // always follow the global icon background default.
        const float iconFill = plateOn
            ? ClampF((useCustomPlate && own.iconScale > 0.0f)
                         ? own.iconScale : backdrop.iconScale,
                     0.4f, 1.5f)
            : (item->kind == DockItemKind::FileExplorer ? 0.78f : 1.0f);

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
                config_.settings.clockAnalog
                    ? config_.settings.analogClockColors.opacity
                    : (own.opacity >= 0.0f ? own.opacity : backdrop.opacity),
                0.0f, 1.0f);
            const float rimOpacity = ClampF(
                config_.settings.clockAnalog
                    ? config_.settings.analogClockColors.borderOpacity
                    : (own.strokeOpacity >= 0.0f
                           ? own.strokeOpacity
                           : backdrop.strokeOpacity),
                0.0f, 1.0f);

            D2D1_COLOR_F top{};
            D2D1_COLOR_F middle{};
            D2D1_COLOR_F bottomColor{};
            bool useMiddle = false;
            int gradStyle = own.gradientStyle;
            D2D1_COLOR_F rimColor = PlateColor(own.strokeColor, D2D1::ColorF(1, 1, 1, 1));
            DigitalClockColors effectiveDigital = config_.settings.digitalClockColors;
            D2D1_COLOR_F analogInk{};
            D2D1_COLOR_F analogSecondHand = D2D1::ColorF(0.95f, 0.53f, 0.16f, 1.0f);

            if (config_.settings.clockAnalog)
            {
                const AnalogClockColors& ac = config_.settings.analogClockColors;
                top = ColorFOf(ac.top);
                bottomColor = ac.customBottom
                    ? ColorFOf(ac.bottom) : DerivedPlateBottom(top);
                gradStyle = ac.gradientStyle;
                rimColor = ColorFOf(ac.border);
                analogInk = ColorFOf(ac.ink);
                analogSecondHand = ColorFOf(ac.secondHand);
            }
            else
            {
                top = PlateColor(own.top, kDefaultPlateTop);
                bottomColor = own.customBottom
                    ? PlateColor(own.bottom, DerivedPlateBottom(top))
                    : DerivedPlateBottom(top);
            }

            renderer_.DrawIconBackdrop(
                plate,
                baseRadius * visualScale,
                plateOpacity,
                true,
                top,
                bottomColor,
                gradStyle,
                useMiddle,
                middle);

            const bool clipped = (clockFill > 1.08f) && renderer_.PushRoundedClip(
                D2D1::RoundedRect(plate, baseRadius * visualScale,
                                  baseRadius * visualScale));
            if (!config_.settings.clockAnalog)
            {
                renderer_.DrawDigitalClock(faceRect, clockHour_, clockMinute_,
                                           effectiveDigital, true,
                                           config_.settings.clockDigitWeight);
            }
            else
            {
                renderer_.DrawAnalogClock(
                    faceRect,
                    clockHour_,
                    clockMinute_,
                    clockSecond_,
                    analogInk,
                    analogSecondHand,
                    config_.settings.analogClockColors.showSecondHand);
            }
            if (clipped)
            {
                renderer_.PopClip();
            }

            renderer_.DrawPlateRim(
                plate,
                baseRadius * visualScale,
                rimOpacity,
                config_.settings.backdrop.strokeWidth
                    * dockScale_ * visualScale,
                rimColor);
            continue;
        }

        if (item->IsDownloads())
        {
            const float dlSize = size * 1.08f;
            const float cy = bottom - size * 0.5f;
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
                    const float half = dlSize * 0.5f;
                    renderer_.DrawDownloadStack(
                        images, count,
                        D2D1::RectF(item->centerX - half, cy - half,
                                    item->centerX + half, cy + half),
                        config_.settings.downloadStackPaper);
                    continue;
                }
            }
            if (item->EnsureIconBitmap(renderer_.Target(), renderer_.Wic(), displaySize, 0.f, 1.f))
            {
                const float half = dlSize * 0.5f * (own.iconScale > 0.f ? own.iconScale : 1.f);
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

            const bool clipped = plateOn && (gridFill > 1.02f)
                && renderer_.PushRoundedClip(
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

        const bool skipRoundedClip = !plateOn
            && item->kind == DockItemKind::FileExplorer;
        const float plateCornerFraction = skipRoundedClip
            ? 0.0f
            : ((backdrop.cornerRadius * dockScale_)
               / (std::max)(1.0f, metrics_.iconSize));

        if (!item->EnsureIconBitmap(renderer_.Target(), renderer_.Wic(),
                                    displaySize, plateCornerFraction, iconFill))
        {
            continue;
        }


        const D2D1_RECT_F plate = D2D1::RectF(
            item->centerX - size * 0.5f,
            bottom - size,
            item->centerX + size * 0.5f,
            bottom);

        const float plateOpacity = ClampF(
            (useCustomPlate && own.opacity >= 0.0f) ? own.opacity : backdrop.opacity,
            0.0f, 1.0f);

        // Non-custom icons inherit colors, gradient and border from global
        // settings (`backdrop`); custom icons use their own overrides.
        const D2D1_COLOR_F top = useCustomPlate
            ? PlateColor(own.top, kDefaultPlateTop)
            : PlateColor(backdrop.top, kDefaultPlateTop);
        const bool useSecondStop = useCustomPlate
            ? own.customBottom : backdrop.customBottom;
        const D2D1_COLOR_F bottomColor = useSecondStop
            ? PlateColor(useCustomPlate ? own.bottom : backdrop.bottom,
                         DerivedPlateBottom(top))
            : DerivedPlateBottom(top);
        const int gradStyle = useCustomPlate
            ? own.gradientStyle : backdrop.gradientStyle;

        const bool drawBackdrop = plateOn
            && !(item->iconIsFullBleed && !useCustomPlate && iconFill >= 0.98f);
        if (drawBackdrop)
        {
            renderer_.DrawIconBackdrop(
                plate,
                baseRadius * visualScale,
                plateOpacity,
                true,
                top,
                bottomColor,
                gradStyle);
        }

        const float iconSize = size * iconFill;
        const float iconTop = plate.top + (size - iconSize) * 0.5f;
        renderer_.DrawIcon(item->icon.Get(),
            D2D1::RectF(item->centerX - iconSize * 0.5f,
                        iconTop,
                        item->centerX + iconSize * 0.5f,
                        iconTop + iconSize));

        // Crisp, uniform hairline contour around the clipped tile so dark
        // full-bleed icons stay cleanly separated from a dark Dock panel.
        if (plateOn)
        {
            const float rimOpacity = (useCustomPlate && item->plate.strokeOpacity >= 0.0f)
                ? item->plate.strokeOpacity
                : backdrop.strokeOpacity;
            if (rimOpacity > 0.001f && backdrop.strokeWidth > 0.01f)
            {
                const std::wstring& rimHex = (useCustomPlate && !item->plate.strokeColor.empty())
                    ? item->plate.strokeColor
                    : backdrop.strokeColor;
                renderer_.DrawPlateRim(plate,
                                       baseRadius * visualScale,
                                       rimOpacity,
                                       backdrop.strokeWidth * dockScale_ * visualScale,
                                       [&]()
                                       {
                                           float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
                                           if (ParseHexColor(rimHex, r, g, b, a))
                                           {
                                               return D2D1::ColorF(r, g, b, a);
                                           }
                                           return D2D1::ColorF(1, 1, 1, 1);
                                       }());
            }
        }

        if (item->attentionBadgePresence > 0.005f)
        {
            const int unread = config_.settings.showUnreadBadges
                ? item->unreadCount : 0;
            renderer_.DrawAttentionBadge(
                plate, dockScale_, item->attentionBadgePresence, unread);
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
        && !trayService_.IsPopupOpen()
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
        // Always render a single running indicator dot per icon.
        renderer_.DrawIndicator(
            item->centerX - dot * 0.5f,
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

    const bool presented = renderer_.IsDirectComposition()
        ? renderer_.PresentComposition(window_.SourceOrigin())
        : window_.Present(renderer_.SurfaceDC(), renderer_.Width(), renderer_.Height());
    if (presented)
    {
        const auto& settings = config_.settings;
        const auto panel = dockTransform_.ToPhysical(D2D1::RectF(
            frame_.panelX, geometry_.panelY, frame_.panelX + frame_.panelWidth,
            geometry_.panelY + geometry_.panelHeight));
        window_.UpdateGlass(settings.frostedGlass && settings.backgroundOpacity < 1.0f,
                            fullscreenVisibility_.value > 0.0f, panel, metrics_.cornerRadius);
    }

    // When an auto-hidden dock finishes revealing without the pointer ever
    // entering the panel, evaluate CheckPointer once so autoHideDelayMs arms.
    if (config_.settings.autoHide && !fullscreenActive_
        && fullscreenVisibility_.value > 0.95f
        && !mouseActive_ && !autoHideHidePending_
        && !settingsWindowOpen_ && !launcher_.Visible()
        && !collectionMenuOpen_ && !trayService_.IsPopupOpen())
    {
        CheckPointer();
    }
    SyncInputSensors();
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

    if (fullscreenActive_ && config_.settings.showOverFullscreen)
    {
        const auto now = std::chrono::steady_clock::now();
        const float previousTarget = fullscreenVisibility_.target;
        const RECT monitorRect = monitorIndex_ >= 0
                && monitorIndex_ < static_cast<int>(monitors_.size())
            ? monitors_[static_cast<size_t>(monitorIndex_)].rect
            : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
                   GetSystemMetrics(SM_CYSCREEN)};
        const LONG revealBand = (std::max)(4L, static_cast<LONG>(
            std::lround(6.0f * dockScale_)));
        bool atEdge = false;
        switch (config_.settings.dockEdge)
        {
        case DockEdge::Top:
            atEdge = cursor.x >= monitorRect.left && cursor.x < monitorRect.right
                && cursor.y >= monitorRect.top && cursor.y <= monitorRect.top + revealBand;
            break;
        case DockEdge::Left:
            atEdge = cursor.y >= monitorRect.top && cursor.y < monitorRect.bottom
                && cursor.x >= monitorRect.left && cursor.x <= monitorRect.left + revealBand;
            break;
        case DockEdge::Right:
            atEdge = cursor.y >= monitorRect.top && cursor.y < monitorRect.bottom
                && cursor.x < monitorRect.right && cursor.x >= monitorRect.right - revealBand;
            break;
        case DockEdge::Bottom:
        default:
            atEdge = cursor.x >= monitorRect.left && cursor.x < monitorRect.right
                && cursor.y >= monitorRect.bottom - revealBand && cursor.y < monitorRect.bottom;
            break;
        }

        const bool keepOpen = inside || overWindowMenu || collectionMenuOpen_
            || settingsWindowOpen_ || draggingIndex_ >= 0 || pressedIndex_ >= 0;
        if (fullscreenVisibility_.target >= 0.5f)
        {
            if (!atEdge && !keepOpen)
            {
                SetFullscreenVisibilityTarget(0.0f);
                fullscreenEdgeDwellActive_ = false;
            }
            else
            {
                window_.EnsureTopmost();
            }
        }
        else if (atEdge)
        {
            if (!fullscreenEdgeDwellActive_)
            {
                fullscreenEdgeDwellActive_ = true;
                fullscreenEdgeDwellStart_ = now;
            }
            else if ((now - fullscreenEdgeDwellStart_) >= std::chrono::milliseconds(350))
            {
                SetFullscreenVisibilityTarget(1.0f);
                window_.EnsureTopmost();
            }
        }
        else
        {
            fullscreenEdgeDwellActive_ = false;
        }

        if (fullscreenVisibility_.target != previousTarget)
        {
            WakeAnimation();
        }
    }
    else
    {
        fullscreenEdgeDwellActive_ = false;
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
            || collectionMenuOpen_ || trayService_.IsPopupOpen()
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
            const LONG revealBand = (std::max)(6L, static_cast<LONG>(
                std::lround(8.0f * dockScale_)));
            const LONG revealSpanPad = (std::max)(24L, static_cast<LONG>(
                std::lround(32.0f * dockScale_)));
            const RECT dockBounds = window_.GetBounds();
            const bool verticalDock = config_.settings.dockEdge == DockEdge::Left
                || config_.settings.dockEdge == DockEdge::Right;
            const float effectivePanelWidth = frame_.panelWidth > 0.0f
                ? frame_.panelWidth
                : geometry_.basePanelWidth;
            LONG dockSpanStart = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left)
                + frame_.panelX));
            LONG dockSpanEnd = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left)
                + frame_.panelX + effectivePanelWidth));
            if (dockSpanEnd <= dockSpanStart)
            {
                const LONG axisCenter = verticalDock
                    ? (monitorRect.top + monitorRect.bottom) / 2
                    : (monitorRect.left + monitorRect.right) / 2;
                const LONG halfSpan = (std::max)(
                    120L, static_cast<LONG>(std::lround(effectivePanelWidth * 0.5f)));
                dockSpanStart = axisCenter - halfSpan;
                dockSpanEnd = axisCenter + halfSpan;
            }
            const bool alongDock = verticalDock
                ? cursor.y >= dockSpanStart - revealSpanPad
                    && cursor.y <= dockSpanEnd + revealSpanPad
                : cursor.x >= dockSpanStart - revealSpanPad
                    && cursor.x <= dockSpanEnd + revealSpanPad;
            const bool inTargetMonitor = PtInRect(&monitorRect, cursor) != FALSE;
            bool atRevealEdge = false;
            RECT indicatorRect{};
            if (inTargetMonitor && window_.GetHideIndicatorBounds(indicatorRect))
            {
                const LONG pad = (std::max)(4L, static_cast<LONG>(
                    std::lround(5.0f * dockScale_)));
                RECT hitRect = indicatorRect;
                InflateRect(&hitRect, pad, pad);
                if (cursor.x >= hitRect.left && cursor.x <= hitRect.right
                    && cursor.y >= hitRect.top && cursor.y <= hitRect.bottom)
                {
                    atRevealEdge = true;
                }
            }
            if (inTargetMonitor && !atRevealEdge)
            {
                switch (config_.settings.dockEdge)
                {
                case DockEdge::Top:
                    atRevealEdge = alongDock
                        && cursor.y >= monitorRect.top
                        && cursor.y <= monitorRect.top + revealBand;
                    break;
                case DockEdge::Left:
                    atRevealEdge = alongDock
                        && cursor.x >= monitorRect.left
                        && cursor.x <= monitorRect.left + revealBand;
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
            }

            // Once reveal has begun (or while the dock is visible), keep it
            // open if the pointer is anywhere inside the revealed corridor
            // between the screen edge and the panel top. This prevents moving
            // off the 8 px screen edge toward the icons mid-animation—or
            // pausing in the bottom gap—from cancelling the reveal.
            bool inRevealedCorridor = false;
            if (inTargetMonitor
                && (fullscreenVisibility_.target >= 0.5f
                    || fullscreenVisibility_.value > 0.01f))
            {
                const LONG corridorPad = (std::max)(8L, static_cast<LONG>(
                    std::lround(metrics_.hitMargin)));
                const LONG corridorDepth = (std::max)(
                    revealBand,
                    static_cast<LONG>(std::lround(
                        kBottomGap * dockScale_ + geometry_.panelHeight
                        + metrics_.hitMargin)));
                const bool alongCorridor = verticalDock
                    ? cursor.y >= dockSpanStart - corridorPad
                        && cursor.y <= dockSpanEnd + corridorPad
                    : cursor.x >= dockSpanStart - corridorPad
                        && cursor.x <= dockSpanEnd + corridorPad;
                switch (config_.settings.dockEdge)
                {
                case DockEdge::Top:
                    inRevealedCorridor = alongCorridor
                        && cursor.y >= monitorRect.top
                        && cursor.y <= monitorRect.top + corridorDepth;
                    break;
                case DockEdge::Left:
                    inRevealedCorridor = alongCorridor
                        && cursor.x >= monitorRect.left
                        && cursor.x <= monitorRect.left + corridorDepth;
                    break;
                case DockEdge::Right:
                    inRevealedCorridor = alongCorridor
                        && cursor.x < monitorRect.right
                        && cursor.x >= monitorRect.right - corridorDepth;
                    break;
                case DockEdge::Bottom:
                default:
                    inRevealedCorridor = alongCorridor
                        && cursor.y >= monitorRect.bottom - corridorDepth
                        && cursor.y < monitorRect.bottom;
                    break;
                }
            }

            if ((inTargetMonitor && inside) || atRevealEdge || inRevealedCorridor)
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

        // Explorer's own auto-hidden taskbar or other topmost windows can raise
        // themselves above LightDock or its hidden trigger bar. Reassert topmost
        // both while revealed and while the trigger bar is shown.
        if (config_.settings.autoHide)
        {
            if (fullscreenVisibility_.target > 0.0f)
            {
                window_.EnsureTopmost();
            }
            else
            {
                RECT indBounds{};
                if (config_.settings.hideIndicatorOpacity > 0.001f
                    && fullscreenVisibility_.value <= 0.01f
                    && !settingsWindowOpen_ && !launcher_.Visible()
                    && !window_.GetHideIndicatorBounds(indBounds))
                {
                    WakeAnimation();
                }
                window_.EnsureHideIndicatorTopmost(
                    fullscreenVisibility_.value > 0.01f);
            }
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
        else if (!overWindowMenu && draggingIndex_ < 0 && !externalDragActive_)
        {
            if (std::fabs(mouseX_ - x) > 0.25f || std::fabs(mouseY_ - y) > 0.25f)
            {
                mouseX_ = x;
                mouseY_ = y;
                WakeAnimation();
            }
        }
    }
    else if (mouseActive_ && !collectionMenuOpen_)
    {
        mouseActive_ = false;
        WakeAnimation();
    }

    if (inside && !overWindowMenu)
    {
        mouseY_ = y;
    }
    SyncInputSensors();
}

void App::SyncInputSensors()
{
    if (!window_.Handle())
    {
        return;
    }

    const RECT monitorRect = (monitorIndex_ >= 0
                              && monitorIndex_ < static_cast<int>(monitors_.size()))
        ? monitors_[static_cast<size_t>(monitorIndex_)].rect
        : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};

    // 1. Bottom-right native tray hotzone sensor.
    const bool enableCorner = config_.settings.blockBottomTaskbar
        && config_.settings.trayCornerHotzone
        && !fullscreenActive_ && !trayPeekActive_
        && !modal_ && !settingsWindowOpen_
        && !launcher_.Visible() && !exitRequested_;
    const LONG hotW = (std::max)(12L, static_cast<LONG>(std::lround(24.0f * dpiScale_)));
    const LONG hotH = (std::max)(2L, static_cast<LONG>(std::lround(4.0f * dpiScale_)));
    const RECT cornerRect{
        monitorRect.right - hotW,
        monitorRect.bottom - hotH,
        monitorRect.right,
        monitorRect.bottom,
    };

    // 2. Screen-edge reveal sensor (for Auto-Hide or Show-Over-Fullscreen).
    const bool dockHidden = fullscreenVisibility_.target < 0.5f
        && fullscreenVisibility_.value < 0.15f;
    const bool enableEdge = !modal_ && !exitRequested_ && dockHidden
        && ((config_.settings.autoHide && !fullscreenActive_ && !trayPeekActive_)
            || (fullscreenActive_ && config_.settings.showOverFullscreen));
    RECT edgeRect{};
    if (enableEdge)
    {
        const LONG stripThick = (std::max)(
            2L,
            static_cast<LONG>(std::lround(
                (fullscreenActive_ ? 3.0f : 5.0f) * dockScale_)));
        if (fullscreenActive_ && config_.settings.showOverFullscreen)
        {
            switch (config_.settings.dockEdge)
            {
            case DockEdge::Top:
                edgeRect = RECT{monitorRect.left, monitorRect.top,
                                monitorRect.right, monitorRect.top + stripThick};
                break;
            case DockEdge::Left:
                edgeRect = RECT{monitorRect.left, monitorRect.top,
                                monitorRect.left + stripThick, monitorRect.bottom};
                break;
            case DockEdge::Right:
                edgeRect = RECT{monitorRect.right - stripThick, monitorRect.top,
                                monitorRect.right, monitorRect.bottom};
                break;
            case DockEdge::Bottom:
            default:
                edgeRect = RECT{monitorRect.left, monitorRect.bottom - stripThick,
                                monitorRect.right, monitorRect.bottom};
                break;
            }
        }
        else
        {
            const LONG revealSpanPad = (std::max)(
                24L, static_cast<LONG>(std::lround(32.0f * dockScale_)));
            const RECT dockBounds = window_.GetBounds();
            const bool verticalDock = config_.settings.dockEdge == DockEdge::Left
                || config_.settings.dockEdge == DockEdge::Right;
            const float effW = frame_.panelWidth > 0.0f
                ? frame_.panelWidth : geometry_.basePanelWidth;
            const float px0 = frame_.panelWidth > 0.0f
                ? frame_.panelX
                : (static_cast<float>(geometry_.surfaceWidth) - effW) * 0.5f;
            LONG spanStart = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left) + px0))
                - revealSpanPad;
            LONG spanEnd = static_cast<LONG>(std::lround(
                (verticalDock ? dockBounds.top : dockBounds.left) + px0 + effW))
                + revealSpanPad;
            if (verticalDock)
            {
                spanStart = (std::max)(monitorRect.top, spanStart);
                spanEnd = (std::min)(monitorRect.bottom, spanEnd);
                edgeRect = (config_.settings.dockEdge == DockEdge::Left)
                    ? RECT{monitorRect.left, spanStart,
                           monitorRect.left + stripThick, spanEnd}
                    : RECT{monitorRect.right - stripThick, spanStart,
                           monitorRect.right, spanEnd};
            }
            else
            {
                spanStart = (std::max)(monitorRect.left, spanStart);
                spanEnd = (std::min)(monitorRect.right, spanEnd);
                edgeRect = (config_.settings.dockEdge == DockEdge::Top)
                    ? RECT{spanStart, monitorRect.top,
                           spanEnd, monitorRect.top + stripThick}
                    : RECT{spanStart, monitorRect.bottom - stripThick,
                           spanEnd, monitorRect.bottom};
            }
        }

        if (enableCorner && config_.settings.dockEdge == DockEdge::Bottom
            && edgeRect.right > cornerRect.left)
        {
            edgeRect.right = cornerRect.left;
        }
    }

    // 3. Resting dock panel hit-gate (active whenever DockWindow is click-through
    //    so hovering or dragging a file onto the panel wakes immediately with 0 polling).
    const bool dockVisible = fullscreenVisibility_.value > 0.35f
        && (!fullscreenActive_ || config_.settings.showOverFullscreen);
    const bool enableHitGate = window_.IsClickThrough() && dockVisible
        && !modal_ && !exitRequested_ && !externalDragActive_;
    RECT hitRect{};
    int hitRadius = 0;
    if (enableHitGate)
    {
        const float effW = frame_.panelWidth > 0.0f
            ? frame_.panelWidth : geometry_.basePanelWidth;
        const float px0 = frame_.panelWidth > 0.0f
            ? frame_.panelX
            : (static_cast<float>(geometry_.surfaceWidth) - effW) * 0.5f;
        const float pad = metrics_.hitMargin;
        const D2D1_RECT_F logicalGate = D2D1::RectF(
            px0 - pad,
            geometry_.panelY - pad * 0.5f,
            px0 + effW + pad,
            geometry_.panelY + geometry_.panelHeight + pad * 0.5f);
        const D2D1_RECT_F physGate = dockTransform_.ToPhysical(logicalGate);
        const RECT dockBounds = window_.GetBounds();
        const RECT rawGate{
            dockBounds.left + static_cast<LONG>(std::floor(physGate.left)),
            dockBounds.top + static_cast<LONG>(std::floor(physGate.top)),
            dockBounds.left + static_cast<LONG>(std::ceil(physGate.right)),
            dockBounds.top + static_cast<LONG>(std::ceil(physGate.bottom)),
        };
        IntersectRect(&hitRect, &rawGate, &monitorRect);
        hitRadius = static_cast<int>(std::lround(metrics_.cornerRadius));
    }

    window_.UpdateInputSensors(
        enableHitGate, hitRect, hitRadius,
        enableEdge, edgeRect,
        enableCorner, cornerRect);
}

void App::WakeAnimation()
{
    // Tick owns animating_: only an unfinished animation carries elapsed
    // time into the next frame. A new input just requests a frame.
    needsRender_ = true;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

bool App::HitTest(float x, float y)
{
    const bool fullscreenBlocked = fullscreenActive_
        && !(config_.settings.showOverFullscreen && fullscreenVisibility_.value > 0.35f);
    if (modal_ || fullscreenBlocked || exitRequested_)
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
    if (modal_ || collectionMenuOpen_)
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

    const float physicalX = x;
    const float physicalY = y;
    if (draggingIndex_ < 0 && pressedIndex_ < 0 && !externalDragActive_
        && !HitTest(physicalX, physicalY))
    {
        if (mouseActive_)
        {
            mouseActive_ = false;
            WakeAnimation();
        }
        if (!windowMenuVisible_)
        {
            window_.SetClickThrough(true);
            SyncInputSensors();
        }
        if (config_.settings.autoHide
            || (fullscreenActive_ && config_.settings.showOverFullscreen))
        {
            CheckPointer();
        }
        return;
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

void App::OnMouseLeave()
{
    if (modal_ || collectionMenuOpen_)
    {
        return;
    }
    CheckPointer();
}

void App::OnEdgeSensorMouse(bool inside)
{
    if (modal_ || exitRequested_)
    {
        return;
    }
    if (inside)
    {
        if (fullscreenActive_ && config_.settings.showOverFullscreen)
        {
            if (!fullscreenEdgeDwellActive_)
            {
                fullscreenEdgeDwellActive_ = true;
                fullscreenEdgeDwellStart_ = std::chrono::steady_clock::now();
            }
        }
        else
        {
            CheckPointer();
        }
    }
    else
    {
        fullscreenEdgeDwellActive_ = false;
        if (config_.settings.autoHide)
        {
            CheckPointer();
        }
    }
}

void App::OnCornerSensorMouse(bool inside)
{
    if (modal_ || exitRequested_)
    {
        trayHotzoneTracking_ = false;
        return;
    }
    if (inside)
    {
        if (config_.settings.blockBottomTaskbar
            && config_.settings.trayCornerHotzone
            && !fullscreenActive_ && !trayPeekActive_
            && !settingsWindowOpen_ && !launcher_.Visible())
        {
            const bool mouseButtonDown =
                (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0
                || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
            if (!mouseButtonDown && !trayHotzoneTracking_)
            {
                trayHotzoneTracking_ = true;
                trayHotzoneSince_ = std::chrono::steady_clock::now();
            }
        }
    }
    else
    {
        trayHotzoneTracking_ = false;
    }
}

void App::OnImeModifierKey(bool profileSwitchHint)
{
    if (exitRequested_ || !HasBuiltInDockItem(DockItemKind::ImeSwitcher))
    {
        return;
    }
    if (profileSwitchHint)
    {
        imeProfileQueryNeeded_ = true;
    }
    imeCheckPending_ = true;
    imeCheckAt_ = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(35);
}

void App::OnInputLanguageChanged()
{
    imeProfilesCached_ = false;
    imeProfileQueryNeeded_ = true;
    if (!exitRequested_ && HasBuiltInDockItem(DockItemKind::ImeSwitcher))
    {
        imeCheckPending_ = true;
        imeCheckAt_ = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(20);
    }
}

void App::OnDirectoryWatchTriggered()
{
    if (exitRequested_)
    {
        return;
    }
    toastDirDirty_ = config_.settings.showUnreadBadges;
    folderDirDirty_ = true;
    dirSyncPending_ = true;
    dirSyncAt_ = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(150);
}

void App::OnWatchedProcessExited()
{
    if (!exitRequested_)
    {
        ScheduleWindowSync(35, true);
    }
}

void App::OnPreviewMouseMove(int row)
{
    if (modal_ || !windowMenuVisible_)
    {
        return;
    }
    windowMenuLeaveElapsed_ = 0.0f;
    if (windowMenuHoveredRow_ != row)
    {
        windowMenuHoveredRow_ = row;
        needsRender_ = true;
    }
}

void App::OnPreviewMouseLeave()
{
    if (modal_)
    {
        return;
    }
    if (windowMenuHoveredRow_ != -1)
    {
        windowMenuHoveredRow_ = -1;
        windowPreview_.SetHoveredRow(-1);
        needsRender_ = true;
    }
    CheckPointer();
    if (windowMenuVisible_)
    {
        WakeAnimation();
    }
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

    ActivateWindowWithGenie(**item, target);
}

void App::OnPreviewWindowClosed(int row)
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
    if (target && IsWindow(target))
    {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    (*item)->windows.erase(
        (*item)->windows.begin() + static_cast<ptrdiff_t>(row));
    if ((*item)->windows.empty())
    {
        windowMenuVisible_ = false;
        windowMenuHoveredRow_ = -1;
        windowMenuPressedRow_ = -1;
        windowMenuLeaveElapsed_ = 0.0f;
        windowMenuBounds_ = D2D1::RectF(0, 0, 0, 0);
        windowPreview_.Hide();
    }
    else
    {
        windowMenuHoveredRow_ = (std::min)(
            windowMenuHoveredRow_,
            static_cast<int>((*item)->windows.size()) - 1);
    }

    needsRender_ = true;
    WakeAnimation();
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
            finishingDrag_ = true;
            if (GetCapture() == window_.Handle())
            {
                ReleaseCapture();
            }

            FinishIconDrag(x, y);
            finishingDrag_ = false;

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
            const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            LaunchApplication(static_cast<size_t>(index), shiftHeld);
        }

        return;
    }

    if (button == 2 && !down)
    {
        const int index = IndexAtPoint(x, y);
        if (index >= 0)
        {
            LaunchApplication(static_cast<size_t>(index), true);
        }
        return;
    }

    if (button == 1 && !down)
    {
        ShowContextMenu(IndexAtPoint(x, y), x, y);
    }
}

void App::OnCaptureLost()
{
    if (!finishingDrag_ && collectionDragOutActive_)
    {
        CancelCollectionDragOut();
    }
}

void CALLBACK App::MinimizeEventProc(HWINEVENTHOOK,
                                     DWORD event,
                                     HWND hwnd,
                                     LONG idObject,
                                     LONG idChild,
                                     DWORD,
                                     DWORD)
{
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF
        || !activeApp_ || !hwnd)
    {
        return;
    }
    if (event == EVENT_SYSTEM_MINIMIZESTART)
    {
        activeApp_->OnWindowMinimizeStart(hwnd);
    }
    else if (event == EVENT_SYSTEM_MINIMIZEEND)
    {
        activeApp_->OnWindowMinimizeEnd(hwnd);
    }
}

RECT App::ScreenRectForItem(const DockItem* item) const
{
    const RECT monitorRect = monitorIndex_ >= 0
            && monitorIndex_ < static_cast<int>(monitors_.size())
        ? monitors_[static_cast<size_t>(monitorIndex_)].rect
        : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
               GetSystemMetrics(SM_CYSCREEN)};

    RECT iconScreen{};
    if (item && item->size > 1.0f)
    {
        const float half = item->size * 0.5f;
        const D2D1_RECT_F logicalIcon = D2D1::RectF(
            item->centerX - half,
            item->baselineBottom - item->size,
            item->centerX + half,
            item->baselineBottom);
        const D2D1_RECT_F physicalIcon = dockTransform_.ToPhysical(logicalIcon);
        const RECT dockBounds = window_.GetBounds();
        iconScreen = RECT{
            dockBounds.left + static_cast<LONG>(std::lround(physicalIcon.left)),
            dockBounds.top + static_cast<LONG>(std::lround(physicalIcon.top)),
            dockBounds.left + static_cast<LONG>(std::lround(physicalIcon.right)),
            dockBounds.top + static_cast<LONG>(std::lround(physicalIcon.bottom)),
        };
    }
    else
    {
        const LONG cx = (monitorRect.left + monitorRect.right) / 2;
        const LONG cy = (monitorRect.top + monitorRect.bottom) / 2;
        const LONG half = static_cast<LONG>(std::lround(metrics_.iconSize * 0.5f));
        switch (config_.settings.dockEdge)
        {
        case DockEdge::Top:
            iconScreen = RECT{cx - half, monitorRect.top, cx + half, monitorRect.top + half * 2};
            break;
        case DockEdge::Left:
            iconScreen = RECT{monitorRect.left, cy - half, monitorRect.left + half * 2, cy + half};
            break;
        case DockEdge::Right:
            iconScreen = RECT{monitorRect.right - half * 2, cy - half, monitorRect.right, cy + half};
            break;
        case DockEdge::Bottom:
        default:
            iconScreen = RECT{cx - half, monitorRect.bottom - half * 2, cx + half, monitorRect.bottom};
            break;
        }
    }

    const LONG w = (std::max)(24L, iconScreen.right - iconScreen.left);
    const LONG h = (std::max)(24L, iconScreen.bottom - iconScreen.top);
    switch (config_.settings.dockEdge)
    {
    case DockEdge::Top:
        if (iconScreen.top < monitorRect.top)
        {
            iconScreen.top = monitorRect.top;
            iconScreen.bottom = iconScreen.top + h;
        }
        break;
    case DockEdge::Left:
        if (iconScreen.left < monitorRect.left)
        {
            iconScreen.left = monitorRect.left;
            iconScreen.right = iconScreen.left + w;
        }
        break;
    case DockEdge::Right:
        if (iconScreen.right > monitorRect.right)
        {
            iconScreen.right = monitorRect.right;
            iconScreen.left = iconScreen.right - w;
        }
        break;
    case DockEdge::Bottom:
    default:
        if (iconScreen.bottom > monitorRect.bottom)
        {
            iconScreen.bottom = monitorRect.bottom;
            iconScreen.top = iconScreen.bottom - h;
        }
        break;
    }
    return iconScreen;
}

bool App::ActivateWindowWithGenie(const DockItem& item, HWND target)
{
    if (!target || !IsWindow(target))
    {
        return false;
    }

    if (config_.settings.genieMinimize
        && (IsIconic(target) || !IsWindowVisible(target)))
    {
        const RECT iconScreen = ScreenRectForItem(&item);
        if (GenieEffect::PlayRestore(
                instance_, target, iconScreen, config_.settings.dockEdge,
                [target]()
                {
                    AppLauncher::ActivateWindow(target);
                }))
        {
            return true;
        }
    }

    return AppLauncher::ActivateWindow(target);
}

bool App::OnPrepareMinimize(HWND target)
{
    if (!config_.settings.genieMinimize || exitRequested_ || !target
        || target == window_.Handle() || target != GetForegroundWindow())
    {
        return false;
    }
    return GenieEffect::PrepareMinimize(instance_, target,
        ScreenRectForItem(FindItemForWindow(target)), config_.settings.dockEdge);
}

void App::OnGenieMinimizeRequested(HWND target)
{
    if (!config_.settings.genieMinimize || exitRequested_ || !target
        || target == window_.Handle())
    {
        if (target && IsWindow(target))
        {
            ShowWindowAsync(target, SW_MINIMIZE);
        }
        return;
    }

    const RECT iconScreen = ScreenRectForItem(FindItemForWindow(target));
    GenieEffect::PlayMinimize(instance_, target, iconScreen,
                              config_.settings.dockEdge, true);
}

void App::OnWindowMinimizeStart(HWND hwnd)
{
    if (!config_.settings.genieMinimize || exitRequested_ || !hwnd
        || hwnd == window_.Handle())
    {
        return;
    }
    if (GenieEffect::WasRecentlyIntercepted(hwnd))
    {
        return;
    }

    const RECT iconScreen = ScreenRectForItem(FindItemForWindow(hwnd));
    GenieEffect::PlayMinimize(instance_, hwnd, iconScreen,
                              config_.settings.dockEdge, false);
}

void App::OnWindowMinimizeEnd(HWND hwnd)
{
    if (!hwnd || exitRequested_)
    {
        return;
    }
    GenieEffect::EvictWindow(hwnd);
    for (auto& item : items_)
    {
        for (DockWindowEntry& win : item->windows)
        {
            if (win.hwnd == hwnd && win.minimized)
            {
                win.minimized = false;
                if (windowMenuVisible_ && windowMenuItemId_ == item->id)
                {
                    needsRender_ = true;
                    WakeAnimation();
                }
            }
        }
    }
    CheckFullscreen();
}

void App::WatchForegroundLocation()
{
    // HTML video and F11 resize the same top-level window without a
    // foreground switch or interactive move/size loop. Avoid a global hook.
    const DWORD thread = currentForegroundRoot_
        ? GetWindowThreadProcessId(currentForegroundRoot_, nullptr) : 0;
    if (thread == foregroundLocationThread_) return;
    if (foregroundLocationHook_) UnhookWinEvent(foregroundLocationHook_);
    foregroundLocationHook_ = thread ? SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, &App::WindowWinEventProc, 0, thread,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS) : nullptr;
    foregroundLocationThread_ = foregroundLocationHook_ ? thread : 0;
}

void App::OnForegroundWindowChanged(HWND hwnd)
{
    if (exitRequested_)
    {
        return;
    }

    currentForegroundRoot_ = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
    WatchForegroundLocation();
    if (hwnd && hwnd != window_.Handle())
    {
        lastExternalForeground_ = hwnd;
    }

    OnWindowActivated(hwnd);

    bool previewDirty = false;
    for (auto& item : items_)
    {
        for (DockWindowEntry& win : item->windows)
        {
            const bool nowActive = (win.hwnd == hwnd || win.hwnd == currentForegroundRoot_);
            if (win.active != nowActive)
            {
                win.active = nowActive;
                if (windowMenuVisible_ && windowMenuItemId_ == item->id)
                {
                    previewDirty = true;
                }
            }
        }
    }
    if (previewDirty)
    {
        needsRender_ = true;
    }

    fullscreenCandidateChecks_ = 0;
    CheckFullscreen();

    if (config_.settings.genieMinimize
        && currentForegroundRoot_
        && currentForegroundRoot_ != window_.Handle())
    {
        GenieEffect::NotifyForegroundWindow(currentForegroundRoot_);
    }

    if (HasBuiltInDockItem(DockItemKind::ImeSwitcher))
    {
        imeProfileQueryNeeded_ = true;
        RefreshImeSwitcher(false);
        imeCheckPending_ = true;
        imeCheckAt_ = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(45);
    }
}

void App::ApplySearchHotkeySetting()
{
    GenieEffect::SetSearchHotkey(
        window_.Handle(), DockWindow::kSearchHotkeyRequest,
        config_.settings.searchHotkey);
}

void App::OnSearchHotkey()
{
    if (exitRequested_ || modal_)
    {
        return;
    }
    if (launcher_.Visible() && launcher_.CurrentMode() == Launcher::Mode::Search)
    {
        launcher_.Hide();
        return;
    }
    RECT anchor{};
    for (const auto& item : items_)
    {
        if (item->kind == DockItemKind::SearchButton)
        {
            anchor = ScreenRectForItem(item.get());
            break;
        }
    }
    launcher_.Show(Launcher::Mode::Search, anchor, config_.settings.dockEdge);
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
    const bool externalHasAppLaunchableFiles = externalDragActive_
        && !externalDragPaths_.empty()
        && std::none_of(externalDragPaths_.begin(), externalDragPaths_.end(),
                        [](const std::wstring& p)
                        {
                            const std::wstring ext = GetFileExtension(p);
                            return EqualsIgnoreCase(ext, L".exe")
                                || EqualsIgnoreCase(ext, L".lnk")
                                || EqualsIgnoreCase(ext, L".url");
                        });
    for (int i = 0; i < static_cast<int>(items_.size()); ++i)
    {
        const auto& tile = *items_[i];
        const bool create = !externalDragActive_ && tile.kind == DockItemKind::Pinned;
        const bool append = tile.kind == DockItemKind::Collection && !tile.collectionIsFolder;
        const bool trash = externalDragActive_ && tile.kind == DockItemKind::TrashWidget;
        const bool openWithApp = externalHasAppLaunchableFiles
            && (tile.kind == DockItemKind::Pinned
                || tile.kind == DockItemKind::RunningTransient);
        if (i == draggingIndex_ || (!create && !append && !trash && !openWithApp))
        {
            continue;
        }
        // Keep the edges free for reordering. Work in logical coordinates on all edges.
        const float centerY = tile.baselineBottom + tile.bounceOffset - tile.size * 0.5f;
        const float hitRatio = (create || openWithApp) ? 0.30f : 0.38f;
        if (std::fabs(x - tile.centerX) <= tile.size * hitRatio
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
        if (collectionDragOutActive_)
        {
            CancelCollectionDragOut();
        }
        return;
    }

    const int dropCollection = dragCollectionTargetIndex_;
    dragCollectionTargetIndex_ = -1;

    if (collectionDragOutActive_)
    {
        const std::wstring srcCollectionId = dragOutCollectionId_;
        const size_t srcEntryIndex = dragOutEntryIndex_;
        const bool fromFolder = dragOutFromFolder_;
        const std::wstring entryName = items_[static_cast<size_t>(from)]->name;

        collectionDragOutActive_ = false;
        dragOutCollectionId_.clear();
        dragOutEntryIndex_ = 0;
        dragOutEntry_ = {};
        dragOutFromFolder_ = false;

        auto removeTempPreview = [&]()
        {
            const int idx = FindItemIndex(items_, kCollectionDragOutId);
            if (idx >= 0)
            {
                items_.erase(items_.begin() + idx);
                RebuildItemPointers();
            }
            UpdateSurfaceAndGeometry();
            RepositionWindow();
        };

        auto removeFromSourceCollection = [&](bool keepIconFile)
        {
            if (fromFolder)
            {
                return;
            }
            const int srcIdx = FindItemIndex(items_, srcCollectionId.c_str());
            if (srcIdx >= 0
                && srcIdx < static_cast<int>(items_.size())
                && items_[static_cast<size_t>(srcIdx)]->kind == DockItemKind::Collection
                && srcEntryIndex < items_[static_cast<size_t>(srcIdx)]->collectionEntries.size())
            {
                if (keepIconFile)
                {
                    items_[static_cast<size_t>(srcIdx)]->collectionEntries[srcEntryIndex].iconFile.clear();
                }
                RemoveEntryFromCollection(static_cast<size_t>(srcIdx), srcEntryIndex);
            }
        };

        // 1. Dropped back onto the same collection -> cancel.
        if (dropCollection >= 0
            && dropCollection == CollectionTargetAt(x, y)
            && dropCollection < static_cast<int>(items_.size())
            && items_[static_cast<size_t>(dropCollection)]->id == srcCollectionId)
        {
            removeTempPreview();
            return;
        }

        // 2. Dropped outside the dock -> confirm removal from custom collection.
        const D2D1_POINT_2F physical = dockTransform_.ToPhysical(x, y);
        if (!HitTest(physical.x, physical.y))
        {
            removeTempPreview();
            if (!fromFolder)
            {
                const std::wstring message = config_.settings.englishLanguage
                    ? L"Remove \u201C" + entryName + L"\u201D from the collection?"
                    : L"确定要将“" + entryName + L"”从合集中移除吗？";
                if (ShowAlert(UiText(L"移出合集"), message, L"移除", L"取消"))
                {
                    removeFromSourceCollection(false);
                }
            }
            return;
        }

        // 3. Dropped on the dock (either onto another item/collection or into a slot).
        // Promote the preview item into a real pinned item first.
        DockItem& promoted = *items_[static_cast<size_t>(from)];
        const std::wstring seed = !promoted.targetPath.empty()
            ? promoted.targetPath : promoted.resolvedPath;
        promoted.id = MakeStableId(seed + L"#" + std::to_wstring(GetTickCount64()));
        if (promoted.iconFile.empty() && promoted.iconSource)
        {
            const std::wstring file = MakeCollectionIconFile(promoted.id);
            if (icons_.SaveToCache(promoted.iconSource.Get(),
                                   GetIconCacheDir() + L"\\" + file))
            {
                promoted.iconFile = file;
            }
        }

        // Dropped onto another custom collection or pinned item -> merge/move into it.
        if (dropCollection >= 0 && dropCollection == CollectionTargetAt(x, y))
        {
            const std::wstring targetId = items_[static_cast<size_t>(dropCollection)]->id;
            removeFromSourceCollection(true);
            const int curFrom = FindItemIndex(items_, promoted.id.c_str());
            const int curTarget = FindItemIndex(items_, targetId.c_str());
            if (curFrom >= 0 && curTarget >= 0 && curFrom != curTarget)
            {
                MovePinnedItemIntoCollection(
                    static_cast<size_t>(curFrom),
                    static_cast<size_t>(curTarget));
            }
            return;
        }

        // Compute desired dock slot and move the promoted item there.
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

        if (firstPinned >= 0 && pinnedCount > 1)
        {
            const int target = std::clamp(
                firstPinned + beforeDrop, firstPinned,
                firstPinned + pinnedCount - 1);
            if (target != from)
            {
                auto moved = std::move(items_[static_cast<size_t>(from)]);
                items_.erase(items_.begin() + from);
                items_.insert(items_.begin() + target, std::move(moved));
                RebuildItemPointers();
            }
        }

        removeFromSourceCollection(true);
        SaveConfiguration();
        UpdateSurfaceAndGeometry();
        RepositionWindow();
        return;
    }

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
    std::wstring targetDropItemId;
    DockItemKind targetDropKind = DockItemKind::Pinned;
    if (dragCollectionTargetIndex_ >= 0
        && dragCollectionTargetIndex_ < static_cast<int>(items_.size()))
    {
        const DockItem& candidate =
            *items_[static_cast<size_t>(dragCollectionTargetIndex_)];
        if ((candidate.kind == DockItemKind::Collection && !candidate.collectionIsFolder)
            || candidate.kind == DockItemKind::TrashWidget
            || candidate.kind == DockItemKind::Pinned
            || candidate.kind == DockItemKind::RunningTransient)
        {
            targetDropItemId = candidate.id;
            targetDropKind = candidate.kind;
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
        const int targetDropIndex = targetDropItemId.empty()
            ? -1 : FindItemIndex(items_, targetDropItemId.c_str());
        if (targetDropIndex >= 0)
        {
            if (targetDropKind == DockItemKind::Collection)
            {
                AddPathsToCollection(
                    static_cast<size_t>(targetDropIndex),
                    externalDragPaths_);
                externalDragPaths_.clear();
                RebuildItemPointers();
                WakeAnimation();
                return;
            }
            if (targetDropKind == DockItemKind::TrashWidget)
            {
                std::vector<std::wstring> toRecycle = std::move(externalDragPaths_);
                externalDragPaths_.clear();
                items_[static_cast<size_t>(targetDropIndex)]->bounceSpring.AddImpulse(-8.0f * dockScale_);
                QueueShellQuery<int>([toRecycle = std::move(toRecycle)]()
                {
                    std::wstring doubleNull;
                    for (const std::wstring& p : toRecycle)
                    {
                        if (!p.empty())
                        {
                            doubleNull.append(p);
                            doubleNull.push_back(L'\0');
                        }
                    }
                    doubleNull.push_back(L'\0');
                    SHFILEOPSTRUCTW op{};
                    op.wFunc = FO_DELETE;
                    op.pFrom = doubleNull.c_str();
                    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
                    SHFileOperationW(&op);
                    return 0;
                });
                WakeAnimation();
                return;
            }
            if (targetDropKind == DockItemKind::Pinned
                || targetDropKind == DockItemKind::RunningTransient)
            {
                DockItem& appItem = *items_[static_cast<size_t>(targetDropIndex)];
                std::wstring quotedArgs;
                for (const std::wstring& p : externalDragPaths_)
                {
                    if (!quotedArgs.empty()) quotedArgs.push_back(L' ');
                    quotedArgs.push_back(L'"');
                    quotedArgs.append(p);
                    quotedArgs.push_back(L'"');
                }
                const std::wstring appPath = !appItem.resolvedPath.empty()
                    ? appItem.resolvedPath : appItem.targetPath;
                const std::wstring appId = !appItem.appUserModelId.empty()
                    ? appItem.appUserModelId : appItem.runtimeAppUserModelId;
                const std::wstring baseArgs = appItem.arguments;
                const std::wstring finalArgs = baseArgs.empty()
                    ? quotedArgs : (baseArgs + L" " + quotedArgs);
                appItem.bounceSpring.AddImpulse(-10.0f * dockScale_);
                QueueShellQuery<int>([appPath, appId, finalArgs]()
                {
                    if (!appId.empty()
                        && (AppLauncher::IsPackagedApplicationPath(appPath)
                            || AppLauncher::IsApplicationFrameHostPath(appPath)))
                    {
                        AppLauncher::LaunchPackagedApp(appId, finalArgs);
                    }
                    else if (!appPath.empty())
                    {
                        AppLauncher::Launch(appPath, finalArgs);
                    }
                    return 0;
                });
                externalDragPaths_.clear();
                WakeAnimation();
                return;
            }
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

int App::RunBenchmarkSuite(HINSTANCE instance, const std::wstring& reportPath)
{
    DockWindow::EnablePerMonitorDpiAwareness();
    const HRESULT com = OleInitialize(nullptr);

    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    const double ticksToMs = 1000.0 / static_cast<double>(qpcFreq.QuadPart);

    instance_ = instance;
    config_ = Config::Load();
    EnsureDirectoryExists(Config::Directory());
    EnsureDirectoryExists(GetIconCacheDir());

    if (!icons_.Initialize() || !renderer_.Initialize())
    {
        if (SUCCEEDED(com)) OleUninitialize();
        return 2;
    }

    // Hidden benchmark host window: never touches Explorer's taskbar, AppBar,
    // or the live LightDock daemon's Shell_TrayWnd proxy.
    static constexpr wchar_t kBenchWndClass[] = L"LightDock_BenchHost";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = kBenchWndClass;
    RegisterClassExW(&wc);

    HWND benchHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT
            | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kBenchWndClass, L"", WS_POPUP,
        0, 0, 1600, 320, nullptr, nullptr, instance, nullptr);
    if (!benchHwnd)
    {
        renderer_.Shutdown();
        if (SUCCEEDED(com)) OleUninitialize();
        return 3;
    }
    SetLayeredWindowAttributes(benchHwnd, 0, 1, LWA_ALPHA);
    ShowWindow(benchHwnd, SW_SHOWNOACTIVATE);

    const bool dcompBound = renderer_.BindWindow(benchHwnd);

    RefreshMonitors();
    DetectRefreshRate();
    int benchDpi = 96;
    if (monitorIndex_ >= 0 && monitorIndex_ < static_cast<int>(monitors_.size()))
    {
        benchDpi = DockWindow::QueryMonitorDpi(
            monitors_[static_cast<size_t>(monitorIndex_)].handle, benchHwnd);
    }
    dpiScale_ = (std::max)(1.0f, static_cast<float>(benchDpi) / 96.0f);
    dockScale_ = dpiScale_ * ClampF(config_.settings.overallScale, 0.5f, 1.5f);
    metrics_ = MakeMetrics(config_.settings, dockScale_);
    fullscreenVisibility_.Reset(1.0f);

    LoadItems();
    RefreshClock();

    int dividerCount = 0;
    for (size_t i = 1; i < items_.size(); ++i)
    {
        if (items_[i - 1]->group() != items_[i]->group()) ++dividerCount;
    }
    int slots = static_cast<int>(items_.size());
    for (auto& item : items_)
    {
        item->wideClock = item->kind == DockItemKind::ClockWidget
            && config_.settings.clockWide && !config_.settings.clockAnalog
            && config_.settings.dockEdge != DockEdge::Left
            && config_.settings.dockEdge != DockEdge::Right;
        if (item->wideClock) ++slots;
    }
    geometry_ = ComputeGeometry(slots, metrics_, config_.settings.dockEdge, dividerCount);
    dockTransform_ = DockTransform(config_.settings.dockEdge,
        static_cast<float>(geometry_.surfaceWidth),
        static_cast<float>(geometry_.surfaceHeight));
    renderer_.SetOrientation(config_.settings.dockEdge,
        static_cast<float>(geometry_.surfaceWidth),
        static_cast<float>(geometry_.surfaceHeight));

    const int physicalWidth = (config_.settings.dockEdge == DockEdge::Left
                               || config_.settings.dockEdge == DockEdge::Right)
        ? geometry_.surfaceHeight : geometry_.surfaceWidth;
    const int physicalHeight = (config_.settings.dockEdge == DockEdge::Left
                                || config_.settings.dockEdge == DockEdge::Right)
        ? geometry_.surfaceWidth : geometry_.surfaceHeight;

    SetWindowPos(benchHwnd, nullptr, 0, 0, physicalWidth, physicalHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);

    {
        const float scaleOverflow = (metrics_.magnification - 1.0f) * metrics_.iconSize;
        const float activeHeadroom = scaleOverflow + 52.0f * metrics_.dpiScale;
        const float shadowPad = 32.0f * metrics_.dpiScale;
        const bool expandDownInLogical = (config_.settings.dockEdge != DockEdge::Bottom);
        const float barLogicalTop = expandDownInLogical
            ? (std::max)(0.0f, geometry_.panelY - shadowPad)
            : (std::max)(0.0f, geometry_.panelY - activeHeadroom);
        const float barLogicalBottom = expandDownInLogical
            ? (std::min)(static_cast<float>(geometry_.surfaceHeight),
                         geometry_.panelY + geometry_.panelHeight + activeHeadroom)
            : (std::min)(static_cast<float>(geometry_.surfaceHeight),
                         geometry_.panelY + geometry_.panelHeight + shadowPad);
        const float halfMaxW = geometry_.maxPanelWidth * 0.5f + shadowPad + 24.0f * metrics_.dpiScale;
        const float centerLogicalX = static_cast<float>(geometry_.surfaceWidth) * 0.5f;
        const D2D1_RECT_F barLogical = D2D1::RectF(
            (std::max)(0.0f, centerLogicalX - halfMaxW),
            barLogicalTop,
            (std::min)(static_cast<float>(geometry_.surfaceWidth), centerLogicalX + halfMaxW),
            barLogicalBottom);
        const D2D1_RECT_F barPhysF = dockTransform_.ToPhysical(barLogical);
        const RECT barPhys{
            (std::max)(0L, static_cast<LONG>(std::floor(barPhysF.left))),
            (std::max)(0L, static_cast<LONG>(std::floor(barPhysF.top))),
            (std::min)(static_cast<LONG>(physicalWidth), static_cast<LONG>(std::ceil(barPhysF.right))),
            (std::min)(static_cast<LONG>(physicalHeight), static_cast<LONG>(std::ceil(barPhysF.bottom))),
        };
        renderer_.SetActiveBarRect(barPhys);
    }

    renderer_.Resize(physicalWidth, physicalHeight);
    renderer_.SetPanelStyle(
        geometry_.maxPanelWidth,
        geometry_.panelHeight,
        metrics_.cornerRadius,
        config_.settings.shadowOpacity,
        14.0f * dockScale_,
        5.0f * dockScale_);
    panelWidth_.Reset(geometry_.basePanelWidth);
    frame_ = ApplyLayout(pointers_, geometry_, panelWidth_.value, 0.0f, 0.0f, metrics_);

    // --- Benchmark 1: 1,000-Frame 240Hz Hover Magnification Sweep -----------
    constexpr int kHoverFrames = 1000;
    constexpr double kHoverDt = 1.0 / 240.0;
    const float sweepLeft = frame_.panelX - 24.0f * dockScale_;
    const float sweepRight = frame_.panelX + frame_.panelWidth + 24.0f * dockScale_;

    auto stepHoverFrame = [&](float cursorX)
    {
        mouseActive_ = true;
        mouseX_ = cursorX;
        anchorX_ = cursorX;
        mouseY_ = geometry_.panelY + geometry_.panelHeight * 0.5f;
        hoverPresence_ = 1.0f;

        const float expansion = (config_.settings.panelMode == PanelMode::Fixed)
            ? (std::max)(0.0f, panelWidth_.value - geometry_.basePanelWidth) : 0.0f;
        UpdateScaleTargets(pointers_, anchorX_, hoverPresence_, metrics_, expansion);

        for (auto& item : items_)
        {
            if (config_.settings.panelMode == PanelMode::Static)
            {
                item->scaleSpring.Reset(1.0f);
                item->scale = 1.0f;
            }
            else
            {
                item->scaleSpring.velocity = 0.0f;
                StepExponential(item->scaleSpring.value,
                                item->scaleSpring.target,
                                kHoverDt, kScaleTrackTauSeconds,
                                kScaleSnapEpsilon);
                item->scale = ClampF(item->scaleSpring.value,
                                     0.5f, metrics_.magnification + 0.1f);
            }
        }

        if (config_.settings.panelMode == PanelMode::Fixed)
        {
            const SpringParams panelSpring{10.5f, 1.0f, 0.05f, 0.4f};
            const float fixedStretch = (std::max)(
                0.0f, geometry_.maxPanelWidth - geometry_.basePanelWidth);
            panelWidth_.target = geometry_.basePanelWidth + fixedStretch * hoverPresence_;
            panelWidth_.Update(kHoverDt, panelSpring);
            frame_ = ApplyLayout(pointers_, geometry_, panelWidth_.value,
                                 anchorX_, hoverPresence_, metrics_);
        }
        else
        {
            frame_ = ApplyLayout(pointers_, geometry_, 0.0f,
                                 anchorX_, hoverPresence_, metrics_);
        }

        const int hovered = IndexAtPoint(mouseX_, mouseY_);
        if (hovered >= 0 && static_cast<size_t>(hovered) < items_.size())
        {
            tooltipItemId_ = items_[static_cast<size_t>(hovered)]->id;
            tooltipOpacity_ = config_.settings.tooltipOpacity;
        }
        else
        {
            tooltipItemId_.clear();
            tooltipOpacity_ = 0.0f;
        }

        Render();
    };

    // Warmup 16 frames to upload initial icon textures to GPU VRAM.
    for (int w = 0; w < 16; ++w)
    {
        const float u = static_cast<float>(w) / 15.0f;
        stepHoverFrame(sweepLeft + (sweepRight - sweepLeft) * u);
    }

    std::vector<double> hoverSamples;
    hoverSamples.reserve(kHoverFrames);
    double hoverSumMs = 0.0;
    for (int f = 0; f < kHoverFrames; ++f)
    {
        // Triangle wave back and forth across all dock items.
        const float phase = static_cast<float>(f % 500) / 250.0f;
        const float u = (phase <= 1.0f) ? phase : (2.0f - phase);
        const float cx = sweepLeft + (sweepRight - sweepLeft) * u;

        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        stepHoverFrame(cx);
        QueryPerformanceCounter(&t1);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * ticksToMs;
        hoverSamples.push_back(ms);
        hoverSumMs += ms;
    }
    std::sort(hoverSamples.begin(), hoverSamples.end());
    auto pctVec = [](const std::vector<double>& v, double p) -> double
    {
        if (v.empty()) return 0.0;
        const size_t idx = (std::min)(
            v.size() - 1,
            static_cast<size_t>(std::floor(p * static_cast<double>(v.size() - 1))));
        return v[idx];
    };

    // Settle back to idle state before measuring idle event-loop residency.
    mouseActive_ = false;
    hoverPresence_ = 0.0f;
    tooltipItemId_.clear();
    tooltipOpacity_ = 0.0f;
    animating_ = false;
    needsRender_ = false;
    Render();

    // --- Benchmark 2: 5-Second Untouched Event-Driven Idle Residency --------
    HANDLE curProc = GetCurrentProcess();
    auto cpuTotalMs = [curProc]() -> double
    {
        FILETIME c{}, e{}, k{}, u{};
        if (!GetProcessTimes(curProc, &c, &e, &k, &u)) return 0.0;
        const uint64_t kt = (static_cast<uint64_t>(k.dwHighDateTime) << 32) | k.dwLowDateTime;
        const uint64_t ut = (static_cast<uint64_t>(u.dwHighDateTime) << 32) | u.dwLowDateTime;
        return static_cast<double>(kt + ut) / 10000.0;
    };

    PROCESS_MEMORY_COUNTERS_EX pmc0{}, pmc1{};
    pmc0.cb = sizeof(pmc0);
    pmc1.cb = sizeof(pmc1);
    IO_COUNTERS io0{}, io1{};
    GetProcessMemoryInfo(curProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc0), sizeof(pmc0));
    GetProcessIoCounters(curProc, &io0);
    const double idleCpu0 = cpuTotalMs();
    const auto idleWall0 = std::chrono::steady_clock::now();
    const auto idleEndTarget = idleWall0 + std::chrono::seconds(5);

    HANDLE benchTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    while (std::chrono::steady_clock::now() < idleEndTarget)
    {
        const auto now = std::chrono::steady_clock::now();
        auto wakeAt = ComputeNextWakeDeadline(now, now + framePeriod_);
        if (wakeAt > idleEndTarget) wakeAt = idleEndTarget;
        WaitForInputOrFrame(benchTimer, wakeAt);
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (benchTimer) CloseHandle(benchTimer);

    const auto idleWall1 = std::chrono::steady_clock::now();
    const double idleCpu1 = cpuTotalMs();
    GetProcessMemoryInfo(curProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc1), sizeof(pmc1));
    GetProcessIoCounters(curProc, &io1);

    const double idleWallMs = std::chrono::duration<double, std::milli>(idleWall1 - idleWall0).count();
    const double idleCpuDeltaMs = (std::max)(0.0, idleCpu1 - idleCpu0);
    const double idleCpuPctOneCore = (idleWallMs > 0.0) ? (idleCpuDeltaMs * 100.0 / idleWallMs) : 0.0;
    const uint64_t idlePageFaultDelta = (pmc1.PageFaultCount >= pmc0.PageFaultCount)
        ? (pmc1.PageFaultCount - pmc0.PageFaultCount) : 0;
    const uint64_t idleReadOpDelta = (io1.ReadOperationCount >= io0.ReadOperationCount)
        ? (io1.ReadOperationCount - io0.ReadOperationCount) : 0;
    const uint64_t idleOtherOpDelta = (io1.OtherOperationCount >= io0.OtherOperationCount)
        ? (io1.OtherOperationCount - io0.OtherOperationCount) : 0;

    // --- Benchmark 3: 120-Frame 4K (3840x2160) GPU Genie Strip Mesh ---------
    const GenieEffect::BenchmarkStats genieStats = GenieEffect::RunBenchmark(3840, 2160, 120);

    // --- Benchmark 4: 100-Query 331k-File mmap Spotlight + Pinyin -----------
    const FileSearch::BenchmarkStats searchStats = FileSearch::RunBenchmark(config_.search.excluded);

    PROCESS_MEMORY_COUNTERS_EX pmcFinal{};
    pmcFinal.cb = sizeof(pmcFinal);
    GetProcessMemoryInfo(curProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmcFinal), sizeof(pmcFinal));
    DWORD handleCount = 0;
    GetProcessHandleCount(curProc, &handleCount);
    const DWORD gdiObjects = GetGuiResources(curProc, GR_GDIOBJECTS);
    const DWORD userObjects = GetGuiResources(curProc, GR_USEROBJECTS);

    const int stripW = renderer_.ActiveStripWidth();
    const int stripH = renderer_.ActiveStripHeight();

    char json[4096]{};
    std::snprintf(
        json, sizeof(json),
        "{\n"
        "  \"directComposition\": %s,\n"
        "  \"dockItemCount\": %zu,\n"
        "  \"fullSurface\": { \"width\": %d, \"height\": %d, \"pixels\": %lld },\n"
        "  \"activeDCompStrip\": { \"width\": %d, \"height\": %d, \"pixels\": %lld },\n"
        "  \"idle5s\": {\n"
        "    \"wallMs\": %.2f,\n"
        "    \"cpuDeltaMs\": %.4f,\n"
        "    \"cpuPercentOfOneCore\": %.5f,\n"
        "    \"pageFaultDelta\": %llu,\n"
        "    \"ioReadOpDelta\": %llu,\n"
        "    \"ioOtherOpDelta\": %llu\n"
        "  },\n"
        "  \"dockHover240Hz1000Frames\": {\n"
        "    \"frames\": %d,\n"
        "    \"meanMs\": %.4f,\n"
        "    \"p50Ms\": %.4f,\n"
        "    \"p95Ms\": %.4f,\n"
        "    \"p99Ms\": %.4f,\n"
        "    \"maxMs\": %.4f\n"
        "  },\n"
        "  \"genie4K120Frames\": {\n"
        "    \"usedGpu\": %s,\n"
        "    \"frames\": %d,\n"
        "    \"meanMs\": %.4f,\n"
        "    \"p50Ms\": %.4f,\n"
        "    \"p95Ms\": %.4f,\n"
        "    \"p99Ms\": %.4f,\n"
        "    \"maxMs\": %.4f,\n"
        "    \"legacyCpu4KMeanMs\": %.4f,\n"
        "    \"measuredSpeedupX\": %.2f\n"
        "  },\n"
        "  \"fileSearch100Queries\": {\n"
        "    \"usedMappedV4\": %s,\n"
        "    \"indexedDirs\": %u,\n"
        "    \"indexedFiles\": %u,\n"
        "    \"mappedBytes\": %llu,\n"
        "    \"mmapLoadMs\": %.4f,\n"
        "    \"queries\": %d,\n"
        "    \"totalHits\": %d,\n"
        "    \"meanMs\": %.4f,\n"
        "    \"p50Ms\": %.4f,\n"
        "    \"p95Ms\": %.4f,\n"
        "    \"p99Ms\": %.4f,\n"
        "    \"maxMs\": %.4f\n"
        "  },\n"
        "  \"processResources\": {\n"
        "    \"privateBytesMB\": %.2f,\n"
        "    \"workingSetMB\": %.2f,\n"
        "    \"handles\": %lu,\n"
        "    \"gdiObjects\": %lu,\n"
        "    \"userObjects\": %lu\n"
        "  }\n"
        "}\n",
        dcompBound ? "true" : "false",
        items_.size(),
        physicalWidth, physicalHeight, static_cast<long long>(physicalWidth) * physicalHeight,
        stripW, stripH, static_cast<long long>(stripW) * stripH,
        idleWallMs,
        idleCpuDeltaMs,
        idleCpuPctOneCore,
        static_cast<unsigned long long>(idlePageFaultDelta),
        static_cast<unsigned long long>(idleReadOpDelta),
        static_cast<unsigned long long>(idleOtherOpDelta),
        kHoverFrames,
        hoverSumMs / static_cast<double>(kHoverFrames),
        pctVec(hoverSamples, 0.50),
        pctVec(hoverSamples, 0.95),
        pctVec(hoverSamples, 0.99),
        hoverSamples.empty() ? 0.0 : hoverSamples.back(),
        genieStats.usedGpu ? "true" : "false",
        genieStats.frames,
        genieStats.meanMs,
        genieStats.p50Ms,
        genieStats.p95Ms,
        genieStats.p99Ms,
        genieStats.maxMs,
        genieStats.cpuReferenceMeanMs,
        (genieStats.p50Ms > 0.0) ? (genieStats.cpuReferenceMeanMs / genieStats.p50Ms) : 0.0,
        searchStats.usedMappedV4 ? "true" : "false",
        searchStats.indexedDirs,
        searchStats.indexedFiles,
        static_cast<unsigned long long>(searchStats.mappedBytes),
        searchStats.loadMs,
        searchStats.queryCount,
        searchStats.totalHits,
        searchStats.meanMs,
        searchStats.p50Ms,
        searchStats.p95Ms,
        searchStats.p99Ms,
        searchStats.maxMs,
        static_cast<double>(pmcFinal.PrivateUsage) / (1024.0 * 1024.0),
        static_cast<double>(pmcFinal.WorkingSetSize) / (1024.0 * 1024.0),
        static_cast<unsigned long>(handleCount),
        static_cast<unsigned long>(gdiObjects),
        static_cast<unsigned long>(userObjects));

    WriteFileAtomically(reportPath, json);

    items_.clear();
    pointers_.clear();
    renderer_.Shutdown();
    DestroyWindow(benchHwnd);
    GenieEffect::ClearCache();

    if (SUCCEEDED(com))
    {
        OleUninitialize();
    }
    return 0;
}


} // namespace ld
