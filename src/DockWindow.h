#pragma once

#include "Common.h"
#include "Config.h"
#include "GlassLayer.h"

#include <shellapi.h>

#include <string>
#include <vector>

namespace ld
{

/// The raw Win32 shell: a borderless, topmost, per pixel alpha layered window.
///
/// The HWND is deliberately larger than the visible dock so magnified icons,
/// the launch bounce and the drop shadow have somewhere to live. Transparent
/// parts are made click through via WM_NCHITTEST.
class DockWindow : public IDropTarget
{
public:
    /// Implemented by App.
    class Host
    {
    public:
        virtual ~Host() = default;

        /// Point is in surface (window) pixels.
        virtual bool HitTest(float x, float y) = 0;
        virtual bool IsExternalDragActive() const { return false; }

        virtual void OnMouseMove(float x, float y) = 0;
        virtual void OnMouseLeave() {}
        virtual void OnMouseButton(int button, bool down, float x, float y) = 0;
        virtual void OnCaptureLost() {}
        virtual void OnEdgeSensorMouse(bool inside) { (void)inside; }
        virtual void OnCornerSensorMouse(bool inside) { (void)inside; }
        virtual void OnImeModifierKey(bool profileSwitchHint) { (void)profileSwitchHint; }
        virtual void OnInputLanguageChanged() {}
        virtual void OnDirectoryWatchTriggered() {}
        virtual void OnWatchedProcessExited() {}
        virtual void OnDpiChanged(int dpi) = 0;
        virtual void OnDisplayConfigurationChanged() = 0;
        virtual void OnAppBarChanged() = 0;
        virtual void OnWindowFlashed(HWND hwnd) = 0;
        virtual void OnWindowActivated(HWND hwnd) = 0;
        virtual void OnShellWindowCreated(HWND hwnd) { (void)hwnd; }
        virtual void OnShellWindowDestroyed(HWND hwnd) { (void)hwnd; }
        virtual void OnShellWindowRedraw(HWND hwnd) { (void)hwnd; }
        virtual void OnCommand(UINT id) = 0;
        virtual void OnTrayNotify(LPARAM lParam) = 0;
        virtual void OnDropFiles(HDROP drop) = 0;
        virtual void OnExternalDragEnter(const std::vector<std::wstring>& paths,
                                         float x, float y) = 0;
        virtual void OnExternalDragMove(float x, float y) = 0;
        virtual void OnExternalDragLeave() = 0;
        virtual void OnExternalDrop(float x, float y) = 0;
        virtual void OnAnimationTimer() = 0;
        virtual void OnCloseRequested() = 0;
        virtual void OnDestroy() = 0;
        virtual void OnTrashChanged() = 0;
        virtual bool OnPrepareMinimize(HWND) { return false; }
        virtual void OnGenieMinimizeRequested(HWND) {}
        virtual void OnSearchHotkey() {}
    };

    DockWindow() = default;
    ~DockWindow();

    DockWindow(const DockWindow&) = delete;
    DockWindow& operator=(const DockWindow&) = delete;

    /// Must be called before any window is created.
    static void EnablePerMonitorDpiAwareness();

    static int QueryDpi(HWND hwnd);
    static int QueryMonitorDpi(HMONITOR monitor, HWND fallbackWindow);

    bool Create(HINSTANCE instance, Host* host);
    void EnableLayeredFallback();
    void Destroy();

    HWND Handle() const { return hwnd_; }
    bool IsClickThrough() const { return clickThrough_; }
    POINT SourceOrigin() const { return hasClippedBounds_ ? sourceOrigin_ : POINT{0, 0}; }

    void SetClickThrough(bool clickThrough);
    void ArmMouseLeaveTracking();
    void SetImeRawInputMonitoring(bool enabled);
    void UpdateInputSensors(bool enableHitGate,
                            const RECT& hitGateRect,
                            int hitGateCornerRadius,
                            bool enableEdgeSensor,
                            const RECT& edgeSensorRect,
                            bool enableCornerSensor,
                            const RECT& cornerSensorRect);
    void SetBounds(int x, int y, int width, int height,
                   const RECT* clipRect = nullptr);

    /// Reasserts the layered dock at the topmost z-order without activating it.
    /// Needed when the Windows auto-hidden taskbar raises itself after the
    /// dock has already finished its reveal animation.
    void EnsureTopmost();

    bool SetAppBarReservation(const RECT& monitorRect,
                             DockEdge edge,
                             int thickness,
                             bool forcePositionUpdate = false);
    /// The shell-approved bounds returned by ABM_SETPOS. rcWork can be stale
    /// after a remote desktop session changes the display configuration.
    bool GetAppBarReservationBounds(RECT& bounds) const;
    void RemoveAppBarReservation();
    void UpdateHideIndicator(bool visible, int x, int y, int width, int height,
                             BYTE opacity, COLORREF color);
    void EnsureHideIndicatorTopmost(bool dockVisible);
    bool GetHideIndicatorBounds(RECT& bounds) const;
    RECT GetBounds() const;

    /// Only the rounded panel gets a backdrop. Keep the larger layered
    /// surface transparent around the icons, previews and drop shadow.
    void UpdateGlass(bool enabled, bool visible, const D2D1_RECT_F& panel, float radius);

    int GetDpi() const { return dpi_; }
    void SetDpi(int dpi) { dpi_ = dpi; }

    /// Pushes the off screen surface to the desktop.
    bool Present(HDC surfaceDC, int width, int height);

    /// Notification message used by the taskbar icon.
    static constexpr UINT kTrayCallback = WM_APP + 7;
    static constexpr UINT kGenieMinimizeRequest = WM_APP + 10;
    static constexpr UINT kSearchHotkeyRequest = WM_APP + 11;
    static constexpr UINT kAsyncWorkReady = WM_APP + 12;
    static constexpr UINT kDirectoryChanged = WM_APP + 13;
    static constexpr UINT kProcessExited = WM_APP + 14;

    bool AddTrayIcon(HICON icon, const wchar_t* tip);
    void RemoveTrayIcon();

    // OLE drop target. Explorer keeps this object alive while a drag is over
    // the layered dock window.
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keyState,
                                        POINTL point, DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keyState, POINTL point,
                                       DWORD* effect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keyState,
                                   POINTL point, DWORD* effect) override;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message,
                                    WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK SensorWndProc(HWND hwnd, UINT message,
                                          WPARAM wParam, LPARAM lParam);

    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleSensorMessage(HWND sensor, UINT message,
                                WPARAM wParam, LPARAM lParam);

    HWND hwnd_ = nullptr;
    GlassLayer backdrop_;
    HWND hideIndicator_ = nullptr;
    HWND hitGate_ = nullptr;
    HWND edgeSensor_ = nullptr;
    HWND cornerSensor_ = nullptr;
    bool hitGateVisible_ = false;
    bool edgeSensorVisible_ = false;
    bool cornerSensorVisible_ = false;
    bool hitGateTrackingLeave_ = false;
    bool edgeSensorTrackingLeave_ = false;
    bool cornerSensorTrackingLeave_ = false;
    RECT hitGateRect_{};
    int hitGateRadius_ = -1;
    RECT edgeSensorRect_{};
    RECT cornerSensorRect_{};
    bool trackingMouseLeave_ = false;
    bool imeRawInputRegistered_ = false;
    Host* host_ = nullptr;
    HICON trayIcon_ = nullptr;
    bool trayAdded_ = false;
    bool appBarRegistered_ = false;
    bool appBarUpdating_ = false;
    bool sessionNotificationsRegistered_ = false;
    UINT shellHookMessage_ = 0;
    void WatchTrash();
    ULONG trashRegistration_ = 0;
    UINT taskbarCreatedMessage_ = 0;
    bool shellHookRegistered_ = false;
    bool directCompositionMode_ = true;
    bool clickThrough_ = false;
    int hideIndicatorWidth_ = 0;
    int hideIndicatorHeight_ = 0;
    HDC hideIndicatorDC_ = nullptr;
    HBITMAP hideIndicatorBitmap_ = nullptr;
    HGDIOBJ hideIndicatorOldBitmap_ = nullptr;
    void* hideIndicatorPixels_ = nullptr;
    RECT logicalBounds_{};
    RECT visibleBounds_{};
    POINT sourceOrigin_{0, 0};
    bool hasClippedBounds_ = false;
    RECT appBarMonitor_{};
    RECT appBarBounds_{};
    int appBarHeight_ = 0;
    DockEdge appBarEdge_ = DockEdge::Bottom;
    int dpi_ = 96;
    ULONG refCount_ = 1;

    std::vector<std::wstring> DropPaths(IDataObject* data) const;
    void DropPoint(POINTL point, float& x, float& y) const;
};

} // namespace ld
