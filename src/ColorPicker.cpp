#include "ColorPicker.h"

#include "Utils.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ld::ui
{

namespace
{

constexpr wchar_t kPickerClass[] = L"LightDock_ColorPicker";
constexpr wchar_t kLoupeClass[] = L"LightDock_ColorLoupe";
constexpr int kHexEditId = 201;

// DIP layout constants.
constexpr float kWinW = 304.0f;
constexpr float kWinH = 278.0f;
constexpr float kPad = 14.0f;
constexpr float kHeaderH = 38.0f;
constexpr float kSvW = 240.0f;
constexpr float kSvH = 166.0f;
constexpr float kHueGap = 14.0f;
constexpr float kHueW = 22.0f;

constexpr float kSvLeft = kPad;
constexpr float kSvTop = kHeaderH + 4.0f;
constexpr float kHueLeft = kSvLeft + kSvW + kHueGap;
constexpr float kHueTop = kSvTop;

constexpr float kDropperSize = 26.0f;
constexpr float kDropperLeft = kWinW - kPad - kDropperSize;
constexpr float kDropperTop = (kHeaderH - kDropperSize) * 0.5f + 2.0f;

constexpr float kBottomTop = kSvTop + kSvH + 14.0f;
constexpr float kBottomH = 28.0f;

void RgbToHsv(COLORREF c, float& h, float& s, float& v)
{
    const float r = GetRValue(c) / 255.0f;
    const float g = GetGValue(c) / 255.0f;
    const float b = GetBValue(c) / 255.0f;
    const float mx = (std::max)({r, g, b});
    const float mn = (std::min)({r, g, b});
    const float d = mx - mn;

    v = mx;
    s = (mx > 1e-6f) ? (d / mx) : 0.0f;
    if (d <= 1e-6f)
    {
        return; // Keep existing hue when achromatic.
    }
    if (mx == r)
    {
        h = 60.0f * std::fmod(((g - b) / d), 6.0f);
    }
    else if (mx == g)
    {
        h = 60.0f * (((b - r) / d) + 2.0f);
    }
    else
    {
        h = 60.0f * (((r - g) / d) + 4.0f);
    }
    if (h < 0.0f)
    {
        h += 360.0f;
    }
}

COLORREF HsvToRgb(float h, float s, float v)
{
    h = std::fmod(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    s = ClampF(s, 0.0f, 1.0f);
    v = ClampF(v, 0.0f, 1.0f);

    const float c = v * s;
    const float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    const float m = v - c;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (h < 60.0f)       { r = c; g = x; b = 0.0f; }
    else if (h < 120.0f) { r = x; g = c; b = 0.0f; }
    else if (h < 180.0f) { r = 0.0f; g = c; b = x; }
    else if (h < 240.0f) { r = 0.0f; g = x; b = c; }
    else if (h < 300.0f) { r = x; g = 0.0f; b = c; }
    else                 { r = c; g = 0.0f; b = x; }

    return RGB(
        static_cast<BYTE>(std::lround((r + m) * 255.0f)),
        static_cast<BYTE>(std::lround((g + m) * 255.0f)),
        static_cast<BYTE>(std::lround((b + m) * 255.0f)));
}

D2D1_COLOR_F ToD2D(COLORREF c, float a = 1.0f)
{
    return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f,
                        GetBValue(c) / 255.0f, a);
}

std::wstring FormatHex(COLORREF c)
{
    wchar_t buf[16]{};
    std::swprintf(buf, ARRAYSIZE(buf), L"#%02X%02X%02X",
                  GetRValue(c), GetGValue(c), GetBValue(c));
    return buf;
}

bool TryParseHex(const std::wstring& text, COLORREF& out)
{
    std::wstring s;
    for (wchar_t ch : text)
    {
        if ((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f')
            || (ch >= L'A' && ch <= L'F'))
        {
            s.push_back(ch);
        }
    }
    if (s.size() != 6)
    {
        return false;
    }
    unsigned int rgb = 0;
    if (std::swscanf(s.c_str(), L"%x", &rgb) != 1)
    {
        return false;
    }
    out = RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
    return true;
}

int DpiForWindowSafe(HWND hwnd)
{
    using Fn = UINT(WINAPI*)(HWND);
    static auto fn = reinterpret_cast<Fn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (fn && hwnd)
    {
        const UINT d = fn(hwnd);
        if (d > 0) return static_cast<int>(d);
    }
    HDC dc = GetDC(nullptr);
    const int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return d > 0 ? d : 96;
}

class ColorPickerSession
{
public:
    ColorPickerSession(HWND owner, COLORREF initial, POINT anchor,
                       std::function<void(COLORREF)> onPreview)
        : owner_(owner),
          initial_(initial),
          current_(initial),
          anchor_(anchor),
          onPreview_(std::move(onPreview))
    {
        RgbToHsv(initial, hue_, sat_, val_);
    }

    ~ColorPickerSession()
    {
        DestroyLoupe();
        if (editFont_) DeleteObject(editFont_);
        if (editBrush_) DeleteObject(editBrush_);
        if (hwnd_) DestroyWindow(hwnd_);
    }

    bool Run(COLORREF& outColor)
    {
        RegisterClasses();
        if (!CreateD2D() || !CreatePickerWindow())
        {
            return false;
        }

        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        SetForegroundWindow(hwnd_);

        MSG msg{};
        while (!done_ && GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE)
            {
                if (eyedropper_)
                {
                    CancelEyedropper();
                    continue;
                }
                Finish(false);
                break;
            }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN)
            {
                if (!eyedropper_)
                {
                    Finish(true);
                    break;
                }
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        outColor = accepted_ ? current_ : initial_;
        return accepted_;
    }

private:
    enum class DragMode { None, Sv, Hue };

    static void RegisterClasses()
    {
        static bool registered = false;
        if (registered) return;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PickerProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPickerClass;
        RegisterClassExW(&wc);

        WNDCLASSEXW lc{};
        lc.cbSize = sizeof(lc);
        lc.lpfnWndProc = LoupeProc;
        lc.hInstance = GetModuleHandleW(nullptr);
        lc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        lc.lpszClassName = kLoupeClass;
        RegisterClassExW(&lc);

        registered = true;
    }

    bool CreateD2D()
    {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                     d2d_.AddressOf())))
        {
            return false;
        }
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwrite_.AddressOf()))))
        {
            return false;
        }
        dwrite_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            12.0f, L"", titleFormat_.AddressOf());
        if (titleFormat_)
        {
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            titleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        dwrite_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            12.0f, L"", btnFormat_.AddressOf());
        if (btnFormat_)
        {
            btnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            btnFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        return true;
    }

    bool CreatePickerWindow()
    {
        const HMONITOR mon = MonitorFromPoint(anchor_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);
        const RECT work = mi.rcWork;

        scale_ = static_cast<float>(DpiForWindowSafe(owner_)) / 96.0f;
        const int w = static_cast<int>(std::lround(kWinW * scale_));
        const int h = static_cast<int>(std::lround(kWinH * scale_));
        int x = std::clamp(static_cast<int>(anchor_.x - w / 2),
                           static_cast<int>(work.left + 8),
                           static_cast<int>(work.right - w - 8));
        int y = static_cast<int>(anchor_.y);
        if (y + h > work.bottom - 8)
        {
            y = static_cast<int>(anchor_.y) - h - static_cast<int>(std::lround(34.0f * scale_));
        }
        y = std::clamp(y, static_cast<int>(work.top + 8),
                       static_cast<int>(work.bottom - h - 8));

        hwnd_ = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            kPickerClass, L"COLOR PICKER",
            WS_POPUP | WS_CLIPCHILDREN,
            x, y, w, h, owner_, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd_)
        {
            return false;
        }

        // Windows 11 rounded corners + dark border frame.
        constexpr DWORD kCornerPref = 33; // DWMWA_WINDOW_CORNER_PREFERENCE
        const DWORD roundPref = 2;        // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, kCornerPref, &roundPref, sizeof(roundPref));

        // Create target render context.
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_IGNORE),
            96.0f * scale_, 96.0f * scale_);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hprops =
            D2D1::HwndRenderTargetProperties(
                hwnd_, D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)));
        if (FAILED(d2d_->CreateHwndRenderTarget(props, hprops, rt_.AddressOf())))
        {
            return false;
        }
        rt_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), brush_.AddressOf());

        RebuildHueBitmap();
        RebuildSvBitmap();

        // Hex edit box on the bottom row.
        editBrush_ = CreateSolidBrush(RGB(0x2B, 0x2D, 0x33));
        editFont_ = CreateFontW(
            -static_cast<int>(std::lround(12.5f * scale_)), 0, 0, 0,
            FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            FIXED_PITCH | FF_MODERN, L"Consolas");

        const int ex = Px(kPad + 38.0f);
        const int ey = Px(kBottomTop + 4.0f);
        const int ew = Px(84.0f);
        const int eh = Px(kBottomH - 8.0f);
        hexEdit_ = CreateWindowExW(
            0, L"EDIT", FormatHex(current_).c_str(),
            WS_CHILD | WS_VISIBLE | ES_UPPERCASE | ES_AUTOHSCROLL,
            ex, ey, ew, eh, hwnd_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(kHexEditId)),
            GetModuleHandleW(nullptr), nullptr);
        if (hexEdit_)
        {
            SendMessageW(hexEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
            SendMessageW(hexEdit_, EM_SETLIMITTEXT, 7, 0);
        }

        // OK / Cancel button rects in DIPs.
        cancelRect_ = D2D1::RectF(kWinW - kPad - 116.0f, kBottomTop,
                                  kWinW - kPad - 62.0f, kBottomTop + kBottomH);
        okRect_ = D2D1::RectF(kWinW - kPad - 54.0f, kBottomTop,
                              kWinW - kPad, kBottomTop + kBottomH);
        dropperRect_ = D2D1::RectF(kDropperLeft, kDropperTop,
                                   kDropperLeft + kDropperSize,
                                   kDropperTop + kDropperSize);
        svRect_ = D2D1::RectF(kSvLeft, kSvTop, kSvLeft + kSvW, kSvTop + kSvH);
        hueRect_ = D2D1::RectF(kHueLeft, kHueTop, kHueLeft + kHueW, kHueTop + kSvH);
        return true;
    }

    int Px(float dip) const { return static_cast<int>(std::lround(dip * scale_)); }
    float Dip(int px) const { return static_cast<float>(px) / scale_; }

    void RebuildHueBitmap()
    {
        if (!rt_) return;
        constexpr UINT32 kH = 256;
        std::vector<uint32_t> pixels(kH);
        for (UINT32 y = 0; y < kH; ++y)
        {
            const float h = (static_cast<float>(y) / static_cast<float>(kH - 1)) * 360.0f;
            const COLORREF c = HsvToRgb(h, 1.0f, 1.0f);
            pixels[y] = (0xFFu << 24)
                | (static_cast<uint32_t>(GetRValue(c)) << 16)
                | (static_cast<uint32_t>(GetGValue(c)) << 8)
                | static_cast<uint32_t>(GetBValue(c));
        }
        hueBmp_.Reset();
        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        rt_->CreateBitmap(D2D1::SizeU(1, kH), pixels.data(), 4, &props, hueBmp_.AddressOf());
    }

    void RebuildSvBitmap()
    {
        if (!rt_) return;
        constexpr UINT32 kW = 192;
        constexpr UINT32 kH = 144;
        std::vector<uint32_t> pixels(static_cast<size_t>(kW) * kH);
        const COLORREF pure = HsvToRgb(hue_, 1.0f, 1.0f);
        const float pr = GetRValue(pure) / 255.0f;
        const float pg = GetGValue(pure) / 255.0f;
        const float pb = GetBValue(pure) / 255.0f;
        for (UINT32 y = 0; y < kH; ++y)
        {
            const float v = 1.0f - static_cast<float>(y) / static_cast<float>(kH - 1);
            for (UINT32 x = 0; x < kW; ++x)
            {
                const float s = static_cast<float>(x) / static_cast<float>(kW - 1);
                const BYTE r = static_cast<BYTE>(std::lround(((1.0f - s) + s * pr) * v * 255.0f));
                const BYTE g = static_cast<BYTE>(std::lround(((1.0f - s) + s * pg) * v * 255.0f));
                const BYTE b = static_cast<BYTE>(std::lround(((1.0f - s) + s * pb) * v * 255.0f));
                pixels[static_cast<size_t>(y) * kW + x] =
                    (0xFFu << 24) | (static_cast<uint32_t>(r) << 16)
                    | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
            }
        }
        svBmp_.Reset();
        const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        rt_->CreateBitmap(D2D1::SizeU(kW, kH), pixels.data(), kW * 4, &props, svBmp_.AddressOf());
        svHueCached_ = hue_;
    }

    void ApplyCurrent(bool updateEdit = true)
    {
        current_ = HsvToRgb(hue_, sat_, val_);
        if (updateEdit && hexEdit_)
        {
            syncingEdit_ = true;
            SetWindowTextW(hexEdit_, FormatHex(current_).c_str());
            syncingEdit_ = false;
        }
        if (onPreview_)
        {
            onPreview_(current_);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void UpdateSvFromPoint(float dx, float dy)
    {
        sat_ = ClampF((dx - svRect_.left) / kSvW, 0.0f, 1.0f);
        val_ = 1.0f - ClampF((dy - svRect_.top) / kSvH, 0.0f, 1.0f);
        ApplyCurrent(true);
    }

    void UpdateHueFromPoint(float dy)
    {
        hue_ = ClampF((dy - hueRect_.top) / kSvH, 0.0f, 1.0f) * 360.0f;
        if (hue_ >= 360.0f) hue_ = 359.9f;
        RebuildSvBitmap();
        ApplyCurrent(true);
    }

    void StartEyedropper()
    {
        eyedropper_ = true;
        beforeDropper_ = current_;

        const int lw = Px(92.0f);
        const int lh = Px(34.0f);
        POINT pt{};
        GetCursorPos(&pt);
        loupeHwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
            kLoupeClass, L"", WS_POPUP,
            pt.x + 18, pt.y + 18, lw, lh,
            nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (loupeHwnd_)
        {
            constexpr DWORD kCornerPref = 33;
            const DWORD roundPref = 2;
            DwmSetWindowAttribute(loupeHwnd_, kCornerPref, &roundPref, sizeof(roundPref));
            ShowWindow(loupeHwnd_, SW_SHOWNOACTIVATE);
        }

        SetCapture(hwnd_);
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        SampleUnderCursor();
    }

    void DestroyLoupe()
    {
        if (loupeHwnd_)
        {
            DestroyWindow(loupeHwnd_);
            loupeHwnd_ = nullptr;
        }
    }

    void SampleUnderCursor()
    {
        POINT pt{};
        if (!GetCursorPos(&pt)) return;
        HDC screen = GetDC(nullptr);
        if (!screen) return;
        const COLORREF sampled = GetPixel(screen, pt.x, pt.y);
        ReleaseDC(nullptr, screen);
        if (sampled != CLR_INVALID && sampled != current_)
        {
            current_ = sampled;
            RgbToHsv(current_, hue_, sat_, val_);
            RebuildSvBitmap();
            if (hexEdit_)
            {
                syncingEdit_ = true;
                SetWindowTextW(hexEdit_, FormatHex(current_).c_str());
                syncingEdit_ = false;
            }
            if (onPreview_)
            {
                onPreview_(current_);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (loupeHwnd_)
        {
            const int lw = Px(92.0f);
            const int lh = Px(34.0f);
            SetWindowPos(loupeHwnd_, HWND_TOPMOST, pt.x + 18, pt.y + 18, lw, lh,
                         SWP_NOACTIVATE | SWP_NOSIZE);
            InvalidateRect(loupeHwnd_, nullptr, FALSE);
        }
    }

    void CommitEyedropper()
    {
        eyedropper_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
        DestroyLoupe();
        RebuildSvBitmap();
        if (hexEdit_)
        {
            syncingEdit_ = true;
            SetWindowTextW(hexEdit_, FormatHex(current_).c_str());
            syncingEdit_ = false;
        }
        SetForegroundWindow(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void CancelEyedropper()
    {
        eyedropper_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
        DestroyLoupe();
        current_ = beforeDropper_;
        RgbToHsv(current_, hue_, sat_, val_);
        RebuildSvBitmap();
        if (hexEdit_)
        {
            syncingEdit_ = true;
            SetWindowTextW(hexEdit_, FormatHex(current_).c_str());
            syncingEdit_ = false;
        }
        if (onPreview_)
        {
            onPreview_(current_);
        }
        SetForegroundWindow(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void Finish(bool accept)
    {
        if (done_) return;
        if (eyedropper_)
        {
            DestroyLoupe();
            eyedropper_ = false;
        }
        if (GetCapture() == hwnd_) ReleaseCapture();
        accepted_ = accept;
        done_ = true;
        if (!accept && onPreview_)
        {
            onPreview_(initial_);
        }
        ShowWindow(hwnd_, SW_HIDE);
    }

    void Paint()
    {
        if (!rt_ || !brush_) return;
        rt_->BeginDraw();
        rt_->Clear(D2D1::ColorF(0.118f, 0.122f, 0.141f, 1.0f)); // #1E1F24

        // Outer subtle border.
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f));
        rt_->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kWinW - 0.5f, kWinH - 0.5f),
                              8.0f, 8.0f),
            brush_.Get(), 1.0f);

        // Title.
        if (titleFormat_)
        {
            brush_->SetColor(D2D1::ColorF(0.92f, 0.93f, 0.96f, 0.95f));
            const wchar_t* title = L"COLOR PICKER";
            rt_->DrawText(title, static_cast<UINT32>(wcslen(title)),
                          titleFormat_.Get(),
                          D2D1::RectF(kPad, 4.0f, kWinW - kPad, kHeaderH),
                          brush_.Get());
        }

        // Eyedropper button (white rounded square + dark vector eyedropper).
        brush_->SetColor(dropperHover_
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)
            : D2D1::ColorF(0.93f, 0.94f, 0.96f, 0.96f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(dropperRect_, 6.0f, 6.0f),
                                  brush_.Get());
        {
            const float cx = (dropperRect_.left + dropperRect_.right) * 0.5f;
            const float cy = (dropperRect_.top + dropperRect_.bottom) * 0.5f;
            brush_->SetColor(D2D1::ColorF(0.14f, 0.15f, 0.18f, 1.0f));
            // Diagonal pipette stem + tip + collar.
            rt_->DrawLine(D2D1::Point2F(cx - 5.5f, cy + 5.5f),
                          D2D1::Point2F(cx + 3.5f, cy - 3.5f),
                          brush_.Get(), 2.2f);
            rt_->DrawLine(D2D1::Point2F(cx + 2.5f, cy - 2.5f),
                          D2D1::Point2F(cx + 6.0f, cy - 6.0f),
                          brush_.Get(), 3.6f);
            rt_->DrawLine(D2D1::Point2F(cx - 0.5f, cy - 4.5f),
                          D2D1::Point2F(cx + 4.5f, cy + 0.5f),
                          brush_.Get(), 1.6f);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 6.0f, cy + 6.0f),
                                           1.3f, 1.3f), brush_.Get());
        }

        // 2D SV square clipped to rounded rect.
        if (svBmp_)
        {
            ComPtr<ID2D1RoundedRectangleGeometry> svGeom;
            if (SUCCEEDED(d2d_->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(svRect_, 6.0f, 6.0f), svGeom.AddressOf())))
            {
                rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), svGeom.Get()), nullptr);
                rt_->DrawBitmap(svBmp_.Get(), svRect_, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                rt_->PopLayer();
            }
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(svRect_, 6.0f, 6.0f), brush_.Get(), 1.0f);

            // SV indicator ring.
            const float ix = svRect_.left + sat_ * kSvW;
            const float iy = svRect_.top + (1.0f - val_) * kSvH;
            brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ix, iy), 7.5f, 7.5f), brush_.Get(), 2.0f);
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ix, iy), 6.2f, 6.2f), brush_.Get(), 2.0f);
        }

        // Vertical Hue bar clipped to rounded rect.
        if (hueBmp_)
        {
            ComPtr<ID2D1RoundedRectangleGeometry> hueGeom;
            if (SUCCEEDED(d2d_->CreateRoundedRectangleGeometry(
                    D2D1::RoundedRect(hueRect_, 6.0f, 6.0f), hueGeom.AddressOf())))
            {
                rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), hueGeom.Get()), nullptr);
                rt_->DrawBitmap(hueBmp_.Get(), hueRect_, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                rt_->PopLayer();
            }
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(hueRect_, 6.0f, 6.0f), brush_.Get(), 1.0f);

            // Hue indicator bar.
            const float hy = hueRect_.top + (hue_ / 360.0f) * kSvH;
            brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.85f));
            rt_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(hueRect_.left - 1.5f, hy - 2.5f,
                                              hueRect_.right + 1.5f, hy + 2.5f),
                                  2.0f, 2.0f),
                brush_.Get());
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f));
            rt_->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(hueRect_.left - 1.5f, hy - 2.5f,
                                              hueRect_.right + 1.5f, hy + 2.5f),
                                  2.0f, 2.0f),
                brush_.Get(), 1.2f);
        }

        // Bottom bar: live swatch + hex edit frame + Cancel / OK buttons.
        const D2D1_RECT_F swatch = D2D1::RectF(kPad, kBottomTop, kPad + 28.0f, kBottomTop + kBottomH);
        brush_->SetColor(ToD2D(current_));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(swatch, 6.0f, 6.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.25f));
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(swatch, 6.0f, 6.0f), brush_.Get(), 1.0f);

        const D2D1_RECT_F hexFrame = D2D1::RectF(kPad + 34.0f, kBottomTop, kPad + 126.0f, kBottomTop + kBottomH);
        brush_->SetColor(D2D1::ColorF(0.169f, 0.176f, 0.200f, 1.0f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(hexFrame, 6.0f, 6.0f), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(hexFrame, 6.0f, 6.0f), brush_.Get(), 1.0f);

        // Cancel button.
        brush_->SetColor(cancelHover_
            ? D2D1::ColorF(0.28f, 0.29f, 0.33f, 1.0f)
            : D2D1::ColorF(0.22f, 0.23f, 0.27f, 1.0f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(cancelRect_, 6.0f, 6.0f), brush_.Get());
        if (btnFormat_)
        {
            brush_->SetColor(D2D1::ColorF(0.90f, 0.91f, 0.94f, 1.0f));
            rt_->DrawText(L"取消", 2, btnFormat_.Get(), cancelRect_, brush_.Get());
        }

        // OK button (accent blue).
        brush_->SetColor(okHover_
            ? D2D1::ColorF(0.16f, 0.56f, 1.0f, 1.0f)
            : D2D1::ColorF(0.05f, 0.48f, 0.98f, 1.0f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(okRect_, 6.0f, 6.0f), brush_.Get());
        if (btnFormat_)
        {
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt_->DrawText(L"确定", 2, btnFormat_.Get(), okRect_, brush_.Get());
        }

        rt_->EndDraw();
    }

    void PaintLoupe(HWND hwnd)
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(0x20, 0x22, 0x28));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);

        RECT sw{6, 6, rc.bottom - 6, rc.bottom - 6};
        HBRUSH swBrush = CreateSolidBrush(current_);
        FillRect(dc, &sw, swBrush);
        DeleteObject(swBrush);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 242, 248));
        HFONT oldFont = static_cast<HFONT>(SelectObject(dc, editFont_));
        RECT tr{sw.right + 6, 0, rc.right - 4, rc.bottom};
        const std::wstring hex = FormatHex(current_);
        DrawTextW(dc, hex.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, oldFont);
        EndPaint(hwnd, &ps);
    }

    static bool InRect(const D2D1_RECT_F& r, float x, float y)
    {
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_PAINT:
        {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            Paint();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;

        case WM_CTLCOLOREDIT:
        {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(240, 242, 248));
            SetBkColor(dc, RGB(0x2B, 0x2D, 0x33));
            return reinterpret_cast<LRESULT>(editBrush_);
        }

        case WM_COMMAND:
            if (LOWORD(wParam) == kHexEditId && HIWORD(wParam) == EN_CHANGE && !syncingEdit_)
            {
                wchar_t buf[32]{};
                GetWindowTextW(hexEdit_, buf, ARRAYSIZE(buf));
                COLORREF parsed = 0;
                if (TryParseHex(buf, parsed))
                {
                    current_ = parsed;
                    RgbToHsv(current_, hue_, sat_, val_);
                    RebuildSvBitmap();
                    if (onPreview_) onPreview_(current_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;

        case WM_LBUTTONDOWN:
        {
            if (eyedropper_)
            {
                SampleUnderCursor();
                CommitEyedropper();
                return 0;
            }
            const float dx = Dip(GET_X_LPARAM(lParam));
            const float dy = Dip(GET_Y_LPARAM(lParam));
            if (InRect(svRect_, dx, dy))
            {
                drag_ = DragMode::Sv;
                SetCapture(hwnd_);
                UpdateSvFromPoint(dx, dy);
            }
            else if (InRect(hueRect_, dx, dy))
            {
                drag_ = DragMode::Hue;
                SetCapture(hwnd_);
                UpdateHueFromPoint(dy);
            }
            else if (InRect(dropperRect_, dx, dy))
            {
                StartEyedropper();
            }
            else if (InRect(okRect_, dx, dy))
            {
                Finish(true);
            }
            else if (InRect(cancelRect_, dx, dy))
            {
                Finish(false);
            }
            else
            {
                // Allow dragging the picker window by its header or background.
                ReleaseCapture();
                SendMessageW(hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            }
            return 0;
        }

        case WM_RBUTTONDOWN:
            if (eyedropper_)
            {
                CancelEyedropper();
                return 0;
            }
            break;

        case WM_MOUSEMOVE:
        {
            if (eyedropper_)
            {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                SampleUnderCursor();
                return 0;
            }
            const float dx = Dip(GET_X_LPARAM(lParam));
            const float dy = Dip(GET_Y_LPARAM(lParam));
            if (drag_ == DragMode::Sv)
            {
                UpdateSvFromPoint(dx, dy);
                return 0;
            }
            if (drag_ == DragMode::Hue)
            {
                UpdateHueFromPoint(dy);
                return 0;
            }
            const bool dh = InRect(dropperRect_, dx, dy);
            const bool oh = InRect(okRect_, dx, dy);
            const bool ch = InRect(cancelRect_, dx, dy);
            if (dh != dropperHover_ || oh != okHover_ || ch != cancelHover_)
            {
                dropperHover_ = dh;
                okHover_ = oh;
                cancelHover_ = ch;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (drag_ != DragMode::None)
            {
                drag_ = DragMode::None;
                if (GetCapture() == hwnd_) ReleaseCapture();
            }
            return 0;

        case WM_CLOSE:
            Finish(false);
            return 0;

        default:
            break;
        }
        return DefWindowProcW(hwnd_, msg, wParam, lParam);
    }

    static LRESULT CALLBACK PickerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        ColorPickerSession* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<ColorPickerSession*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        }
        else
        {
            self = reinterpret_cast<ColorPickerSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->HandleMessage(msg, wParam, lParam)
                    : DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK LoupeProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        ColorPickerSession* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<ColorPickerSession*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        else
        {
            self = reinterpret_cast<ColorPickerSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (msg == WM_PAINT && self)
        {
            self->PaintLoupe(hwnd);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND hexEdit_ = nullptr;
    HWND loupeHwnd_ = nullptr;
    HFONT editFont_ = nullptr;
    HBRUSH editBrush_ = nullptr;

    COLORREF initial_ = 0;
    COLORREF current_ = 0;
    COLORREF beforeDropper_ = 0;
    POINT anchor_{};
    std::function<void(COLORREF)> onPreview_;

    float scale_ = 1.0f;
    float hue_ = 195.0f;
    float sat_ = 0.8f;
    float val_ = 0.9f;
    float svHueCached_ = -1.0f;

    DragMode drag_ = DragMode::None;
    bool eyedropper_ = false;
    bool syncingEdit_ = false;
    bool dropperHover_ = false;
    bool okHover_ = false;
    bool cancelHover_ = false;
    bool accepted_ = false;
    bool done_ = false;

    D2D1_RECT_F svRect_{};
    D2D1_RECT_F hueRect_{};
    D2D1_RECT_F dropperRect_{};
    D2D1_RECT_F cancelRect_{};
    D2D1_RECT_F okRect_{};

    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<IDWriteTextFormat> titleFormat_;
    ComPtr<IDWriteTextFormat> btnFormat_;
    ComPtr<ID2D1Bitmap> hueBmp_;
    ComPtr<ID2D1Bitmap> svBmp_;
};

} // namespace

bool ShowColorPicker(HWND owner,
                     COLORREF initial,
                     POINT anchorScreen,
                     COLORREF& outColor,
                     std::function<void(COLORREF)> onPreview)
{
    ColorPickerSession session(owner, initial, anchorScreen, std::move(onPreview));
    return session.Run(outColor);
}

} // namespace ld::ui
