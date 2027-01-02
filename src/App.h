#pragma once

#include "Common.h"

#include "AppLauncher.h"
#include "Config.h"
#include "DockItem.h"
#include "DockLayout.h"
#include "DockRenderer.h"
#include "DockTransform.h"
#include "DockWindow.h"
#include "WindowPreview.h"
#include "IconLoader.h"
#include "Launcher.h"
#include "NotificationBadges.h"
#include "MacUi.h"
#include "ProcessMonitor.h"
#include "TrayService.h"

#include <chrono>
#include <future>
#include <memory>
#include <vector>

namespace ld
{

/// Wires configuration, icons, layout, animation and the window together and
/// owns the message loop.
class App : public DockWindow::Host, public WindowPreview::Host,
            public Launcher::Host
{
public:
    App();
    ~App() override;

    int Run(HINSTANCE instance);
    int RunBenchmarkSuite(HINSTANCE instance, const std::wstring& reportPath);

    // --- DockWindow::Host --------------------------------------------------
    bool HitTest(float x, float y) override;
    bool IsExternalDragActive() const override { return externalDragActive_; }
    void OnMouseMove(float x, float y) override;
    void OnMouseLeave() override;
    void OnMouseButton(int button, bool down, float x, float y) override;
    void OnCaptureLost() override;
    void OnEdgeSensorMouse(bool inside) override;
    void OnCornerSensorMouse(bool inside) override;
    void OnImeModifierKey(bool profileSwitchHint) override;
    void OnInputLanguageChanged() override;
    void OnDirectoryWatchTriggered() override;
    void OnWatchedProcessExited() override;
    static void CALLBACK MinimizeEventProc(HWINEVENTHOOK hook,
                                           DWORD event,
                                           HWND hwnd,
                                           LONG idObject,
                                           LONG idChild,
                                           DWORD eventThread,
                                           DWORD eventTime);
    static void CALLBACK WindowWinEventProc(HWINEVENTHOOK hook,
                                            DWORD event,
                                            HWND hwnd,
                                            LONG idObject,
                                            LONG idChild,
                                            DWORD eventThread,
                                            DWORD eventTime);
    void OnWindowMinimizeStart(HWND hwnd);
    void OnWindowMinimizeEnd(HWND hwnd);
    void OnForegroundWindowChanged(HWND hwnd);
    void OnTopLevelWindowNameChanged(HWND hwnd);
    RECT ScreenRectForItem(const DockItem* item) const;
    bool ActivateWindowWithGenie(const DockItem& item, HWND target);
    void OnDpiChanged(int dpi) override;
    void OnDisplayConfigurationChanged() override;
    void OnAppBarChanged() override;
    void OnWindowFlashed(HWND hwnd) override;
    void OnWindowActivated(HWND hwnd) override;
    void OnShellWindowCreated(HWND hwnd) override;
    void OnShellWindowDestroyed(HWND hwnd) override;
    void OnShellWindowRedraw(HWND hwnd) override;
    void OnCommand(UINT id) override;
    void OnTrayNotify(LPARAM lParam) override;
    void OnDropFiles(HDROP drop) override;
    void OnExternalDragEnter(const std::vector<std::wstring>& paths,
                             float x, float y) override;
    void OnExternalDragMove(float x, float y) override;
    void OnExternalDragLeave() override;
    void OnExternalDrop(float x, float y) override;
    void OnAnimationTimer() override;
    void OnDestroy() override;
    void OnTrashChanged() override;
    bool OnPrepareMinimize(HWND target) override;
    void OnGenieMinimizeRequested(HWND target) override;
    void OnSearchHotkey() override;
    void ApplySearchHotkeySetting();
    void OnCloseRequested() override;

    // --- WindowPreview::Host -----------------------------------------------
    void OnPreviewWindowActivated(int row) override;
    void OnPreviewWindowClosed(int row) override;
    void OnPreviewMouseMove(int row) override;
    void OnPreviewMouseLeave() override;

    // --- Launcher::Host ------------------------------------------------------
    const wchar_t* LauncherText(const wchar_t* chinese) const override;
    Launcher::DockStyle LauncherDockStyle() const override;
    void OnLauncherPin(const std::wstring& path) override;
    void OnLauncherSystemStart() override;
    void OnLauncherVisibilityChanged(bool visible) override;
    std::vector<std::wstring> LauncherPins() const override;
    void SetLauncherPins(const std::vector<std::wstring>& pins) override;
    std::vector<std::wstring> LauncherHidden() const override;
    void SetLauncherHidden(const std::vector<std::wstring>& hidden) override;

private:
    enum : UINT
    {
        kMenuOpen = 1,
        kMenuRemove = 2,
        kMenuAdd = 3,
        kMenuExit = 4,
        kMenuEdit = 5,
        kMenuSettings = 6,
        kMenuLanguageChinese = 7,
        kMenuLanguageEnglish = 8,
        kMenuAbout = 9,
        kMenuOpenFolder = 10,
        kMenuPinRunning = 11,
        kMenuToggleDockStart = 12,
        kMenuToggleDockSearch = 13,
        kMenuToggleDockClock = 14,
        kMenuQuitApp = 15,
        kMenuToggleDockTrash = 16,
        kMenuEmptyTrash = 17,
        kMenuTrashStorage = 18,
        kMenuTrashProperties = 19,
        kMenuAddCollection = 20,
        kMenuEditCollection = 21,
        kMenuCollectionAddFiles = 22,
        kMenuCollectionAddFolderEntry = 23,
        kMenuCollectionRefresh = 24,
        kMenuCollectionOpenFolder = 25,
        kMenuSystemTrayPeek = 26,
        kMenuTrayQuickSettings = 27,
        kMenuTrayNotifications = 28,
        kMenuTraySettings = 29,
        kMenuSpotlight = 30,
        kMenuGoogle = 31,
        kMenuBing = 32,
        kMenuBaidu = 33,
        kMenuToggleDownloads = 34,
        kMenuDownloadsSettings = 35,
        kMenuComputerManagement = 36,
        kMenuTerminal = 37,
        kMenuTerminalAdmin = 38,
        kMenuTaskManager = 39,
        kMenuRun = 40,
        kMenuDesktop = 41,
        kMenuToggleDockSettings = 42,
        kMenuToggleDockExplorer = 43,
        kMenuToggleDockTray = 44,
        kMenuStartActionDock = 45,
        kMenuStartActionSystem = 46,
        kMenuToggleAutoHide = 47,
        kMenuToggleZoom = 48,
        kMenuEdgeLeft = 49,
        kMenuEdgeBottom = 50,
        kMenuEdgeRight = 51,
        kMenuEdgeTop = 52,
        kMenuMinimizeGenie = 53,
        kMenuMinimizeScale = 54,
        kMenuToggleDockIme = 55,
        kMenuImeToggleNative = 56,
        kMenuImeSettings = 57,
        kMenuRecentFolderBase = 200,
        kMenuAddRunningBase = 1000,
        kMenuCollectionRemoveEntryBase = 20000,
        kMenuCollectionItemBase = 30000,

        /// Monitor entries start here; kMenuMonitorBase + index.
        kMenuMonitorBase = 50000,
        /// Input method entries start here; kMenuImeLayoutBase + index.
        kMenuImeLayoutBase = 55000,
    };

    /// Settings window page indices.
    static constexpr int kSettingsIconLibraryPage = 2;
    static constexpr int kSettingsAboutPage = 3;

    /// One entry per attached display.
    struct MonitorTarget
    {
        HMONITOR handle = nullptr;
        std::wstring device;
        RECT rect{};
        bool primary = false;
    };

    /// One taskbar-style top-level window. Dynamic running items are keyed by
    /// HWND rather than executable path so multiple Explorer/Chrome windows
    /// remain distinct and clicking an icon can activate the exact window.
    struct RunningWindowInfo
    {
        DWORD processId = 0;
        HWND hwnd = nullptr;
        std::wstring path;
        std::wstring title;

        /// Windows taskbar identity for packaged/UWP apps. Unlike the host
        /// executable path this stays unique when ApplicationFrameHost.exe
        /// owns windows for several applications.
        std::wstring appUserModelId;

        /// Localized shell display name resolved from appUserModelId.
        std::wstring applicationName;
    };

    enum
    {
        kIdleIntervalMs = 50,
    };

    bool Initialize(HINSTANCE instance);
    void Shutdown();

    // --- data --------------------------------------------------------------
    std::unique_ptr<DockItem> CreateBuiltInDockItem(DockItemKind kind);
    bool HasBuiltInDockItem(DockItemKind kind) const;
    void ToggleBuiltInDockApp(DockItemKind kind);
    void RefreshClock();
    struct ImeProfileEntry
    {
        DWORD profileType = 0;
        LANGID langid = 0;
        CLSID clsid{};
        GUID guidProfile{};
        HKL hkl = nullptr;
        std::wstring languageName;
        std::wstring profileName;
        std::wstring badge;
        bool isActive = false;
        bool isChineseIme = false;
        ComPtr<IWICBitmap> icon;
    };
    void RefreshImeSwitcher(bool force = false);
    HWND TargetWindowForIme();
    std::vector<ImeProfileEntry> EnumerateImeProfiles() const;
    void EnsureImeProfilesCached(bool forceReload = false);
    void SyncImeRawInputRegistration();
    void QueryImeStatus(HWND target, HKL& layout, std::wstring& label,
                        bool& isChineseIme, bool& nativeMode) const;
    void ShowImeMenu(size_t itemIndex);
    void ReloadTrashIcons();
    void RefreshTrash(bool force = false);
    void RefreshDownloadStack();
    void EmptyTrash();
    void OpenTrashProperties();
    void LoadItems();
    void RebuildItemPointers();
    void AddApplication(const std::wstring& path,
                        const std::wstring& appUserModelId = {});
    std::wstring NextCollectionName() const;
    CollectionEntry MakePinnedEntry(const DockItem& pinned);
    int CollectionTargetAt(float x, float y);
    bool ShowCreateCollectionDialog();
    bool ShowEditCollectionEntryDialog(HWND parentOwner,
                                       CollectionEntry& entry,
                                       ComPtr<IWICBitmap>& icon,
                                       bool& iconDirty);
    void AddFolderCollection(const std::wstring& folderPath,
                             const std::wstring& customName = {},
                             int insertIndex = -1);
    void AddPathsToCollection(size_t collectionIndex,
                              const std::vector<std::wstring>& paths);
    void MovePinnedItemIntoCollection(size_t pinnedIndex,
                                      size_t collectionIndex);
    void RemoveEntryFromCollection(size_t collectionIndex, size_t entryIndex);
    void RefreshCollectionPreview(DockItem& item,
                                  bool forceFolderRescan = false);
    void AddMenuColorControls(ui::Form& form, bool& custom, COLORREF& color);
    void OpenCollectionMenu(size_t index);
    void BeginCollectionEntryDragOut(const std::wstring& collectionId,
                                     size_t entryIndex,
                                     POINT screenPos);
    void CancelCollectionDragOut();
    void LaunchCollectionEntry(const CollectionEntry& entry);
    void FinishExternalDrag(bool commit, float x, float y);
    void RemoveApplication(size_t index);
    void LaunchApplication(size_t index, bool forceNewInstance = false);
    void QuitApplication(size_t index);
    struct ProcessSnapshot
    {
        std::vector<RunningWindowInfo> windows;
        std::vector<std::wstring> names;
        std::vector<bool> running;
        std::vector<std::wstring> explorerFolders;
    };
    void RecordRecentExplorerFolder(const std::wstring& path);
    std::future<ProcessSnapshot> processQuery_;
    bool discardProcessQuery_ = false;
    void ApplyProcessQuery();
    void RefreshRunningApplications(const std::vector<RunningWindowInfo>& windows);
    DockItem* FindItemForWindow(HWND hwnd) const;
    void ClearItemAttention(DockItem& item);
    void BeginShellPopupPlacement(bool search, float physicalX, float physicalY);
    void UpdateShellPopupPlacement();
    void SaveConfiguration() const;

    // --- geometry ----------------------------------------------------------
    void RebuildMetrics();
    void UpdateSurfaceAndGeometry();
    void RepositionWindow(bool forceAppBarPositionUpdate = false);
    void UpdateDockWindowPosition();
    void CheckFullscreen();
    void SetFullscreenVisibilityTarget(float target);
    void CheckDisplayChange();
    void DetectRefreshRate();

    // --- monitor -----------------------------------------------------------
    bool RefreshMonitors();
    RECT CurrentWorkArea() const;
    void SelectMonitor(int index);
    void AppendMonitorMenu(std::vector<ui::MenuItem>& menu);
    void UpdateBottomTaskbarBlocking();
    void RestoreBottomTaskbar();
    void BeginSystemTrayPeek(bool focusTray = true);
    void EndSystemTrayPeek();
    void ToggleSystemTrayPeek();
    void ToggleCustomTrayPopup(int itemIndex = -1);
    void UpdateSystemTrayPeek();
    struct HiddenTaskbarState
    {
        HWND hwnd = nullptr;
        bool addedLayered = false;
        bool addedTransparent = false;
        bool savedAlpha = false;
        COLORREF originalColorKey = 0;
        BYTE originalAlpha = 255;
        DWORD originalLayeredFlags = 0;
    };
    void SuppressTaskbarWindow(HiddenTaskbarState& state);
    void RestoreTaskbarWindow(const HiddenTaskbarState& state, bool bringTopmost);
    void EnsureTaskbarShowHook(bool enable);
    static void CALLBACK TaskbarShowEventProc(HWINEVENTHOOK hook,
                                              DWORD event,
                                              HWND hwnd,
                                              LONG idObject,
                                              LONG idChild,
                                              DWORD idEventThread,
                                              DWORD dwmsEventTime);

    // --- loop --------------------------------------------------------------
    void Tick(double dt);
    void Render();
    void PollProcesses(bool includeProcessSnapshot = false);
    void PollToasts();
    void ApplyToastQuery();
    void UpdateUnreadBadges();
    void CheckPointer();
    void SyncInputSensors();
    void ScheduleWindowSync(int delayMs = 45, bool needProcessCheck = false);
    void SyncDirectoryWatches();
    void ClearDirectoryWatches();
    void SyncPinnedProcessWatches();
    void ClearPinnedProcessWatches();
    std::chrono::steady_clock::time_point ComputeNextWakeDeadline(
        std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::time_point nextFrame) const;
    float HoverStrength() const;
    void WakeAnimation();
    void RequestExit();

    // --- input -------------------------------------------------------------
    int IndexAtPoint(float x, float y) const;
    int WindowMenuRowAt(float physicalX, float physicalY) const;
    bool PointInWindowMenu(float physicalX, float physicalY) const;
    void ShowContextMenu(int index, float x, float y);
    void ShowTrayMenu();
    void HandleMenuCommand(UINT id);
    const wchar_t* UiText(const wchar_t* chinese) const;
    static std::vector<RunningWindowInfo> FindRunningTaskbarWindows(HWND dock);
    std::vector<std::wstring> FindRunningTaskbarApplications() const;
    void AddRunningApplication(size_t index);
    std::vector<std::wstring> PickApplicationFiles();
    std::wstring PickFolder(const wchar_t* title);
    std::vector<std::wstring> PickCollectionFiles();
    void FinishIconDrag(float x, float y);

    /// Draws a small "dock" glyph at runtime: no .ico resource to maintain.
    static HICON MakeTrayIcon(int size);

    /// Per application editor: name, target, arguments, icon.
    bool EditItem(size_t index, int initialPage = 0);

    /// How the dock behaves: panel mode, icon size, spacing, magnification,
    /// plus the global plate defaults (shape only, never colours).
    void ShowSearchSettings();
    void ShowDownloadsSettings();
    bool ShowSettings(int initialPage = 0);

    /// File picker with a custom filter and title.
    std::wstring PickFile(const wchar_t* title,
                          const COMDLG_FILTERSPEC* filters,
                          UINT filterCount);
    std::vector<std::wstring> PickFiles(const wchar_t* title,
                                        const COMDLG_FILTERSPEC* filters,
                                        UINT filterCount,
                                        bool allowMultiSelect,
                                        const std::wstring& initialDir = {});

    HINSTANCE instance_ = nullptr;

    /// Icon editor state, only valid while EditItem is running. The form's
    /// controls bind straight to the plain values below.
    struct ItemEditor
    {
        std::unique_ptr<ui::Form> form;
        DockItem* item = nullptr;

        /// Plate look and icon source when the dialog opened. Live preview
        /// writes straight into the item so the dock repaints immediately;
        /// cancelling restores both snapshots.
        PlateStyle originalPlate;
        ComPtr<IWICBitmap> originalIconSource;
        bool originalClockAnalog = false;
        bool originalClockWide = false;
        int originalClockDigitWeight = 1;
        DigitalClockColors originalDigitalClockColors;
        AnalogClockColors originalAnalogClockColors;
        COLORREF originalSearchGlyphColor = RGB(0xEE, 0xF0, 0xF3);
        COLORREF originalControlCenterGlyphColor = RGB(0x2D, 0x35, 0x40);
        bool originalClockAutoColor = true;
        std::array<ClockTimeTheme, 6> originalClockThemes = DefaultClockThemes();

        std::wstring pendingIconPath;
        ComPtr<IWICBitmap> pendingIcon;
        bool resetDefaultIcon = false;

        ComPtr<IWICBitmap> originalTrashEmptyIcon;
        ComPtr<IWICBitmap> originalTrashFullIcon;
        std::wstring trashEmptyIconLabel;
        std::wstring trashFullIconLabel;
        ComPtr<IWICBitmap> pendingTrashEmptyIcon;
        ComPtr<IWICBitmap> pendingTrashFullIcon;
        bool resetTrashEmptyIcon = false;
        bool resetTrashFullIcon = false;

        std::wstring name;
        std::wstring path;
        std::wstring arguments;
        std::wstring iconLabel;

        int clockStyle = 0; // 0 = digital, 1 = analog
        bool clockWide = false;
        int clockDigitWeight = 1;
        int clockColorMode = 0; // 0 = auto, 1 = fixed
        std::array<ClockTimeTheme, 6> clockThemes = DefaultClockThemes();
        std::array<int, 6> clockThemeQuarterHours{};
        std::array<bool, 6> clockThemeExpanded{};
        DigitalClockColors digitalClockColors;
        int dividerOpacity = 100;
        AnalogClockColors analogClockColors;
        int analogOpacity = 100;
        int analogBorderOpacity = 35;
        COLORREF searchGlyphColor = RGB(0xEE, 0xF0, 0xF3);
        COLORREF controlCenterGlyphColor = RGB(0x2D, 0x35, 0x40);
        bool plateEnabled = true;
        bool plateCustom = false;
        bool borderExpanded = false;
        int iconScale = 80;
        bool customOpacity = false;
        int opacity = 100;
        COLORREF topColor = RGB(255, 255, 255);
        bool customBottom = false;
        int gradientStyle = 0;
        COLORREF bottomColor = RGB(235, 235, 235);
        bool customMenuColor = false;
        COLORREF menuColor = 0;
        CollectionColors originalColors;
        COLORREF placeholderColor = 0;
        int placeholderOpacity = 0;
        int menuOpacity = 0;
        bool customStroke = false;
        COLORREF strokeColor = RGB(255, 255, 255);
        bool customStrokeOpacity = false;
        int strokeOpacity = 45;

        bool saved = false;
        bool closed = false;
    };

    /// "Dock 设置" window: dock behaviour, panel look, global plate shape
    /// and tooltip defaults.
    struct SettingsEditor
    {
        std::unique_ptr<ui::Form> form;

        /// Settings when the window opened; cancelling rolls back to these
        /// (the live preview writes straight into the running config).
        DockSettings original;

        bool hoverZoom = false;
        int edge = 0;
        int overallScale = 89;
        int monitorIndex = 0;
        int languageIndex = 0;

        int magnify = 16;
        int dockMode = 0; // 0 = fixed, 1 = auto-hide, 2 = floating slide
        int dockPositionPercent = 50;
        int dockEdgeOffset = 0;
        bool autoHide = false;
        bool autoHideDetailsExpanded = false;
        int autoHideDelay = 250;
        int autoHideSpeed = 60;
        COLORREF hideIndicatorColor = RGB(255, 255, 255);
        int hideIndicatorOpacity = 45;
        bool notifyAttention = true;
        bool showUnreadBadges = true;
        bool multiWindowDots = false;
        bool liquidGlassRim = true;
        bool showOverFullscreen = false;
        std::wstring fullscreenExclusions = L"DingTalk.exe";
        bool genieMinimize = true;
        std::wstring searchHotkey = L"Win+F";
        bool blockBottomTaskbar = false;
        bool trayCornerHotzone = true;
        bool launchAtStartup = true;
        int startButtonAction = 0;

        bool frostedGlass = true;
        int backgroundOpacity = 39;
        int dockCorner = 18;
        bool gradient = false;
        COLORREF topColor = RGB(255, 255, 255);
        COLORREF bottomColor = RGB(255, 255, 255);

        int plateCorner = 12;
        int plateScale = 80;
        int plateOpacity = 100;
        COLORREF plateTopColor = RGB(0xBA, 0xBA, 0xBA);
        bool plateCustomBottom = true;
        int plateGradientStyle = 0;
        COLORREF plateBottomColor = RGB(0x67, 0x6E, 0x76);

        bool borderDetailsExpanded = false;
        int strokeWidth = 10;
        COLORREF strokeColor = RGB(255, 255, 255);
        int strokeOpacity = 22;

        bool tooltipDetailsExpanded = false;
        int tooltipOpacity = 95;
        int tooltipFade = 50;
        int tooltipScale = 100;
        int tooltipCorner = 10;

        bool closed = false;
        bool saved = false;
    };

    ItemEditor editor_;
    SettingsEditor settings_;

    /// Copies the settings form values into the running config and repaints.
    void PreviewSettings();
    void LoadSettingsModel(const DockSettings& source);

    /// Writes the editor's plate values into the edited item and repaints.
    void PreviewPlate();

    /// macOS style alert. Returns true when the confirm button was chosen.
    bool ShowAlert(const std::wstring& title, const std::wstring& message,
                   const wchar_t* confirm, const wchar_t* cancel);

    /// Shows a popup menu while keeping the dock animating underneath.
    UINT RunMenu(const std::vector<ui::MenuItem>& items, POINT anchor,
                 ui::MenuOptions options = {});

    struct LibraryIconEntry
    {
        std::wstring label;
        std::wstring filePath; // non-empty for custom library icons
        std::wstring emoji;    // non-empty for built-in emoji icons
        ComPtr<IWICBitmap> icon;
    };

    void EnsureEmojiLibraryLoaded();
    void ReloadCustomIconLibrary();
    int ImportFilesToIconLibrary(const std::vector<std::wstring>& paths);
    int ImportClipboardToIconLibrary(HWND owner);
    bool SaveBitmapToIconLibrary(IWICBitmap* bitmap,
                                 const std::wstring& preferredStem,
                                 const std::wstring& sourcePath = {});
    void RemoveCustomLibraryIcon(size_t index);
    std::vector<std::wstring> PickIconLibraryFiles();
    bool ShowIconLibraryPicker(HWND parentOwner,
                               ComPtr<IWICBitmap>& outIcon,
                               std::wstring& outLabel);

    /// The application icon as a WIC bitmap (cached), for headers.
    IWICBitmapSource* AppIconBitmap();
    HICON AppIconHandle();
    ComPtr<IWICBitmap> appIconBitmap_;
    HICON appIcon_ = nullptr;

    /// Runs a nested modal loop for `window` until `closed` flips.
    void RunModal(HWND window, const bool& closed);

    /// Applies current settings to layout and persists them.
    void ApplySettings();

    DockConfig config_;
    LayoutMetrics metrics_;
    DockGeometry geometry_;
    DockTransform dockTransform_;
    LayoutFrame frame_;

    std::vector<MonitorTarget> monitors_;
    int monitorIndex_ = 0;

    std::vector<std::unique_ptr<DockItem>> items_;
    std::vector<DockItem*> pointers_;
    std::vector<std::wstring> menuRunningCandidates_;

    DockWindow window_;
    WindowPreview windowPreview_;
    Launcher launcher_;
    TrayService trayService_;

    /// Opens (or closes, when already open) LightDock's own Start/Search
    /// popup next to the item at `index`.
    void ToggleLauncher(Launcher::Mode mode, size_t index);
    RECT ItemScreenRect(const DockItem& item) const;
    DockRenderer renderer_;
    IconLoader icons_;

    bool mouseActive_ = false;
    bool cursorInDockBounds_ = false;
    float mouseX_ = 0.0f;
    float mouseY_ = 0.0f;
    float mousePhysicalX_ = 0.0f;
    float mousePhysicalY_ = 0.0f;

    int pressedIndex_ = -1;
    int draggingIndex_ = -1;
    float dragStartX_ = 0.0f;
    float dragStartY_ = 0.0f;

    /// Drag recognition is based on the physical screen pointer, never on the
    /// animated icon/dock geometry. This prevents hover/bounce/repositioning
    /// from turning a stationary click into a reorder drag.
    POINT dragStartScreen_{};

    float dragGrabX_ = 0.0f;
    float dragGrabY_ = 0.0f;
    float dragLift_ = 0.0f;
    float dragPlaceholderAmount_ = 0.0f;
    int dragTargetIndex_ = -1;
    int dragVisualTargetIndex_ = -1;
    int dragCollectionTargetIndex_ = -1;
    int menuIndex_ = -1;
    bool collectionMenuOpen_ = false;
    ULONGLONG lastCollectionMenuClosedAt_ = 0;
    std::wstring lastCollectionMenuId_;

    bool shellPopupPlacementPending_ = false;
    bool shellPopupSearch_ = false;
    POINT shellPopupAnchorScreen_{};
    std::chrono::steady_clock::time_point shellPopupPlacementStarted_{};

    bool externalDragActive_ = false;
    std::vector<std::wstring> externalDragPaths_;
    std::chrono::steady_clock::time_point lastExternalDragFrame_{};

    bool collectionDragOutActive_ = false;
    bool finishingDrag_ = false;
    std::wstring dragOutCollectionId_;
    size_t dragOutEntryIndex_ = 0;
    CollectionEntry dragOutEntry_;
    bool dragOutFromFolder_ = false;
    float tooltipPresence_ = 0.0f;
    std::wstring tooltipItemId_;
    float tooltipOpacity_ = 0.0f;

    /// Hover-expanded window menu for apps that own multiple top-level windows.
    std::wstring windowMenuItemId_;
    float windowMenuLeaveElapsed_ = 0.0f;
    bool windowMenuVisible_ = false;
    int windowMenuHoveredRow_ = -1;
    int windowMenuPressedRow_ = -1;
    int windowMenuVisibleRows_ = 0;
    float windowMenuItemWidth_ = 0.0f;
    D2D1_RECT_F windowMenuBounds_{};

    /// Width of the panel in macOS "expand once" mode, animated.
    Spring panelWidth_;
    Spring fullscreenVisibility_;
    float hideAnimationStart_ = 1.0f;
    float hideAnimationTarget_ = 1.0f;
    double hideAnimationElapsed_ = 0.0;
    bool hideAnimationActive_ = false;
    Spring hideIndicatorVisibility_;
    HWINEVENTHOOK minimizeHook_ = nullptr;
    HWINEVENTHOOK foregroundHook_ = nullptr;
    void WatchForegroundLocation();
    HWINEVENTHOOK foregroundLocationHook_ = nullptr;
    DWORD foregroundLocationThread_ = 0;
    HWINEVENTHOOK windowStateHook_ = nullptr;
    HWINEVENTHOOK windowCloakHook_ = nullptr;
    HWND currentForegroundRoot_ = nullptr;
    bool fullscreenActive_ = false;
    bool fullscreenVerifyPending_ = false;
    std::chrono::steady_clock::time_point fullscreenVerifyAt_{};
    bool fullscreenLocationRecheckPending_ = false;
    std::chrono::steady_clock::time_point fullscreenLocationRecheckAt_{};
    bool windowSyncPending_ = false;
    bool windowSyncNeedProcessSnapshot_ = false;
    std::chrono::steady_clock::time_point windowSyncAt_{};
    std::chrono::steady_clock::time_point nextFallbackProcessReconcileAt_{};
    bool imeCheckPending_ = false;
    bool imeProfileQueryNeeded_ = true;
    std::chrono::steady_clock::time_point imeCheckAt_{};
    bool dirSyncPending_ = false;
    bool toastDirDirty_ = false;
    bool folderDirDirty_ = false;
    std::chrono::steady_clock::time_point dirSyncAt_{};
    struct DirectoryWatchState;
    std::vector<std::unique_ptr<DirectoryWatchState>> directoryWatches_;
    struct PinnedProcessWatchState;
    std::vector<std::unique_ptr<PinnedProcessWatchState>> processWatches_;
    bool fullscreenEdgeDwellActive_ = false;
    std::chrono::steady_clock::time_point fullscreenEdgeDwellStart_{};
    int fullscreenCandidateChecks_ = 0;
    std::chrono::steady_clock::time_point hideDeadline_{};
    std::chrono::steady_clock::time_point attentionPeekUntil_{};
    std::vector<HiddenTaskbarState> hiddenTaskbars_;
    HWINEVENTHOOK taskbarShowHook_ = nullptr;
    static App* activeApp_;
    bool weEnabledTaskbarAutoHide_ = false;
    UINT_PTR originalTaskbarState_ = 0;
    bool trayPeekActive_ = false;
    bool trayPeekHovered_ = false;
    bool trayPeekLeaving_ = false;
    std::chrono::steady_clock::time_point trayPeekStartedAt_{};
    std::chrono::steady_clock::time_point trayPeekLeaveSince_{};
    bool trayHotzoneTracking_ = false;
    std::chrono::steady_clock::time_point trayHotzoneSince_{};
    bool autoHideHidePending_ = false;
    bool settingsWindowOpen_ = false;

    /// True while a modal editor is up: the dock stops reacting to the mouse.
    bool modal_ = false;

    /// Eased pointer influence actually applied this frame (0..1).
    Spring hoverPresenceSpring_;
    float hoverPresence_ = 0.0f;

    /// Cursor X that shapes the row (magnification centre and row drift).
    /// It tracks the real cursor while the pointer still has influence, and
    /// freezes at the last influential position once it leaves. Without the
    /// freeze, flicking the cursor sideways teleports the anchor to the
    /// clamped end of the row before the release starts, so the row jumps and
    /// then snaps back — while leaving vertically only fades and looks fine.
    float anchorX_ = 0.0f;

    // TEMP-DIAG-BEGIN
    float diagMouseX_ = -1.0f;
    // TEMP-DIAG-END

    bool animating_ = false;
    bool needsRender_ = true;
    bool running_ = false;
    bool exitRequested_ = false;

    float dpiScale_ = 1.0f;
    float dockScale_ = 1.0f;
    int frameIntervalMs_ = 16;
    std::chrono::nanoseconds framePeriod_{16666667};

    RECT lastWorkArea_{};
    int lastVisibleTaskbarInset_ = -1;
    // Rebuild once after Windows Explorer has settled its work area. This
    // also repairs stale reservations left by older force-killed versions.
    bool displayResyncPending_ = false;

    std::chrono::steady_clock::time_point lastFrame_;
    std::chrono::steady_clock::time_point lastPoll_;
    std::chrono::steady_clock::time_point lastHoverWatchCheck_{};
    ToastSeenStore toastSeen_;
    std::vector<ToastRecord> activeToasts_;
    std::future<std::vector<ToastRecord>> toastQuery_;
    std::chrono::steady_clock::time_point lastToastPoll_{};
    std::chrono::steady_clock::time_point lastDisplayCheck_;
    std::chrono::steady_clock::time_point lastFullscreenCheck_;
    int clockHour_ = -1;
    int clockMinute_ = -1;
    int clockSecond_ = -1;
    int clockMonth_ = 1;
    int clockDayOfMonth_ = 1;
    int clockDay_ = -1;
    HWND lastExternalForeground_ = nullptr;
    HKL lastImeLayout_ = nullptr;
    int lastImeNative_ = -1;
    std::wstring lastImeLabel_;
    std::wstring lastImeKey_;
    bool imeProfilesCached_ = false;
    std::vector<ImeProfileEntry> cachedImeProfiles_;
    CLSID lastImeActiveClsid_{};
    GUID lastImeActiveGuid_{};
    LANGID lastImeActiveLangId_ = 0;
    DWORD lastImeActiveType_ = 0;
    HKL lastImeActiveHkl_ = nullptr;
    bool lastImeHasActiveProfile_ = false;
    std::vector<ImeProfileEntry> menuImeProfiles_;
    std::vector<HKL> menuImeLayouts_;
    bool menuImeCanToggleNative_ = false;
    bool menuImeNative_ = false;
    std::future<std::pair<int64_t, int64_t>> trashQuery_;
    struct DownloadPreview
    {
        std::vector<std::wstring> folders;
        std::vector<ULONGLONG> stamps;
        ComPtr<IWICBitmap> images[3];
    };
    std::future<DownloadPreview> downloadQuery_;
    std::vector<std::wstring> previewFolders_;
    std::vector<ULONGLONG> previewStamps_;
    std::chrono::steady_clock::time_point nextTrashQuery_{};
    std::chrono::steady_clock::time_point trashBurstDeadline_{};
    int64_t trashItemCount_ = -1;
    int64_t trashTotalBytes_ = -1;
    ComPtr<IWICBitmap> trashEmptyIcon_;
    ComPtr<IWICBitmap> trashFullIcon_;
    std::vector<LibraryIconEntry> emojiLibrary_;
    std::vector<LibraryIconEntry> customIconLibrary_;
    std::vector<std::wstring> recentExplorerFolders_;
    std::vector<std::wstring> menuRecentFolders_;
};

} // namespace ld
