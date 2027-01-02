#include "DockWindow.h"
#include "GenieEffect.h"
#include "TrayService.h"

#include <dwmapi.h>
#include <wtsapi32.h>

namespace ld
{

namespace
{

const wchar_t kWindowClassName[] = L"LightDock_Window_Class";
const wchar_t kHideIndicatorClassName[] = L"LightDock_Hide_Indicator";
const wchar_t kSensorClassName[] = L"LightDock_Input_Sensor";
constexpr UINT_PTR kSnapshotExpiry = 0x4C444B32u;
constexpr UINT kAppBarCallback = WM_APP + 8;
constexpr UINT kTrashChanged = WM_APP + 9;
constexpr WPARAM kShellWindowCreated = 1;         // HSHELL_WINDOWCREATED
constexpr WPARAM kShellWindowDestroyed = 2;       // HSHELL_WINDOWDESTROYED
constexpr WPARAM kShellWindowActivated = 4;       // HSHELL_WINDOWACTIVATED
constexpr WPARAM kShellRedraw = 6;                // HSHELL_REDRAW (title / icon change)
constexpr WPARAM kShellRudeAppActivated = 0x8004; // HSHELL_RUDEAPPACTIVATED
constexpr WPARAM kShellFlash = 0x8006;            // HSHELL_FLASH (HSHELL_REDRAW | HSHELL_HIGHBIT)

LRESULT CALLBACK PassiveWndProc(HWND hwnd, UINT message,
                                WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCHITTEST)
    {
        return HTTRANSPARENT;
    }
    if (message == WM_MOUSEACTIVATE)
    {
        return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool SystemAllowsGlass()
{
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)
        && (contrast.dwFlags & HCF_HIGHCONTRASTON))
    {
        return false;
    }

    DWORD value = 1;
    DWORD size = sizeof(value);
    const LSTATUS result = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return result != ERROR_SUCCESS || value != 0;
}

bool EnableGlass(HWND hwnd)
{
    // DWMWA_SYSTEMBACKDROP_TYPE on Windows 11 ignores SetWindowRgn and renders
    // square/system-radius corners behind custom rounded panels. Use
    // WCA_ACCENT_POLICY with respectWindowRegion (0x10) so the frosted glass
    // clips to the window's rounded HRGN on both Windows 10 and Windows 11.
    struct AccentPolicy { int state; DWORD flags, color, animation; };
    struct AttributeData { int attribute; void* data; SIZE_T size; };
    using SetAttribute = BOOL(WINAPI*)(HWND, const AttributeData*);
    auto setAttribute = reinterpret_cast<SetAttribute>(GetProcAddress(
        GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!setAttribute)
    {
        return false;
    }

    constexpr DWORD respectWindowRegion = 0x10;
    // ACCENT_ENABLE_ACRYLICBLURBEHIND (4) requires a non-zero alpha byte.
    AccentPolicy acrylic{4, respectWindowRegion, 0x01000000, 0};
    AttributeData acrylicData{19, &acrylic, sizeof(acrylic)};
    if (setAttribute(hwnd, &acrylicData))
    {
        return true;
    }

    // Fallback for older Windows 10 builds without acrylic blur.
    AccentPolicy blur{3, respectWindowRegion, 0, 0};
    AttributeData blurData{19, &blur, sizeof(blur)};
    return setAttribute(hwnd, &blurData);
}

using FnSetProcessDpiAwarenessContext = BOOL(WINAPI*)(HANDLE);
using FnGetDpiForWindow = UINT(WINAPI*)(HWND);
using FnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

} // namespace

DockWindow::~DockWindow()
{
    Destroy();
}
void DockWindow::EnablePerMonitorDpiAwareness()
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32)
    {
        user32 = LoadLibraryW(L"user32.dll");
    }

    if (user32)
    {
        auto setContext = reinterpret_cast<FnSetProcessDpiAwarenessContext>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));

        if (setContext)
        {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
            const HANDLE context =
                reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4));

            setContext(context);
            return;
        }
    }

    // Windows 7 / early Windows 10 fallback.
    SetProcessDPIAware();
}

int DockWindow::QueryDpi(HWND hwnd)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32)
    {
        auto getDpi = reinterpret_cast<FnGetDpiForWindow>(
            GetProcAddress(user32, "GetDpiForWindow"));

        if (getDpi)
        {
            const UINT dpi = getDpi(hwnd);
            if (dpi >= 96 && dpi <= 960)
            {
                return static_cast<int>(dpi);
            }
        }
    }

    return 96;
}

int DockWindow::QueryMonitorDpi(HMONITOR monitor, HWND fallbackWindow)
{
    // GetDpiForWindow reports the old display until a window is actually
    // moved. Query the selected monitor first when RDP switches topology.
    static FnGetDpiForMonitor getMonitorDpi = []()
        -> FnGetDpiForMonitor
    {
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (!shcore)
        {
            shcore = LoadLibraryW(L"shcore.dll");
        }
        return shcore
            ? reinterpret_cast<FnGetDpiForMonitor>(
                  GetProcAddress(shcore, "GetDpiForMonitor"))
            : nullptr;
    }();

    UINT dpiX = 0;
    UINT dpiY = 0;
    if (monitor && getMonitorDpi
        && SUCCEEDED(getMonitorDpi(monitor, 0, &dpiX, &dpiY))
        && dpiX >= 96 && dpiX <= 960)
    {
        return static_cast<int>(dpiX);
    }
    return QueryDpi(fallbackWindow);
}

bool DockWindow::Create(HINSTANCE instance, Host* host)
{
    host_ = host;

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = &DockWindow::WndProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = nullptr;
    windowClass.lpszClassName = kWindowClassName;

    RegisterClassExW(&windowClass);

    directCompositionMode_ = true;
    clickThrough_ = false;
    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kWindowClassName,
        L"LightDock",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr,
        nullptr,
        instance,
        this);

    if (!hwnd_)
    {
        return false;
    }

    // Use the OLE drop target below so DragEnter/DragOver/Drop all arrive on
    // the same live path. The legacy WM_DROPFILES mechanism only reports the
    // final release and cannot drive a preview animation.
    const HRESULT dropResult = RegisterDragDrop(hwnd_, this);
    if (FAILED(dropResult))
    {
        wchar_t message[160]{};
        swprintf(message, 160, L"无法注册 Dock 拖放目标（错误码 0x%08lX）。",
                 static_cast<unsigned long>(dropResult));
        MessageBoxW(hwnd_, message, L"LightDock", MB_OK | MB_ICONERROR);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return false;
    }

    // RDP reconnect/disconnect notifications complement the display-change
    // message and the fallback polling in App. Registration may fail during
    // session startup; periodic topology checks continue to work regardless.
    sessionNotificationsRegistered_ =
        WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    shellHookMessage_ = RegisterWindowMessageW(L"SHELLHOOK");
    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    shellHookRegistered_ = RegisterShellHookWindow(hwnd_) != FALSE;
    WatchTrash();
    dpi_ = QueryDpi(hwnd_);

    return true;
}

void DockWindow::WatchTrash()
{
    if (trashRegistration_)
    {
        SHChangeNotifyDeregister(trashRegistration_);
        trashRegistration_ = 0;
    }
    PIDLIST_ABSOLUTE bin = nullptr;
    if (SUCCEEDED(SHGetSpecialFolderLocation(nullptr, CSIDL_BITBUCKET, &bin)))
    {
        SHChangeNotifyEntry entry{bin, TRUE};
        trashRegistration_ = SHChangeNotifyRegister(
            hwnd_, SHCNRF_ShellLevel | SHCNRF_NewDelivery,
            SHCNE_DISKEVENTS | SHCNE_UPDATEITEM | SHCNE_UPDATEDIR,
            kTrashChanged, 1, &entry);
        CoTaskMemFree(bin);
    }
}

void DockWindow::Destroy()
{
    RemoveTrayIcon();
    RemoveAppBarReservation();

    if (sessionNotificationsRegistered_ && hwnd_)
    {
        WTSUnRegisterSessionNotification(hwnd_);
        sessionNotificationsRegistered_ = false;
    }

    if (shellHookRegistered_ && hwnd_)
    {
        DeregisterShellHookWindow(hwnd_);
        shellHookRegistered_ = false;
    }

    if (hideIndicator_)
    {
        DestroyWindow(hideIndicator_);
        hideIndicator_ = nullptr;
    }

    auto destroySensor = [](HWND& sensor, bool& vis, bool dropRegistered)
    {
        if (sensor)
        {
            if (dropRegistered)
            {
                RevokeDragDrop(sensor);
            }
            DestroyWindow(sensor);
            sensor = nullptr;
        }
        vis = false;
    };
    destroySensor(hitGate_, hitGateVisible_, true);
    destroySensor(edgeSensor_, edgeSensorVisible_, true);
    destroySensor(cornerSensor_, cornerSensorVisible_, false);
    hitGateRect_ = {};
    hitGateRadius_ = -1;
    edgeSensorRect_ = {};
    cornerSensorRect_ = {};
    SetImeRawInputMonitoring(false);

    if (hideIndicatorDC_)
    {
        if (hideIndicatorOldBitmap_)
        {
            SelectObject(hideIndicatorDC_, hideIndicatorOldBitmap_);
        }
        if (hideIndicatorBitmap_)
        {
            DeleteObject(hideIndicatorBitmap_);
        }
        DeleteDC(hideIndicatorDC_);
    }
    hideIndicatorDC_ = nullptr;
    hideIndicatorBitmap_ = nullptr;
    hideIndicatorOldBitmap_ = nullptr;
    hideIndicatorPixels_ = nullptr;
    hideIndicatorWidth_ = 0;
    hideIndicatorHeight_ = 0;

    if (hwnd_)
    {
        RevokeDragDrop(hwnd_);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

bool DockWindow::SetAppBarReservation(const RECT& monitorRect,
                                     DockEdge edge,
                                     int thickness,
                                     bool forcePositionUpdate)
{
    if (!hwnd_ || monitorRect.right <= monitorRect.left
        || monitorRect.bottom <= monitorRect.top)
    {
        return false;
    }

    const int maxThickness = (edge == DockEdge::Left || edge == DockEdge::Right)
        ? monitorRect.right - monitorRect.left
        : monitorRect.bottom - monitorRect.top;
    thickness = (std::clamp)(thickness, 1, maxThickness);

    const bool monitorChanged =
        appBarMonitor_.left != monitorRect.left
        || appBarMonitor_.top != monitorRect.top
        || appBarMonitor_.right != monitorRect.right
        || appBarMonitor_.bottom != monitorRect.bottom;
    const bool edgeChanged = appBarEdge_ != edge;

    if (appBarRegistered_ && !forcePositionUpdate
        && appBarHeight_ == thickness
        && !edgeChanged
        && !monitorChanged)
    {
        return true;
    }

    // Moving an AppBar to another monitor or screen edge without ABM_REMOVE
    // can leave Explorer's previous work-area reservation stuck on the old
    // monitor or edge. Unregister first so the old slot is cleanly released.
    if (appBarRegistered_ && (monitorChanged || edgeChanged))
    {
        RemoveAppBarReservation();
    }

    if (!appBarRegistered_)
    {
        const wchar_t* stateFile = L"LightDock.appbar.hwnd";
        wchar_t tempDir[MAX_PATH]{};
        const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
        const std::wstring statePath = (tempLen > 0 && tempLen < MAX_PATH)
            ? std::wstring(tempDir) + stateFile
            : std::wstring();
        if (!statePath.empty())
        {
            HANDLE file = CreateFileW(statePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
            {
                uintptr_t staleValue = 0;
                DWORD bytesRead = 0;
                if (ReadFile(file, &staleValue, sizeof(staleValue), &bytesRead, nullptr)
                    && bytesRead == sizeof(staleValue) && staleValue != 0)
                {
                    HWND staleHwnd = reinterpret_cast<HWND>(staleValue);
                    if (staleHwnd != hwnd_ && !IsWindow(staleHwnd))
                    {
                        APPBARDATA stale{};
                        stale.cbSize = sizeof(stale);
                        stale.hWnd = staleHwnd;
                        TrayService::AppBarMessage(ABM_REMOVE, &stale);
                    }
                }
                CloseHandle(file);
            }
        }

        APPBARDATA registration{};
        registration.cbSize = sizeof(registration);
        registration.hWnd = hwnd_;
        registration.uCallbackMessage = kAppBarCallback;
        if (!TrayService::AppBarMessage(ABM_NEW, &registration))
        {
            TrayService::AppBarMessage(ABM_REMOVE, &registration);
            if (!TrayService::AppBarMessage(ABM_NEW, &registration))
            {
                return false;
            }
        }
        appBarRegistered_ = true;

        if (!statePath.empty())
        {
            HANDLE file = CreateFileW(statePath.c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
            {
                const auto value = reinterpret_cast<uintptr_t>(hwnd_);
                DWORD written = 0;
                WriteFile(file, &value, sizeof(value), &written, nullptr);
                CloseHandle(file);
            }
        }
    }

    APPBARDATA data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    switch (edge)
    {
    case DockEdge::Top: data.uEdge = ABE_TOP; break;
    case DockEdge::Left: data.uEdge = ABE_LEFT; break;
    case DockEdge::Right: data.uEdge = ABE_RIGHT; break;
    case DockEdge::Bottom: default: data.uEdge = ABE_BOTTOM; break;
    }
    data.rc = monitorRect;
    auto applyThickness = [&]()
    {
        switch (edge)
        {
        case DockEdge::Top: data.rc.bottom = data.rc.top + thickness; break;
        case DockEdge::Left: data.rc.right = data.rc.left + thickness; break;
        case DockEdge::Right: data.rc.left = data.rc.right - thickness; break;
        case DockEdge::Bottom: default: data.rc.top = data.rc.bottom - thickness; break;
        }
    };
    applyThickness();

    appBarUpdating_ = true;
    TrayService::AppBarMessage(ABM_QUERYPOS, &data);
    // QUERYPOS may move the proposed edge around another appbar. Keep the
    // requested thickness while honoring the shell-adjusted bottom edge.
    applyThickness();
    if (!TrayService::AppBarMessage(ABM_SETPOS, &data))
    {
        appBarUpdating_ = false;
        // A successful ABM_NEW without a valid ABM_SETPOS must not leave a
        // registered, non-positioned bar consuming the desktop work area.
        RemoveAppBarReservation();
        return false;
    }
    appBarUpdating_ = false;

    // Windows can adjust the rectangle again in ABM_SETPOS. This is the
    // actual approved AppBar slot, not the (potentially stale) work area.
    appBarMonitor_ = monitorRect;
    appBarBounds_ = data.rc;
    appBarHeight_ = thickness;
    appBarEdge_ = edge;
    return true;
}

bool DockWindow::GetAppBarReservationBounds(RECT& bounds) const
{
    if (!appBarRegistered_ || appBarHeight_ <= 0
        || appBarBounds_.right <= appBarBounds_.left
        || appBarBounds_.bottom <= appBarBounds_.top)
    {
        return false;
    }

    bounds = appBarBounds_;
    return true;
}

void DockWindow::RemoveAppBarReservation()
{
    if (!hwnd_ || !appBarRegistered_)
    {
        return;
    }

    APPBARDATA data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    appBarRegistered_ = false;
    appBarUpdating_ = true;
    TrayService::AppBarMessage(ABM_REMOVE, &data);
    appBarUpdating_ = false;
    wchar_t tempDir[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
    if (tempLen > 0 && tempLen < MAX_PATH)
    {
        DeleteFileW((std::wstring(tempDir) + L"LightDock.appbar.hwnd").c_str());
    }
    appBarHeight_ = 0;
    appBarEdge_ = DockEdge::Bottom;
    appBarMonitor_ = RECT{};
    appBarBounds_ = RECT{};
}

void DockWindow::UpdateHideIndicator(bool visible, int x, int y,
                                     int width, int height, BYTE opacity,
                                     COLORREF color)
{
    if (!visible || opacity == 0 || width <= 0 || height <= 0 || !hwnd_)
    {
        if (hideIndicator_)
        {
            ShowWindow(hideIndicator_, SW_HIDE);
        }
        return;
    }

    if (!hideIndicator_)
    {
        HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = PassiveWndProc;
        windowClass.hInstance = instance;
        windowClass.lpszClassName = kHideIndicatorClassName;
        RegisterClassExW(&windowClass);

        hideIndicator_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW
                | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
            kHideIndicatorClassName, L"LightDock hidden indicator",
            WS_POPUP, x, y, width, height, nullptr, nullptr, instance, nullptr);
        if (!hideIndicator_)
        {
            return;
        }
    }

    if (width != hideIndicatorWidth_ || height != hideIndicatorHeight_
        || !hideIndicatorDC_ || !hideIndicatorBitmap_ || !hideIndicatorPixels_)
    {
        if (hideIndicatorDC_)
        {
            if (hideIndicatorOldBitmap_)
            {
                SelectObject(hideIndicatorDC_, hideIndicatorOldBitmap_);
            }
            if (hideIndicatorBitmap_)
            {
                DeleteObject(hideIndicatorBitmap_);
                hideIndicatorBitmap_ = nullptr;
            }
        }

        if (!hideIndicatorDC_)
        {
            hideIndicatorDC_ = CreateCompatibleDC(nullptr);
        }
        if (!hideIndicatorDC_)
        {
            ShowWindow(hideIndicator_, SW_HIDE);
            return;
        }

        BITMAPINFO bitmapInfo{};
        bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmapInfo.bmiHeader.biWidth = width;
        bitmapInfo.bmiHeader.biHeight = -height;
        bitmapInfo.bmiHeader.biPlanes = 1;
        bitmapInfo.bmiHeader.biBitCount = 32;
        bitmapInfo.bmiHeader.biCompression = BI_RGB;
        hideIndicatorBitmap_ = CreateDIBSection(
            hideIndicatorDC_, &bitmapInfo, DIB_RGB_COLORS,
            &hideIndicatorPixels_, nullptr, 0);
        if (!hideIndicatorBitmap_ || !hideIndicatorPixels_)
        {
            ShowWindow(hideIndicator_, SW_HIDE);
            return;
        }
        hideIndicatorOldBitmap_ = SelectObject(hideIndicatorDC_,
                                               hideIndicatorBitmap_);
        hideIndicatorWidth_ = width;
        hideIndicatorHeight_ = height;
    }

    // Supersample the capsule edge to get smooth, per-pixel alpha at any DPI.
    constexpr int samplesPerAxis = 4;
    constexpr int sampleCount = samplesPerAxis * samplesPerAxis;
    const double radius = static_cast<double>((std::min)(width, height)) * 0.5;
    const double leftCenter = radius;
    const double rightCenter = static_cast<double>(width) - radius;
    const double topCenter = radius;
    const double bottomCenter = static_cast<double>(height) - radius;
    const BYTE red = GetRValue(color);
    const BYTE green = GetGValue(color);
    const BYTE blue = GetBValue(color);
    auto* pixels = static_cast<std::uint32_t*>(hideIndicatorPixels_);
    for (int py = 0; py < height; ++py)
    {
        for (int px = 0; px < width; ++px)
        {
            int covered = 0;
            for (int sy = 0; sy < samplesPerAxis; ++sy)
            {
                const double sampleY = py + (sy + 0.5) / samplesPerAxis;
                for (int sx = 0; sx < samplesPerAxis; ++sx)
                {
                    const double sampleX = px + (sx + 0.5) / samplesPerAxis;
                    const double centerX = (std::clamp)(
                        sampleX, leftCenter, rightCenter);
                    const double centerY = (std::clamp)(
                        sampleY, topCenter, bottomCenter);
                    const double dx = sampleX - centerX;
                    const double dy = sampleY - centerY;
                    if (dx * dx + dy * dy <= radius * radius)
                    {
                        ++covered;
                    }
                }
            }

            const BYTE alpha = static_cast<BYTE>(
                (static_cast<unsigned int>(opacity) * covered + sampleCount / 2)
                / sampleCount);
            const BYTE premulRed = static_cast<BYTE>(
                (static_cast<unsigned int>(red) * alpha + 127) / 255);
            const BYTE premulGreen = static_cast<BYTE>(
                (static_cast<unsigned int>(green) * alpha + 127) / 255);
            const BYTE premulBlue = static_cast<BYTE>(
                (static_cast<unsigned int>(blue) * alpha + 127) / 255);
            pixels[static_cast<size_t>(py) * width + px]
                = static_cast<std::uint32_t>(premulBlue)
                | (static_cast<std::uint32_t>(premulGreen) << 8)
                | (static_cast<std::uint32_t>(premulRed) << 16)
                | (static_cast<std::uint32_t>(alpha) << 24);
        }
    }

    // Push the premultiplied bitmap first, then atomically show and raise the
    // indicator to the topmost band so it never appears underneath a maximized
    // or newly-activated window.
    POINT destination{x, y};
    POINT source{0, 0};
    SIZE size{width, height};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    if (UpdateLayeredWindow(hideIndicator_, nullptr, &destination, &size,
                            hideIndicatorDC_, &source, 0, &blend, ULW_ALPHA))
    {
        SetWindowPos(hideIndicator_, HWND_TOPMOST, x, y, width, height,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }
    else
    {
        ShowWindow(hideIndicator_, SW_HIDE);
    }
}

void DockWindow::EnsureHideIndicatorTopmost(bool dockVisible)
{
    if (!hideIndicator_ || !IsWindow(hideIndicator_)
        || !IsWindowVisible(hideIndicator_))
    {
        return;
    }

    if (dockVisible && hwnd_ && IsWindow(hwnd_))
    {
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                     | SWP_NOOWNERZORDER);
        SetWindowPos(hideIndicator_, hwnd_, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                     | SWP_NOOWNERZORDER);
    }
    else
    {
        SetWindowPos(hideIndicator_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                     | SWP_NOOWNERZORDER);
    }
}

bool DockWindow::GetHideIndicatorBounds(RECT& bounds) const
{
    if (!hideIndicator_ || !IsWindow(hideIndicator_)
        || !IsWindowVisible(hideIndicator_))
    {
        return false;
    }
    return GetWindowRect(hideIndicator_, &bounds) != FALSE
        && bounds.right > bounds.left
        && bounds.bottom > bounds.top;
}

void GlassLayer::Reset()
{
    if (glass_)
    {
        DestroyWindow(glass_);
        glass_ = nullptr;
    }
    glassUnavailable_ = false;
}

void DockWindow::UpdateGlass(bool enabled, bool visible,
                             const D2D1_RECT_F& panel, float radius)
{
    D2D1_RECT_F clippedPanel = panel;
    if (hasClippedBounds_)
    {
        if (!visible || IsRectEmpty(&visibleBounds_))
        {
            backdrop_.Update(hwnd_, enabled, false, D2D1::RectF(), 0.0f);
            return;
        }
        const float ox = static_cast<float>(sourceOrigin_.x);
        const float oy = static_cast<float>(sourceOrigin_.y);
        const float visW = static_cast<float>(
            visibleBounds_.right - visibleBounds_.left);
        const float visH = static_cast<float>(
            visibleBounds_.bottom - visibleBounds_.top);
        clippedPanel.left = (std::max)(0.0f, panel.left - ox);
        clippedPanel.top = (std::max)(0.0f, panel.top - oy);
        clippedPanel.right = (std::min)(visW, panel.right - ox);
        clippedPanel.bottom = (std::min)(visH, panel.bottom - oy);
        if (clippedPanel.right <= clippedPanel.left
            || clippedPanel.bottom <= clippedPanel.top)
        {
            backdrop_.Update(hwnd_, enabled, false, D2D1::RectF(), 0.0f);
            return;
        }
    }
    backdrop_.Update(hwnd_, enabled, visible, clippedPanel, radius);
}

void GlassLayer::Update(HWND foreground, bool enabled, bool visible,
                        const D2D1_RECT_F& panel, float radius)
{
    if (!enabled)
    {
        glassVisible_ = false;
        Reset();
        return;
    }

    // Stay inside the antialiased Direct2D outline. A GDI window region
    // has only binary coverage and must never leak into the shadow.
    const RECT rect{static_cast<LONG>(std::ceil(panel.left)),
                    static_cast<LONG>(std::ceil(panel.top)),
                    static_cast<LONG>(std::floor(panel.right)),
                    static_cast<LONG>(std::floor(panel.bottom))};
    if (!visible || IsRectEmpty(&rect))
    {
        if (glassVisible_ && glass_) ShowWindow(glass_, SW_HIDE);
        glassVisible_ = false;
        return;
    }

    const int rounded = (std::max)(0L, std::lround(radius));
    if (glassVisible_ && rounded == glassRadius_ && EqualRect(&rect, &glassPanel_))
    {
        return;
    }

    const bool reshape = rounded != glassRadius_
        || rect.right - rect.left != glassPanel_.right - glassPanel_.left
        || rect.bottom - rect.top != glassPanel_.bottom - glassPanel_.top;
    glassVisible_ = true;
    glassPanel_ = rect;
    glassRadius_ = rounded;
    Sync(foreground, reshape);
}

void GlassLayer::Sync(HWND foreground, bool reshape)
{
    if (!glassVisible_ || glassUnavailable_ || !IsWindowVisible(foreground)) return;

    const int width = glassPanel_.right - glassPanel_.left;
    const int height = glassPanel_.bottom - glassPanel_.top;
    RECT bounds{};
    if (!GetWindowRect(foreground, &bounds)) return;
    const int x = bounds.left + glassPanel_.left;
    const int y = bounds.top + glassPanel_.top;
    auto fallback = [this]()
    {
        Reset();
        glassUnavailable_ = true; // Retry on settings / composition changes.
    };

    if (!glass_)
    {
        if (!SystemAllowsGlass()) return fallback();

        WNDCLASSW wc{};
        wc.lpfnWndProc = PassiveWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"LightDock_Glass";
        RegisterClassW(&wc);
        // An owned popup would be forced ABOVE the icons. This passive
        // surface has no backing bitmap and sits directly below the foreground.
        glass_ = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW
                | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"", WS_POPUP, x, y, width, height,
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!glass_ || !EnableGlass(glass_)) return fallback();
        reshape = true;
    }

    if (reshape)
    {
        HRGN region = glassRadius_ > 0
            ? CreateRoundRectRgn(0, 0, width + 1, height + 1,
                                 glassRadius_ * 2, glassRadius_ * 2)
            : CreateRectRgn(0, 0, width, height);
        if (!region || !SetWindowRgn(glass_, region, FALSE))
        {
            if (region) DeleteObject(region); // Ownership transfers on success.
            return fallback();
        }
    }

    if (!SetWindowPos(glass_, foreground, x, y, width, height,
                      SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW
                          | (reshape ? 0 : SWP_NOSIZE)))
    {
        fallback();
    }
}

void DockWindow::EnableLayeredFallback()
{
    if (!hwnd_ || !directCompositionMode_)
    {
        return;
    }
    directCompositionMode_ = false;
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    exStyle &= ~WS_EX_NOREDIRECTIONBITMAP;
    exStyle |= WS_EX_LAYERED;
    if (clickThrough_)
    {
        exStyle |= WS_EX_TRANSPARENT;
    }
    else
    {
        exStyle &= ~WS_EX_TRANSPARENT;
    }
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, exStyle);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void DockWindow::SetClickThrough(bool clickThrough)
{
    if (!hwnd_ || clickThrough_ == clickThrough)
    {
        return;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (clickThrough)
    {
        if (directCompositionMode_)
        {
            // win32k requires WS_EX_LAYERED | WS_EX_TRANSPARENT to pass mouse
            // hit-testing across process boundaries while DirectComposition
            // continues driving visual output unaffected.
            exStyle |= (WS_EX_LAYERED | WS_EX_TRANSPARENT);
        }
        else
        {
            exStyle |= WS_EX_TRANSPARENT;
        }
        trackingMouseLeave_ = false;
    }
    else
    {
        if (directCompositionMode_)
        {
            exStyle &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
        }
        else
        {
            exStyle &= ~WS_EX_TRANSPARENT;
        }
    }
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, exStyle);
    clickThrough_ = clickThrough;
}

void DockWindow::ArmMouseLeaveTracking()
{
    if (!hwnd_ || clickThrough_ || trackingMouseLeave_)
    {
        return;
    }
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = hwnd_;
    if (TrackMouseEvent(&tme))
    {
        trackingMouseLeave_ = true;
    }
}

void DockWindow::SetImeRawInputMonitoring(bool enabled)
{
    if (!hwnd_ || imeRawInputRegistered_ == enabled)
    {
        return;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage = 0x06;     // Keyboard
    if (enabled)
    {
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = hwnd_;
        if (RegisterRawInputDevices(&rid, 1, sizeof(rid)))
        {
            imeRawInputRegistered_ = true;
        }
    }
    else
    {
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
        imeRawInputRegistered_ = false;
    }
}

LRESULT CALLBACK DockWindow::SensorWndProc(HWND hwnd, UINT message,
                                           WPARAM wParam, LPARAM lParam)
{
    DockWindow* self = nullptr;
    if (message == WM_NCCREATE)
    {
        const auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(cs ? cs->lpCreateParams : nullptr);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    self = reinterpret_cast<DockWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->HandleSensorMessage(hwnd, message, wParam, lParam);
}

LRESULT DockWindow::HandleSensorMessage(HWND sensor, UINT message,
                                        WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    {
        if (sensor == hitGate_)
        {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(sensor, &pt);
            const RECT bounds = GetBounds();
            const float x = static_cast<float>(pt.x - bounds.left);
            const float y = static_cast<float>(pt.y - bounds.top);

            if (hitGateVisible_)
            {
                ShowWindow(hitGate_, SW_HIDE);
                hitGateVisible_ = false;
                hitGateTrackingLeave_ = false;
            }
            SetClickThrough(false);
            // Only arm TrackMouseEvent on hwnd_ if win32k already maps the
            // cursor to hwnd_; otherwise TrackMouseEvent fires an immediate
            // spurious WM_MOUSELEAVE while the cursor is still over the dock.
            if (WindowFromPoint(pt) == hwnd_)
            {
                ArmMouseLeaveTracking();
            }

            if (host_)
            {
                if (message == WM_MOUSEMOVE)
                {
                    host_->OnMouseMove(x, y);
                }
                else
                {
                    const bool down = (message == WM_LBUTTONDOWN);
                    const int button = (message == WM_RBUTTONUP)
                        ? 1 : ((message == WM_MBUTTONUP) ? 2 : 0);
                    host_->OnMouseMove(x, y);
                    host_->OnMouseButton(button, down, x, y);
                }
            }
            return 0;
        }

        if (sensor == edgeSensor_)
        {
            if (!edgeSensorTrackingLeave_)
            {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, sensor, 0};
                if (TrackMouseEvent(&tme))
                {
                    edgeSensorTrackingLeave_ = true;
                }
            }
            if (host_)
            {
                host_->OnEdgeSensorMouse(true);
            }
            return 0;
        }

        if (sensor == cornerSensor_)
        {
            if (!cornerSensorTrackingLeave_)
            {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, sensor, 0};
                if (TrackMouseEvent(&tme))
                {
                    cornerSensorTrackingLeave_ = true;
                }
            }
            if (host_)
            {
                host_->OnCornerSensorMouse(true);
            }
            return 0;
        }
        break;
    }

    case WM_MOUSELEAVE:
        if (sensor == hitGate_)
        {
            hitGateTrackingLeave_ = false;
        }
        else if (sensor == edgeSensor_)
        {
            edgeSensorTrackingLeave_ = false;
            if (host_) host_->OnEdgeSensorMouse(false);
        }
        else if (sensor == cornerSensor_)
        {
            cornerSensorTrackingLeave_ = false;
            if (host_) host_->OnCornerSensorMouse(false);
        }
        return 0;
    }
    return DefWindowProcW(sensor, message, wParam, lParam);
}

void DockWindow::UpdateInputSensors(bool enableHitGate,
                                    const RECT& hitGateRect,
                                    int hitGateCornerRadius,
                                    bool enableEdgeSensor,
                                    const RECT& edgeSensorRect,
                                    bool enableCornerSensor,
                                    const RECT& cornerSensorRect)
{
    if (!hwnd_)
    {
        return;
    }

    static bool classRegistered = false;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!classRegistered)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &DockWindow::SensorWndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSensorClassName;
        RegisterClassExW(&wc);
        classRegistered = true;
    }

    auto ensureSensor = [&](HWND& sensor, bool registerDrop) -> bool
    {
        if (sensor && IsWindow(sensor))
        {
            return true;
        }
        sensor = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kSensorClassName, L"", WS_POPUP,
            0, 0, 1, 1, nullptr, nullptr, instance, this);
        if (!sensor)
        {
            return false;
        }
        // Alpha = 1/255 (~0.39%): completely invisible visually while allowing
        // win32k to deliver instant zero-polling WM_MOUSEMOVE / OLE DragEnter.
        SetLayeredWindowAttributes(sensor, 0, 1, LWA_ALPHA);
        if (registerDrop)
        {
            RegisterDragDrop(sensor, this);
        }
        return true;
    };

    auto syncSensor = [&](HWND& sensor, bool& vis, bool& tracking,
                          RECT& cachedRect, bool enabled, const RECT& desired,
                          bool registerDrop, int radius, int* cachedRadius)
    {
        const int w = desired.right - desired.left;
        const int h = desired.bottom - desired.top;
        if (!enabled || w <= 0 || h <= 0)
        {
            if (vis && sensor && IsWindow(sensor))
            {
                ShowWindow(sensor, SW_HIDE);
            }
            vis = false;
            tracking = false;
            return;
        }

        if (!ensureSensor(sensor, registerDrop))
        {
            return;
        }

        const bool sizeChanged = (w != (cachedRect.right - cachedRect.left))
            || (h != (cachedRect.bottom - cachedRect.top));
        const bool posChanged = (desired.left != cachedRect.left)
            || (desired.top != cachedRect.top);
        const bool radiusChanged = cachedRadius && (*cachedRadius != radius);

        if (cachedRadius && (sizeChanged || radiusChanged || !vis))
        {
            *cachedRadius = radius;
            HRGN rgn = radius > 0
                ? CreateRoundRectRgn(0, 0, w + 1, h + 1, radius * 2, radius * 2)
                : CreateRectRgn(0, 0, w, h);
            if (rgn && !SetWindowRgn(sensor, rgn, FALSE))
            {
                DeleteObject(rgn);
            }
        }

        if (!vis || sizeChanged || posChanged)
        {
            cachedRect = desired;
            SetWindowPos(sensor, HWND_TOPMOST,
                         desired.left, desired.top, w, h,
                         SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
            vis = true;
        }
    };

    syncSensor(hitGate_, hitGateVisible_, hitGateTrackingLeave_,
               hitGateRect_, enableHitGate, hitGateRect,
               true, (std::max)(0, hitGateCornerRadius), &hitGateRadius_);
    syncSensor(edgeSensor_, edgeSensorVisible_, edgeSensorTrackingLeave_,
               edgeSensorRect_, enableEdgeSensor, edgeSensorRect,
               true, 0, nullptr);
    syncSensor(cornerSensor_, cornerSensorVisible_, cornerSensorTrackingLeave_,
               cornerSensorRect_, enableCornerSensor, cornerSensorRect,
               false, 0, nullptr);
}

void DockWindow::SetBounds(int x, int y, int width, int height,
                           const RECT* clipRect)
{
    if (!hwnd_)
    {
        return;
    }

    logicalBounds_ = RECT{x, y, x + width, y + height};

    if (clipRect && !IsRectEmpty(clipRect))
    {
        hasClippedBounds_ = true;
        RECT clipped{};
        if (!IntersectRect(&clipped, &logicalBounds_, clipRect)
            || IsRectEmpty(&clipped))
        {
            visibleBounds_ = RECT{};
            sourceOrigin_ = POINT{0, 0};
            ShowWindow(hwnd_, SW_HIDE);
            backdrop_.Update(hwnd_, true, false, D2D1::RectF(), 0.0f);
            return;
        }

        visibleBounds_ = clipped;
        sourceOrigin_ = POINT{clipped.left - x, clipped.top - y};
        SetWindowPos(hwnd_, HWND_TOPMOST,
                     clipped.left, clipped.top,
                     clipped.right - clipped.left,
                     clipped.bottom - clipped.top,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        return;
    }

    hasClippedBounds_ = false;
    visibleBounds_ = logicalBounds_;
    sourceOrigin_ = POINT{0, 0};

    // HWND_TOPMOST was previously paired with SWP_NOZORDER, which makes the
    // HWND_TOPMOST argument a no-op. That allowed Explorer's auto-hidden
    // taskbar to raise itself above LightDock after the dock revealed.
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, width, height,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
}

void DockWindow::EnsureTopmost()
{
    if (!hwnd_)
    {
        return;
    }

    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                 | SWP_NOOWNERZORDER);
    if (hideIndicator_ && IsWindow(hideIndicator_)
        && IsWindowVisible(hideIndicator_))
    {
        SetWindowPos(hideIndicator_, hwnd_, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE
                     | SWP_NOOWNERZORDER);
    }
}

RECT DockWindow::GetBounds() const
{
    if (hasClippedBounds_)
    {
        return logicalBounds_;
    }

    RECT bounds{};
    if (hwnd_)
    {
        GetWindowRect(hwnd_, &bounds);
    }

    return bounds;
}

bool DockWindow::Present(HDC surfaceDC, int width, int height)
{
    if (!hwnd_ || !surfaceDC)
    {
        return false;
    }

    POINT origin{0, 0};
    SIZE size{width, height};
    POINT* dstPosPtr = nullptr;
    POINT dstPos{0, 0};
    if (hasClippedBounds_)
    {
        if (IsRectEmpty(&visibleBounds_))
        {
            return false;
        }
        origin = sourceOrigin_;
        dstPos = POINT{visibleBounds_.left, visibleBounds_.top};
        dstPosPtr = &dstPos;
        size = SIZE{visibleBounds_.right - visibleBounds_.left,
                    visibleBounds_.bottom - visibleBounds_.top};
    }

    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    return UpdateLayeredWindow(
               hwnd_,
               nullptr,
               dstPosPtr,
               &size,
               surfaceDC,
               &origin,
               0,
               &blend,
               ULW_ALPHA) != FALSE;
}

bool DockWindow::AddTrayIcon(HICON icon, const wchar_t* tip)
{
    if (!hwnd_ || !icon)
    {
        return false;
    }

    if (trayAdded_)
    {
        RemoveTrayIcon();
    }

    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = 1;
    data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    data.uCallbackMessage = kTrayCallback;
    data.hIcon = icon;

    if (tip)
    {
        wcsncpy(data.szTip, tip, ARRAYSIZE(data.szTip) - 1);
    }

    trayAdded_ = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    trayIcon_ = trayAdded_ ? icon : nullptr;

    if (!trayAdded_)
    {
        DestroyIcon(icon);
    }

    return trayAdded_;
}

void DockWindow::RemoveTrayIcon()
{
    if (!trayAdded_ || !hwnd_)
    {
        return;
    }

    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd_;
    data.uID = 1;

    Shell_NotifyIconW(NIM_DELETE, &data);
    trayAdded_ = false;

    if (trayIcon_)
    {
        DestroyIcon(trayIcon_);
        trayIcon_ = nullptr;
    }
}

LRESULT CALLBACK DockWindow::WndProc(HWND hwnd, UINT message,
                                     WPARAM wParam, LPARAM lParam)
{
    DockWindow* self = nullptr;

    if (message == WM_NCCREATE)
    {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<DockWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    else
    {
        self = reinterpret_cast<DockWindow*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (!self)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    return self->HandleMessage(message, wParam, lParam);
}

LRESULT DockWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (shellHookMessage_ != 0 && message == shellHookMessage_)
    {
        HWND target = reinterpret_cast<HWND>(lParam);
        if (host_)
        {
            if (wParam == kShellFlash)
            {
                host_->OnWindowFlashed(target);
            }
            else if (wParam == kShellWindowActivated
                     || wParam == kShellRudeAppActivated)
            {
                host_->OnWindowActivated(target);
            }
            else if (wParam == kShellWindowCreated)
            {
                host_->OnShellWindowCreated(target);
            }
            else if (wParam == kShellWindowDestroyed)
            {
                host_->OnShellWindowDestroyed(target);
            }
            else if (wParam == kShellRedraw)
            {
                host_->OnShellWindowRedraw(target);
            }
        }
        return 0;
    }

    if (taskbarCreatedMessage_ != 0 && message == taskbarCreatedMessage_)
    {
        shellHookRegistered_ = RegisterShellHookWindow(hwnd_) != FALSE;
        WatchTrash();
        if (host_) host_->OnTrashChanged();
        return 0;
    }

    switch (message)
    {
    case GenieEffect::kPrepareSnapshot:
        if (host_ && host_->OnPrepareMinimize(reinterpret_cast<HWND>(wParam))
            && !SetTimer(hwnd_, kSnapshotExpiry, 32, nullptr))
        {
            GenieEffect::DiscardPendingSnapshot();
        }
        return 0;

    case kGenieMinimizeRequest:
        if (host_) host_->OnGenieMinimizeRequested(reinterpret_cast<HWND>(wParam));
        return 0;

    case kSearchHotkeyRequest:
    case WM_HOTKEY:
        if (host_) host_->OnSearchHotkey();
        return 0;

    case kAsyncWorkReady:
        return 0;

    case kDirectoryChanged:
        if (host_) host_->OnDirectoryWatchTriggered();
        return 0;

    case kProcessExited:
        if (host_) host_->OnWatchedProcessExited();
        return 0;

    case WM_INPUTLANGCHANGE:
        if (host_) host_->OnInputLanguageChanged();
        break;

    case WM_INPUT:
    {
        if (host_ && imeRawInputRegistered_)
        {
            BYTE rawBuf[64]{};
            UINT rawSize = sizeof(rawBuf);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam),
                                RID_INPUT, rawBuf, &rawSize,
                                sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1))
            {
                const auto* raw = reinterpret_cast<const RAWINPUT*>(rawBuf);
                if (raw->header.dwType == RIM_TYPEKEYBOARD)
                {
                    const USHORT vk = raw->data.keyboard.VKey;
                    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT
                        || vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL
                        || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU
                        || vk == VK_LWIN || vk == VK_RWIN
                        || vk == VK_CAPITAL || vk == VK_SPACE
                        || vk == VK_KANJI || vk == VK_CONVERT
                        || vk == VK_NONCONVERT || vk == VK_MODECHANGE)
                    {
                        const bool ctrlHeld = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                        const bool altHeld = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                        const bool winHeld = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
                            || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                        if (vk != VK_SPACE || ctrlHeld || altHeld || winHeld)
                        {
                            const bool profileHint = winHeld || altHeld
                                || (vk == VK_SPACE && (ctrlHeld || winHeld))
                                || ((vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)
                                    && (ctrlHeld || altHeld));
                            host_->OnImeModifierKey(profileHint);
                        }
                    }
                }
            }
        }
        return DefWindowProcW(hwnd_, message, wParam, lParam);
    }

    case kTrashChanged:
    {
        if (wParam == 0 && lParam == 0)
        {
            if (host_) host_->OnTrashChanged();
            return 0;
        }
        PIDLIST_ABSOLUTE* items = nullptr;
        LONG events = 0;
        HANDLE lock = SHChangeNotification_Lock(
            reinterpret_cast<HANDLE>(wParam), static_cast<DWORD>(lParam), &items, &events);
        if (lock)
        {
            SHChangeNotification_Unlock(lock);
            if (host_) host_->OnTrashChanged();
        }
        return 0;
    }
    case WM_NCCREATE:
        return TRUE;

    case WM_NCHITTEST:
    {
        POINT screen{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};

        const RECT bounds = GetBounds();

        const float x = static_cast<float>(screen.x - bounds.left);
        const float y = static_cast<float>(screen.y - bounds.top);

        // During an active Explorer drag onto the dock, keep the whole canvas
        // as a drop target so DragOver continues across transparent margins
        // while reordering or hovering. Do not hijack ordinary left-button
        // drags in other windows sitting in the transparent headroom above.
        if (host_ && host_->IsExternalDragActive())
        {
            return HTCLIENT;
        }

        // Everything that is not the dock (or a live icon) falls through to
        // whatever is underneath.
        return (host_ && host_->HitTest(x, y)) ? HTCLIENT : HTTRANSPARENT;
    }

    case kAppBarCallback:
        if (lParam == ABN_POSCHANGED && appBarRegistered_
            && host_ && !appBarUpdating_)
        {
            host_->OnAppBarChanged();
        }
        return 0;

    case WM_MOUSEMOVE:
    {
        ArmMouseLeaveTracking();
        const float x = static_cast<float>(
            GET_X_LPARAM(lParam) + (hasClippedBounds_ ? sourceOrigin_.x : 0));
        const float y = static_cast<float>(
            GET_Y_LPARAM(lParam) + (hasClippedBounds_ ? sourceOrigin_.y : 0));

        if (host_)
        {
            host_->OnMouseMove(x, y);
        }

        return 0;
    }

    case WM_MOUSELEAVE:
        trackingMouseLeave_ = false;
        if (host_)
        {
            host_->OnMouseLeave();
        }
        return 0;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    {
        const float x = static_cast<float>(
            GET_X_LPARAM(lParam) + (hasClippedBounds_ ? sourceOrigin_.x : 0));
        const float y = static_cast<float>(
            GET_Y_LPARAM(lParam) + (hasClippedBounds_ ? sourceOrigin_.y : 0));

        if (host_)
        {
            const bool down = (message == WM_LBUTTONDOWN);
            const int button = (message == WM_RBUTTONUP)
                ? 1 : ((message == WM_MBUTTONUP) ? 2 : 0);

            host_->OnMouseButton(button, down, x, y);
        }

        return 0;
    }

    case WM_MOUSEACTIVATE:
        // Never steal focus from the application the user is working in.
        return MA_NOACTIVATE;

    case WM_CAPTURECHANGED:
        if (host_ && reinterpret_cast<HWND>(lParam) != hwnd_)
        {
            host_->OnCaptureLost();
        }
        return 0;

    case WM_COMMAND:
        if (host_)
        {
            host_->OnCommand(LOWORD(wParam));
        }

        return 0;

    case kTrayCallback:
        if (host_)
        {
            host_->OnTrayNotify(lParam);
        }

        return 0;

    case WM_DROPFILES:
        if (host_)
        {
            host_->OnDropFiles(reinterpret_cast<HDROP>(wParam));
        }

        return 0;

    case WM_TIMER:
        if (wParam == kSnapshotExpiry)
        {
            if (!GenieEffect::CheckPendingMinimize())
                KillTimer(hwnd_, kSnapshotExpiry);
            return 0;
        }
        if (host_ && wParam == 0x4C444B31u)
        {
            host_->OnAnimationTimer();
            return 0;
        }

        break;

    case WM_WINDOWPOSCHANGED:
    {
        const auto* pos = reinterpret_cast<const WINDOWPOS*>(lParam);
        if (pos->flags & SWP_HIDEWINDOW)
        {
            backdrop_.Reset();
        }
        else if ((pos->flags & SWP_SHOWWINDOW)
                 || !(pos->flags & SWP_NOMOVE) || !(pos->flags & SWP_NOZORDER))
        {
            backdrop_.Sync(hwnd_, false);
        }
        break;
    }

    case WM_SETTINGCHANGE:
        if (wParam == SPI_SETWORKAREA)
        {
            // Explorer broadcasts our own ABM_SETPOS asynchronously too.
            // A full display resync here would remove and re-add the bar
            // indefinitely. ABN_POSCHANGED and the fixed-mode check handle
            // actual changes to the available work area.
            return 0;
        }
        if (host_)
        {
            host_->OnInputLanguageChanged();
        }
        [[fallthrough]];
    case WM_DWMCOMPOSITIONCHANGED:
    case WM_THEMECHANGED:
        backdrop_.Reset();
        backdrop_.Sync(hwnd_, true);
        break;

    case WM_DISPLAYCHANGE:
        if (host_)
        {
            host_->OnDisplayConfigurationChanged();
        }
        return 0;

    case WM_WTSSESSION_CHANGE:
        // RDP can replace the virtual monitor even when its pixel dimensions
        // happen to match the local display. Also repair AppBar registration.
        if (host_ && (wParam == WTS_REMOTE_CONNECT
                      || wParam == WTS_REMOTE_DISCONNECT
                      || wParam == WTS_CONSOLE_CONNECT
                      || wParam == WTS_CONSOLE_DISCONNECT
                      || wParam == WTS_SESSION_UNLOCK))
        {
            host_->OnDisplayConfigurationChanged();
        }
        return 0;

    case WM_POWERBROADCAST:
        if (host_ && (wParam == PBT_APMRESUMEAUTOMATIC
                      || wParam == PBT_APMRESUMESUSPEND))
        {
            host_->OnDisplayConfigurationChanged();
        }
        return TRUE;

    case WM_DPICHANGED:
    {
        const int dpi = static_cast<int>(HIWORD(wParam));
        dpi_ = dpi;

        if (host_)
        {
            host_->OnDpiChanged(dpi);
        }

        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
    {
        // Painting is fully driven by UpdateLayeredWindow.
        PAINTSTRUCT paint{};
        BeginPaint(hwnd_, &paint);
        EndPaint(hwnd_, &paint);
        return 0;
    }

    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;

    case WM_CLOSE:
        if (host_)
        {
            host_->OnCloseRequested();
        }
        else
        {
            DestroyWindow(hwnd_);
        }
        return 0;

    case WM_ENDSESSION:
        if (wParam != FALSE)
        {
            RemoveAppBarReservation();
            if (host_)
            {
                host_->OnDestroy();
            }
        }
        return 0;

    case WM_DESTROY:
        backdrop_.Reset();
        if (trashRegistration_)
        {
            SHChangeNotifyDeregister(trashRegistration_);
            trashRegistration_ = 0;
        }
        // Keep the shell's work area correct even if someone destroys this
        // HWND without going through DockWindow::Destroy first.
        if (shellHookRegistered_ && hwnd_)
        {
            DeregisterShellHookWindow(hwnd_);
            shellHookRegistered_ = false;
        }
        RemoveAppBarReservation();
        if (host_)
        {
            host_->OnDestroy();
        }

        return 0;
    }

    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

HRESULT STDMETHODCALLTYPE DockWindow::QueryInterface(REFIID iid, void** object)
{
    if (!object)
    {
        return E_POINTER;
    }

    *object = nullptr;
    if (iid == IID_IUnknown || iid == IID_IDropTarget)
    {
        *object = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE DockWindow::AddRef()
{
    return static_cast<ULONG>(InterlockedIncrement(
        reinterpret_cast<LONG*>(&refCount_)));
}

ULONG STDMETHODCALLTYPE DockWindow::Release()
{
    return static_cast<ULONG>(InterlockedDecrement(
        reinterpret_cast<LONG*>(&refCount_)));
}

void DockWindow::DropPoint(POINTL point, float& x, float& y) const
{
    const RECT bounds = GetBounds();
    x = static_cast<float>(point.x - bounds.left);
    y = static_cast<float>(point.y - bounds.top);
}

std::vector<std::wstring> DockWindow::DropPaths(IDataObject* data) const
{
    std::vector<std::wstring> paths;
    if (!data)
    {
        return paths;
    }

    FORMATETC format{};
    format.cfFormat = CF_HDROP;
    format.dwAspect = DVASPECT_CONTENT;
    format.lindex = -1;
    format.tymed = TYMED_HGLOBAL;

    STGMEDIUM medium{};
    if (FAILED(data->GetData(&format, &medium)))
    {
        return paths;
    }

    const HDROP drop = static_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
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
        paths.push_back(std::move(path));
    }

    ReleaseStgMedium(&medium);
    return paths;
}

HRESULT STDMETHODCALLTYPE DockWindow::DragEnter(IDataObject* data,
                                                  DWORD,
                                                  POINTL point,
                                                  DWORD* effect)
{
    const std::vector<std::wstring> paths = DropPaths(data);
    float x = 0.0f;
    float y = 0.0f;
    DropPoint(point, x, y);

    if (effect)
    {
        *effect = paths.empty() ? DROPEFFECT_NONE : DROPEFFECT_COPY;
    }

    if (!paths.empty() && host_)
    {
        host_->OnExternalDragEnter(paths, x, y);
    }

    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockWindow::DragOver(DWORD,
                                                POINTL point,
                                                DWORD* effect)
{
    if (effect)
    {
        *effect = DROPEFFECT_COPY;
    }

    float x = 0.0f;
    float y = 0.0f;
    DropPoint(point, x, y);
    if (host_)
    {
        host_->OnExternalDragMove(x, y);
    }

    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockWindow::DragLeave()
{
    if (host_)
    {
        host_->OnExternalDragLeave();
    }

    return S_OK;
}

HRESULT STDMETHODCALLTYPE DockWindow::Drop(IDataObject* data,
                                            DWORD,
                                            POINTL point,
                                            DWORD* effect)
{
    const std::vector<std::wstring> paths = DropPaths(data);
    float x = 0.0f;
    float y = 0.0f;
    DropPoint(point, x, y);

    if (effect)
    {
        *effect = paths.empty() ? DROPEFFECT_NONE : DROPEFFECT_COPY;
    }

    if (host_ && !paths.empty())
    {
        // The paths were captured on DragEnter; the app keeps that list for
        // the final insertion, while this call supplies the exact release
        // position.
        host_->OnExternalDrop(x, y);
    }
    else if (host_)
    {
        host_->OnExternalDragLeave();
    }

    return S_OK;
}

} // namespace ld
