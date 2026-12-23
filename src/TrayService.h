#pragma once

#include "Common.h"
#include "IconLoader.h"

#include <functional>
#include <string>
#include <vector>

namespace ld
{

enum class TrayClickKind
{
    LeftClick,
    DoubleClick,
    RightClick,
};

struct TrayIconEntry
{
    HWND hwnd = nullptr;
    UINT uID = 0;
    GUID guidItem{};
    bool hasGuid = false;
    UINT uCallbackMessage = 0;
    UINT uVersion = 0;
    bool hidden = false;
    std::wstring tooltip;
    std::wstring processName;
    ComPtr<IWICBitmap> icon;
};

/// Lightweight Shell_TrayWnd proxy that intercepts Shell_NotifyIconW
/// WM_COPYDATA messages (forwarding them to the real Explorer tray so the
/// native taskbar stays intact) and renders a custom macOS-style tray popup.
class TrayService
{
public:
    TrayService() = default;
    ~TrayService();

    TrayService(const TrayService&) = delete;
    TrayService& operator=(const TrayService&) = delete;

    bool Initialize(HINSTANCE instance,
                    IWICImagingFactory* wic,
                    IconLoader* icons);
    void Shutdown();

    /// Broadcasts TaskbarCreated so running tray apps re-register their icons.
    void RefreshIcons();

    /// Drops entries whose owner HWND no longer exists.
    void PruneDeadIcons();

    /// Returns visible (non-hidden) live tray entries.
    std::vector<TrayIconEntry> VisibleEntries();

    /// Dispatches a left/double/right click back to the owning application.
    /// Returns false if blocked (e.g., UIPI when target process is elevated).
    bool SendClick(const TrayIconEntry& entry,
                   TrayClickKind kind,
                   POINT screenPt,
                   DWORD* outLastError = nullptr) const;

    /// Returns the last clicked/active icon's screen rect for Shell_NotifyIconGetRect.
    bool TryGetIconScreenRect(HWND ownerHwnd, UINT uID, const GUID& guid, bool hasGuid,
                              RECT& outRect) const;
    void SetLastClickedIconRect(const TrayIconEntry& entry, const RECT& screenRect);

    /// Opens (or toggles closed) the custom floating tray popup whose arrow tip
    /// is anchored at `anchorScreen` inside `workArea`.
    void TogglePopup(HWND owner,
                     POINT anchorScreen,
                     const RECT& workArea,
                     bool english,
                     std::function<void()> onQuickSettings,
                     std::function<void()> onNotifications,
                     bool arrowAtBottom = true);

    void ClosePopup();
    void OnPopupDestroyed(HWND hwnd);
    bool IsPopupOpen() const;
    IWICImagingFactory* WicFactory() const { return wic_; }

    /// Returns the real Explorer Shell_TrayWnd (never our proxy window).
    static HWND RealExplorerTray();

    /// Invokes SHAppBarMessage while temporarily yielding proxy Z-order so
    /// shell32.dll routes shared-memory AppBar messages directly to Explorer.
    static UINT_PTR AppBarMessage(DWORD dwMessage, PAPPBARDATA pData);

private:
    static LRESULT CALLBACK ProxyWndProc(HWND hwnd, UINT message,
                                         WPARAM wParam, LPARAM lParam);
    bool EnsureProxyFirst();
    LRESULT HandleProxyMessage(UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleCopyData(WPARAM wParam, LPARAM lParam);
    ComPtr<IWICBitmap> DecodeHIcon(HICON hIcon, HWND ownerHwnd) const;
    int FindEntryIndex(HWND ownerHwnd, UINT uID, const GUID& guid, bool hasGuid) const;

    HINSTANCE instance_ = nullptr;
    IWICImagingFactory* wic_ = nullptr;
    IconLoader* icons_ = nullptr;

    HWND proxyHwnd_ = nullptr;
    HWND realExplorerTray_ = nullptr;
    UINT taskbarCreatedMsg_ = 0;

    std::vector<TrayIconEntry> entries_;

    // Last clicked icon screen rect (used to answer Shell_NotifyIconGetRect).
    HWND lastRectHwnd_ = nullptr;
    UINT lastRectUid_ = 0;
    GUID lastRectGuid_{};
    bool lastRectHasGuid_ = false;
    RECT lastRectScreen_{};
    ULONGLONG lastRectTick_ = 0;
    ULONGLONG lastReclaimRefreshTick_ = 0;

    // Active custom popup window (if open).
    HWND popupHwnd_ = nullptr;

    int appBarBypassDepth_ = 0;
    static TrayService* activeInstance_;
};

} // namespace ld
