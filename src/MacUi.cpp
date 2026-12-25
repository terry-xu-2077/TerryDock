#include "MacUi.h"
#include "ColorPicker.h"
#include "DockRenderer.h"

#include <commctrl.h>
#include <dwmapi.h>

namespace ld::ui
{

namespace
{

// ---------------------------------------------------------------------------
// Shared factories
// ---------------------------------------------------------------------------

ID2D1Factory* D2DFactory()
{
    static ComPtr<ID2D1Factory> factory;
    if (!factory)
    {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                          __uuidof(ID2D1Factory), nullptr,
                          reinterpret_cast<void**>(factory.AddressOf()));
    }
    return factory.Get();
}

IDWriteFactory* DWFactory()
{
    static ComPtr<IDWriteFactory> factory;
    if (!factory)
    {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(factory.AddressOf()));
    }
    return factory.Get();
}

IWICImagingFactory* WicFactory()
{
    static ComPtr<IWICImagingFactory> factory;
    if (!factory)
    {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                         CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    }
    return factory.Get();
}

const wchar_t* UserLocale()
{
    static wchar_t locale[LOCALE_NAME_MAX_LENGTH] = {};
    if (!locale[0]
        && GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH) == 0)
    {
        wcscpy(locale, L"en-us");
    }
    return locale;
}

/// Segoe Fluent Icons on Windows 11, Segoe MDL2 Assets on Windows 10.
const wchar_t* IconFontFamily()
{
    static const wchar_t* family = []() -> const wchar_t*
    {
        ComPtr<IDWriteFontCollection> fonts;
        if (DWFactory()
            && SUCCEEDED(DWFactory()->GetSystemFontCollection(&fonts, FALSE)))
        {
            UINT32 index = 0;
            BOOL exists = FALSE;
            fonts->FindFamilyName(L"Segoe Fluent Icons", &index, &exists);
            if (exists)
            {
                return L"Segoe Fluent Icons";
            }
        }
        return L"Segoe MDL2 Assets";
    }();
    return family;
}

ComPtr<IDWriteTextFormat> MakeFormat(float size, DWRITE_FONT_WEIGHT weight,
                                     bool wrap = false,
                                     const wchar_t* family = L"Segoe UI")
{
    ComPtr<IDWriteTextFormat> format;
    if (!DWFactory()
        || FAILED(DWFactory()->CreateTextFormat(
            family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, UserLocale(), &format)))
    {
        return format;
    }

    format->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR
                                       : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP
                                 : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (!wrap)
    {
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        DWFactory()->CreateEllipsisTrimmingSign(format.Get(), &ellipsis);
        format->SetTrimming(&trimming, ellipsis.Get());
    }
    return format;
}

ID2D1StrokeStyle* RoundStroke()
{
    static ComPtr<ID2D1StrokeStyle> style;
    if (!style && D2DFactory())
    {
        D2DFactory()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
            nullptr, 0, &style);
    }
    return style.Get();
}

ID2D1StrokeStyle* DashedStroke()
{
    static ComPtr<ID2D1StrokeStyle> style;
    if (!style && D2DFactory())
    {
        constexpr FLOAT dashes[] = {4.0f, 3.5f};
        D2DFactory()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND,
                2.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
            dashes, static_cast<UINT32>(ARRAYSIZE(dashes)), &style);
    }
    return style.Get();
}

void DrawDropIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                  float cx, float cy, float size, const D2D1_COLOR_F& color)
{
    const float r = size * 0.5f;
    const float stroke = std::max(1.5f, size * 0.11f);
    ID2D1StrokeStyle* style = RoundStroke();
    brush->SetColor(color);

    // Arrow pointing down into tray.
    rt->DrawLine(D2D1::Point2F(cx, cy - r * 0.85f),
                 D2D1::Point2F(cx, cy + r * 0.30f), brush, stroke, style);
    rt->DrawLine(D2D1::Point2F(cx - r * 0.38f, cy - r * 0.05f),
                 D2D1::Point2F(cx, cy + r * 0.32f), brush, stroke, style);
    rt->DrawLine(D2D1::Point2F(cx + r * 0.38f, cy - r * 0.05f),
                 D2D1::Point2F(cx, cy + r * 0.32f), brush, stroke, style);

    // Open tray bracket.
    rt->DrawLine(D2D1::Point2F(cx - r * 0.85f, cy + r * 0.35f),
                 D2D1::Point2F(cx - r * 0.85f, cy + r * 0.78f),
                 brush, stroke, style);
    rt->DrawLine(D2D1::Point2F(cx - r * 0.85f, cy + r * 0.78f),
                 D2D1::Point2F(cx + r * 0.85f, cy + r * 0.78f),
                 brush, stroke, style);
    rt->DrawLine(D2D1::Point2F(cx + r * 0.85f, cy + r * 0.78f),
                 D2D1::Point2F(cx + r * 0.85f, cy + r * 0.35f),
                 brush, stroke, style);
}

int DpiForMonitor(HMONITOR monitor)
{
    using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static Fn fn = []() -> Fn
    {
        HMODULE shcore = LoadLibraryW(L"shcore.dll");
        return shcore ? reinterpret_cast<Fn>(
                            GetProcAddress(shcore, "GetDpiForMonitor"))
                      : nullptr;
    }();

    UINT x = 96, y = 96;
    if (fn && monitor && SUCCEEDED(fn(monitor, 0, &x, &y)) && x > 0)
    {
        return static_cast<int>(x);
    }

    HDC dc = GetDC(nullptr);
    const int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    ReleaseDC(nullptr, dc);
    return dpi > 0 ? dpi : 96;
}

int DpiForWindow(HWND hwnd)
{
    using Fn = UINT(WINAPI*)(HWND);
    static Fn fn = []() -> Fn
    {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 ? reinterpret_cast<Fn>(
                            GetProcAddress(user32, "GetDpiForWindow"))
                      : nullptr;
    }();
    if (fn && hwnd)
    {
        const UINT dpi = fn(hwnd);
        if (dpi > 0)
        {
            return static_cast<int>(dpi);
        }
    }
    return DpiForMonitor(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
}

void AdjustForDpi(RECT& rect, DWORD style, DWORD exStyle, int dpi)
{
    using Fn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static Fn fn = []() -> Fn
    {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 ? reinterpret_cast<Fn>(
                            GetProcAddress(user32, "AdjustWindowRectExForDpi"))
                      : nullptr;
    }();
    if (fn)
    {
        fn(&rect, style, FALSE, exStyle, static_cast<UINT>(dpi));
    }
    else
    {
        AdjustWindowRectEx(&rect, style, FALSE, exStyle);
    }
}

constexpr D2D1_COLOR_F Rgb(int r, int g, int b, float a = 1.0f)
{
    return D2D1_COLOR_F{r / 255.0f, g / 255.0f, b / 255.0f, a};
}

D2D1_COLOR_F Fade(D2D1_COLOR_F color, float alpha)
{
    color.a *= alpha;
    return color;
}

D2D1_COLOR_F Mix(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t)
{
    return D2D1_COLOR_F{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                        a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

D2D1_COLOR_F FromColorRef(COLORREF color)
{
    return Rgb(GetRValue(color), GetGValue(color), GetBValue(color));
}

COLORREF ToColorRef(const D2D1_COLOR_F& color)
{
    return RGB(static_cast<int>(color.r * 255.0f + 0.5f),
               static_cast<int>(color.g * 255.0f + 0.5f),
               static_cast<int>(color.b * 255.0f + 0.5f));
}

D2D1_RECT_F Inflate(const D2D1_RECT_F& rect, float dx, float dy)
{
    return D2D1::RectF(rect.left - dx, rect.top - dy,
                       rect.right + dx, rect.bottom + dy);
}

D2D1_RECT_F Offset(const D2D1_RECT_F& rect, float dx, float dy)
{
    return D2D1::RectF(rect.left + dx, rect.top + dy,
                       rect.right + dx, rect.bottom + dy);
}

bool Contains(const D2D1_RECT_F& rect, float x, float y)
{
    return x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
}

float Width(const D2D1_RECT_F& rect) { return rect.right - rect.left; }
float Height(const D2D1_RECT_F& rect) { return rect.bottom - rect.top; }

/// Simple premultiplied 32bpp DIB + memory DC.
struct Surface
{
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ old = nullptr;
    int width = 0;
    int height = 0;

    bool Resize(int w, int h)
    {
        if (dc && w == width && h == height)
        {
            return true;
        }
        Release();

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        dc = CreateCompatibleDC(nullptr);
        bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits,
                                  nullptr, 0);
        if (!dc || !bitmap)
        {
            Release();
            return false;
        }
        old = SelectObject(dc, bitmap);
        width = w;
        height = h;
        return true;
    }

    void Release()
    {
        if (dc && old)
        {
            SelectObject(dc, old);
        }
        if (bitmap)
        {
            DeleteObject(bitmap);
        }
        if (dc)
        {
            DeleteDC(dc);
        }
        dc = nullptr;
        bitmap = nullptr;
        old = nullptr;
        width = height = 0;
    }
};

void FillRoundRect(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                   const D2D1_RECT_F& rect, float radius,
                   const D2D1_COLOR_F& color)
{
    brush->SetColor(color);
    rt->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush);
}

/// Cheap soft shadow: stacked, slightly growing translucent round rects.
void SoftShadow(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                const D2D1_RECT_F& rect, float radius, float spread,
                float offsetY, float strength)
{
    const int steps = std::max(2, static_cast<int>(spread));
    for (int i = steps; i >= 1; --i)
    {
        const float grow = static_cast<float>(i);
        FillRoundRect(rt, brush,
                      Offset(Inflate(rect, grow, grow), 0.0f, offsetY),
                      radius + grow, D2D1::ColorF(0, 0, 0,
                          strength / static_cast<float>(steps)));
    }
}

void DrawCheck(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
               float cx, float cy, float size, const D2D1_COLOR_F& color,
               float width)
{
    brush->SetColor(color);
    const float s = size / 2.0f;
    rt->DrawLine(D2D1::Point2F(cx - s, cy + 0.05f * size),
                 D2D1::Point2F(cx - s * 0.25f, cy + s * 0.75f),
                 brush, width, RoundStroke());
    rt->DrawLine(D2D1::Point2F(cx - s * 0.25f, cy + s * 0.75f),
                 D2D1::Point2F(cx + s, cy - s * 0.8f),
                 brush, width, RoundStroke());
}

void DrawChevron(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush,
                 float cx, float cy, float size, int direction,
                 const D2D1_COLOR_F& color, float width)
{
    // direction: 0 right, 1 up, 2 down
    brush->SetColor(color);
    const float s = size / 2.0f;
    D2D1_POINT_2F a, b, c;
    if (direction == 0)
    {
        a = D2D1::Point2F(cx - s * 0.5f, cy - s);
        b = D2D1::Point2F(cx + s * 0.5f, cy);
        c = D2D1::Point2F(cx - s * 0.5f, cy + s);
    }
    else if (direction == 1)
    {
        a = D2D1::Point2F(cx - s, cy + s * 0.5f);
        b = D2D1::Point2F(cx, cy - s * 0.5f);
        c = D2D1::Point2F(cx + s, cy + s * 0.5f);
    }
    else
    {
        a = D2D1::Point2F(cx - s, cy - s * 0.5f);
        b = D2D1::Point2F(cx, cy + s * 0.5f);
        c = D2D1::Point2F(cx + s, cy - s * 0.5f);
    }
    rt->DrawLine(a, b, brush, width, RoundStroke());
    rt->DrawLine(b, c, brush, width, RoundStroke());
}

Palette MakeLight()
{
    Palette p;
    p.dark = false;
    p.windowBg = Rgb(242, 242, 245);
    p.sidebarBg = Rgb(232, 232, 236);
    p.hairline = Rgb(0, 0, 0, 0.10f);
    p.card = Rgb(255, 255, 255);
    p.cardBorder = Rgb(0, 0, 0, 0.07f);
    p.separator = Rgb(0, 0, 0, 0.08f);
    p.text = Rgb(29, 29, 31);
    p.secondaryText = Rgb(110, 110, 115);
    p.tertiaryText = Rgb(160, 160, 166);
    p.accent = Rgb(0, 122, 255);
    p.accentPressed = Rgb(0, 98, 214);
    p.onAccent = Rgb(255, 255, 255);
    p.controlBg = Rgb(255, 255, 255);
    p.controlPressed = Rgb(232, 232, 236);
    p.controlBorder = Rgb(0, 0, 0, 0.14f);
    p.shadow = Rgb(0, 0, 0, 0.08f);
    p.fieldBg = Rgb(255, 255, 255);
    p.fieldBorder = Rgb(0, 0, 0, 0.16f);
    p.fill = Rgb(120, 120, 128, 0.20f);
    p.knob = Rgb(255, 255, 255);
    p.hover = Rgb(0, 0, 0, 0.06f);
    p.segmentSelected = Rgb(255, 255, 255);

    p.menuBg = Rgb(248, 248, 250, 0.985f);
    p.menuBorder = Rgb(0, 0, 0, 0.16f);
    p.menuInnerBorder = Rgb(255, 255, 255, 0.0f);
    p.menuSeparator = Rgb(0, 0, 0, 0.10f);
    p.menuText = Rgb(29, 29, 31);
    p.menuDisabledText = Rgb(0, 0, 0, 0.28f);
    p.menuHeaderText = Rgb(0, 0, 0, 0.45f);
    return p;
}

Palette MakeDark()
{
    Palette p;
    p.dark = true;
    p.windowBg = Rgb(30, 30, 32);
    p.sidebarBg = Rgb(38, 38, 41);
    p.hairline = Rgb(0, 0, 0, 0.55f);
    p.card = Rgb(44, 44, 47);
    p.cardBorder = Rgb(255, 255, 255, 0.06f);
    p.separator = Rgb(255, 255, 255, 0.08f);
    p.text = Rgb(236, 236, 240);
    p.secondaryText = Rgb(152, 152, 158);
    p.tertiaryText = Rgb(110, 110, 116);
    p.accent = Rgb(10, 132, 255);
    p.accentPressed = Rgb(0, 106, 220);
    p.onAccent = Rgb(255, 255, 255);
    p.controlBg = Rgb(78, 78, 82);
    p.controlPressed = Rgb(98, 98, 103);
    p.controlBorder = Rgb(255, 255, 255, 0.08f);
    p.shadow = Rgb(0, 0, 0, 0.30f);
    p.fieldBg = Rgb(32, 32, 34);
    p.fieldBorder = Rgb(255, 255, 255, 0.14f);
    p.fill = Rgb(120, 120, 128, 0.36f);
    p.knob = Rgb(236, 236, 240);
    p.hover = Rgb(255, 255, 255, 0.07f);
    p.segmentSelected = Rgb(99, 99, 104);

    p.menuBg = Rgb(42, 42, 45, 0.985f);
    p.menuBorder = Rgb(0, 0, 0, 0.70f);
    p.menuInnerBorder = Rgb(255, 255, 255, 0.13f);
    p.menuSeparator = Rgb(255, 255, 255, 0.12f);
    p.menuText = Rgb(236, 236, 240);
    p.menuDisabledText = Rgb(255, 255, 255, 0.28f);
    p.menuHeaderText = Rgb(255, 255, 255, 0.45f);
    return p;
}

} // namespace

ID2D1Factory* Direct2D() { return D2DFactory(); }
IDWriteFactory* DirectWrite() { return DWFactory(); }

ComPtr<IDWriteTextFormat> CreateTextFormat(float size,
                                           DWRITE_FONT_WEIGHT weight,
                                           bool wrap, const wchar_t* family)
{
    return MakeFormat(size, weight, wrap, family);
}

const wchar_t* IconFont() { return IconFontFamily(); }
int MonitorDpi(HMONITOR monitor) { return DpiForMonitor(monitor); }

void FillSoftShadow(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                    const D2D1_RECT_F& rect, float radius, float spread,
                    float offsetY, float strength)
{
    SoftShadow(target, brush, rect, radius, spread, offsetY, strength);
}

// ---------------------------------------------------------------------------
// Theme
// ---------------------------------------------------------------------------

bool SystemUsesDarkTheme()
{
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size)
        != ERROR_SUCCESS)
    {
        return false;
    }
    return value == 0;
}

const Palette& GetPalette(bool dark)
{
    static const Palette light = MakeLight();
    static const Palette darkPalette = MakeDark();
    return dark ? darkPalette : light;
}

void ApplyWindowChrome(HWND hwnd, const Palette& palette)
{
    if (!hwnd)
    {
        return;
    }

    const BOOL dark = palette.dark ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (19 on early Windows 10 builds).
    if (FAILED(DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark))))
    {
        DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }

    // 35 = DWMWA_CAPTION_COLOR, 36 = DWMWA_TEXT_COLOR (Windows 11).
    const COLORREF caption = ToColorRef(palette.windowBg);
    DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
    const COLORREF text = ToColorRef(palette.text);
    DwmSetWindowAttribute(hwnd, 36, &text, sizeof(text));
}

ComPtr<ID2D1Bitmap> CreateBitmapFromWic(ID2D1RenderTarget* target,
                                        IWICBitmapSource* source,
                                        UINT maxPixelSize)
{
    ComPtr<ID2D1Bitmap> bitmap;
    if (!target || !source || !WicFactory())
    {
        return bitmap;
    }

    // Convert to premultiplied PBGRA before scaling so transparent icon edges
    // blend cleanly without dark/light fringe halos.
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(WicFactory()->CreateFormatConverter(&converter))
        || FAILED(converter->Initialize(
            source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
            nullptr, 0.0, WICBitmapPaletteTypeCustom)))
    {
        return bitmap;
    }

    IWICBitmapSource* finalSource = converter.Get();
    ComPtr<IWICBitmapScaler> scaler;
    UINT srcW = 0, srcH = 0;
    if (maxPixelSize > 0
        && SUCCEEDED(converter->GetSize(&srcW, &srcH))
        && srcW > 0 && srcH > 0
        && (std::max)(srcW, srcH) > maxPixelSize
        && SUCCEEDED(WicFactory()->CreateBitmapScaler(&scaler)))
    {
        const double scale = static_cast<double>(maxPixelSize)
            / static_cast<double>((std::max)(srcW, srcH));
        const UINT dstW = (std::max)(1u, static_cast<UINT>(std::lround(srcW * scale)));
        const UINT dstH = (std::max)(1u, static_cast<UINT>(std::lround(srcH * scale)));
        // WICBitmapInterpolationModeHighQualityCubic (= 4, Windows 8+);
        // MinGW headers omit the enumerator, so fall back to Fant if rejected.
        constexpr auto kHighQualityCubic =
            static_cast<WICBitmapInterpolationMode>(4);
        HRESULT hr = scaler->Initialize(
            converter.Get(), dstW, dstH, kHighQualityCubic);
        if (FAILED(hr))
        {
            hr = scaler->Initialize(
                converter.Get(), dstW, dstH,
                WICBitmapInterpolationModeFant);
        }
        if (SUCCEEDED(hr))
        {
            finalSource = scaler.Get();
        }
    }

    target->CreateBitmapFromWicBitmap(finalSource, nullptr, &bitmap);
    return bitmap;
}

// ---------------------------------------------------------------------------
// Menu
// ---------------------------------------------------------------------------

MenuItem MenuItem::Command(UINT id, std::wstring text, bool enabled,
                           bool checked)
{
    MenuItem item;
    item.id = id;
    item.text = std::move(text);
    item.enabled = enabled;
    item.checked = checked;
    return item;
}

MenuItem MenuItem::Submenu(std::wstring text, std::vector<MenuItem> children)
{
    MenuItem item;
    item.text = std::move(text);
    item.children = std::move(children);
    item.enabled = !item.children.empty();
    return item;
}

MenuItem MenuItem::Separator()
{
    MenuItem item;
    item.type = Type::Separator;
    item.enabled = false;
    return item;
}

MenuItem MenuItem::Header(std::wstring text)
{
    MenuItem item;
    item.type = Type::Header;
    item.text = std::move(text);
    item.enabled = false;
    return item;
}

namespace
{

constexpr float kMenuMargin = 14.0f;   // shadow area around the body
constexpr float kMenuPad = 5.0f;

constexpr float kMenuSepH = 9.0f;
constexpr float kMenuHeaderH = 22.0f;
constexpr float kMenuRadius = 9.0f;
constexpr float kMenuItemRadius = 5.0f;
constexpr wchar_t kMenuClass[] = L"LightDock_MacMenu";

LRESULT CALLBACK MenuWindowProc(HWND hwnd, UINT message, WPARAM wParam,
                                LPARAM lParam)
{
    switch (message)
    {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

bool Selectable(const MenuItem& item)
{
    return item.type == MenuItem::Type::Command && item.enabled;
}

class MenuSession
{
public:
    MenuSession(HWND owner, const MenuOptions& options)
        : owner_(owner), options_(options)
    {
        dark_ = SystemUsesDarkTheme();
        palette_ = &GetPalette(dark_);
        text_ = MakeFormat(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
        wrappedText_ = MakeFormat(13.0f, DWRITE_FONT_WEIGHT_NORMAL, true);
        if (wrappedText_)
        {
            wrappedText_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            // EMERGENCY_BREAK (= 2) wraps cleanly at spaces/CJK boundaries and
            // breaks long unbroken tokens (e.g. underscores/extensions) at the edge.
            if (FAILED(wrappedText_->SetWordWrapping(
                    static_cast<DWRITE_WORD_WRAPPING>(2))))
            {
                wrappedText_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            }
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            DWFactory()->CreateEllipsisTrimmingSign(wrappedText_.Get(), &ellipsis);
            wrappedText_->SetTrimming(&trimming, ellipsis.Get());
        }
        folderTitle_ = MakeFormat(14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        header_ = options_.bubbleTip
            ? MakeFormat(11.0f, DWRITE_FONT_WEIGHT_NORMAL)
            : MakeFormat(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        if (options_.bubbleTip && header_) header_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    ~MenuSession()
    {
        while (!levels_.empty())
        {
            PopLevel();
        }
    }

    UINT Run(const std::vector<MenuItem>& items, POINT anchor)
    {
        RegisterClassOnce();
        if (!OpenLevel(items, anchor, -1, nullptr))
        {
            return 0;
        }

        ReleaseCapture();
        const HWND initialForeground = GetForegroundWindow();
        const DWORD thread = GetCurrentThreadId();
        bool buttonWasDown = AnyButtonDown();
        POINT lastCursor{-100000, -100000};

        while (!done_)
        {
            MsgWaitForMultipleObjectsEx(0, nullptr, 15, QS_ALLINPUT,
                                        MWMO_INPUTAVAILABLE);
            MSG message{};
            while (!done_ && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
            {
                if (message.message == WM_QUIT)
                {
                    PostQuitMessage(static_cast<int>(message.wParam));
                    Finish(0);
                    break;
                }

                if ((message.message >= WM_MOUSEFIRST
                     && message.message <= WM_MOUSELAST)
                    || (message.message >= WM_NCMOUSEMOVE
                        && message.message <= WM_NCXBUTTONDBLCLK))
                {
                    HandleMouse(message);
                    continue;
                }

                if (message.message == WM_KEYDOWN
                    || message.message == WM_SYSKEYDOWN)
                {
                    HandleKey(message.wParam);
                    continue;
                }

                if (message.message == WM_KEYUP || message.message == WM_CHAR
                    || message.message == WM_SYSKEYUP
                    || message.message == WM_SYSCHAR)
                {
                    continue;
                }

                TranslateMessage(&message);
                DispatchMessageW(&message);
            }

            if (done_)
            {
                break;
            }

            POINT cursor{};
            GetCursorPos(&cursor);
            if (cursor.x != lastCursor.x || cursor.y != lastCursor.y)
            {
                lastCursor = cursor;
                HoverAt(cursor);
            }

            // Clicks in other applications never reach our queue.
            const bool down = AnyButtonDown();
            if (down && !buttonWasDown && LevelAt(cursor) < 0)
            {
                Finish(0);
                break;
            }
            buttonWasDown = down;

            const HWND foreground = GetForegroundWindow();
            if (foreground && foreground != initialForeground
                && GetWindowThreadProcessId(foreground, nullptr) != thread)
            {
                Finish(0);
                break;
            }

            ProcessPending();
            ProcessFades();

            if (options_.idle)
            {
                options_.idle();
            }
            if (options_.bubbleTip && levels_.size() == 1)
            {
                auto& root = *levels_.front();
                const POINT tip = options_.bubbleTip();
                if (tip.x != root.tip.x || tip.y != root.tip.y)
                {
                    PlaceBubble(root, tip);
                    Render(root);
                }
            }
        }

        while (!levels_.empty())
        {
            PopLevel();
        }
        return result_;
    }

private:
    struct Level
    {
        std::vector<MenuItem> ownedItems;
        const std::vector<MenuItem>* items = nullptr;
        HWND hwnd = nullptr;
        float scale = 1.0f;
        POINT position{};       // window top-left (physical)
        SIZE size{};            // window size (physical)
        RECT body{};            // body in screen pixels
        RECT screen{};
        POINT tip{};
        int margin = 0;
        bool bubbleRoot = false;
        DockRenderer::TailSide side = DockRenderer::TailSide::None;
        ComPtr<ID2D1LinearGradientBrush> background;
        float bodyW = 0.0f;     // DIPs
        float bodyH = 0.0f;
        float textLeft = 0.0f;
        bool hasCheck = false;
        bool hasIcon = false;
        bool hasChildren = false;
        std::vector<D2D1_RECT_F> rects;   // relative to body (DIPs)
        std::vector<ComPtr<ID2D1Bitmap>> icons;
        int hover = -1;
        int childFor = -1;
        ULONGLONG shownAt = 0;
        BYTE alpha = 0;
        float animScale = 0.91f;
        float animOffsetY = 10.0f;
        bool animDone = false;
        Surface surface;
        ComPtr<ID2D1DCRenderTarget> target;
        ComPtr<ID2D1SolidColorBrush> brush;
    };

    struct Pending
    {
        bool active = false;
        int level = -1;
        int index = -1;
        ULONGLONG at = 0;
    };

    static bool AnyButtonDown()
    {
        return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0
            || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0
            || (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
    }

    static void RegisterClassOnce()
    {
        static bool registered = false;
        if (registered)
        {
            return;
        }
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = MenuWindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = kMenuClass;
        RegisterClassExW(&windowClass);
        registered = true;
    }

    float Measure(const std::wstring& text, IDWriteTextFormat* format) const
    {
        ComPtr<IDWriteTextLayout> layout;
        if (!format || FAILED(DWFactory()->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), format,
                4000.0f, 100.0f, &layout)))
        {
            return 0.0f;
        }
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return metrics.widthIncludingTrailingWhitespace;
    }

    float MeasureWrappedHeight(const std::wstring& text, float maxWidth) const
    {
        IDWriteTextFormat* format = wrappedText_ ? wrappedText_.Get() : text_.Get();
        ComPtr<IDWriteTextLayout> layout;
        if (!format || maxWidth <= 1.0f || FAILED(DWFactory()->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), format,
                maxWidth, 64.0f, &layout)))
        {
            return 0.0f;
        }
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        return std::min(metrics.height, 58.0f);
    }

    void PlaceBubble(Level& level, POINT tip)
    {
        using Side = DockRenderer::TailSide;
        level.tip = tip;
        const LONG w = level.size.cx - 2 * level.margin;
        const LONG h = level.size.cy - 2 * level.margin;
        const LONG tail = std::lround(options_.bubbleTail);
        LONG x = tip.x - w / 2;
        LONG y = tip.y - h / 2;
        switch (options_.bubbleEdge)
        {
        case DockEdge::Bottom: level.side = Side::Bottom; y = tip.y - h - tail; break;
        case DockEdge::Top:    level.side = Side::Top;    y = tip.y + tail; break;
        case DockEdge::Left:   level.side = Side::Left;   x = tip.x + tail; break;
        case DockEdge::Right:  level.side = Side::Right;  x = tip.x - w - tail; break;
        }
        const auto& screen = level.screen;
        x = std::clamp(x, screen.left, std::max(screen.left, screen.right - w));
        y = std::clamp(y, screen.top, std::max(screen.top, screen.bottom - h));
        level.body = {x, y, x + w, y + h};
        level.position = {x - level.margin, y - level.margin};
    }

    bool OpenLevel(const std::vector<MenuItem>& items, POINT anchor,
                   int parentIndex, const Level* parent)
    {
        auto level = std::make_unique<Level>();
        level->ownedItems = items;
        level->items = &level->ownedItems;

        HMONITOR monitor = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        GetMonitorInfoW(monitor, &info);
        const RECT bounds = info.rcMonitor;
        level->scale = static_cast<float>(DpiForMonitor(monitor)) / 96.0f;
        const float s = level->scale;

        // --- measure ------------------------------------------------------
        float textW = 0.0f;
        for (const MenuItem& item : items)
        {
            if (item.type == MenuItem::Type::Command)
            {
                float width = item.folderAction.empty() ? Measure(item.text, text_.Get())
                    : Measure(item.text, folderTitle_.Get()) + Measure(item.folderAction, text_.Get()) + 52.f;
                if (item.folderAction.empty() && options_.maxTextWidth > 0.0f)
                {
                    width = std::min(width, options_.maxTextWidth);
                }
                textW = std::max(textW, width);
                level->hasCheck = level->hasCheck || item.checked;
                level->hasIcon = level->hasIcon || static_cast<bool>(item.icon);
                level->hasChildren =
                    level->hasChildren || !item.children.empty();
            }
            else if (item.type == MenuItem::Type::Header)
            {
                textW = std::max(textW, Measure(item.text, header_.Get()));
            }
        }

        const float itemH = options_.RowHeight();
        const float iconSlot = options_.IconSlot();

        level->textLeft = kMenuPad + 10.0f
            + (level->hasCheck ? 16.0f : 0.0f)
            + (level->hasIcon ? iconSlot : 0.0f);
        float width = level->textLeft + std::ceil(textW) + 28.0f
            + (level->hasChildren ? 14.0f : 0.0f) + kMenuPad;
        width = std::max(width, 168.0f);
        if (!parent && options_.minWidth > 0)
        {
            width = std::max(width, options_.minWidth / s + 2.0f * kMenuPad);
        }
        width = std::min(width, 520.0f);

        const float availTextW = std::max(
            1.0f, width - kMenuPad - level->textLeft
                - (level->hasChildren ? 22.0f : 10.0f));
        float y = kMenuPad;
        for (const MenuItem& item : items)
        {
            float h = item.type == MenuItem::Type::Separator ? kMenuSepH
                : item.type == MenuItem::Type::Header ? kMenuHeaderH
                : !item.folderAction.empty() ? 26.f : itemH;
            if (item.type == MenuItem::Type::Command && item.folderAction.empty()
                && options_.maxTextWidth > 0.0f)
            {
                const float wrappedH = MeasureWrappedHeight(item.text, availTextW);
                h = std::max(h, std::ceil(wrappedH) + 10.0f);
            }
            level->rects.push_back(D2D1::RectF(kMenuPad, y, width - kMenuPad,
                                               y + h));
            y += h;
        }
        level->bodyW = width;
        level->bodyH = y + kMenuPad + (parent ? 0.0f : options_.bubbleBottomPadding);

        const int bodyWpx = static_cast<int>(std::ceil(level->bodyW * s));
        const int bodyHpx = static_cast<int>(std::ceil(level->bodyH * s));
        level->bubbleRoot = !parent && options_.bubbleTip;
        level->screen = bounds;
        const int margin = static_cast<int>(std::ceil(std::max(kMenuMargin * s,
            level->bubbleRoot ? options_.bubbleTail + options_.bubbleStroke : 0.0f)));
        level->margin = margin;

        // --- position (body, screen pixels) --------------------------------
        int x = anchor.x;
        int top = anchor.y;
        if (parent)
        {
            const D2D1_RECT_F& item = parent->rects[parentIndex];
            x = parent->body.right - static_cast<int>(3 * s);
            top = parent->body.top
                + static_cast<int>(std::lround((item.top - kMenuPad) * parent->scale));
            if (x + bodyWpx > bounds.right)
            {
                x = parent->body.left - bodyWpx + static_cast<int>(3 * s);
            }
        }
        else if (!level->bubbleRoot)
        {
            if (options_.alignItem >= 0
                && options_.alignItem < static_cast<int>(items.size()))
            {
                const D2D1_RECT_F& item = level->rects[options_.alignItem];
                const float itemCenter = (item.top + item.bottom) * 0.5f * s;
                top = anchor.y + options_.anchorHeight / 2
                    - static_cast<int>(std::lround(itemCenter));
                x = anchor.x - static_cast<int>(std::lround(
                    (level->textLeft - 10.0f) * s));
            }
            else
            {
                if (options_.alignCenterX)
                {
                    x = anchor.x - bodyWpx / 2;
                }
                else if (options_.alignRight)
                {
                    x = anchor.x - bodyWpx;
                }
                if (options_.alignBottom)
                {
                    top = anchor.y - bodyHpx;
                }
                if (x + bodyWpx > bounds.right)
                {
                    x = anchor.x - bodyWpx;
                }
                if (top + bodyHpx > bounds.bottom)
                {
                    top = anchor.y - bodyHpx;
                }
            }
        }

        x = std::clamp(x, static_cast<int>(bounds.left),
                       std::max(static_cast<int>(bounds.left),
                                static_cast<int>(bounds.right) - bodyWpx));
        top = std::clamp(top, static_cast<int>(bounds.top),
                         std::max(static_cast<int>(bounds.top),
                                  static_cast<int>(bounds.bottom) - bodyHpx));

        level->body = RECT{x, top, x + bodyWpx, top + bodyHpx};
        level->position = POINT{x - margin, top - margin};
        level->size = SIZE{bodyWpx + 2 * margin, bodyHpx + 2 * margin};
        if (level->bubbleRoot)
        {
            PlaceBubble(*level, anchor);
        }

        level->hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
            kMenuClass, L"", WS_POPUP,
            level->position.x, level->position.y,
            level->size.cx, level->size.cy,
            owner_, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!level->hwnd || !level->surface.Resize(level->size.cx,
                                                   level->size.cy))
        {
            if (level->hwnd)
            {
                DestroyWindow(level->hwnd);
            }
            level->surface.Release();
            return false;
        }

        const D2D1_RENDER_TARGET_PROPERTIES properties =
            D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                  D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f * s, 96.0f * s);
        if (FAILED(D2DFactory()->CreateDCRenderTarget(&properties,
                                                      &level->target))
            || FAILED(level->target->CreateSolidColorBrush(
                D2D1::ColorF(0, 0, 0), &level->brush)))
        {
            DestroyWindow(level->hwnd);
            level->surface.Release();
            return false;
        }
        level->target->SetTextAntialiasMode(
            D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        const UINT targetIconPx = static_cast<UINT>(
            (std::max)(16.0f, std::ceil(options_.IconSize() * s)));
        level->icons.resize(items.size());
        for (size_t i = 0; i < items.size(); ++i)
        {
            if (items[i].icon)
            {
                level->icons[i] = CreateBitmapFromWic(level->target.Get(),
                                                      items[i].icon.Get(),
                                                      targetIconPx);
            }
        }

        level->shownAt = GetTickCount64();
        level->alpha = 0;
        levels_.push_back(std::move(level));
        Render(*levels_.back());
        ShowWindow(levels_.back()->hwnd, SW_SHOWNOACTIVATE);
        return true;
    }

    void PopLevel()
    {
        if (levels_.empty())
        {
            return;
        }
        Level& level = *levels_.back();
        if (level.hwnd)
        {
            DestroyWindow(level.hwnd);
        }
        level.target.Reset();
        level.surface.Release();
        levels_.pop_back();
        if (!levels_.empty())
        {
            levels_.back()->childFor = -1;
        }
    }

    void CloseAbove(int level)
    {
        while (static_cast<int>(levels_.size()) > level + 1)
        {
            PopLevel();
        }
    }

    void Render(Level& level)
    {
        ID2D1DCRenderTarget* rt = level.target.Get();
        ID2D1SolidColorBrush* brush = level.brush.Get();
        const Palette& p = *palette_;

        RECT bind{0, 0, level.size.cx, level.size.cy};
        if (FAILED(rt->BindDC(level.surface.dc, &bind)))
        {
            return;
        }

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));

        const float s = level.scale;
        const float m = level.margin / s;
        if (std::abs(level.animScale - 1.0f) > 0.0005f
            || std::abs(level.animOffsetY) > 0.05f)
        {
            const float cx = level.bodyW * 0.5f;
            const float cy = level.bodyH * 0.5f;
            rt->SetTransform(
                D2D1::Matrix3x2F::Scale(level.animScale, level.animScale,
                                        D2D1::Point2F(cx, cy))
                * D2D1::Matrix3x2F::Translation(m, m + level.animOffsetY));
        }
        else
        {
            rt->SetTransform(D2D1::Matrix3x2F::Translation(m, m));
        }

        const D2D1_RECT_F body = D2D1::RectF(0, 0, level.bodyW, level.bodyH);
        if (options_.bubbleTip)
        {
            const float tail = options_.bubbleTail / s;
            const float radius = std::min(options_.bubbleRadius / s,
                std::max(0.0f, 0.5f * std::min(level.bodyH, level.bodyW) - tail));
            const D2D1_POINT_2F tip = D2D1::Point2F(
                (level.tip.x - level.body.left) / s, (level.tip.y - level.body.top) / s);
            auto path = DockRenderer::CreateBubbleGeometry(
                D2DFactory(), body, radius, level.side, tip, tail);
            if (!level.background)
            {
                const D2D1_GRADIENT_STOP stops[] =
                    {{0.0f, options_.bubbleTop}, {1.0f, options_.bubbleBottom}};
                ComPtr<ID2D1GradientStopCollection> colors;
                if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, colors.AddressOf())))
                {
                    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0, 0), D2D1::Point2F(0, level.bodyH)),
                        colors.Get(), level.background.AddressOf());
                }
            }
            if (path)
            {
                brush->SetColor(options_.bubbleTop);
                ID2D1Brush* fill = brush;
                if (level.background) fill = level.background.Get();
                rt->FillGeometry(path.Get(), fill);
                brush->SetColor(D2D1::ColorF(0.72f, 0.78f, 0.84f, 0.90f));
                rt->DrawGeometry(path.Get(), brush, options_.bubbleStroke / s, RoundStroke());
            }
            else
            {
                FillRoundRect(rt, brush, body, radius, options_.bubbleTop);
            }
        }
        else
        {
            SoftShadow(rt, brush, body, kMenuRadius, 12.0f, 4.0f,
                       p.dark ? 0.55f : 0.20f);
            FillRoundRect(rt, brush, body, kMenuRadius, p.menuBg);

            brush->SetColor(p.menuBorder);
            rt->DrawRoundedRectangle(
                D2D1::RoundedRect(Inflate(body, -0.5f / s, -0.5f / s),
                                  kMenuRadius, kMenuRadius),
                brush, 1.0f / s);
            if (p.menuInnerBorder.a > 0.0f)
            {
                brush->SetColor(p.menuInnerBorder);
                rt->DrawRoundedRectangle(
                    D2D1::RoundedRect(Inflate(body, -1.5f / s, -1.5f / s),
                                      kMenuRadius - 1.0f, kMenuRadius - 1.0f),
                    brush, 1.0f / s);
            }
        }

        const std::vector<MenuItem>& items = *level.items;
        for (size_t i = 0; i < items.size(); ++i)
        {
            const MenuItem& item = items[i];
            const D2D1_RECT_F& r = level.rects[i];
            const float cy = (r.top + r.bottom) * 0.5f;
            const Palette* rowPalette = &p;
            if (options_.bubbleTip)
            {
                // Sample the actual gradient behind this row, including the header.
                const float t = cy / level.bodyH;
                const auto& a = options_.bubbleTop;
                const auto& b = options_.bubbleBottom;
                auto linear = [t](float x, float y)
                {
                    const float c = x + (y - x) * t;
                    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
                };
                const float luminance = 0.2126f * linear(a.r, b.r)
                    + 0.7152f * linear(a.g, b.g) + 0.0722f * linear(a.b, b.b);
                rowPalette = &GetPalette(luminance < 0.18f);
            }
            const auto& row = *rowPalette;

            if (item.type == MenuItem::Type::Separator)
            {
                brush->SetColor(row.menuSeparator);
                rt->FillRectangle(D2D1::RectF(r.left + 9.0f, cy - 0.5f / s,
                                              r.right - 9.0f, cy + 0.5f / s),
                                  brush);
                continue;
            }

            if (item.type == MenuItem::Type::Header)
            {
                brush->SetColor(options_.bubbleTip ? Fade(row.menuText, 0.68f) : row.menuHeaderText);
                rt->DrawText(item.text.c_str(),
                             static_cast<UINT32>(item.text.size()),
                             header_.Get(),
                             D2D1::RectF(r.left + 9.0f, r.top + 2.0f,
                                         r.right - 9.0f, r.bottom),
                             brush);
                continue;
            }

            const bool draggingRow = drag_.active
                && levels_[drag_.level].get() == &level
                && drag_.dragIndex == static_cast<int>(i);
            const bool highlighted = item.enabled
                && (draggingRow
                    || (!drag_.active
                        && (level.hover == static_cast<int>(i)
                            || level.childFor == static_cast<int>(i))));
            if (highlighted)
            {
                FillRoundRect(rt, brush, r, kMenuItemRadius,
                              draggingRow ? Fade(row.accent, 0.45f) : row.accent);
            }

            const D2D1_COLOR_F color = !item.enabled ? (options_.bubbleTip ? row.menuText : row.menuDisabledText)
                : highlighted ? row.onAccent : row.menuText;

            if (!item.folderAction.empty())
            {
                if (!highlighted)
                    FillRoundRect(rt, brush, r, kMenuItemRadius, Fade(color, 0.075f));
                constexpr float arrowScale = 12.f;
                const float cx = r.right - 17.f;
                const float end = cx - 12.f;
                const float start = end - std::ceil(Measure(item.folderAction, text_.Get())) - 2.f;
                brush->SetColor(color);
                rt->DrawText(item.text.c_str(), static_cast<UINT32>(item.text.size()), folderTitle_.Get(),
                    D2D1::RectF(r.left + 10.f, r.top, start - 8.f, r.bottom), brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                brush->SetColor(Fade(color, highlighted ? 1.f : 0.78f));
                rt->DrawText(item.folderAction.c_str(), static_cast<UINT32>(item.folderAction.size()),
                    text_.Get(), D2D1::RectF(start, r.top, end, r.bottom), brush);

                auto point = [&](float x, float y) {
                    return D2D1::Point2F(cx + x * arrowScale, cy + y * arrowScale);
                };
                ComPtr<ID2D1Factory> factory;
                rt->GetFactory(factory.AddressOf());
                ComPtr<ID2D1PathGeometry> path;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(factory->CreatePathGeometry(path.AddressOf()))
                    && SUCCEEDED(path->Open(sink.AddressOf())))
                {
                    sink->BeginFigure(point(-0.58f, 0.36f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddBezier(D2D1::BezierSegment(point(-0.54f, -0.12f),
                        point(-0.22f, -0.26f), point(0.07f, -0.26f)));
                    sink->AddLine(point(0.07f, -0.5f));
                    sink->AddLine(point(0.58f, -0.03f));
                    sink->AddLine(point(0.07f, 0.43f));
                    sink->AddLine(point(0.07f, 0.17f));
                    sink->AddBezier(D2D1::BezierSegment(point(-0.2f, 0.12f),
                        point(-0.38f, 0.15f), point(-0.58f, 0.36f)));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);

                    if (SUCCEEDED(sink->Close())) rt->FillGeometry(path.Get(), brush);
                }
                continue;
            }

            float x = r.left + 10.0f;
            if (level.hasCheck)
            {
                if (item.checked)
                {
                    DrawCheck(rt, brush, x + 5.0f, cy, 9.0f, color, 1.6f);
                }
                x += 16.0f;
            }
            if (level.hasIcon)
            {
                const float iconSz = options_.IconSize();
                const float iconSlot = options_.IconSlot();
                if (level.icons[i])
                {
                    const auto pixels = level.icons[i]->GetPixelSize();
                    const float maxPx = static_cast<float>(
                        (std::max)({1u, pixels.width, pixels.height}));
                    const float drawW = (pixels.width / maxPx) * iconSz;
                    const float drawH = (pixels.height / maxPx) * iconSz;
                    const float left = std::round((x + (iconSz - drawW) * 0.5f) * s) / s;
                    const float top = std::round((cy - drawH * 0.5f) * s) / s;
                    const float right = std::round((left + drawW) * s) / s;
                    const float bottom = std::round((top + drawH) * s) / s;
                    const D2D1_RECT_F iconRect = D2D1::RectF(left, top, right, bottom);
                    bool pushedClip = false;
                    if (options_.dockIconSize > 0.0f && D2DFactory())
                    {
                        const float iconR = (std::max)(2.0f, (std::min)(drawW, drawH) * 0.24f);
                        ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
                        if (SUCCEEDED(D2DFactory()->CreateRoundedRectangleGeometry(
                                D2D1::RoundedRect(iconRect, iconR, iconR),
                                clipGeo.AddressOf()))
                            && clipGeo)
                        {
                            rt->PushLayer(
                                D2D1::LayerParameters(iconRect, clipGeo.Get()),
                                nullptr);
                            pushedClip = true;
                        }
                    }
                    rt->DrawBitmap(level.icons[i].Get(),
                                   iconRect,
                                   item.enabled ? 1.0f : 0.4f,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    if (pushedClip)
                    {
                        rt->PopLayer();
                    }
                }
                x += iconSlot;
            }

            brush->SetColor(color);
            const float right = r.right - (level.hasChildren ? 22.0f : 10.0f);
            IDWriteTextFormat* labelFormat =
                (options_.maxTextWidth > 0.0f && wrappedText_)
                    ? wrappedText_.Get() : text_.Get();
            rt->DrawText(item.text.c_str(),
                         static_cast<UINT32>(item.text.size()), labelFormat,
                         D2D1::RectF(x, r.top, right, r.bottom), brush,
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);

            if (!item.children.empty())
            {
                DrawChevron(rt, brush, r.right - 11.0f, cy, 8.0f, 0, color,
                            1.5f);
            }
        }

        if (drag_.active && options_.onReorder
            && levels_[drag_.level].get() == &level
            && drag_.rangeStart >= 0 && drag_.rangeEnd > drag_.rangeStart)
        {
            float lineY = 0.0f;
            if (drag_.insertIndex <= drag_.rangeStart)
            {
                lineY = level.rects[drag_.rangeStart].top - 1.0f;
            }
            else if (drag_.insertIndex > drag_.rangeEnd)
            {
                lineY = level.rects[drag_.rangeEnd].bottom + 1.0f;
            }
            else
            {
                lineY = (level.rects[drag_.insertIndex - 1].bottom
                         + level.rects[drag_.insertIndex].top) * 0.5f;
            }
            const D2D1_RECT_F& ref = level.rects[drag_.rangeStart];
            const D2D1_RECT_F bar = D2D1::RectF(
                ref.left + 8.0f, lineY - 1.25f,
                ref.right - 8.0f, lineY + 1.25f);
            FillRoundRect(rt, brush, bar, 1.25f, p.accent);
            brush->SetColor(p.accent);
            rt->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(ref.left + 8.0f, lineY), 3.0f, 3.0f),
                brush);
        }

        if (FAILED(rt->EndDraw()))
        {
            return;
        }

        Present(level);
    }

    void Present(Level& level)
    {
        BLENDFUNCTION blend{AC_SRC_OVER, 0, level.alpha, AC_SRC_ALPHA};
        POINT source{0, 0};
        HDC screen = GetDC(nullptr);
        UpdateLayeredWindow(level.hwnd, screen, &level.position, &level.size,
                            level.surface.dc, &source, 0, &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screen);
    }

    void ProcessFades()
    {
        const ULONGLONG now = GetTickCount64();
        for (auto& level : levels_)
        {
            if (level->animDone)
            {
                continue;
            }
            // Gentle elastic pop-in: noticeably springy, still softer than Search.
            const float t = std::min(
                1.0f, static_cast<float>(now - level->shownAt) / 210.0f);
            const float inv = 1.0f - t;
            const float easeAlpha = 1.0f - inv * inv * inv;
            // Mild ease-out-back (c1=1.75 -> clean subtle overshoot ~1.015).
            constexpr float c1 = 1.75f;
            constexpr float c3 = c1 + 1.0f;
            const float easeScale = 1.0f + c3 * (-inv * inv * inv)
                + c1 * (inv * inv);

            level->alpha = static_cast<BYTE>(std::lround(easeAlpha * 255.0f));
            if (t >= 1.0f)
            {
                level->alpha = 255;
                level->animScale = 1.0f;
                level->animOffsetY = 0.0f;
                level->animDone = true;
            }
            else
            {
                level->animScale = 0.91f + 0.09f * easeScale;
                level->animOffsetY = (1.0f - easeScale) * 10.0f;
            }
            Render(*level);
        }
    }

    int LevelAt(POINT point) const
    {
        for (int i = static_cast<int>(levels_.size()) - 1; i >= 0; --i)
        {
            if (PtInRect(&levels_[i]->body, point))
            {
                return i;
            }
        }
        return -1;
    }

    int ItemAt(int levelIndex, POINT point) const
    {
        const Level& level = *levels_[levelIndex];
        const float x = (point.x - level.body.left) / level.scale;
        const float y = (point.y - level.body.top) / level.scale;
        for (size_t i = 0; i < level.rects.size(); ++i)
        {
            if (Contains(level.rects[i], x, y)
                || (y >= level.rects[i].top && y < level.rects[i].bottom
                    && x >= 0 && x < level.bodyW))
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void SetHover(int levelIndex, int index)
    {
        Level& level = *levels_[levelIndex];
        if (index >= 0 && !Selectable((*level.items)[index]))
        {
            index = -1;
        }
        if (level.hover == index)
        {
            return;
        }
        level.hover = index;
        Render(level);
    }

    void HoverAt(POINT point)
    {
        const int levelIndex = LevelAt(point);
        if (levelIndex < 0)
        {
            Level& deepest = *levels_.back();
            if (deepest.childFor < 0 && deepest.hover >= 0)
            {
                deepest.hover = -1;
                Render(deepest);
            }
            return;
        }

        // Arriving in a submenu cancels the pending close of that submenu.
        if (pendingClose_.active && levelIndex > pendingClose_.level)
        {
            pendingClose_.active = false;
        }
        if (levelIndex > 0)
        {
            Level& parent = *levels_[levelIndex - 1];
            if (parent.hover != parent.childFor)
            {
                parent.hover = parent.childFor;
                Render(parent);
            }
        }

        const int index = ItemAt(levelIndex, point);
        Level& level = *levels_[levelIndex];
        const int previous = level.hover;
        SetHover(levelIndex, index);
        if (level.hover == previous)
        {
            return;
        }

        const ULONGLONG now = GetTickCount64();
        if (level.childFor >= 0 && level.childFor != level.hover)
        {
            pendingClose_ = Pending{true, levelIndex, -1, now + 220};
        }

        pendingOpen_.active = false;
        if (level.hover >= 0 && level.childFor != level.hover
            && !(*level.items)[level.hover].children.empty())
        {
            pendingOpen_ = Pending{true, levelIndex, level.hover,
                                   now + (level.childFor >= 0 ? 220 : 90)};
        }
    }

    void ProcessPending()
    {
        const ULONGLONG now = GetTickCount64();
        if (pendingClose_.active && now >= pendingClose_.at)
        {
            pendingClose_.active = false;
            if (pendingClose_.level < static_cast<int>(levels_.size()))
            {
                CloseAbove(pendingClose_.level);
                Render(*levels_[pendingClose_.level]);
            }
        }
        if (pendingOpen_.active && now >= pendingOpen_.at)
        {
            pendingOpen_.active = false;
            if (pendingOpen_.level < static_cast<int>(levels_.size())
                && levels_[pendingOpen_.level]->hover == pendingOpen_.index)
            {
                OpenChild(pendingOpen_.level, pendingOpen_.index, false);
            }
        }
    }

    void OpenChild(int levelIndex, int index, bool selectFirst)
    {
        CloseAbove(levelIndex);
        Level& level = *levels_[levelIndex];
        const MenuItem& item = (*level.items)[index];
        if (item.children.empty() || !item.enabled)
        {
            return;
        }
        level.childFor = index;
        level.hover = index;
        Render(level);
        // Anchor on the parent item so the submenu picks the right monitor.
        const POINT anchor{
            level.body.right,
            level.body.top + static_cast<LONG>(std::lround(
                level.rects[index].top * level.scale))};
        if (OpenLevel(item.children, anchor, index, &level) && selectFirst)
        {
            MoveHover(1);
        }
    }

    void MoveHover(int direction)
    {
        Level& level = *levels_.back();
        const int count = static_cast<int>(level.items->size());
        int index = level.hover;
        for (int step = 0; step < count; ++step)
        {
            index = index < 0 ? (direction > 0 ? 0 : count - 1)
                              : (index + direction + count) % count;
            if (Selectable((*level.items)[index]))
            {
                SetHover(static_cast<int>(levels_.size()) - 1, index);
                return;
            }
        }
    }

    void Activate(int levelIndex, int index)
    {
        if (levelIndex < 0 || index < 0)
        {
            return;
        }
        const MenuItem& item = (*levels_[levelIndex]->items)[index];
        if (!Selectable(item))
        {
            return;
        }
        if (!item.children.empty())
        {
            OpenChild(levelIndex, index, false);
            return;
        }
        Finish(item.id);
    }

    bool IsReorderable(const MenuItem& item) const
    {
        return (options_.onReorder || options_.onDragOut)
            && options_.reorderIdMax >= options_.reorderIdMin
            && item.type == MenuItem::Type::Command
            && item.enabled
            && item.children.empty()
            && item.id >= options_.reorderIdMin
            && item.id <= options_.reorderIdMax;
    }

    void ComputeReorderRange(const Level& level, int index, int& start, int& end) const
    {
        start = index;
        end = index;
        const int count = static_cast<int>(level.ownedItems.size());
        while (start > 0 && IsReorderable(level.ownedItems[start - 1]))
        {
            --start;
        }
        while (end + 1 < count && IsReorderable(level.ownedItems[end + 1]))
        {
            ++end;
        }
    }

    void UpdateDragInsert(POINT point)
    {
        if (drag_.level < 0 || drag_.level >= static_cast<int>(levels_.size()))
        {
            return;
        }
        Level& level = *levels_[drag_.level];
        const float localY = static_cast<float>(point.y - level.body.top) / level.scale;
        int nextInsert = drag_.rangeEnd + 1;
        for (int i = drag_.rangeStart; i <= drag_.rangeEnd; ++i)
        {
            const float mid = (level.rects[i].top + level.rects[i].bottom) * 0.5f;
            if (localY < mid)
            {
                nextInsert = i;
                break;
            }
        }
        if (nextInsert != drag_.insertIndex)
        {
            drag_.insertIndex = nextInsert;
            Render(level);
        }
    }

    void CommitDrag()
    {
        if (!drag_.active || !options_.onReorder || drag_.level < 0
            || drag_.level >= static_cast<int>(levels_.size()))
        {
            return;
        }
        Level& level = *levels_[drag_.level];
        const int from = drag_.dragIndex;
        const int target = drag_.insertIndex > from
            ? drag_.insertIndex - 1 : drag_.insertIndex;
        if (target < drag_.rangeStart || target > drag_.rangeEnd || target == from)
        {
            Render(level);
            return;
        }

        const UINT fromId = level.ownedItems[from].id;
        const UINT toId = level.ownedItems[target].id;

        std::vector<UINT> slotIds;
        slotIds.reserve(static_cast<size_t>(drag_.rangeEnd - drag_.rangeStart + 1));
        for (int i = drag_.rangeStart; i <= drag_.rangeEnd; ++i)
        {
            slotIds.push_back(level.ownedItems[i].id);
        }

        if (from < target)
        {
            std::rotate(level.ownedItems.begin() + from,
                        level.ownedItems.begin() + from + 1,
                        level.ownedItems.begin() + target + 1);
            std::rotate(level.icons.begin() + from,
                        level.icons.begin() + from + 1,
                        level.icons.begin() + target + 1);
        }
        else
        {
            std::rotate(level.ownedItems.begin() + target,
                        level.ownedItems.begin() + from,
                        level.ownedItems.begin() + from + 1);
            std::rotate(level.icons.begin() + target,
                        level.icons.begin() + from,
                        level.icons.begin() + from + 1);
        }

        for (int i = drag_.rangeStart; i <= drag_.rangeEnd; ++i)
        {
            level.ownedItems[i].id = slotIds[static_cast<size_t>(i - drag_.rangeStart)];
        }

        level.hover = target;
        if (options_.onReorder)
        {
            options_.onReorder(fromId, toId);
        }
        Render(level);
    }

    void HandleMouse(const MSG& message)
    {
        POINT point = message.pt;
        switch (message.message)
        {
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
            if (drag_.pending)
            {
                if (!drag_.active)
                {
                    const int dx = std::abs(point.x - drag_.startPt.x);
                    const int dy = std::abs(point.y - drag_.startPt.y);
                    if (dx > 4 || dy > 4)
                    {
                        drag_.active = true;
                        pendingOpen_.active = false;
                        pendingClose_.active = false;
                        if (drag_.level >= 0
                            && drag_.level < static_cast<int>(levels_.size()))
                        {
                            SetCapture(levels_[drag_.level]->hwnd);
                            Render(*levels_[drag_.level]);
                        }
                    }
                }
                if (drag_.active)
                {
                    if (options_.onDragOut
                        && drag_.level >= 0
                        && drag_.level < static_cast<int>(levels_.size()))
                    {
                        Level& level = *levels_[drag_.level];
                        RECT expanded = level.body;
                        InflateRect(&expanded, 14, 14);
                        if (!PtInRect(&expanded, point)
                            && drag_.dragIndex >= 0
                            && drag_.dragIndex < static_cast<int>(level.ownedItems.size()))
                        {
                            const UINT draggedId = level.ownedItems[drag_.dragIndex].id;
                            options_.onDragOut(draggedId, point);
                            Finish(0);
                            break;
                        }
                    }
                    if (options_.onReorder)
                    {
                        UpdateDragInsert(point);
                    }
                    break;
                }
            }
            HoverAt(point);
            break;

        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_NCLBUTTONDOWN:
        case WM_NCRBUTTONDOWN:
        case WM_NCMBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDBLCLK:
        {
            drag_ = {};
            const int levelIndex = LevelAt(point);
            if (levelIndex < 0)
            {
                Finish(0);
                break;
            }
            downInside_ = true;
            const int index = ItemAt(levelIndex, point);
            if (index >= 0 && !(*levels_[levelIndex]->items)[index].children.empty())
            {
                OpenChild(levelIndex, index, false);
            }
            else if (message.message == WM_LBUTTONDOWN
                     && index >= 0
                     && IsReorderable((*levels_[levelIndex]->items)[index]))
            {
                drag_.pending = true;
                drag_.level = levelIndex;
                drag_.dragIndex = index;
                drag_.insertIndex = index;
                drag_.startPt = point;
                ComputeReorderRange(*levels_[levelIndex], index,
                                    drag_.rangeStart, drag_.rangeEnd);
            }
            break;
        }

        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_NCLBUTTONUP:
        case WM_NCRBUTTONUP:
        {
            if (message.message == WM_LBUTTONUP && drag_.pending && drag_.active)
            {
                ReleaseCapture();
                CommitDrag();
                drag_ = {};
                downInside_ = false;
                break;
            }
            drag_ = {};
            const int levelIndex = LevelAt(point);
            if ((message.message == WM_RBUTTONUP || message.message == WM_NCRBUTTONUP)
                && options_.onRightClick && downInside_ && levelIndex >= 0)
            {
                const int index = ItemAt(levelIndex, point);
                if (index >= 0)
                {
                    const MenuItem& item = (*levels_[levelIndex]->items)[index];
                    if (item.type == MenuItem::Type::Command && item.enabled
                        && item.children.empty()
                        && options_.contextIdMax >= options_.contextIdMin
                        && item.id >= options_.contextIdMin
                        && item.id <= options_.contextIdMax)
                    {
                        downInside_ = false;
                        if (options_.onRightClick(item.id, point))
                        {
                            Finish(0);
                        }
                        break;
                    }
                }
            }
            if (downInside_ && levelIndex >= 0)
            {
                const int index = ItemAt(levelIndex, point);
                if (index >= 0
                    && (*levels_[levelIndex]->items)[index].children.empty())
                {
                    Activate(levelIndex, index);
                }
            }
            downInside_ = false;
            break;
        }

        default:
            break;
        }
    }

    void HandleKey(WPARAM key)
    {
        Level& level = *levels_.back();
        const int levelIndex = static_cast<int>(levels_.size()) - 1;
        switch (key)
        {
        case VK_DOWN:
            MoveHover(1);
            break;
        case VK_UP:
            MoveHover(-1);
            break;
        case VK_RIGHT:
            if (level.hover >= 0
                && !(*level.items)[level.hover].children.empty())
            {
                OpenChild(levelIndex, level.hover, true);
            }
            break;
        case VK_LEFT:
            if (levels_.size() > 1)
            {
                PopLevel();
                Render(*levels_.back());
            }
            break;
        case VK_RETURN:
        case VK_SPACE:
            if (level.hover >= 0)
            {
                if (!(*level.items)[level.hover].children.empty())
                {
                    OpenChild(levelIndex, level.hover, true);
                }
                else
                {
                    Activate(levelIndex, level.hover);
                }
            }
            break;
        case VK_ESCAPE:
            if (levels_.size() > 1)
            {
                PopLevel();
                Render(*levels_.back());
            }
            else
            {
                Finish(0);
            }
            break;
        case VK_MENU:
        case VK_F10:
        case VK_TAB:
            Finish(0);
            break;
        default:
            break;
        }
    }

    void Finish(UINT result)
    {
        if (drag_.active)
        {
            ReleaseCapture();
        }
        drag_ = {};
        result_ = result;
        done_ = true;
    }

    struct DragState
    {
        bool pending = false;
        bool active = false;
        int level = -1;
        int dragIndex = -1;
        int insertIndex = -1;
        int rangeStart = -1;
        int rangeEnd = -1;
        POINT startPt{};
    };

    HWND owner_ = nullptr;
    MenuOptions options_;
    bool dark_ = false;
    const Palette* palette_ = nullptr;
    ComPtr<IDWriteTextFormat> text_;
    ComPtr<IDWriteTextFormat> wrappedText_;
    ComPtr<IDWriteTextFormat> header_;
    ComPtr<IDWriteTextFormat> folderTitle_;
    std::vector<std::unique_ptr<Level>> levels_;
    Pending pendingOpen_;
    Pending pendingClose_;
    DragState drag_;
    bool downInside_ = false;
    bool done_ = false;
    UINT result_ = 0;
};

} // namespace

UINT TrackMenu(HWND owner, const std::vector<MenuItem>& items, POINT anchor,
               const MenuOptions& options)
{
    if (items.empty() || !D2DFactory() || !DWFactory())
    {
        return 0;
    }
    MenuSession session(owner, options);
    return session.Run(items, anchor);
}

// ---------------------------------------------------------------------------
// Form
// ---------------------------------------------------------------------------

namespace
{

constexpr wchar_t kFormClass[] = L"LightDock_MacForm";
constexpr float kSidebarW = 196.0f;
constexpr float kFooterH = 58.0f;
constexpr float kTitleBandH = 54.0f;
constexpr float kSegmentBandH = 58.0f;
constexpr float kPagePadX = 26.0f;
constexpr float kRowPadX = 14.0f;
constexpr float kCardRadius = 10.0f;
constexpr float kMaxContentW = 620.0f;
constexpr UINT_PTR kAnimTimer = 1;

} // namespace

Form::~Form()
{
    Destroy();
    if (fieldBrush_)
    {
        DeleteObject(fieldBrush_);
    }
    if (editFont_)
    {
        DeleteObject(editFont_);
    }
    if (backDc_)
    {
        SelectObject(backDc_, backOld_);
        DeleteDC(backDc_);
    }
    if (backBitmap_)
    {
        DeleteObject(backBitmap_);
    }
}

int Form::AddPage(std::wstring title, wchar_t glyph, D2D1_COLOR_F tint)
{
    Page page;
    page.title = std::move(title);
    page.glyph = glyph;
    page.tint = tint;
    pages_.push_back(std::move(page));
    return static_cast<int>(pages_.size()) - 1;
}

void Form::AddSection(std::wstring title, std::wstring footnote)
{
    if (pages_.empty())
    {
        AddPage(L"");
    }
    Section section;
    section.title = std::move(title);
    section.footnote = std::move(footnote);
    pages_.back().sections.push_back(std::move(section));
}

Form::Section& Form::CurrentSection()
{
    if (pages_.empty() || pages_.back().sections.empty())
    {
        AddSection();
    }
    return pages_.back().sections.back();
}

Form::Control& Form::NewControl(Kind kind, std::wstring label)
{
    auto control = std::make_unique<Control>();
    control->kind = kind;
    control->label = std::move(label);
    Section& section = CurrentSection();
    control->page = static_cast<int>(pages_.size()) - 1;
    if (kind == Kind::Header || kind == Kind::Paragraph || kind == Kind::DropZone)
    {
        section.plain = true;
    }
    section.rows.push_back(control.get());
    controls_.push_back(std::move(control));
    return *controls_.back();
}

Form::Control& Form::AddSwitch(std::wstring label, bool* value,
                               std::wstring sublabel)
{
    Control& control = NewControl(Kind::Switch, std::move(label));
    control.boolValue = value;
    control.sublabel = std::move(sublabel);
    control.knob = value && *value ? 1.0f : 0.0f;
    return control;
}

Form::Control& Form::AddSlider(std::wstring label, int* value, int minimum,
                               int maximum,
                               std::function<std::wstring(int)> format,
                               int step)
{
    Control& control = NewControl(Kind::Slider, std::move(label));
    control.intValue = value;
    control.minimum = minimum;
    control.maximum = std::max(maximum, minimum + 1);
    control.format = std::move(format);
    control.step = std::max(1, step);
    return control;
}

Form::Control& Form::AddChoice(std::wstring label, int* value,
                               std::vector<std::wstring> options)
{
    Control& control = NewControl(Kind::Choice, std::move(label));
    control.intValue = value;
    control.options = std::move(options);
    return control;
}

Form::Control& Form::AddColor(std::wstring label, COLORREF* value,
                              std::function<std::wstring()> caption)
{
    Control& control = NewControl(Kind::Color, std::move(label));
    control.colorValue = value;
    control.caption = std::move(caption);
    return control;
}

Form::Control& Form::AddEdit(std::wstring label, std::wstring* value,
                             std::wstring buttonText,
                             std::function<void()> onButton)
{
    Control& control = NewControl(Kind::Edit, std::move(label));
    control.textValue = value;
    control.buttonText = std::move(buttonText);
    control.onButton = std::move(onButton);
    return control;
}

Form::Control& Form::AddInfo(std::wstring label,
                             std::function<std::wstring()> value)
{
    Control& control = NewControl(Kind::Info, std::move(label));
    control.caption = std::move(value);
    return control;
}

Form::Control& Form::AddHeader(std::function<IWICBitmapSource*()> image,
                               std::function<std::wstring()> title,
                               std::function<std::wstring()> subtitle,
                               float imageSize)
{
    Control& control = NewControl(Kind::Header, L"");
    control.image = std::move(image);
    control.dynamicLabel = std::move(title);
    control.caption = std::move(subtitle);
    control.imageSize = imageSize;
    return control;
}

Form::Control& Form::AddParagraph(std::wstring text)
{
    return NewControl(Kind::Paragraph, std::move(text));
}

Form::Control& Form::AddAction(std::wstring label, std::wstring buttonText,
                               std::function<void()> onButton,
                               std::wstring sublabel)
{
    Control& control = NewControl(Kind::Action, std::move(label));
    control.buttonText = std::move(buttonText);
    control.onButton = std::move(onButton);
    control.sublabel = std::move(sublabel);
    return control;
}

Form::Control& Form::AddDisclosure(
    std::wstring label, bool* expanded,
    std::function<void(D2D1_COLOR_F& top, bool& useMid,
                       D2D1_COLOR_F& mid, D2D1_COLOR_F& bottom)> preview)
{
    Control& control = NewControl(Kind::Disclosure, std::move(label));
    control.boolValue = expanded;
    control.gradientPreview = std::move(preview);
    return control;
}

Form::Control& Form::AddItemList(std::wstring emptyText,
                                 std::function<std::vector<ListItem>()> provider,
                                 std::function<void(size_t)> onRemove)
{
    Control& control = NewControl(Kind::ItemList, L"");
    control.emptyText = std::move(emptyText);
    control.listProvider = std::move(provider);
    control.onListRemove = std::move(onRemove);
    return control;
}

Form::Control& Form::AddIconGrid(std::wstring emptyText,
                                 std::function<std::vector<GridIcon>()> provider,
                                 std::function<void(size_t)> onSelect,
                                 std::function<void(size_t)> onRemove)
{
    Control& control = NewControl(Kind::IconGrid, L"");
    control.emptyText = std::move(emptyText);
    control.gridProvider = std::move(provider);
    control.onGridSelect = std::move(onSelect);
    control.onGridRemove = std::move(onRemove);
    return control;
}

Form::Control& Form::AddDropZone(std::wstring title,
                                 std::wstring subtitle,
                                 std::function<void()> onClick)
{
    Control& control = NewControl(Kind::DropZone, std::move(title));
    control.sublabel = std::move(subtitle);
    control.onButton = std::move(onClick);
    control.acceptDropHighlight = true;
    return control;
}

void Form::AddButton(int id, std::wstring text, ButtonRole role,
                     bool alignLeft)
{
    Button button;
    button.id = id;
    button.text = std::move(text);
    button.role = role;
    button.alignLeft = alignLeft;
    buttons_.push_back(std::move(button));
}

// --- lifetime ---------------------------------------------------------------

void Form::CreateTextFormats()
{
    body_ = MakeFormat(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    bodyRight_ = MakeFormat(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (bodyRight_)
    {
        bodyRight_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    small_ = MakeFormat(11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    sectionTitle_ = MakeFormat(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    pageTitle_ = MakeFormat(19.0f, DWRITE_FONT_WEIGHT_BOLD);
    headerTitle_ = MakeFormat(16.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    buttonText_ = MakeFormat(13.0f, DWRITE_FONT_WEIGHT_NORMAL);
    if (buttonText_)
    {
        buttonText_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    glyph_ = MakeFormat(12.0f, DWRITE_FONT_WEIGHT_NORMAL, false,
                        IconFontFamily());
    if (glyph_)
    {
        glyph_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    wrap_ = MakeFormat(12.5f, DWRITE_FONT_WEIGHT_NORMAL, true);
}

void Form::CreateEditFonts()
{
    if (editFont_)
    {
        DeleteObject(editFont_);
    }
    editFont_ = CreateFontW(
        -static_cast<int>(std::lround(13.0f * scale_)), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        L"Segoe UI");

    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, editFont_);
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    editLineHeight_ = std::max(8, static_cast<int>(metrics.tmHeight));

    for (auto& control : controls_)
    {
        if (control->edit)
        {
            SendMessageW(control->edit, WM_SETFONT,
                         reinterpret_cast<WPARAM>(editFont_), TRUE);
        }
    }
}

class Form::DropTarget final : public IDropTarget
{
public:
    explicit DropTarget(Form* owner) : owner_(owner)
    {
    }

    void Detach()
    {
        owner_ = nullptr;
        hasFiles_ = false;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject)
        {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IDropTarget)
        {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&refCount_));
    }

    IFACEMETHODIMP_(ULONG) Release() override
    {
        const ULONG count = static_cast<ULONG>(InterlockedDecrement(&refCount_));
        if (count == 0)
        {
            delete this;
        }
        return count;
    }

    IFACEMETHODIMP DragEnter(IDataObject* pDataObj, DWORD /*grfKeyState*/,
                             POINTL /*pt*/, DWORD* pdwEffect) override
    {
        const bool allowed = owner_ && owner_->onDropFiles
            && (!owner_->canDropFiles || owner_->canDropFiles());
        hasFiles_ = allowed && HasFileDrop(pDataObj);
        if (owner_)
        {
            owner_->SetDragHover(hasFiles_);
        }
        if (pdwEffect)
        {
            *pdwEffect = hasFiles_ ? PreferredEffect(*pdwEffect) : DROPEFFECT_NONE;
        }
        return S_OK;
    }

    IFACEMETHODIMP DragOver(DWORD /*grfKeyState*/, POINTL /*pt*/,
                            DWORD* pdwEffect) override
    {
        if (pdwEffect)
        {
            *pdwEffect = hasFiles_ ? PreferredEffect(*pdwEffect) : DROPEFFECT_NONE;
        }
        return S_OK;
    }

    IFACEMETHODIMP DragLeave() override
    {
        hasFiles_ = false;
        if (owner_)
        {
            owner_->SetDragHover(false);
        }
        return S_OK;
    }

    IFACEMETHODIMP Drop(IDataObject* pDataObj, DWORD /*grfKeyState*/,
                        POINTL /*pt*/, DWORD* pdwEffect) override
    {
        Form* owner = owner_;
        const bool accept = hasFiles_ && owner && owner->onDropFiles;
        hasFiles_ = false;
        if (owner)
        {
            owner->SetDragHover(false);
        }
        if (!accept)
        {
            if (pdwEffect)
            {
                *pdwEffect = DROPEFFECT_NONE;
            }
            return S_OK;
        }
        std::vector<std::wstring> paths = ExtractPaths(pDataObj);
        if (pdwEffect)
        {
            *pdwEffect = paths.empty() ? DROPEFFECT_NONE
                                       : PreferredEffect(*pdwEffect);
        }
        if (!paths.empty())
        {
            owner->HandleDropPaths(std::move(paths));
        }
        return S_OK;
    }

private:
    static DWORD PreferredEffect(DWORD allowed)
    {
        if (allowed & DROPEFFECT_COPY)
        {
            return DROPEFFECT_COPY;
        }
        if (allowed & DROPEFFECT_LINK)
        {
            return DROPEFFECT_LINK;
        }
        if (allowed & DROPEFFECT_MOVE)
        {
            return DROPEFFECT_MOVE;
        }
        return DROPEFFECT_COPY;
    }

    static bool HasFileDrop(IDataObject* dataObj)
    {
        if (!dataObj)
        {
            return false;
        }
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return dataObj->QueryGetData(&fmt) == S_OK;
    }

    static std::vector<std::wstring> ExtractPaths(IDataObject* dataObj)
    {
        std::vector<std::wstring> paths;
        if (!dataObj)
        {
            return paths;
        }
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (FAILED(dataObj->GetData(&fmt, &stg))
            || stg.tymed != TYMED_HGLOBAL || !stg.hGlobal)
        {
            return paths;
        }
        HDROP drop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
        if (drop)
        {
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
            for (UINT i = 0; i < count; ++i)
            {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (len > 0)
                {
                    std::wstring path(len + 1, L'\0');
                    DragQueryFileW(drop, i, path.data(), len + 1);
                    path.resize(len);
                    paths.push_back(std::move(path));
                }
            }
            GlobalUnlock(stg.hGlobal);
        }
        ReleaseStgMedium(&stg);
        return paths;
    }

    LONG refCount_ = 1;
    Form* owner_ = nullptr;
    bool hasFiles_ = false;
};

void Form::SetDragHover(bool active)
{
    if (dragHover_ == active)
    {
        return;
    }
    dragHover_ = active;
    if (hwnd_)
    {
        Invalidate();
    }
}

void Form::HandleDropPaths(std::vector<std::wstring> paths)
{
    if (canDropFiles && !canDropFiles())
    {
        return;
    }
    if (onDropFiles && !paths.empty())
    {
        onDropFiles(paths);
        Refresh();
    }
}

void Form::HandlePaste()
{
    if (!onPaste)
    {
        return;
    }
    if (canPaste && !canPaste())
    {
        return;
    }
    onPaste();
    Refresh();
}

bool Form::Create(const Options& options)
{
    options_ = options;
    if (pages_.empty())
    {
        AddPage(L"");
    }
    if (!D2DFactory() || !DWFactory())
    {
        return false;
    }

    static bool registered = false;
    if (!registered)
    {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.style = CS_DBLCLKS;
        windowClass.lpfnWndProc = &Form::WindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = kFormClass;
        RegisterClassExW(&windowClass);
        registered = true;
    }

    dark_ = SystemUsesDarkTheme();
    palette_ = &GetPalette(dark_);
    fieldBrush_ = CreateSolidBrush(ToColorRef(palette_->fieldBg));
    CreateTextFormats();

    RECT work = options.center;
    if (work.right <= work.left || work.bottom <= work.top)
    {
        HMONITOR monitor = MonitorFromWindow(options.owner,
                                             MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        GetMonitorInfoW(monitor, &info);
        work = info.rcWork;
    }
    HMONITOR monitor = MonitorFromRect(&work, MONITOR_DEFAULTTONEAREST);
    const int dpi = DpiForMonitor(monitor);
    scale_ = static_cast<float>(dpi) / 96.0f;

    width_ = options.width;
    height_ = options.height > 0.0f ? options.height : 2000.0f;
    if (options.height <= 0.0f)
    {
        for (Page& page : pages_)
        {
            LayoutPage(page);
        }
        float content = 0.0f;
        for (const Page& page : pages_)
        {
            content = std::max(content, page.contentHeight);
        }
        height_ = content + (buttons_.empty() ? 0.0f : kFooterH)
            + Viewport().top;
        options_.height = height_;
    }

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU
        | WS_CLIPCHILDREN;
    const DWORD exStyle = options.icon ? 0 : WS_EX_DLGMODALFRAME;
    RECT frame{0, 0, static_cast<LONG>(std::lround(Px(width_))),
               static_cast<LONG>(std::lround(Px(height_)))};
    AdjustForDpi(frame, style, exStyle, dpi);
    const int w = frame.right - frame.left;
    const int h = frame.bottom - frame.top;
    const int workW = static_cast<int>(work.right - work.left);
    const int workH = static_cast<int>(work.bottom - work.top);
    const int x = static_cast<int>(work.left) + (workW - w) / 2;
    const int y = static_cast<int>(work.top) + std::max(0, (workH - h) / 2);

    hwnd_ = CreateWindowExW(exStyle, kFormClass, options.title.c_str(), style,
                            x, y, w, h, options.owner, nullptr,
                            options.instance ? options.instance
                                             : GetModuleHandleW(nullptr),
                            this);
    if (!hwnd_)
    {
        return false;
    }

    if (options.icon)
    {
        SendMessageW(hwnd_, WM_SETICON, ICON_SMALL,
                     reinterpret_cast<LPARAM>(options.icon));
        SendMessageW(hwnd_, WM_SETICON, ICON_BIG,
                     reinterpret_cast<LPARAM>(options.icon));
    }

    // The window may have landed on a monitor with another DPI.
    const int actualDpi = DpiForWindow(hwnd_);
    if (actualDpi != dpi)
    {
        scale_ = static_cast<float>(actualDpi) / 96.0f;
        RECT resized{0, 0, static_cast<LONG>(std::lround(Px(width_))),
                     static_cast<LONG>(std::lround(Px(height_)))};
        AdjustForDpi(resized, style, exStyle, actualDpi);
        SetWindowPos(hwnd_, nullptr, 0, 0, resized.right - resized.left,
                     resized.bottom - resized.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    const D2D1_RENDER_TARGET_PROPERTIES properties =
        D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_IGNORE),
            96.0f * scale_, 96.0f * scale_);
    if (FAILED(D2DFactory()->CreateDCRenderTarget(&properties, &target_))
        || FAILED(target_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0),
                                                 &brush_)))
    {
        Destroy();
        return false;
    }

    CreateEditFonts();
    for (auto& control : controls_)
    {
        if (control->kind != Kind::Edit)
        {
            continue;
        }
        DWORD editStyle = WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP;
        if (control->readOnly)
        {
            editStyle |= ES_READONLY;
        }
        control->edit = CreateWindowExW(
            0, L"EDIT", control->textValue ? control->textValue->c_str() : L"",
            editStyle, 0, 0, 10, 10, hwnd_, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        if (control->edit)
        {
            SendMessageW(control->edit, WM_SETFONT,
                         reinterpret_cast<WPARAM>(editFont_), TRUE);
            SendMessageW(control->edit, EM_SETMARGINS,
                         EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
            SetWindowSubclass(control->edit, &Form::EditSubclassProc, 1,
                              reinterpret_cast<DWORD_PTR>(this));
        }
    }

    ApplyWindowChrome(hwnd_, *palette_);
    if (onDropFiles)
    {
        dropTarget_ = new DropTarget(this);
        if (FAILED(RegisterDragDrop(hwnd_, dropTarget_)))
        {
            dropTarget_->Detach();
            dropTarget_->Release();
            dropTarget_ = nullptr;
            DragAcceptFiles(hwnd_, TRUE);
        }
    }
    Layout();
    SelectPage(std::clamp(page_, 0, static_cast<int>(pages_.size()) - 1));
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    return true;
}

void Form::Destroy()
{
    dragHover_ = false;
    if (hwnd_)
    {
        HWND hwnd = hwnd_;
        if (dropTarget_)
        {
            RevokeDragDrop(hwnd);
            dropTarget_->Detach();
            dropTarget_->Release();
            dropTarget_ = nullptr;
        }
        if (timerRunning_)
        {
            KillTimer(hwnd, kAnimTimer);
            timerRunning_ = false;
        }
        DestroyWindow(hwnd);
        hwnd_ = nullptr;
    }
    else if (dropTarget_)
    {
        dropTarget_->Detach();
        dropTarget_->Release();
        dropTarget_ = nullptr;
    }
    for (auto& control : controls_)
    {
        control->edit = nullptr;
        control->cachedBitmap.Reset();
        control->cachedSource = nullptr;
        control->listBitmaps.clear();
        control->listBitmapKeys.clear();
        control->gridBitmaps.clear();
        control->gridBitmapKeys.clear();
    }
}

void Form::SelectPage(int page)
{
    if (page < 0 || page >= static_cast<int>(pages_.size()))
    {
        return;
    }
    page_ = page;
    if (focus_.target == Target::Control
        || focus_.target == Target::ControlButton
        || focus_.target == Target::ControlSecondaryButton)
    {
        focus_ = Hit{};
    }
    if (hwnd_)
    {
        if (GetFocus() && GetParent(GetFocus()) == hwnd_)
        {
            SetFocus(hwnd_);
        }
        PositionEdits();
        Invalidate();
    }
}

void Form::Refresh()
{
    for (auto& control : controls_)
    {
        if (control->kind == Kind::Switch && control->boolValue)
        {
            control->knob = *control->boolValue ? 1.0f : 0.0f;
        }
    }
    if (hwnd_)
    {
        Layout();
    }
    SyncEditsFromValues();
    PositionEdits();
    Invalidate();
}

void Form::SetText(Control& control, const std::wstring& text)
{
    if (control.textValue)
    {
        *control.textValue = text;
    }
    if (control.edit)
    {
        syncing_ = true;
        SetWindowTextW(control.edit, text.c_str());
        syncing_ = false;
    }
    Invalidate();
}

void Form::SyncEditsFromValues()
{
    syncing_ = true;
    for (auto& control : controls_)
    {
        if (control->edit && control->textValue)
        {
            const int len = GetWindowTextLengthW(control->edit);
            std::wstring current(static_cast<size_t>(len) + 1, L'\0');
            const int written = GetWindowTextW(
                control->edit, current.data(), len + 1);
            current.resize(written > 0 ? static_cast<size_t>(written) : 0);
            if (current != *control->textValue)
            {
                SetWindowTextW(control->edit, control->textValue->c_str());
            }
        }
    }
    syncing_ = false;
}

// --- layout -----------------------------------------------------------------

D2D1_RECT_F Form::Viewport() const
{
    float left = 0.0f;
    float top = 0.0f;
    if (options_.navigation == Navigation::Sidebar)
    {
        left = kSidebarW;
        top = kTitleBandH;
    }
    else if (options_.navigation == Navigation::Segmented)
    {
        top = kSegmentBandH;
    }
    const float bottom = height_ - (buttons_.empty() ? 0.0f : kFooterH);
    return D2D1::RectF(left, top, width_, std::max(top, bottom));
}

float Form::MeasureWidth(const std::wstring& text, IDWriteTextFormat* format)
{
    ComPtr<IDWriteTextLayout> layout;
    if (text.empty() || !format
        || FAILED(DWFactory()->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, 4000.0f,
            200.0f, &layout)))
    {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    return std::ceil(metrics.widthIncludingTrailingWhitespace);
}

float Form::MeasureHeight(const std::wstring& text, IDWriteTextFormat* format,
                          float width)
{
    ComPtr<IDWriteTextLayout> layout;
    if (text.empty() || !format
        || FAILED(DWFactory()->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format,
            std::max(1.0f, width), 4000.0f, &layout)))
    {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    return std::ceil(metrics.height);
}

namespace
{

D2D1_RECT_F GridTileRect(const Form::Control& c, size_t idx)
{
    const int cols = std::max(1, c.gridColumns);
    const float rowW = static_cast<float>(cols) * c.gridTileSize
        + static_cast<float>(cols - 1) * c.gridGap;
    const float startX = c.row.left
        + std::max(12.0f, (Width(c.row) - rowW) * 0.5f);
    const float startY = c.row.top + 12.0f;
    const int col = static_cast<int>(idx) % cols;
    const int row = static_cast<int>(idx) / cols;
    const float x = startX + static_cast<float>(col) * (c.gridTileSize + c.gridGap);
    const float y = startY + static_cast<float>(row) * (c.gridTileSize + c.gridGap);
    return D2D1::RectF(x, y, x + c.gridTileSize, y + c.gridTileSize);
}

D2D1_RECT_F GridRemoveRect(const D2D1_RECT_F& tile)
{
    return D2D1::RectF(tile.right - 16.0f, tile.top + 2.0f,
                       tile.right - 2.0f, tile.top + 16.0f);
}

} // namespace

void Form::LayoutPage(Page& page)
{
    const D2D1_RECT_F viewport = Viewport();
    const float available = Width(viewport) - 2.0f * kPagePadX;
    const float innerW = std::min(available, kMaxContentW);
    const float x0 = (Width(viewport) - innerW) * 0.5f;
    float y = options_.navigation == Navigation::None ? 22.0f : 6.0f;

    for (Section& section : page.sections)
    {
        bool anyVisible = false;
        for (Control* control : section.rows)
        {
            if (IsVisible(*control))
            {
                anyVisible = true;
                break;
            }
        }
        if (!anyVisible)
        {
            section.titleRect = D2D1::RectF();
            section.card = D2D1::RectF();
            for (Control* control : section.rows)
            {
                control->row = D2D1::RectF();
                control->box = D2D1::RectF();
            }
            continue;
        }

        if (!section.title.empty())
        {
            section.titleRect = D2D1::RectF(x0 + 4.0f, y, x0 + innerW, y + 18.0f);
            y += 24.0f;
        }

        const float cardTop = y;
        for (Control* control : section.rows)
        {
            Control& c = *control;
            if (!IsVisible(c))
            {
                c.row = D2D1::RectF();
                c.box = D2D1::RectF();
                continue;
            }
            float h = 40.0f;
            switch (c.kind)
            {
            case Kind::Slider: h = 44.0f; break;
            case Kind::Edit: h = 46.0f; break;
            case Kind::Action: h = 40.0f; break;
            case Kind::Disclosure: h = 40.0f; break;
            case Kind::ItemList:
            {
                c.listCache = c.listProvider ? c.listProvider()
                                             : std::vector<ListItem>{};
                const bool hasDropFooter = c.dynamicDropFooter
                    && !c.dynamicDropFooter().empty();
                h = c.listCache.empty()
                    ? 114.0f
                    : static_cast<float>(c.listCache.size()) * 42.0f
                        + (hasDropFooter ? 52.0f : 0.0f);
                break;
            }
            case Kind::IconGrid:
            {
                c.gridCache = c.gridProvider ? c.gridProvider()
                                             : std::vector<GridIcon>{};
                const float availW = std::max(1.0f, innerW - 24.0f);
                const int cols = std::max(1, static_cast<int>(std::floor(
                    (availW + c.gridGap) / (c.gridTileSize + c.gridGap))));
                c.gridColumns = cols;
                if (c.gridCache.empty())
                {
                    h = 114.0f;
                }
                else
                {
                    const int rows = static_cast<int>(
                        (c.gridCache.size() + static_cast<size_t>(cols) - 1)
                        / static_cast<size_t>(cols));
                    h = 24.0f + static_cast<float>(rows) * c.gridTileSize
                        + static_cast<float>(std::max(0, rows - 1)) * c.gridGap;
                }
                break;
            }
            case Kind::DropZone: h = 104.0f; break;
            case Kind::Header: h = c.imageSize + 16.0f; break;
            case Kind::Paragraph:
                h = MeasureHeight(c.label, wrap_.Get(), innerW - 8.0f) + 10.0f;
                break;
            default: break;
            }
            if (c.kind != Kind::DropZone && !c.sublabel.empty())
            {
                h += 14.0f;
            }

            c.row = D2D1::RectF(x0, y, x0 + innerW, y + h);
            const float right = c.row.right - kRowPadX;
            const float cy = (c.row.top + c.row.bottom) * 0.5f;
            const float labelW = MeasureWidth(c.label, body_.Get());
            const float labelRight = c.row.left + kRowPadX + labelW;

            switch (c.kind)
            {
            case Kind::Switch:
                c.box = D2D1::RectF(right - 38.0f, cy - 11.0f, right, cy + 11.0f);
                break;
            case Kind::Slider:
            {
                const float valueW = 58.0f;
                const float trackRight = right - valueW - 10.0f;
                const float trackW = std::clamp(
                    trackRight - labelRight - 24.0f, 90.0f, 230.0f);
                c.box = D2D1::RectF(trackRight - trackW, cy - 11.0f,
                                    trackRight, cy + 11.0f);
                break;
            }
            case Kind::Choice:
            {
                float optionW = 0.0f;
                for (const std::wstring& option : c.options)
                {
                    optionW = std::max(optionW, MeasureWidth(option, body_.Get()));
                }
                const float w = std::clamp(optionW + 44.0f, 110.0f, 300.0f);
                c.box = D2D1::RectF(right - w, cy - 12.0f, right, cy + 12.0f);
                break;
            }
            case Kind::Color:
                c.box = D2D1::RectF(right - 46.0f, cy - 12.0f, right, cy + 12.0f);
                break;
            case Kind::Edit:
            {
                float rightEdge = right;
                float fieldRight = right;
                if (!c.buttonText.empty())
                {
                    const float bw = std::max(
                        76.0f, MeasureWidth(c.buttonText, buttonText_.Get())
                                   + 28.0f);
                    c.button = D2D1::RectF(rightEdge - bw, cy - 13.0f, rightEdge,
                                           cy + 13.0f);
                    rightEdge = c.button.left - 6.0f;
                    fieldRight = c.button.left - 8.0f;
                }
                else
                {
                    c.button = {};
                }
                if (!c.secondaryButtonText.empty())
                {
                    const float sbw = std::max(
                        76.0f,
                        MeasureWidth(c.secondaryButtonText, buttonText_.Get())
                            + 22.0f);
                    c.secondaryButton = D2D1::RectF(
                        rightEdge - sbw, cy - 13.0f, rightEdge, cy + 13.0f);
                    fieldRight = c.secondaryButton.left - 8.0f;
                }
                else
                {
                    c.secondaryButton = {};
                }
                c.box = D2D1::RectF(
                    c.row.left + kRowPadX + 96.0f, cy - 14.0f,
                    std::max(c.row.left + kRowPadX + 120.0f, fieldRight),
                    cy + 14.0f);
                break;
            }
            case Kind::Disclosure:
                c.box = D2D1::RectF(
                    right - (c.gradientPreview ? 66.0f : 24.0f),
                    cy - 11.0f, right, cy + 11.0f);
                break;
            case Kind::Action:
            {
                const float bw = std::max(
                    84.0f, MeasureWidth(c.buttonText, buttonText_.Get()) + 28.0f);
                c.button = D2D1::RectF(right - bw, cy - 13.0f, right, cy + 13.0f);
                if (!c.secondaryButtonText.empty())
                {
                    const float sbw = std::max(
                        84.0f,
                        MeasureWidth(c.secondaryButtonText, buttonText_.Get())
                            + 24.0f);
                    c.secondaryButton = D2D1::RectF(
                        c.button.left - 8.0f - sbw, cy - 13.0f,
                        c.button.left - 8.0f, cy + 13.0f);
                    c.box = D2D1::RectF(c.secondaryButton.left, c.button.top,
                                        c.button.right, c.button.bottom);
                }
                else
                {
                    c.secondaryButton = {};
                    c.box = c.button;
                }
                break;
            }
            case Kind::ItemList:
            case Kind::IconGrid:
            case Kind::DropZone:
                c.box = c.row;
                break;
            case Kind::Header:
                c.box = D2D1::RectF(c.row.left + 4.0f, c.row.top + 8.0f,
                                    c.row.left + 4.0f + c.imageSize,
                                    c.row.top + 8.0f + c.imageSize);
                break;
            default:
                c.box = D2D1::RectF(right, cy, right, cy);
                break;
            }
            y += h;
        }

        section.card = D2D1::RectF(x0, cardTop, x0 + innerW, y);
        if (!section.footnote.empty())
        {
            const float fh = MeasureHeight(section.footnote, small_.Get(),
                                           innerW - 8.0f);
            section.footRect = D2D1::RectF(x0 + 4.0f, y + 7.0f,
                                           x0 + innerW - 4.0f, y + 7.0f + fh);
            y += 7.0f + fh;
        }
        y += 22.0f;
    }

    page.contentHeight = y - 22.0f + 22.0f;
}

void Form::Layout()
{
    if (!hwnd_)
    {
        return;
    }
    RECT client{};
    GetClientRect(hwnd_, &client);
    width_ = Dip(static_cast<float>(client.right));
    height_ = Dip(static_cast<float>(client.bottom));

    if (options_.navigation == Navigation::Sidebar)
    {
        float y = 12.0f;
        for (Page& page : pages_)
        {
            page.nav = D2D1::RectF(10.0f, y, kSidebarW - 10.0f, y + 32.0f);
            y += 34.0f;
        }
    }
    else if (options_.navigation == Navigation::Segmented)
    {
        float segmentW = 0.0f;
        for (const Page& page : pages_)
        {
            segmentW = std::max(segmentW,
                                MeasureWidth(page.title, buttonText_.Get()) + 36.0f);
        }
        const float total = segmentW * static_cast<float>(pages_.size());
        float x = (width_ - total) * 0.5f;
        for (Page& page : pages_)
        {
            page.nav = D2D1::RectF(x, 16.0f, x + segmentW, 42.0f);
            x += segmentW;
        }
    }

    const float buttonY = height_ - kFooterH + (kFooterH - 28.0f) * 0.5f;
    float right = width_ - 20.0f;
    for (auto it = buttons_.rbegin(); it != buttons_.rend(); ++it)
    {
        if (it->alignLeft)
        {
            continue;
        }
        const float w = std::max(88.0f,
                                 MeasureWidth(it->text, buttonText_.Get()) + 34.0f);
        it->rect = D2D1::RectF(right - w, buttonY, right, buttonY + 28.0f);
        right -= w + 10.0f;
    }
    float left = options_.navigation == Navigation::Sidebar
        ? kSidebarW + 20.0f : 20.0f;
    for (Button& button : buttons_)
    {
        if (!button.alignLeft)
        {
            continue;
        }
        const float w = std::max(88.0f,
                                 MeasureWidth(button.text, buttonText_.Get()) + 34.0f);
        button.rect = D2D1::RectF(left, buttonY, left + w, buttonY + 28.0f);
        left += w + 10.0f;
    }

    for (Page& page : pages_)
    {
        LayoutPage(page);
        SetScroll(page, page.scroll);
    }
    PositionEdits();
}

float Form::PageOffset(const Page& page) const
{
    return Viewport().top - page.scroll;
}

D2D1_RECT_F Form::ToClient(const Page& page, const D2D1_RECT_F& rect) const
{
    const D2D1_RECT_F viewport = Viewport();
    return Offset(rect, viewport.left, PageOffset(page));
}

void Form::PositionEdits()
{
    if (!hwnd_)
    {
        return;
    }
    const D2D1_RECT_F viewport = Viewport();
    for (auto& control : controls_)
    {
        if (!control->edit)
        {
            continue;
        }
        const Page& page = pages_[control->page];
        const D2D1_RECT_F field = ToClient(page, control->box);
        const bool visible = control->page == page_
            && field.top >= viewport.top - 0.5f
            && field.bottom <= viewport.bottom + 0.5f;

        const int left = static_cast<int>(std::lround(Px(field.left + 9.0f)));
        const int right = static_cast<int>(std::lround(Px(field.right - 9.0f)));
        const int centre = static_cast<int>(std::lround(
            Px((field.top + field.bottom) * 0.5f)));
        const int top = centre - editLineHeight_ / 2;

        EnableWindow(control->edit, IsEnabled(*control) ? TRUE : FALSE);
        SetWindowPos(control->edit, nullptr, left, top,
                     std::max(1, right - left), editLineHeight_,
                     SWP_NOZORDER | SWP_NOACTIVATE
                         | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        if (!visible && GetFocus() == control->edit)
        {
            SetFocus(hwnd_);
        }
    }
}

void Form::UpdateTheme()
{
    dark_ = SystemUsesDarkTheme();
    palette_ = &GetPalette(dark_);
    if (fieldBrush_)
    {
        DeleteObject(fieldBrush_);
    }
    fieldBrush_ = CreateSolidBrush(ToColorRef(palette_->fieldBg));
    ApplyWindowChrome(hwnd_, *palette_);
    RedrawWindow(hwnd_, nullptr, nullptr,
                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

// --- drawing helpers ---------------------------------------------------------

void Form::FillRound(const D2D1_RECT_F& rect, float radius,
                     const D2D1_COLOR_F& color)
{
    brush_->SetColor(color);
    target_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius),
                                  brush_.Get());
}

void Form::StrokeRound(const D2D1_RECT_F& rect, float radius,
                       const D2D1_COLOR_F& color, float width)
{
    const float w = width / scale_;
    brush_->SetColor(color);
    target_->DrawRoundedRectangle(
        D2D1::RoundedRect(Inflate(rect, -w * 0.5f, -w * 0.5f), radius, radius),
        brush_.Get(), w);
}

void Form::FillRect(const D2D1_RECT_F& rect, const D2D1_COLOR_F& color)
{
    brush_->SetColor(color);
    target_->FillRectangle(rect, brush_.Get());
}

void Form::Line(float x0, float y0, float x1, float y1,
                const D2D1_COLOR_F& color, float width)
{
    brush_->SetColor(color);
    target_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1),
                      brush_.Get(), width / scale_);
}

void Form::Text(const std::wstring& text, IDWriteTextFormat* format,
                const D2D1_RECT_F& rect, const D2D1_COLOR_F& color,
                DWRITE_TEXT_ALIGNMENT align)
{
    if (text.empty() || !format)
    {
        return;
    }
    const DWRITE_TEXT_ALIGNMENT previous = format->GetTextAlignment();
    if (previous != align)
    {
        format->SetTextAlignment(align);
    }
    brush_->SetColor(color);
    target_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), format,
                      rect, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (previous != align)
    {
        format->SetTextAlignment(previous);
    }
}

void Form::DrawFocusRing(const D2D1_RECT_F& rect, float radius)
{
    brush_->SetColor(Fade(palette_->accent, 0.45f));
    target_->DrawRoundedRectangle(
        D2D1::RoundedRect(Inflate(rect, 2.0f, 2.0f), radius + 2.0f,
                          radius + 2.0f),
        brush_.Get(), 3.0f);
}

bool Form::IsEnabled(const Control& control) const
{
    return !control.enabled || control.enabled();
}

bool Form::IsVisible(const Control& control) const
{
    return !control.visible || control.visible();
}

// --- painting ------------------------------------------------------------------

void Form::Paint()
{
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd_, &ps);
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int w = std::max(1, static_cast<int>(client.right));
    const int h = std::max(1, static_cast<int>(client.bottom));

    if (!backDc_ || w != backWidth_ || h != backHeight_)
    {
        if (backDc_)
        {
            SelectObject(backDc_, backOld_);
            DeleteDC(backDc_);
        }
        if (backBitmap_)
        {
            DeleteObject(backBitmap_);
        }
        backDc_ = CreateCompatibleDC(dc);
        backBitmap_ = CreateCompatibleBitmap(dc, w, h);
        backOld_ = SelectObject(backDc_, backBitmap_);
        backWidth_ = w;
        backHeight_ = h;
    }

    RECT bind{0, 0, w, h};
    if (target_ && SUCCEEDED(target_->BindDC(backDc_, &bind)))
    {
        target_->BeginDraw();
        Draw();
        if (target_->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET))
        {
            brush_.Reset();
            target_.Reset();
            const D2D1_RENDER_TARGET_PROPERTIES properties =
                D2D1::RenderTargetProperties(
                    D2D1_RENDER_TARGET_TYPE_DEFAULT,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                      D2D1_ALPHA_MODE_IGNORE),
                    96.0f * scale_, 96.0f * scale_);
            if (SUCCEEDED(D2DFactory()->CreateDCRenderTarget(&properties,
                                                             &target_)))
            {
                target_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush_);
            }
            for (auto& control : controls_)
            {
                control->cachedBitmap.Reset();
                control->cachedSource = nullptr;
                control->listBitmaps.clear();
                control->listBitmapKeys.clear();
                control->gridBitmaps.clear();
                control->gridBitmapKeys.clear();
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    BitBlt(dc, 0, 0, w, h, backDc_, 0, 0, SRCCOPY);
    EndPaint(hwnd_, &ps);
}

void Form::Draw()
{
    const Palette& p = *palette_;
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    target_->Clear(p.windowBg);

    if (pages_.empty())
    {
        return;
    }
    Page& page = pages_[page_];
    const D2D1_RECT_F viewport = Viewport();

    if (options_.navigation == Navigation::Sidebar)
    {
        DrawSidebar();
        Text(page.title, pageTitle_.Get(),
             D2D1::RectF(viewport.left + kPagePadX, 10.0f,
                         viewport.right - kPagePadX, kTitleBandH - 6.0f),
             p.text);
    }
    else if (options_.navigation == Navigation::Segmented)
    {
        DrawSegmented();
    }

    if (page.scroll > 0.5f
        && options_.navigation != Navigation::None)
    {
        FillRect(D2D1::RectF(viewport.left, viewport.top - 1.0f / scale_,
                             viewport.right, viewport.top),
                 p.hairline);
    }

    target_->PushAxisAlignedClip(viewport, D2D1_ANTIALIAS_MODE_ALIASED);
    target_->SetTransform(
        D2D1::Matrix3x2F::Translation(viewport.left, PageOffset(page)));
    DrawPage(page);
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    target_->PopAxisAlignedClip();

    DrawScrollbar(page);
    DrawFooter();
}

void Form::DrawSidebar()
{
    const Palette& p = *palette_;
    FillRect(D2D1::RectF(0, 0, kSidebarW, height_), p.sidebarBg);
    FillRect(D2D1::RectF(kSidebarW - 1.0f / scale_, 0, kSidebarW, height_),
             p.hairline);

    for (size_t i = 0; i < pages_.size(); ++i)
    {
        const Page& page = pages_[i];
        const bool selected = static_cast<int>(i) == page_;
        const bool hovered = hover_.target == Target::Nav
            && hover_.index == static_cast<int>(i);
        if (selected)
        {
            FillRound(page.nav, 7.0f, p.accent);
        }
        else if (hovered)
        {
            FillRound(page.nav, 7.0f, p.hover);
        }

        const float cy = (page.nav.top + page.nav.bottom) * 0.5f;
        float textLeft = page.nav.left + 10.0f;
        if (page.glyph)
        {
            const D2D1_RECT_F tile = D2D1::RectF(page.nav.left + 7.0f, cy - 11.0f,
                                                 page.nav.left + 29.0f, cy + 11.0f);
            FillRound(tile, 6.0f, page.tint);
            const wchar_t glyph[2] = {page.glyph, 0};
            Text(glyph, glyph_.Get(), tile, D2D1::ColorF(1, 1, 1, 1),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            textLeft = tile.right + 10.0f;
        }
        Text(page.title, body_.Get(),
             D2D1::RectF(textLeft, page.nav.top, page.nav.right - 8.0f,
                         page.nav.bottom),
             selected ? p.onAccent : p.text);
    }
}

void Form::DrawSegmented()
{
    const Palette& p = *palette_;
    if (pages_.empty())
    {
        return;
    }
    const D2D1_RECT_F track = Inflate(
        D2D1::RectF(pages_.front().nav.left, pages_.front().nav.top,
                    pages_.back().nav.right, pages_.back().nav.bottom),
        2.0f, 2.0f);
    FillRound(track, 8.0f, p.fill);

    for (size_t i = 0; i < pages_.size(); ++i)
    {
        const Page& page = pages_[i];
        const bool selected = static_cast<int>(i) == page_;
        if (selected)
        {
            FillRound(Offset(page.nav, 0.0f, 0.5f), 6.0f, p.shadow);
            FillRound(page.nav, 6.0f, p.segmentSelected);
        }
        else if (i > 0 && static_cast<int>(i) != page_ + 1)
        {
            Line(page.nav.left, page.nav.top + 6.0f, page.nav.left,
                 page.nav.bottom - 6.0f, p.separator);
        }
        Text(page.title, buttonText_.Get(), page.nav, p.text,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

void Form::DrawPage(const Page& page)
{
    const Palette& p = *palette_;
    for (const Section& section : page.sections)
    {
        bool anyVisible = false;
        for (const Control* control : section.rows)
        {
            if (IsVisible(*control))
            {
                anyVisible = true;
                break;
            }
        }
        if (!anyVisible)
        {
            continue;
        }
        if (!section.title.empty())
        {
            Text(section.title, sectionTitle_.Get(), section.titleRect,
                 p.secondaryText);
        }
        if (!section.plain && !section.rows.empty())
        {
            if (!p.dark)
            {
                FillRound(Offset(section.card, 0.0f, 0.5f), kCardRadius,
                          Rgb(0, 0, 0, 0.03f));
            }
            FillRound(section.card, kCardRadius, p.card);
            StrokeRound(section.card, kCardRadius, p.cardBorder);
        }

        for (size_t i = 0; i < section.rows.size(); ++i)
        {
            Control& control = *section.rows[i];
            if (!IsVisible(control))
            {
                continue;
            }
            DrawControl(control);
            bool hasNextVisible = false;
            for (size_t j = i + 1; j < section.rows.size(); ++j)
            {
                if (IsVisible(*section.rows[j]))
                {
                    hasNextVisible = true;
                    break;
                }
            }
            if (!section.plain && hasNextVisible)
            {
                const Control* nextVisible = nullptr;
                for (size_t j = i + 1; j < section.rows.size(); ++j)
                {
                    if (IsVisible(*section.rows[j]))
                    {
                        nextVisible = section.rows[j];
                        break;
                    }
                }
                const float sepIndent = (control.indent > 0
                    && nextVisible && nextVisible->indent > 0)
                    ? static_cast<float>(control.indent) * 18.0f
                    : 0.0f;
                FillRect(D2D1::RectF(control.row.left + kRowPadX + sepIndent,
                                     control.row.bottom - 1.0f / scale_,
                                     control.row.right, control.row.bottom),
                         p.separator);
            }
        }

        if (!section.footnote.empty())
        {
            brush_->SetColor(p.secondaryText);
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(DWFactory()->CreateTextLayout(
                    section.footnote.c_str(),
                    static_cast<UINT32>(section.footnote.size()), small_.Get(),
                    Width(section.footRect), Height(section.footRect) + 4.0f,
                    &layout)))
            {
                layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                target_->DrawTextLayout(
                    D2D1::Point2F(section.footRect.left, section.footRect.top),
                    layout.Get(), brush_.Get());
            }
        }
    }
}

void Form::DrawControl(Control& c)
{
    const Palette& p = *palette_;
    const bool enabled = IsEnabled(c);
    const float a = enabled ? 1.0f : 0.4f;
    const float cy = (c.row.top + c.row.bottom) * 0.5f;
    const bool focused = focusVisible_ && focus_.index >= 0
        && focus_.target == Target::Control
        && controls_[focus_.index].get() == &c;
    const bool pressed = pressed_.target == Target::Control
        && pressed_.index >= 0 && controls_[pressed_.index].get() == &c;

    // --- nested indentation background & guide bar --------------------------
    const float indentPx = c.indent > 0
        ? static_cast<float>(c.indent) * 18.0f : 0.0f;
    if (c.indent > 0)
    {
        FillRect(c.row,
                 p.dark ? Rgb(0, 0, 0, 0.16f) : Rgb(0, 0, 0, 0.03f));
        const float barX = c.row.left + kRowPadX + 2.0f;
        FillRect(D2D1::RectF(barX, c.row.top, barX + 2.0f, c.row.bottom),
                 Fade(p.accent, 0.55f));
    }

    // --- label --------------------------------------------------------------
    if (c.kind != Kind::Header && c.kind != Kind::Paragraph
        && c.kind != Kind::ItemList && c.kind != Kind::IconGrid
        && c.kind != Kind::DropZone)
    {
        const float labelLeft = c.row.left + kRowPadX + indentPx;
        const float labelRight = c.kind == Kind::Info
            ? c.row.right - kRowPadX
            : std::max(labelLeft + 40.0f, c.box.left - 12.0f);
        const std::wstring labelText = c.dynamicLabel ? c.dynamicLabel() : c.label;
        const D2D1_COLOR_F labelColor = Fade(p.text, c.indent > 0 ? a * 0.88f : a);
        if (c.sublabel.empty())
        {
            Text(labelText, body_.Get(),
                 D2D1::RectF(labelLeft, c.row.top,
                             c.kind == Kind::Edit ? c.box.left - 8.0f : labelRight,
                             c.row.bottom),
                 labelColor);
        }
        else
        {
            Text(labelText, body_.Get(),
                 D2D1::RectF(labelLeft, cy - 18.0f, labelRight,
                             cy + 1.0f),
                 labelColor);
            Text(c.sublabel, small_.Get(),
                 D2D1::RectF(labelLeft, cy + 1.0f, labelRight,
                             cy + 18.0f),
                 Fade(p.secondaryText, a));
        }
    }

    switch (c.kind)
    {
    case Kind::Switch:
    {
        const D2D1_COLOR_F track = Mix(p.fill, p.accent, c.knob);
        FillRound(c.box, Height(c.box) * 0.5f, Fade(track, a));
        const float d = Height(c.box) - 4.0f;
        const float x = c.box.left + 2.0f + c.knob * (Width(c.box) - 4.0f - d);
        const D2D1_ELLIPSE knob = D2D1::Ellipse(
            D2D1::Point2F(x + d * 0.5f, cy), d * 0.5f, d * 0.5f);
        brush_->SetColor(Fade(Rgb(0, 0, 0, 0.18f), a));
        target_->FillEllipse(D2D1::Ellipse(
            D2D1::Point2F(knob.point.x, knob.point.y + 0.6f),
            knob.radiusX + 0.6f, knob.radiusY + 0.6f), brush_.Get());
        brush_->SetColor(Fade(p.knob, enabled ? 1.0f : 0.7f));
        target_->FillEllipse(knob, brush_.Get());
        if (focused)
        {
            DrawFocusRing(c.box, Height(c.box) * 0.5f);
        }
        break;
    }

    case Kind::Slider:
    {
        const int value = c.intValue ? *c.intValue : c.minimum;
        const float t = static_cast<float>(value - c.minimum)
            / static_cast<float>(c.maximum - c.minimum);
        const float r = 9.0f;
        const float x = c.box.left + r + ClampF(t, 0.0f, 1.0f)
            * (Width(c.box) - 2.0f * r);
        FillRound(D2D1::RectF(c.box.left, cy - 2.0f, c.box.right, cy + 2.0f),
                  2.0f, Fade(p.fill, a));
        FillRound(D2D1::RectF(c.box.left, cy - 2.0f, x, cy + 2.0f), 2.0f,
                  Fade(p.accent, a));

        brush_->SetColor(Fade(Rgb(0, 0, 0, p.dark ? 0.45f : 0.16f), a));
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy + 0.7f),
                                           r + 0.7f, r + 0.7f),
                             brush_.Get());
        brush_->SetColor(pressed ? Mix(p.knob, p.controlPressed, 0.6f) : p.knob);
        target_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), r, r),
                             brush_.Get());
        brush_->SetColor(Fade(p.controlBorder, a));
        target_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), r - 0.25f,
                                           r - 0.25f),
                             brush_.Get(), 0.5f);
        if (focused)
        {
            DrawFocusRing(D2D1::RectF(x - r, cy - r, x + r, cy + r), r);
        }

        const std::wstring text = c.format ? c.format(value)
                                           : std::to_wstring(value);
        Text(text, bodyRight_.Get(),
             D2D1::RectF(c.box.right + 8.0f, c.row.top,
                         c.row.right - kRowPadX, c.row.bottom),
             Fade(p.secondaryText, a), DWRITE_TEXT_ALIGNMENT_TRAILING);
        break;
    }

    case Kind::Choice:
    {
        FillRound(Offset(c.box, 0.0f, 0.5f), 6.0f, Fade(p.shadow, a));
        FillRound(c.box, 6.0f, Fade(pressed ? p.controlPressed : p.controlBg, a));
        StrokeRound(c.box, 6.0f, Fade(p.controlBorder, a));
        const int index = c.intValue ? *c.intValue : -1;
        const std::wstring text = index >= 0
            && index < static_cast<int>(c.options.size())
            ? c.options[index] : std::wstring();
        Text(text, body_.Get(),
             D2D1::RectF(c.box.left + 10.0f, c.box.top, c.box.right - 26.0f,
                         c.box.bottom),
             Fade(p.text, a));
        const D2D1_RECT_F knob = D2D1::RectF(c.box.right - 20.0f, c.box.top + 3.0f,
                                             c.box.right - 3.0f, c.box.bottom - 3.0f);
        FillRound(knob, 4.0f, Fade(p.accent, a));
        const float kx = (knob.left + knob.right) * 0.5f;
        DrawChevron(target_.Get(), brush_.Get(), kx, cy - 3.0f, 6.0f, 1,
                    Fade(p.onAccent, a), 1.4f);
        DrawChevron(target_.Get(), brush_.Get(), kx, cy + 3.0f, 6.0f, 2,
                    Fade(p.onAccent, a), 1.4f);
        if (focused)
        {
            DrawFocusRing(c.box, 6.0f);
        }
        break;
    }

    case Kind::Color:
    {
        if (c.caption)
        {
            Text(c.caption(), bodyRight_.Get(),
                 D2D1::RectF(c.box.left - 200.0f, c.row.top, c.box.left - 10.0f,
                             c.row.bottom),
                 Fade(p.secondaryText, a), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        FillRound(Offset(c.box, 0.0f, 0.5f), 6.0f, Fade(p.shadow, a));
        FillRound(c.box, 6.0f, Fade(pressed ? p.controlPressed : p.controlBg, a));
        StrokeRound(c.box, 6.0f, Fade(p.controlBorder, a));
        const D2D1_RECT_F inner = Inflate(c.box, -3.5f, -3.5f);
        FillRound(inner, 3.5f,
                  Fade(FromColorRef(c.colorValue ? *c.colorValue : 0), a));
        StrokeRound(inner, 3.5f, Fade(Rgb(0, 0, 0, 0.12f), a));
        if (focused)
        {
            DrawFocusRing(c.box, 6.0f);
        }
        break;
    }

    case Kind::Edit:
    {
        const bool editFocused = c.edit && GetFocus() == c.edit;
        FillRound(c.box, 6.0f, Fade(p.fieldBg, enabled ? 1.0f : 0.6f));
        StrokeRound(c.box, 6.0f, editFocused ? p.accent : Fade(p.fieldBorder, a),
                    editFocused ? 1.5f : 1.0f);
        if (editFocused)
        {
            DrawFocusRing(c.box, 6.0f);
        }

        auto drawInlineBtn = [&](const D2D1_RECT_F& rect,
                                 const std::wstring& label, Target target)
        {
            const bool btnPressed = pressed_.target == target
                && pressed_.index >= 0 && controls_[pressed_.index].get() == &c;
            const bool btnFocused = focusVisible_
                && focus_.target == target
                && focus_.index >= 0 && controls_[focus_.index].get() == &c;
            FillRound(Offset(rect, 0.0f, 0.5f), 6.0f, Fade(p.shadow, a));
            FillRound(rect, 6.0f,
                      Fade(btnPressed ? p.controlPressed : p.controlBg, a));
            StrokeRound(rect, 6.0f, Fade(p.controlBorder, a));
            Text(label, buttonText_.Get(), rect, Fade(p.text, a),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            if (btnFocused)
            {
                DrawFocusRing(rect, 6.0f);
            }
        };

        if (!c.secondaryButtonText.empty())
        {
            drawInlineBtn(c.secondaryButton, c.secondaryButtonText,
                          Target::ControlSecondaryButton);
        }
        if (!c.buttonText.empty())
        {
            drawInlineBtn(c.button, c.buttonText, Target::ControlButton);
        }
        break;
    }

    case Kind::Disclosure:
    {
        const bool expanded = c.boolValue && *c.boolValue;
        const bool hovered = hover_.target == Target::Control
            && hover_.index >= 0 && controls_[hover_.index].get() == &c;
        if (pressed || hovered)
        {
            FillRound(Inflate(c.row, -3.0f, -2.0f), 6.0f,
                      Fade(p.text, pressed ? 0.09f : 0.05f));
        }

        const float chevX = c.row.right - 16.0f;
        if (c.gradientPreview)
        {
            D2D1_COLOR_F top{}, mid{}, bot{};
            bool useMid = false;
            c.gradientPreview(top, useMid, mid, bot);
            const D2D1_RECT_F pill = D2D1::RectF(
                chevX - 50.0f, cy - 9.0f, chevX - 14.0f, cy + 9.0f);
            D2D1_GRADIENT_STOP stops[3]{};
            UINT32 count = 2;
            if (useMid)
            {
                stops[0] = {0.0f, top};
                stops[1] = {0.5f, mid};
                stops[2] = {1.0f, bot};
                count = 3;
            }
            else
            {
                stops[0] = {0.0f, top};
                stops[1] = {1.0f, bot};
            }
            ComPtr<ID2D1GradientStopCollection> coll;
            ComPtr<ID2D1LinearGradientBrush> grad;
            if (SUCCEEDED(target_->CreateGradientStopCollection(
                    stops, count, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                    coll.AddressOf()))
                && SUCCEEDED(target_->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0.0f, pill.top),
                        D2D1::Point2F(0.0f, pill.bottom)),
                    coll.Get(), grad.AddressOf())))
            {
                grad->SetOpacity(a);
                target_->FillRoundedRectangle(
                    D2D1::RoundedRect(pill, 5.0f, 5.0f), grad.Get());
            }
            else
            {
                FillRound(pill, 5.0f, Fade(top, a));
            }
            StrokeRound(pill, 5.0f, Fade(p.controlBorder, a));
        }

        DrawChevron(target_.Get(), brush_.Get(), chevX, cy, 8.0f,
                    expanded ? 2 : 0,
                    Fade(hovered ? p.text : p.secondaryText, a), 1.6f);
        if (focused)
        {
            DrawFocusRing(Inflate(c.row, -2.0f, -2.0f), 6.0f);
        }
        break;
    }

    case Kind::Action:
    {
        auto drawInlineBtn = [&](const D2D1_RECT_F& rect,
                                 const std::wstring& label, Target target)
        {
            const bool btnPressed = pressed_.target == target
                && pressed_.index >= 0 && controls_[pressed_.index].get() == &c;
            const bool btnFocused = focusVisible_
                && focus_.target == target
                && focus_.index >= 0 && controls_[focus_.index].get() == &c;
            FillRound(Offset(rect, 0.0f, 0.5f), 6.0f, Fade(p.shadow, a));
            FillRound(rect, 6.0f,
                      Fade(btnPressed ? p.controlPressed : p.controlBg, a));
            StrokeRound(rect, 6.0f, Fade(p.controlBorder, a));
            Text(label, buttonText_.Get(), rect, Fade(p.text, a),
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            if (btnFocused)
            {
                DrawFocusRing(rect, 6.0f);
            }
        };

        if (!c.secondaryButtonText.empty())
        {
            drawInlineBtn(c.secondaryButton, c.secondaryButtonText,
                          Target::ControlSecondaryButton);
        }
        if (!c.buttonText.empty())
        {
            drawInlineBtn(c.button, c.buttonText, Target::ControlButton);
        }
        break;
    }

    case Kind::ItemList:
    {
        if (c.listCache.empty())
        {
            const D2D1_RECT_F box = Inflate(c.row, -12.0f, -10.0f);
            FillRound(box, 8.0f, Fade(p.fieldBg, 0.45f));
            StrokeRound(box, 8.0f, p.cardBorder, 1.0f);

            const float iconCenterY = box.top + 28.0f;
            DrawDropIcon(target_.Get(), brush_.Get(),
                         (box.left + box.right) * 0.5f, iconCenterY,
                         22.0f, dragHover_ ? p.accent : p.secondaryText);

            const std::wstring primaryText = c.dynamicEmptyText
                ? c.dynamicEmptyText() : c.emptyText;
            const std::wstring subText = c.dynamicEmptySubtext
                ? c.dynamicEmptySubtext() : std::wstring();
            if (subText.empty())
            {
                Text(primaryText, body_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 48.0f,
                                 box.right - 14.0f, box.bottom - 10.0f),
                     p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            else
            {
                Text(primaryText, body_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 46.0f,
                                 box.right - 14.0f, box.top + 68.0f),
                     p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
                Text(subText, small_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 67.0f,
                                 box.right - 14.0f, box.bottom - 6.0f),
                     p.secondaryText, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            if (dragHover_)
            {
                const D2D1_RECT_F overlay = Inflate(c.row, -4.0f, -4.0f);
                FillRound(overlay, 8.0f,
                          Fade(p.accent, p.dark ? 0.13f : 0.08f));
                brush_->SetColor(Mix(p.controlBorder, p.accent, 0.80f));
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(overlay, 8.0f, 8.0f),
                    brush_.Get(), 1.75f, DashedStroke());
            }
            break;
        }

        if (c.listBitmaps.size() != c.listCache.size())
        {
            c.listBitmaps.resize(c.listCache.size());
            c.listBitmapKeys.resize(c.listCache.size(), nullptr);
        }

        const bool editable = !c.listEditable || c.listEditable();
        const bool showEdit = editable && static_cast<bool>(c.onListEdit);
        const bool showRemove = editable && static_cast<bool>(c.onListRemove);

        for (size_t i = 0; i < c.listCache.size(); ++i)
        {
            const ListItem& item = c.listCache[i];
            if (c.listBitmapKeys[i] != item.icon.Get())
            {
                c.listBitmapKeys[i] = item.icon.Get();
                c.listBitmaps[i] = CreateBitmapFromWic(
                    target_.Get(), item.icon.Get());
            }

            const float rowTop = c.row.top + static_cast<float>(i) * 42.0f;
            const float rowBot = rowTop + 42.0f;
            const float rowCy = (rowTop + rowBot) * 0.5f;

            const bool isDraggedRow = listDragActive_
                && pressed_.target == Target::ListRow
                && pressed_.index >= 0
                && controls_[pressed_.index].get() == &c
                && pressed_.subIndex == static_cast<int>(i);
            const bool isHoveredRow = !listDragActive_
                && hover_.target == Target::ListRow
                && hover_.index >= 0
                && controls_[hover_.index].get() == &c
                && hover_.subIndex == static_cast<int>(i);
            if (isDraggedRow || isHoveredRow)
            {
                FillRound(D2D1::RectF(c.row.left + 4.0f, rowTop + 2.0f,
                                      c.row.right - 4.0f, rowBot - 2.0f),
                          6.0f,
                          isDraggedRow ? Fade(p.accent, 0.22f)
                                       : Fade(p.text, 0.05f));
            }

            if (i > 0)
            {
                FillRect(D2D1::RectF(c.row.left + kRowPadX,
                                     rowTop - 0.5f / scale_,
                                     c.row.right, rowTop + 0.5f / scale_),
                         p.separator);
            }

            float textLeft = c.row.left + kRowPadX;
            if (c.listBitmaps[i])
            {
                target_->DrawBitmap(
                    c.listBitmaps[i].Get(),
                    D2D1::RectF(textLeft, rowCy - 12.0f,
                                textLeft + 24.0f, rowCy + 12.0f),
                    a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                textLeft += 32.0f;
            }

            const float textRight = (showEdit && showRemove)
                ? (c.row.right - 92.0f)
                : (showRemove ? (c.row.right - 40.0f)
                              : (showEdit ? (c.row.right - 64.0f)
                                          : (c.row.right - kRowPadX)));

            if (item.subtitle.empty())
            {
                Text(item.title, body_.Get(),
                     D2D1::RectF(textLeft, rowTop, textRight, rowBot),
                     Fade(p.text, a));
            }
            else
            {
                Text(item.title, body_.Get(),
                     D2D1::RectF(textLeft, rowTop + 3.0f,
                                 textRight, rowCy + 1.0f),
                     Fade(p.text, a));
                Text(item.subtitle, small_.Get(),
                     D2D1::RectF(textLeft, rowCy + 1.0f,
                                 textRight, rowBot - 3.0f),
                     Fade(p.secondaryText, a));
            }

            if (showEdit)
            {
                const float editRight = showRemove
                    ? (c.row.right - 40.0f) : (c.row.right - 12.0f);
                const D2D1_RECT_F editRect = D2D1::RectF(
                    editRight - 44.0f, rowCy - 12.0f, editRight, rowCy + 12.0f);
                const bool editHovered = hover_.target == Target::ListEdit
                    && hover_.index >= 0
                    && controls_[hover_.index].get() == &c
                    && hover_.subIndex == static_cast<int>(i);
                const bool editPressed = pressed_.target == Target::ListEdit
                    && pressed_.index >= 0
                    && controls_[pressed_.index].get() == &c
                    && pressed_.subIndex == static_cast<int>(i);
                FillRound(editRect, 5.0f,
                          Fade(editPressed ? p.controlPressed
                                           : (editHovered ? Mix(p.controlBg, p.accent, 0.14f)
                                                          : p.controlBg), a));
                StrokeRound(editRect, 5.0f, Fade(p.controlBorder, a));
                const std::wstring& editLbl = c.editButtonText.empty()
                    ? std::wstring(L"编辑") : c.editButtonText;
                Text(editLbl, small_.Get(), editRect, Fade(p.text, a),
                     DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            if (showRemove)
            {
                const D2D1_RECT_F rmRect = D2D1::RectF(
                    c.row.right - 34.0f, rowCy - 12.0f,
                    c.row.right - 10.0f, rowCy + 12.0f);
                const bool rmHovered = hover_.target == Target::ListRemove
                    && hover_.index >= 0
                    && controls_[hover_.index].get() == &c
                    && hover_.subIndex == static_cast<int>(i);
                const bool rmPressed = pressed_.target == Target::ListRemove
                    && pressed_.index >= 0
                    && controls_[pressed_.index].get() == &c
                    && pressed_.subIndex == static_cast<int>(i);
                if (rmPressed || rmHovered)
                {
                    FillRound(rmRect, 5.0f,
                              rmPressed ? Rgb(220, 68, 55, 0.28f)
                                        : Rgb(220, 68, 55, 0.16f));
                }
                const float rcx = (rmRect.left + rmRect.right) * 0.5f;
                const float rcy = (rmRect.top + rmRect.bottom) * 0.5f;
                const float arm = 3.8f;
                brush_->SetColor(Fade(rmHovered
                    ? Rgb(235, 87, 74) : p.secondaryText, a));
                target_->DrawLine(
                    D2D1::Point2F(rcx - arm, rcy - arm),
                    D2D1::Point2F(rcx + arm, rcy + arm),
                    brush_.Get(), 1.4f, RoundStroke());
                target_->DrawLine(
                    D2D1::Point2F(rcx + arm, rcy - arm),
                    D2D1::Point2F(rcx - arm, rcy + arm),
                    brush_.Get(), 1.4f, RoundStroke());
            }
        }

        if (listDragActive_ && pressed_.target == Target::ListRow
            && pressed_.index >= 0 && controls_[pressed_.index].get() == &c
            && listDragInsert_ >= 0
            && listDragInsert_ <= static_cast<int>(c.listCache.size()))
        {
            const float lineY = c.row.top
                + static_cast<float>(listDragInsert_) * 42.0f;
            const D2D1_RECT_F bar = D2D1::RectF(
                c.row.left + kRowPadX, lineY - 1.25f,
                c.row.right - kRowPadX, lineY + 1.25f);
            FillRound(bar, 1.25f, p.accent);
            brush_->SetColor(p.accent);
            target_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(c.row.left + kRowPadX, lineY),
                              3.2f, 3.2f),
                brush_.Get());
        }

        if (c.dynamicDropFooter)
        {
            const std::wstring footerText = c.dynamicDropFooter();
            if (!footerText.empty())
            {
                const float listBottom = c.row.top
                    + static_cast<float>(c.listCache.size()) * 42.0f;
                FillRect(D2D1::RectF(c.row.left + kRowPadX,
                                     listBottom - 0.5f / scale_,
                                     c.row.right, listBottom + 0.5f / scale_),
                         p.separator);
                const D2D1_RECT_F dropBar = D2D1::RectF(
                    c.row.left + kRowPadX, listBottom + 2.0f,
                    c.row.right - kRowPadX, c.row.bottom - 2.0f);

                const float labelW = MeasureWidth(footerText, small_.Get());
                const float midX = (dropBar.left + dropBar.right) * 0.5f;
                const float midY = (dropBar.top + dropBar.bottom) * 0.5f;
                DrawDropIcon(target_.Get(), brush_.Get(),
                             midX - labelW * 0.5f - 10.0f, midY,
                             13.0f, dragHover_ ? p.accent : p.secondaryText);
                Text(footerText, small_.Get(),
                     D2D1::RectF(midX - labelW * 0.5f + 4.0f, dropBar.top,
                                 dropBar.right - 6.0f, dropBar.bottom),
                     p.secondaryText);
            }
        }
        if (dragHover_)
        {
            const D2D1_RECT_F overlay = Inflate(c.row, -4.0f, -4.0f);
            FillRound(overlay, 8.0f, Fade(p.accent, p.dark ? 0.13f : 0.08f));
            brush_->SetColor(Mix(p.controlBorder, p.accent, 0.80f));
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(overlay, 8.0f, 8.0f),
                brush_.Get(), 1.75f, DashedStroke());
        }
        break;
    }

    case Kind::IconGrid:
    {
        if (c.gridCache.empty())
        {
            const D2D1_RECT_F box = Inflate(c.row, -12.0f, -10.0f);
            FillRound(box, 8.0f, Fade(p.fieldBg, 0.45f));
            StrokeRound(box, 8.0f, p.cardBorder, 1.0f);

            const float iconCenterY = box.top + 28.0f;
            DrawDropIcon(target_.Get(), brush_.Get(),
                         (box.left + box.right) * 0.5f, iconCenterY,
                         22.0f,
                         (dragHover_ && c.acceptDropHighlight)
                             ? p.accent : p.secondaryText);

            const std::wstring primaryText = c.dynamicEmptyText
                ? c.dynamicEmptyText() : c.emptyText;
            const std::wstring subText = c.dynamicEmptySubtext
                ? c.dynamicEmptySubtext() : std::wstring();
            if (subText.empty())
            {
                Text(primaryText, body_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 48.0f,
                                 box.right - 14.0f, box.bottom - 10.0f),
                     p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            else
            {
                Text(primaryText, body_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 46.0f,
                                 box.right - 14.0f, box.top + 68.0f),
                     p.text, DWRITE_TEXT_ALIGNMENT_CENTER);
                Text(subText, small_.Get(),
                     D2D1::RectF(box.left + 14.0f, box.top + 67.0f,
                                 box.right - 14.0f, box.bottom - 6.0f),
                     p.secondaryText, DWRITE_TEXT_ALIGNMENT_CENTER);
            }

            if (dragHover_ && c.acceptDropHighlight)
            {
                const D2D1_RECT_F overlay = Inflate(c.row, -4.0f, -4.0f);
                FillRound(overlay, 8.0f,
                          Fade(p.accent, p.dark ? 0.13f : 0.08f));
                brush_->SetColor(Mix(p.controlBorder, p.accent, 0.80f));
                target_->DrawRoundedRectangle(
                    D2D1::RoundedRect(overlay, 8.0f, 8.0f),
                    brush_.Get(), 1.75f, DashedStroke());
            }
            break;
        }

        if (c.gridBitmaps.size() != c.gridCache.size())
        {
            c.gridBitmaps.resize(c.gridCache.size());
            c.gridBitmapKeys.resize(c.gridCache.size(), nullptr);
        }

        const Page& pg = pages_[c.page];
        const float viewH = Height(Viewport());

        for (size_t i = 0; i < c.gridCache.size(); ++i)
        {
            const D2D1_RECT_F tile = GridTileRect(c, i);
            if (tile.bottom < pg.scroll - 20.0f
                || tile.top > pg.scroll + viewH + 20.0f)
            {
                continue;
            }

            const GridIcon& item = c.gridCache[i];
            if (c.gridBitmapKeys[i] != item.icon.Get())
            {
                c.gridBitmapKeys[i] = item.icon.Get();
                c.gridBitmaps[i] = CreateBitmapFromWic(
                    target_.Get(), item.icon.Get());
            }

            const bool selected = c.selectedGridIndex
                && *c.selectedGridIndex == static_cast<int>(i);
            const bool tileHovered =
                (hover_.target == Target::GridItem
                 || hover_.target == Target::GridRemove)
                && hover_.index >= 0
                && controls_[hover_.index].get() == &c
                && hover_.subIndex == static_cast<int>(i);
            const bool tilePressed = pressed_.target == Target::GridItem
                && pressed_.index >= 0
                && controls_[pressed_.index].get() == &c
                && pressed_.subIndex == static_cast<int>(i);

            D2D1_COLOR_F tileFill = Fade(p.fieldBg, p.dark ? 0.65f : 0.85f);
            D2D1_COLOR_F tileBorder = Fade(p.cardBorder, 0.7f);
            float borderWidth = 1.0f;

            if (selected)
            {
                tileFill = Fade(p.accent, p.dark ? 0.24f : 0.16f);
                tileBorder = p.accent;
                borderWidth = 2.0f;
            }
            else if (tilePressed)
            {
                tileFill = p.controlPressed;
                tileBorder = p.controlBorder;
            }
            else if (tileHovered)
            {
                tileFill = Mix(p.fieldBg, p.accent, 0.10f);
                tileBorder = p.controlBorder;
            }

            FillRound(tile, 10.0f, Fade(tileFill, a));
            StrokeRound(tile, 10.0f, Fade(tileBorder, a), borderWidth);

            if (c.gridBitmaps[i])
            {
                target_->DrawBitmap(
                    c.gridBitmaps[i].Get(),
                    Inflate(tile, -8.0f, -8.0f),
                    a, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }

            if (item.removable && c.onGridRemove && tileHovered)
            {
                const D2D1_RECT_F rmRect = GridRemoveRect(tile);
                const bool rmHovered = hover_.target == Target::GridRemove
                    && hover_.subIndex == static_cast<int>(i);
                const float rcx = (rmRect.left + rmRect.right) * 0.5f;
                const float rcy = (rmRect.top + rmRect.bottom) * 0.5f;
                const float rr = Width(rmRect) * 0.5f;
                brush_->SetColor(rmHovered
                    ? Rgb(220, 68, 55, 0.92f)
                    : (p.dark ? Rgb(30, 30, 34, 0.85f)
                               : Rgb(80, 80, 88, 0.78f)));
                target_->FillEllipse(
                    D2D1::Ellipse(D2D1::Point2F(rcx, rcy), rr, rr),
                    brush_.Get());
                const float arm = 2.8f;
                brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f));
                target_->DrawLine(
                    D2D1::Point2F(rcx - arm, rcy - arm),
                    D2D1::Point2F(rcx + arm, rcy + arm),
                    brush_.Get(), 1.35f, RoundStroke());
                target_->DrawLine(
                    D2D1::Point2F(rcx + arm, rcy - arm),
                    D2D1::Point2F(rcx - arm, rcy + arm),
                    brush_.Get(), 1.35f, RoundStroke());
            }
        }

        if (dragHover_ && c.acceptDropHighlight)
        {
            const D2D1_RECT_F overlay = Inflate(c.row, -4.0f, -4.0f);
            FillRound(overlay, 8.0f, Fade(p.accent, p.dark ? 0.13f : 0.08f));
            brush_->SetColor(Mix(p.controlBorder, p.accent, 0.80f));
            target_->DrawRoundedRectangle(
                D2D1::RoundedRect(overlay, 8.0f, 8.0f),
                brush_.Get(), 1.75f, DashedStroke());
        }
        break;
    }

    case Kind::DropZone:
    {
        const D2D1_RECT_F box = Inflate(c.row, -1.0f, -2.0f);
        const bool isDrag = dragHover_ && c.acceptDropHighlight;
        const bool isHover = !isDrag && hover_.target == Target::Control
            && hover_.index >= 0 && controls_[hover_.index].get() == &c;
        const D2D1_COLOR_F fill = isDrag
            ? Fade(p.accent, p.dark ? 0.16f : 0.10f)
            : (pressed
                   ? Fade(p.controlPressed, 0.85f)
                   : (isHover
                          ? Mix(Fade(p.card, 0.90f), p.accent, 0.08f)
                          : Fade(p.card, p.dark ? 0.68f : 0.85f)));
        FillRound(box, 10.0f, fill);

        const D2D1_COLOR_F border = isDrag
            ? Mix(p.controlBorder, p.accent, 0.85f)
            : (isHover
                   ? Mix(p.controlBorder, p.accent, 0.45f)
                   : Fade(p.controlBorder, 0.85f));
        brush_->SetColor(border);
        target_->DrawRoundedRectangle(
            D2D1::RoundedRect(box, 10.0f, 10.0f),
            brush_.Get(), isDrag ? 1.75f : 1.25f, DashedStroke());

        const float cx = (box.left + box.right) * 0.5f;
        const float iconCenterY = box.top + 27.0f;
        DrawDropIcon(target_.Get(), brush_.Get(), cx, iconCenterY, 22.0f,
                     (isDrag || isHover) ? p.accent : p.secondaryText);

        if (c.sublabel.empty())
        {
            Text(c.label, body_.Get(),
                 D2D1::RectF(box.left + 16.0f, box.top + 48.0f,
                             box.right - 16.0f, box.bottom - 10.0f),
                 Fade(p.text, a), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        else
        {
            Text(c.label, body_.Get(),
                 D2D1::RectF(box.left + 16.0f, box.top + 46.0f,
                             box.right - 16.0f, box.top + 68.0f),
                 Fade(p.text, a), DWRITE_TEXT_ALIGNMENT_CENTER);
            Text(c.sublabel, small_.Get(),
                 D2D1::RectF(box.left + 16.0f, box.top + 68.0f,
                             box.right - 16.0f, box.bottom - 8.0f),
                 Fade(p.secondaryText, a), DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        break;
    }

    case Kind::Info:
        if (c.caption)
        {
            const float labelW = MeasureWidth(c.label, body_.Get());
            Text(c.caption(), bodyRight_.Get(),
                 D2D1::RectF(c.row.left + kRowPadX + labelW + 16.0f, c.row.top,
                             c.row.right - kRowPadX, c.row.bottom),
                 Fade(p.secondaryText, a), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        break;

    case Kind::Header:
    {
        IWICBitmapSource* source = c.image ? c.image() : nullptr;
        if (source != c.cachedSource)
        {
            c.cachedSource = source;
            c.cachedBitmap = CreateBitmapFromWic(target_.Get(), source);
        }
        float textLeft = c.row.left + 4.0f;
        if (c.cachedBitmap)
        {
            target_->DrawBitmap(c.cachedBitmap.Get(), c.box, 1.0f,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            textLeft = c.box.right + 14.0f;
        }
        const std::wstring title = c.dynamicLabel ? c.dynamicLabel() : c.label;
        const std::wstring subtitle = c.caption ? c.caption() : std::wstring();
        const float hc = (c.box.top + c.box.bottom) * 0.5f;
        if (subtitle.empty())
        {
            Text(title, headerTitle_.Get(),
                 D2D1::RectF(textLeft, c.box.top, c.row.right - 4.0f, c.box.bottom),
                 p.text);
        }
        else
        {
            Text(title, headerTitle_.Get(),
                 D2D1::RectF(textLeft, hc - 22.0f, c.row.right - 4.0f, hc),
                 p.text);
            Text(subtitle, small_.Get(),
                 D2D1::RectF(textLeft, hc + 1.0f, c.row.right - 4.0f, hc + 19.0f),
                 p.secondaryText);
        }
        break;
    }

    case Kind::Paragraph:
    {
        brush_->SetColor(p.text);
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(DWFactory()->CreateTextLayout(
                c.label.c_str(), static_cast<UINT32>(c.label.size()),
                wrap_.Get(), Width(c.row) - 8.0f, Height(c.row), &layout)))
        {
            target_->DrawTextLayout(D2D1::Point2F(c.row.left + 4.0f,
                                                  c.row.top + 2.0f),
                                    layout.Get(), brush_.Get());
        }
        break;
    }
    }
}

void Form::DrawFooter()
{
    if (buttons_.empty())
    {
        return;
    }
    const Palette& p = *palette_;
    const float top = height_ - kFooterH;
    const float left = options_.navigation == Navigation::Sidebar ? kSidebarW : 0.0f;
    FillRect(D2D1::RectF(left, top, width_, top + 1.0f / scale_), p.hairline);

    for (size_t i = 0; i < buttons_.size(); ++i)
    {
        const Button& button = buttons_[i];
        const bool pressed = pressed_.target == Target::Footer
            && pressed_.index == static_cast<int>(i)
            && hover_ == pressed_;
        const bool focused = focusVisible_ && focus_.target == Target::Footer
            && focus_.index == static_cast<int>(i);

        if (button.role == ButtonRole::Primary)
        {
            FillRound(Offset(button.rect, 0.0f, 0.5f), 6.0f, p.shadow);
            FillRound(button.rect, 6.0f, pressed ? p.accentPressed : p.accent);
            Text(button.text, buttonText_.Get(), button.rect, p.onAccent,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        else
        {
            FillRound(Offset(button.rect, 0.0f, 0.5f), 6.0f, p.shadow);
            FillRound(button.rect, 6.0f, pressed ? p.controlPressed : p.controlBg);
            StrokeRound(button.rect, 6.0f, p.controlBorder);
            Text(button.text, buttonText_.Get(), button.rect, p.text,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        if (focused)
        {
            DrawFocusRing(button.rect, 6.0f);
        }
    }
}

D2D1_RECT_F Form::ThumbRect(const Page& page) const
{
    const D2D1_RECT_F viewport = Viewport();
    const float viewH = Height(viewport);
    if (page.contentHeight <= viewH + 0.5f)
    {
        return D2D1::RectF(0, 0, 0, 0);
    }
    const float trackTop = viewport.top + 4.0f;
    const float trackH = viewH - 8.0f;
    const float thumbH = std::max(32.0f, trackH * viewH / page.contentHeight);
    const float maxScroll = page.contentHeight - viewH;
    const float y = trackTop + (trackH - thumbH) * (page.scroll / maxScroll);
    return D2D1::RectF(viewport.right - 10.0f, y, viewport.right - 3.0f,
                       y + thumbH);
}

void Form::DrawScrollbar(const Page& page)
{
    const D2D1_RECT_F thumb = ThumbRect(page);
    if (Width(thumb) <= 0.0f || scrollbarAlpha_ <= 0.01f)
    {
        return;
    }
    const D2D1_COLOR_F color = palette_->dark ? Rgb(255, 255, 255, 0.35f)
                                              : Rgb(0, 0, 0, 0.32f);
    FillRound(Inflate(thumb, -1.0f, 0.0f), 3.0f,
              Fade(color, scrollbarAlpha_));
}

// --- input -----------------------------------------------------------------------

Form::Hit Form::HitTest(float x, float y) const
{
    for (size_t i = 0; i < buttons_.size(); ++i)
    {
        if (Contains(buttons_[i].rect, x, y))
        {
            return Hit{Target::Footer, static_cast<int>(i)};
        }
    }

    if (options_.navigation != Navigation::None)
    {
        for (size_t i = 0; i < pages_.size(); ++i)
        {
            if (Contains(pages_[i].nav, x, y))
            {
                return Hit{Target::Nav, static_cast<int>(i)};
            }
        }
    }

    if (pages_.empty())
    {
        return {};
    }
    const Page& page = pages_[page_];
    const D2D1_RECT_F viewport = Viewport();
    if (!Contains(viewport, x, y))
    {
        return {};
    }

    const D2D1_RECT_F thumb = ThumbRect(page);
    if (Width(thumb) > 0.0f && x >= thumb.left - 3.0f)
    {
        return Hit{Target::Thumb, 0};
    }

    const float px = x - viewport.left;
    const float py = y - PageOffset(page);
    for (size_t i = 0; i < controls_.size(); ++i)
    {
        const Control& c = *controls_[i];
        if (c.page != page_ || !IsVisible(c) || !IsEnabled(c))
        {
            continue;
        }
        switch (c.kind)
        {
        case Kind::Slider:
            if (Contains(D2D1::RectF(c.box.left - 6.0f, c.row.top,
                                     c.box.right + 6.0f, c.row.bottom), px, py))
            {
                return Hit{Target::Control, static_cast<int>(i)};
            }
            break;
        case Kind::Switch:
        case Kind::Choice:
        case Kind::Color:
            if (Contains(Inflate(c.box, 3.0f, 3.0f), px, py))
            {
                return Hit{Target::Control, static_cast<int>(i)};
            }
            break;
        case Kind::Edit:
            if (!c.secondaryButtonText.empty()
                && Contains(c.secondaryButton, px, py))
            {
                return Hit{Target::ControlSecondaryButton, static_cast<int>(i)};
            }
            if (!c.buttonText.empty() && Contains(c.button, px, py))
            {
                return Hit{Target::ControlButton, static_cast<int>(i)};
            }
            if (Contains(c.box, px, py))
            {
                return Hit{Target::Control, static_cast<int>(i)};
            }
            break;
        case Kind::Disclosure:
            if (Contains(c.row, px, py))
            {
                return Hit{Target::Control, static_cast<int>(i)};
            }
            break;
        case Kind::Action:
            if (!c.secondaryButtonText.empty()
                && Contains(c.secondaryButton, px, py))
            {
                return Hit{Target::ControlSecondaryButton, static_cast<int>(i)};
            }
            if (!c.buttonText.empty() && Contains(c.button, px, py))
            {
                return Hit{Target::ControlButton, static_cast<int>(i)};
            }
            break;
        case Kind::ItemList:
        {
            const bool editable = !c.listEditable || c.listEditable();
            if (!editable)
            {
                break;
            }
            const bool showEdit = static_cast<bool>(c.onListEdit);
            const bool showRemove = static_cast<bool>(c.onListRemove);
            for (size_t r = 0; r < c.listCache.size(); ++r)
            {
                const float rowTop =
                    c.row.top + static_cast<float>(r) * 42.0f;
                const float rowCy = rowTop + 21.0f;
                if (showRemove)
                {
                    const D2D1_RECT_F rmRect = D2D1::RectF(
                        c.row.right - 34.0f, rowCy - 12.0f,
                        c.row.right - 10.0f, rowCy + 12.0f);
                    if (Contains(rmRect, px, py))
                    {
                        return Hit{Target::ListRemove, static_cast<int>(i),
                                   static_cast<int>(r)};
                    }
                }
                if (showEdit)
                {
                    const float editRight = showRemove
                        ? (c.row.right - 40.0f) : (c.row.right - 12.0f);
                    const D2D1_RECT_F editRect = D2D1::RectF(
                        editRight - 44.0f, rowCy - 12.0f,
                        editRight, rowCy + 12.0f);
                    if (Contains(editRect, px, py))
                    {
                        return Hit{Target::ListEdit, static_cast<int>(i),
                                   static_cast<int>(r)};
                    }
                }
                if (c.onListReorder && c.listCache.size() > 1)
                {
                    const D2D1_RECT_F rowRect = D2D1::RectF(
                        c.row.left, rowTop, c.row.right, rowTop + 42.0f);
                    if (Contains(rowRect, px, py))
                    {
                        return Hit{Target::ListRow, static_cast<int>(i),
                                   static_cast<int>(r)};
                    }
                }
            }
            break;
        }
        case Kind::IconGrid:
        {
            if (c.gridCache.empty())
            {
                if (c.acceptDropHighlight && onPaste
                    && (!canPaste || canPaste())
                    && Contains(Inflate(c.row, -12.0f, -10.0f), px, py))
                {
                    return Hit{Target::Control, static_cast<int>(i)};
                }
                break;
            }
            const float viewH = Height(Viewport());
            for (size_t r = 0; r < c.gridCache.size(); ++r)
            {
                const D2D1_RECT_F tile = GridTileRect(c, r);
                if (tile.bottom < page.scroll - 20.0f
                    || tile.top > page.scroll + viewH + 20.0f)
                {
                    continue;
                }
                const GridIcon& item = c.gridCache[r];
                if (item.removable && c.onGridRemove
                    && Contains(GridRemoveRect(tile), px, py))
                {
                    return Hit{Target::GridRemove, static_cast<int>(i),
                               static_cast<int>(r)};
                }
                if ((c.onGridSelect || c.onGridActivate || c.selectedGridIndex)
                    && Contains(tile, px, py))
                {
                    return Hit{Target::GridItem, static_cast<int>(i),
                               static_cast<int>(r)};
                }
            }
            break;
        }
        case Kind::DropZone:
            if (Contains(c.row, px, py))
            {
                return Hit{Target::Control, static_cast<int>(i)};
            }
            break;
        default:
            break;
        }
    }
    return {};
}

void Form::SetSliderFromX(Control& control, float x)
{
    if (!control.intValue)
    {
        return;
    }
    const Page& page = pages_[control.page];
    const D2D1_RECT_F box = ToClient(page, control.box);
    const float r = 9.0f;
    const float t = ClampF((x - box.left - r) / std::max(1.0f, Width(box) - 2 * r),
                           0.0f, 1.0f);
    int value = control.minimum
        + static_cast<int>(std::lround(t * (control.maximum - control.minimum)));
    if (control.step > 1)
    {
        value = control.minimum
            + ((value - control.minimum + control.step / 2) / control.step)
                * control.step;
    }
    value = std::clamp(value, control.minimum, control.maximum);
    if (value != *control.intValue)
    {
        *control.intValue = value;
        Notify(control);
    }
}

void Form::OnMouseDown(float x, float y)
{
    listDragActive_ = false;
    listDragInsert_ = -1;
    const Hit hit = HitTest(x, y);
    pressed_ = hit;
    focusVisible_ = false;
    SetCapture(hwnd_);

    if (hit.target == Target::ListRow)
    {
        SetFocus(hwnd_);
        listDragStartY_ = y;
        listDragInsert_ = hit.subIndex;
    }
    else if (hit.target == Target::Control)
    {
        Control& control = *controls_[hit.index];
        if (control.kind == Kind::Edit)
        {
            SetFocus(control.edit);
            SendMessageW(control.edit, EM_SETSEL, 0, -1);
            pressed_ = Hit{};
            ReleaseCapture();
        }
        else
        {
            SetFocus(hwnd_);
            focus_ = hit;
            if (control.kind == Kind::Slider)
            {
                SetSliderFromX(control, x);
            }
        }
    }
    else if (hit.target == Target::Thumb)
    {
        const D2D1_RECT_F thumb = ThumbRect(pages_[page_]);
        thumbGrab_ = Contains(thumb, thumb.left + 1.0f, y) ? y - thumb.top
                                                           : Height(thumb) * 0.5f;
        OnMouseMove(x, y);
    }
    else if (hit.target == Target::Nav)
    {
        SetFocus(hwnd_);
        SelectPage(hit.index);
        pressed_ = Hit{};
    }
    else
    {
        SetFocus(hwnd_);
        if (hit.target != Target::None)
        {
            focus_ = hit;
        }
    }
    Invalidate();
}

void Form::OnMouseMove(float x, float y)
{
    if (!tracking_)
    {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&track);
        tracking_ = true;
    }

    if (pressed_.target == Target::ListRow
        && pressed_.index >= 0
        && pressed_.index < static_cast<int>(controls_.size()))
    {
        Control& control = *controls_[pressed_.index];
        if (!listDragActive_ && std::fabs(y - listDragStartY_) > 4.0f)
        {
            listDragActive_ = true;
        }
        if (listDragActive_)
        {
            const float py = y - PageOffset(pages_[page_]);
            const int count = static_cast<int>(control.listCache.size());
            int insertIdx = count;
            for (int r = 0; r < count; ++r)
            {
                const float mid = control.row.top
                    + (static_cast<float>(r) + 0.5f) * 42.0f;
                if (py < mid)
                {
                    insertIdx = r;
                    break;
                }
            }
            if (insertIdx != listDragInsert_)
            {
                listDragInsert_ = insertIdx;
                Invalidate();
            }
            else
            {
                Invalidate();
            }
        }
        return;
    }

    if (pressed_.target == Target::Control)
    {
        Control& control = *controls_[pressed_.index];
        if (control.kind == Kind::Slider)
        {
            SetSliderFromX(control, x);
            return;
        }
    }

    if (pressed_.target == Target::Thumb)
    {
        Page& page = pages_[page_];
        const D2D1_RECT_F viewport = Viewport();
        const D2D1_RECT_F thumb = ThumbRect(page);
        const float trackH = Height(viewport) - 8.0f - Height(thumb);
        const float t = ClampF((y - thumbGrab_ - viewport.top - 4.0f)
                                   / std::max(1.0f, trackH),
                               0.0f, 1.0f);
        SetScroll(page, t * (page.contentHeight - Height(viewport)));
        return;
    }

    const Hit hit = HitTest(x, y);
    if (hit != hover_)
    {
        hover_ = hit;
        Invalidate();
    }

    // Reveal the overlay scrollbar while hovering near it.
    const D2D1_RECT_F viewport = Viewport();
    if (!pages_.empty() && x > viewport.right - 16.0f && Contains(viewport, x, y)
        && Width(ThumbRect(pages_[page_])) > 0.0f)
    {
        scrollbarShownAt_ = GetTickCount64();
        if (scrollbarAlpha_ < 1.0f)
        {
            StartAnimation();
        }
    }
}

void Form::OnMouseUp(float x, float y)
{
    const Hit pressed = pressed_;
    const bool wasListDrag = listDragActive_;
    const int dragInsert = listDragInsert_;
    pressed_ = Hit{};
    listDragActive_ = false;
    listDragInsert_ = -1;
    if (GetCapture() == hwnd_)
    {
        ReleaseCapture();
    }

    if (pressed.target == Target::ListRow && wasListDrag
        && pressed.index >= 0
        && pressed.index < static_cast<int>(controls_.size()))
    {
        Control& control = *controls_[pressed.index];
        const int count = static_cast<int>(control.listCache.size());
        const int from = pressed.subIndex;
        const int target = dragInsert > from ? dragInsert - 1 : dragInsert;
        if (control.onListReorder && from >= 0 && from < count
            && target >= 0 && target < count && target != from)
        {
            control.onListReorder(static_cast<size_t>(from),
                                  static_cast<size_t>(target));
            Refresh();
            return;
        }
        Invalidate();
        return;
    }

    if (pressed.target == Target::Footer
        || pressed.target == Target::ControlButton
        || pressed.target == Target::ControlSecondaryButton
        || pressed.target == Target::ListEdit
        || pressed.target == Target::ListRemove
        || pressed.target == Target::GridItem
        || pressed.target == Target::GridRemove
        || (pressed.target == Target::Control
            && controls_[pressed.index]->kind != Kind::Slider))
    {
        if (HitTest(x, y) == pressed)
        {
            Activate(pressed);
        }
    }
    Invalidate();
}

void Form::OnWheel(int delta)
{
    if (pages_.empty())
    {
        return;
    }
    Page& page = pages_[page_];
    SetScroll(page, page.scroll - static_cast<float>(delta) / WHEEL_DELTA * 48.0f);
}

void Form::SetScroll(Page& page, float value)
{
    const float maxScroll = std::max(0.0f, page.contentHeight
                                               - Height(Viewport()));
    const float clamped = ClampF(value, 0.0f, maxScroll);
    if (std::abs(clamped - page.scroll) < 0.01f)
    {
        page.scroll = clamped;
        return;
    }
    page.scroll = clamped;
    if (&page == &pages_[page_] && maxScroll > 0.0f)
    {
        scrollbarShownAt_ = GetTickCount64();
        scrollbarAlpha_ = 1.0f;
        StartAnimation();
    }
    PositionEdits();
    Invalidate();
}

void Form::EnsureVisible(Control& control)
{
    if (control.page != page_)
    {
        return;
    }
    Page& page = pages_[page_];
    const float viewH = Height(Viewport());
    if (control.row.top < page.scroll)
    {
        SetScroll(page, control.row.top - 8.0f);
    }
    else if (control.row.bottom > page.scroll + viewH)
    {
        SetScroll(page, control.row.bottom - viewH + 8.0f);
    }
}

std::vector<Form::Hit> Form::FocusOrder() const
{
    std::vector<Hit> order;
    if (!pages_.empty())
    {
        for (const Section& section : pages_[page_].sections)
        {
            for (const Control* control : section.rows)
            {
                if (!IsEnabled(*control))
                {
                    continue;
                }
                int index = -1;
                for (size_t i = 0; i < controls_.size(); ++i)
                {
                    if (controls_[i].get() == control)
                    {
                        index = static_cast<int>(i);
                        break;
                    }
                }
                switch (control->kind)
                {
                case Kind::Switch:
                case Kind::Slider:
                case Kind::Choice:
                case Kind::Color:
                    order.push_back(Hit{Target::Control, index});
                    break;
                case Kind::Edit:
                    order.push_back(Hit{Target::Control, index});
                    if (!control->secondaryButtonText.empty())
                    {
                        order.push_back(
                            Hit{Target::ControlSecondaryButton, index});
                    }
                    if (!control->buttonText.empty())
                    {
                        order.push_back(Hit{Target::ControlButton, index});
                    }
                    break;
                case Kind::Action:
                    if (!control->secondaryButtonText.empty())
                    {
                        order.push_back(
                            Hit{Target::ControlSecondaryButton, index});
                    }
                    if (!control->buttonText.empty())
                    {
                        order.push_back(Hit{Target::ControlButton, index});
                    }
                    break;
                default:
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < buttons_.size(); ++i)
    {
        order.push_back(Hit{Target::Footer, static_cast<int>(i)});
    }
    return order;
}

void Form::ChangeFocus(int direction)
{
    const std::vector<Hit> order = FocusOrder();
    if (order.empty())
    {
        return;
    }
    int current = -1;
    for (size_t i = 0; i < order.size(); ++i)
    {
        if (order[i] == focus_)
        {
            current = static_cast<int>(i);
            break;
        }
    }
    const int count = static_cast<int>(order.size());
    const int next = current < 0 ? (direction > 0 ? 0 : count - 1)
                                 : (current + direction + count) % count;
    focus_ = order[next];
    focusVisible_ = true;

    if (focus_.target == Target::Control
        || focus_.target == Target::ControlButton
        || focus_.target == Target::ControlSecondaryButton)
    {
        Control& control = *controls_[focus_.index];
        EnsureVisible(control);
        if (focus_.target == Target::Control && control.kind == Kind::Edit
            && control.edit)
        {
            SetFocus(control.edit);
            SendMessageW(control.edit, EM_SETSEL, 0, -1);
        }
        else
        {
            SetFocus(hwnd_);
        }
    }
    else
    {
        SetFocus(hwnd_);
    }
    Invalidate();
}

void Form::OnKey(WPARAM key)
{
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    switch (key)
    {
    case VK_TAB:
        if (control && options_.navigation != Navigation::None)
        {
            const int count = static_cast<int>(pages_.size());
            SelectPage((page_ + (shift ? count - 1 : 1)) % count);
        }
        else
        {
            ChangeFocus(shift ? -1 : 1);
        }
        return;

    case VK_ESCAPE:
        if (onClose)
        {
            onClose();
        }
        return;

    case 'V':
        if (control)
        {
            HandlePaste();
            return;
        }
        return;

    case VK_RETURN:
        if (focusVisible_ && focus_.target == Target::Footer)
        {
            Activate(focus_);
            return;
        }
        for (const Button& button : buttons_)
        {
            if (button.role == ButtonRole::Primary && onButton)
            {
                onButton(button.id);
                return;
            }
        }
        return;

    case VK_SPACE:
        if (focus_.target != Target::None && focus_.target != Target::Nav)
        {
            if (!(focus_.target == Target::Control
                  && controls_[focus_.index]->kind == Kind::Slider))
            {
                Activate(focus_);
            }
        }
        return;

    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_HOME:
    case VK_END:
        break;

    default:
        return;
    }

    if (focus_.target == Target::Control)
    {
        Control& c = *controls_[focus_.index];
        if (c.kind == Kind::Slider && c.intValue)
        {
            const int big = std::max(c.step, (c.maximum - c.minimum) / 10);
            int value = *c.intValue;
            switch (key)
            {
            case VK_LEFT: case VK_DOWN: value -= c.step; break;
            case VK_RIGHT: case VK_UP: value += c.step; break;
            case VK_PRIOR: value += big; break;
            case VK_NEXT: value -= big; break;
            case VK_HOME: value = c.minimum; break;
            case VK_END: value = c.maximum; break;
            default: break;
            }
            value = std::clamp(value, c.minimum, c.maximum);
            if (value != *c.intValue)
            {
                *c.intValue = value;
                Notify(c);
            }
            focusVisible_ = true;
            return;
        }
        if (c.kind == Kind::Choice && c.intValue && !c.options.empty()
            && (key == VK_UP || key == VK_DOWN))
        {
            const int count = static_cast<int>(c.options.size());
            *c.intValue = std::clamp(*c.intValue + (key == VK_DOWN ? 1 : -1),
                                     0, count - 1);
            Notify(c);
            return;
        }
    }

    // Scroll the page with the keyboard when nothing else wants the keys.
    if (!pages_.empty())
    {
        Page& page = pages_[page_];
        const float viewH = Height(Viewport());
        switch (key)
        {
        case VK_UP: SetScroll(page, page.scroll - 40.0f); break;
        case VK_DOWN: SetScroll(page, page.scroll + 40.0f); break;
        case VK_PRIOR: SetScroll(page, page.scroll - viewH); break;
        case VK_NEXT: SetScroll(page, page.scroll + viewH); break;
        case VK_HOME: SetScroll(page, 0.0f); break;
        case VK_END: SetScroll(page, page.contentHeight); break;
        default: break;
        }
    }
}

void Form::Activate(const Hit& hit)
{
    switch (hit.target)
    {
    case Target::Footer:
        if (onButton)
        {
            onButton(buttons_[hit.index].id);
        }
        return;

    case Target::Nav:
        SelectPage(hit.index);
        return;

    case Target::ControlButton:
    {
        Control& control = *controls_[hit.index];
        if (control.onButton && IsEnabled(control))
        {
            control.onButton();
            Invalidate();
        }
        return;
    }

    case Target::ControlSecondaryButton:
    {
        Control& control = *controls_[hit.index];
        if (control.onSecondaryButton && IsEnabled(control))
        {
            control.onSecondaryButton();
            Invalidate();
        }
        return;
    }

    case Target::ListEdit:
    {
        Control& control = *controls_[hit.index];
        if (control.onListEdit && IsEnabled(control) && hit.subIndex >= 0)
        {
            control.onListEdit(static_cast<size_t>(hit.subIndex));
            Refresh();
        }
        return;
    }

    case Target::ListRemove:
    {
        Control& control = *controls_[hit.index];
        if (control.onListRemove && IsEnabled(control) && hit.subIndex >= 0)
        {
            control.onListRemove(static_cast<size_t>(hit.subIndex));
            Refresh();
        }
        return;
    }

    case Target::GridItem:
    {
        Control& control = *controls_[hit.index];
        if (IsEnabled(control) && hit.subIndex >= 0)
        {
            if (control.selectedGridIndex)
            {
                *control.selectedGridIndex = hit.subIndex;
            }
            if (control.onGridSelect)
            {
                control.onGridSelect(static_cast<size_t>(hit.subIndex));
            }
            Invalidate();
        }
        return;
    }

    case Target::GridRemove:
    {
        Control& control = *controls_[hit.index];
        if (control.onGridRemove && IsEnabled(control) && hit.subIndex >= 0)
        {
            control.onGridRemove(static_cast<size_t>(hit.subIndex));
            Refresh();
        }
        return;
    }

    case Target::Control:
        break;

    default:
        return;
    }

    Control& control = *controls_[hit.index];
    if (!IsEnabled(control))
    {
        return;
    }

    switch (control.kind)
    {
    case Kind::Disclosure:
        if (control.boolValue)
        {
            *control.boolValue = !*control.boolValue;
            Refresh();
        }
        break;

    case Kind::DropZone:
        if (control.onButton)
        {
            control.onButton();
            Invalidate();
        }
        else
        {
            HandlePaste();
        }
        break;

    case Kind::IconGrid:
        if (control.gridCache.empty())
        {
            HandlePaste();
        }
        break;

    case Kind::Switch:
        if (control.boolValue)
        {
            *control.boolValue = !*control.boolValue;
            Notify(control);
            StartAnimation();
        }
        break;

    case Kind::Choice:
    {
        if (!control.intValue || control.options.empty())
        {
            break;
        }
        std::vector<MenuItem> items;
        for (size_t i = 0; i < control.options.size(); ++i)
        {
            items.push_back(MenuItem::Command(
                static_cast<UINT>(i + 1), control.options[i], true,
                static_cast<int>(i) == *control.intValue));
        }
        const D2D1_RECT_F box = ToClient(pages_[control.page], control.box);
        POINT anchor{static_cast<LONG>(std::lround(Px(box.left))),
                     static_cast<LONG>(std::lround(Px(box.top)))};
        ClientToScreen(hwnd_, &anchor);
        MenuOptions options;
        options.alignItem = *control.intValue;
        options.anchorHeight = static_cast<int>(std::lround(Px(Height(box))));
        options.minWidth = static_cast<int>(std::lround(Px(Width(box))));
        const UINT chosen = TrackMenu(hwnd_, items, anchor, options);
        if (chosen > 0 && static_cast<int>(chosen - 1) != *control.intValue)
        {
            *control.intValue = static_cast<int>(chosen - 1);
            Notify(control);
        }
        Invalidate();
        break;
    }

    case Kind::Color:
    {
        if (!control.colorValue)
        {
            break;
        }
        const COLORREF original = *control.colorValue;
        COLORREF chosen = original;
        const D2D1_RECT_F boxClient = ToClient(pages_[page_], control.box);
        POINT anchor{
            static_cast<LONG>(std::lround(Px((boxClient.left + boxClient.right) * 0.5f))),
            static_cast<LONG>(std::lround(Px(boxClient.bottom + 6.0f)))
        };
        ClientToScreen(hwnd_, &anchor);
        const bool accepted = ShowColorPicker(
            hwnd_, original, anchor, chosen,
            [this, &control](COLORREF live)
            {
                *control.colorValue = live;
                Notify(control);
                Invalidate();
            });
        *control.colorValue = accepted ? chosen : original;
        Notify(control);
        Invalidate();
        break;
    }

    case Kind::Edit:
        if (control.edit)
        {
            SetFocus(control.edit);
        }
        break;

    default:
        break;
    }
}

void Form::Notify(Control& control)
{
    if (onChange)
    {
        onChange(control);
    }
    if (hwnd_)
    {
        PositionEdits();
        Invalidate();
    }
}

void Form::StartAnimation()
{
    if (hwnd_ && !timerRunning_)
    {
        SetTimer(hwnd_, kAnimTimer, 15, nullptr);
        timerRunning_ = true;
    }
}

bool Form::StepAnimation()
{
    bool active = false;
    for (auto& control : controls_)
    {
        if (control->kind != Kind::Switch || !control->boolValue)
        {
            continue;
        }
        const float target = *control->boolValue ? 1.0f : 0.0f;
        if (std::abs(control->knob - target) > 0.001f)
        {
            const float step = 15.0f / 140.0f;
            control->knob = target > control->knob
                ? std::min(target, control->knob + step)
                : std::max(target, control->knob - step);
            active = true;
        }
    }

    const ULONGLONG elapsed = GetTickCount64() - scrollbarShownAt_;
    float alpha = 0.0f;
    if (elapsed < 900)
    {
        alpha = 1.0f;
    }
    else if (elapsed < 1150)
    {
        alpha = 1.0f - static_cast<float>(elapsed - 900) / 250.0f;
    }
    if (pressed_.target == Target::Thumb)
    {
        alpha = 1.0f;
        scrollbarShownAt_ = GetTickCount64();
    }
    if (alpha != scrollbarAlpha_ || alpha > 0.0f)
    {
        active = active || alpha > 0.0f;
        scrollbarAlpha_ = alpha;
    }
    return active;
}

void Form::Invalidate()
{
    if (hwnd_)
    {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

// --- window procedure --------------------------------------------------------

LRESULT CALLBACK Form::WindowProc(HWND hwnd, UINT message, WPARAM wParam,
                                  LPARAM lParam)
{
    Form* self = nullptr;
    if (message == WM_NCCREATE)
    {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<Form*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self)
        {
            self->hwnd_ = hwnd;
        }
    }
    else
    {
        self = reinterpret_cast<Form*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (!self || self->hwnd_ != hwnd)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->HandleMessage(message, wParam, lParam);
}

LRESULT CALLBACK Form::EditSubclassProc(HWND hwnd, UINT message, WPARAM wParam,
                                        LPARAM lParam, UINT_PTR, DWORD_PTR data)
{
    auto* self = reinterpret_cast<Form*>(data);
    if (message == WM_KEYDOWN && wParam == 'V'
        && (GetKeyState(VK_CONTROL) & 0x8000) != 0)
    {
        if (self && self->hwnd_ && self->onPaste
            && (!self->canPaste || self->canPaste()))
        {
            const bool readOnly =
                (GetWindowLongW(hwnd, GWL_STYLE) & ES_READONLY) != 0;
            const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
            const bool hasMediaOrFiles =
                IsClipboardFormatAvailable(CF_HDROP)
                || IsClipboardFormatAvailable(CF_DIBV5)
                || IsClipboardFormatAvailable(CF_DIB)
                || IsClipboardFormatAvailable(CF_BITMAP)
                || (pngFmt != 0 && IsClipboardFormatAvailable(pngFmt));
            if (readOnly || hasMediaOrFiles)
            {
                self->HandlePaste();
                return 0;
            }
        }
    }
    if (message == WM_KEYDOWN
        && (wParam == VK_TAB || wParam == VK_RETURN || wParam == VK_ESCAPE))
    {
        if (self && self->hwnd_)
        {
            if (wParam == VK_TAB)
            {
                for (size_t i = 0; i < self->controls_.size(); ++i)
                {
                    if (self->controls_[i]->edit == hwnd)
                    {
                        self->focus_ = Hit{Target::Control, static_cast<int>(i)};
                    }
                }
            }
            self->OnKey(wParam);
        }
        return 0;
    }
    if (message == WM_CHAR && (wParam == L'\t' || wParam == L'\r'
                               || wParam == 0x1B))
    {
        return 0;
    }
    if (message == WM_NCDESTROY)
    {
        RemoveWindowSubclass(hwnd, &Form::EditSubclassProc, 1);
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

LRESULT Form::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_PAINT:
        Paint();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        Layout();
        Invalidate();
        return 0;

    case WM_DROPFILES:
    {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        std::vector<std::wstring> paths;
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
        for (UINT i = 0; i < count; ++i)
        {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len > 0)
            {
                std::wstring path(len + 1, L'\0');
                DragQueryFileW(drop, i, path.data(), len + 1);
                path.resize(len);
                paths.push_back(std::move(path));
            }
        }
        DragFinish(drop);
        HandleDropPaths(std::move(paths));
        return 0;
    }

    case WM_LBUTTONDOWN:
        OnMouseDown(Dip(static_cast<float>(GET_X_LPARAM(lParam))),
                    Dip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_LBUTTONDBLCLK:
    {
        const float dx = Dip(static_cast<float>(GET_X_LPARAM(lParam)));
        const float dy = Dip(static_cast<float>(GET_Y_LPARAM(lParam)));
        const Hit hit = HitTest(dx, dy);
        if (hit.target == Target::GridItem && hit.index >= 0
            && hit.index < static_cast<int>(controls_.size())
            && hit.subIndex >= 0)
        {
            Control& control = *controls_[hit.index];
            if (control.onGridActivate)
            {
                if (control.selectedGridIndex)
                {
                    *control.selectedGridIndex = hit.subIndex;
                }
                if (control.onGridSelect)
                {
                    control.onGridSelect(static_cast<size_t>(hit.subIndex));
                }
                control.onGridActivate(static_cast<size_t>(hit.subIndex));
                return 0;
            }
        }
        OnMouseDown(dx, dy);
        return 0;
    }

    case WM_MOUSEMOVE:
        OnMouseMove(Dip(static_cast<float>(GET_X_LPARAM(lParam))),
                    Dip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_LBUTTONUP:
        OnMouseUp(Dip(static_cast<float>(GET_X_LPARAM(lParam))),
                  Dip(static_cast<float>(GET_Y_LPARAM(lParam))));
        return 0;

    case WM_CAPTURECHANGED:
        if (pressed_.target != Target::None
            && reinterpret_cast<HWND>(lParam) != hwnd_)
        {
            pressed_ = Hit{};
            listDragActive_ = false;
            listDragInsert_ = -1;
            Invalidate();
        }
        return 0;

    case WM_MOUSELEAVE:
        tracking_ = false;
        if (hover_.target != Target::None)
        {
            hover_ = Hit{};
            Invalidate();
        }
        return 0;

    case WM_MOUSEWHEEL:
        OnWheel(GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case WM_KEYDOWN:
        OnKey(wParam);
        return 0;

    case WM_CHAR:
        return 0;

    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;

    case WM_TIMER:
        if (wParam == kAnimTimer)
        {
            if (!StepAnimation())
            {
                KillTimer(hwnd_, kAnimTimer);
                timerRunning_ = false;
            }
            Invalidate();
        }
        return 0;

    case WM_COMMAND:
    {
        const HWND source = reinterpret_cast<HWND>(lParam);
        const WORD code = HIWORD(wParam);
        for (size_t i = 0; i < controls_.size(); ++i)
        {
            Control& control = *controls_[i];
            if (!source || control.edit != source)
            {
                continue;
            }
            if (code == EN_CHANGE && !syncing_)
            {
                if (control.textValue)
                {
                    const int length = GetWindowTextLengthW(source);
                    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
                    const int written = GetWindowTextW(source, text.data(),
                                                       length + 1);
                    text.resize(written > 0 ? static_cast<size_t>(written) : 0);
                    *control.textValue = text;
                }
                if (onChange)
                {
                    onChange(control);
                }
                Invalidate();
            }
            else if (code == EN_SETFOCUS)
            {
                focus_ = Hit{Target::Control, static_cast<int>(i)};
                Invalidate();
            }
            else if (code == EN_KILLFOCUS)
            {
                Invalidate();
            }
            break;
        }
        return 0;
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
    {
        HDC dc = reinterpret_cast<HDC>(wParam);
        const HWND control = reinterpret_cast<HWND>(lParam);
        const bool enabled = IsWindowEnabled(control) != FALSE;
        SetTextColor(dc, ToColorRef(enabled ? palette_->text
                                            : palette_->tertiaryText));
        SetBkColor(dc, ToColorRef(palette_->fieldBg));
        return reinterpret_cast<LRESULT>(fieldBrush_);
    }

    case WM_SETTINGCHANGE:
        if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam),
                             L"ImmersiveColorSet") == 0)
        {
            UpdateTheme();
        }
        break;

    case WM_DPICHANGED:
    {
        scale_ = static_cast<float>(HIWORD(wParam)) / 96.0f;
        if (target_)
        {
            target_->SetDpi(96.0f * scale_, 96.0f * scale_);
        }
        CreateEditFonts();
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        Invalidate();
        return 0;
    }

    case WM_CLOSE:
        if (onClose)
        {
            onClose();
        }
        return 0;

    case WM_NCDESTROY:
    {
        HWND hwnd = hwnd_;
        hwnd_ = nullptr;
        timerRunning_ = false;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

} // namespace ld::ui
