#include "DockRenderer.h"
#include "ClockDigitPaths.h"
#include "Config.h"

namespace ld
{

namespace
{

/// Signed distance to a rounded rectangle (negative inside).
float RoundedRectDistance(float px, float py, const D2D1_RECT_F& rect, float radius)
{
    const float halfWidth = (rect.right - rect.left) * 0.5f;
    const float halfHeight = (rect.bottom - rect.top) * 0.5f;

    const float cx = rect.left + halfWidth;
    const float cy = rect.top + halfHeight;
    const float r = (std::min)(radius, (std::min)(halfWidth, halfHeight));

    const float dx = std::fabs(px - cx) - (halfWidth - r);
    const float dy = std::fabs(py - cy) - (halfHeight - r);

    const float ox = (std::max)(dx, 0.0f);
    const float oy = (std::max)(dy, 0.0f);

    return std::sqrt(ox * ox + oy * oy)
        + (std::min)((std::max)(dx, dy), 0.0f) - r;
}

/// D2DERR_RECREATE_TARGET, spelled out so we do not depend on d2derr.h.
constexpr HRESULT kRecreateTarget = static_cast<HRESULT>(0x8899000CL);

/// Separable box blur with edge clamping. Three passes approximate a Gaussian.
void BoxBlurHorizontal(float* data, int width, int height, int radius)
{
    if (width <= 0 || height <= 0 || radius <= 0)
    {
        return;
    }

    std::vector<float> temp(static_cast<size_t>(width));
    const float inverse = 1.0f / static_cast<float>(radius * 2 + 1);

    for (int y = 0; y < height; ++y)
    {
        float* row = data + static_cast<size_t>(y) * static_cast<size_t>(width);

        double acc = static_cast<double>(row[0]) * static_cast<double>(radius + 1);
        for (int i = 1; i <= radius; ++i)
        {
            const int index = (std::min)(i, width - 1);
            acc += row[index];
        }

        for (int x = 0; x < width; ++x)
        {
            temp[static_cast<size_t>(x)] = static_cast<float>(acc * inverse);

            const int outIndex = (std::max)(x - radius, 0);
            const int inIndex = (std::min)(x + radius + 1, width - 1);

            acc -= row[outIndex];
            acc += row[inIndex];
        }

        std::memcpy(row, temp.data(), static_cast<size_t>(width) * sizeof(float));
    }
}

void BoxBlurVertical(float* data, int width, int height, int radius)
{
    if (width <= 0 || height <= 0 || radius <= 0)
    {
        return;
    }

    std::vector<float> temp(static_cast<size_t>(height));
    const float inverse = 1.0f / static_cast<float>(radius * 2 + 1);

    for (int x = 0; x < width; ++x)
    {
        double acc = static_cast<double>(data[x]) * static_cast<double>(radius + 1);
        for (int i = 1; i <= radius; ++i)
        {
            const int index = (std::min)(i, height - 1);
            acc += data[static_cast<size_t>(index) * static_cast<size_t>(width) + x];
        }

        for (int y = 0; y < height; ++y)
        {
            temp[static_cast<size_t>(y)] = static_cast<float>(acc * inverse);

            const int outIndex = (std::max)(y - radius, 0);
            const int inIndex = (std::min)(y + radius + 1, height - 1);

            acc -= data[static_cast<size_t>(outIndex) * static_cast<size_t>(width) + x];
            acc += data[static_cast<size_t>(inIndex) * static_cast<size_t>(width) + x];
        }

        for (int y = 0; y < height; ++y)
        {
            data[static_cast<size_t>(y) * static_cast<size_t>(width) + x] =
                temp[static_cast<size_t>(y)];
        }
    }
}

D2D1_COLOR_F ClockColor(COLORREF color)
{
    return D2D1::ColorF(GetRValue(color) / 255.0f,
                        GetGValue(color) / 255.0f,
                        GetBValue(color) / 255.0f);
}

} // namespace

DockRenderer::~DockRenderer()
{
    Shutdown();
}

bool DockRenderer::Initialize()
{
    if (FAILED(CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(wic_.AddressOf()))))
    {
        return false;
    }

    if (FAILED(D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(d2d_.AddressOf()))))
    {
        return false;
    }

    if (FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite_.AddressOf()))))
    {
        return false;
    }

    CreateClockDigits();

    const D2D1_STROKE_STYLE_PROPERTIES roundStrokeProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND,
        2.0f,
        D2D1_DASH_STYLE_SOLID,
        0.0f);
    d2d_->CreateStrokeStyle(&roundStrokeProps, nullptr, 0, clockRoundStrokeStyle_.AddressOf());

    screenDC_ = GetDC(nullptr);
    return d2d_ && wic_;
}

void DockRenderer::Shutdown()
{
    ReleaseSurface();

    if (screenDC_)
    {
        ReleaseDC(nullptr, screenDC_);
        screenDC_ = nullptr;
    }

    clockRoundStrokeStyle_.Reset();
    clockDigits_ = {};
    shadow_.Reset();
    rt_.Reset();
    dwrite_.Reset();
    d2d_.Reset();
    wic_.Reset();
}

void DockRenderer::ReleaseSurface()
{
    if (rt_)
    {
        rt_.Reset();
    }

    backgroundBrush_.Reset();
    panelGradient_.Reset();
    edgeBrush_.Reset();
    rimBrush_.Reset();
    indicatorBrush_.Reset();
    badgeBrush_.Reset();
    clockFaceBrush_.Reset();
    plateSolid_.Reset();
    plateGradient_.Reset();
    plateRadialGradient_.Reset();
    plateReady_ = false;
    shadow_.Reset();

    if (memoryDC_)
    {
        if (previousBitmap_)
        {
            SelectObject(memoryDC_, previousBitmap_);
            previousBitmap_ = nullptr;
        }

        DeleteDC(memoryDC_);
        memoryDC_ = nullptr;
    }

    if (dib_)
    {
        DeleteObject(dib_);
        dib_ = nullptr;
        dibBits_ = nullptr;
    }

    width_ = 0;
    height_ = 0;
    brushDirty_ = true;
    shadowDirty_ = true;
}

bool DockRenderer::Resize(int width, int height)
{
    if (width <= 0 || height <= 0 || !d2d_)
    {
        return false;
    }

    if (rt_ && width == width_ && height == height_)
    {
        return true;
    }

    ReleaseSurface();

    HDC reference = screenDC_ ? screenDC_ : GetDC(nullptr);
    if (!reference)
    {
        return false;
    }

    memoryDC_ = CreateCompatibleDC(reference);
    if (!memoryDC_)
    {
        if (!screenDC_)
        {
            ReleaseDC(nullptr, reference);
        }

        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height; // top down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    dib_ = CreateDIBSection(
        reference, &info, DIB_RGB_COLORS, &dibBits_, nullptr, 0);

    if (!screenDC_)
    {
        ReleaseDC(nullptr, reference);
    }

    if (!dib_)
    {
        ReleaseSurface();
        return false;
    }

    if (dibBits_)
    {
        std::memset(dibBits_, 0, static_cast<size_t>(width) * height * 4);
    }

    previousBitmap_ = SelectObject(memoryDC_, dib_);

    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    if (FAILED(d2d_->CreateDCRenderTarget(&properties, rt_.AddressOf())))
    {
        ReleaseSurface();
        return false;
    }

    const RECT surface{0, 0, width, height};
    if (FAILED(rt_->BindDC(memoryDC_, &surface)))
    {
        ReleaseSurface();
        return false;
    }

    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    width_ = width;
    height_ = height;
    brushDirty_ = true;
    shadowDirty_ = true;

    return true;
}

void DockRenderer::SetOrientation(DockEdge edge,
                                  float logicalWidth,
                                  float logicalHeight)
{
    edge_ = edge;
    logicalWidth_ = logicalWidth;
    logicalHeight_ = logicalHeight;
}

bool DockRenderer::BeginDraw()
{
    if (!rt_)
    {
        return false;
    }

    rt_->BeginDraw();
    rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    rt_->SetTransform(transform.Matrix());

    drawing_ = true;

    if (shadowDirty_)
    {
        BuildShadow();
    }

    EnsureBrushes();

    return true;
}

bool DockRenderer::EndDraw()
{
    if (!rt_ || !drawing_)
    {
        return false;
    }

    drawing_ = false;

    const HRESULT hr = rt_->EndDraw(nullptr, nullptr);

    if (hr == kRecreateTarget)
    {
        const int width = width_;
        const int height = height_;
        ReleaseSurface();
        return Resize(width, height);
    }

    return SUCCEEDED(hr);
}

void DockRenderer::SetPanelStyle(float shadowBaseWidth,
                                 float panelHeight,
                                 float cornerRadius,
                                 float shadowOpacity,
                                 float shadowBlur,
                                 float shadowOffsetY)
{
    if (shadowBaseWidth != shadowBaseWidth_
        || panelHeight != panelHeight_
        || cornerRadius != cornerRadius_
        || shadowOpacity != shadowOpacity_
        || shadowBlur != shadowBlur_
        || shadowOffsetY != shadowOffsetY_)
    {
        brushDirty_ = true;
        shadowDirty_ = true;
    }

    shadowBaseWidth_ = shadowBaseWidth;
    panelHeight_ = panelHeight;
    cornerRadius_ = cornerRadius;
    shadowOpacity_ = shadowOpacity;
    shadowBlur_ = shadowBlur;
    shadowOffsetY_ = shadowOffsetY;
}

void DockRenderer::EnsureBrushes()
{
    if (!rt_ || !brushDirty_)
    {
        return;
    }

    backgroundBrush_.Reset();
    panelGradient_.Reset();
    edgeBrush_.Reset();
    rimBrush_.Reset();
    indicatorBrush_.Reset();
    badgeBrush_.Reset();

    // Built-in look: plain white. The panel opacity (a separate knob) decides
    // how much of the wallpaper shows through.
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
        backgroundBrush_.AddressOf());

    if (panelCustom_)
    {
        const D2D1_GRADIENT_STOP bgStops[] =
        {
            {0.0f, panelTop_},
            {1.0f, panelBottom_},
        };

        ComPtr<ID2D1GradientStopCollection> bgCollection;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                bgStops,
                static_cast<UINT32>(ARRAYSIZE(bgStops)),
                D2D1_GAMMA_2_2,
                D2D1_EXTEND_MODE_CLAMP,
                bgCollection.AddressOf())))
        {
            rt_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, 0.0f),
                    D2D1::Point2F(0.0f, panelHeight_)),
                bgCollection.Get(),
                panelGradient_.AddressOf());
        }
    }

    // The running dots and dividers must read against the panel: only switch to
    // dark ink when the panel is both light-coloured AND sufficiently opaque
    // (a 12% white frosted glass panel over a dark wallpaper still reads dark).
    const bool lightPanel = panelLuminance_ > 0.6f && lastBackgroundOpacity_ >= 0.45f;

    constexpr float kIndicatorOpacity = 0.80f;
    rt_->CreateSolidColorBrush(
        lightPanel
            ? D2D1::ColorF(0.16f, 0.17f, 0.20f, kIndicatorOpacity)
            : D2D1::ColorF(0.92f, 0.94f, 0.99f, kIndicatorOpacity),
        indicatorBrush_.AddressOf());

    // Panel outline: one uniform one-device-pixel hairline around the
    // whole panel. No extra top highlight or gradient.
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
        edgeBrush_.AddressOf());

    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), rimBrush_.AddressOf());

    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 0.231f, 0.188f, 1.0f), badgeBrush_.AddressOf());

    brushDirty_ = false;
}

void DockRenderer::BuildShadow()
{
    shadow_.Reset();
    shadowDirty_ = true;

    if (!rt_ || width_ == 0)
    {
        return;
    }

    const float panelWidth = shadowBaseWidth_;
    const float panelHeight = panelHeight_;

    if (panelWidth <= 0.0f || panelHeight <= 0.0f)
    {
        return;
    }

    const float spread = 1.0f;
    const int extent = static_cast<int>(
        std::ceil(shadowBlur_ * 2.0f + std::fabs(shadowOffsetY_) + spread + 2.0f));

    const int bitmapWidth = static_cast<int>(std::ceil(panelWidth)) + extent * 2;
    const int bitmapHeight = static_cast<int>(std::ceil(panelHeight)) + extent * 2;

    if (bitmapWidth <= 0 || bitmapHeight <= 0)
    {
        return;
    }

    const D2D1_RECT_F shape = D2D1::RectF(
        static_cast<float>(extent) - spread,
        static_cast<float>(extent) - spread + shadowOffsetY_,
        static_cast<float>(extent) + panelWidth + spread,
        static_cast<float>(extent) + panelHeight + spread);

    std::vector<float> alpha(
        static_cast<size_t>(bitmapWidth) * static_cast<size_t>(bitmapHeight), 0.0f);

    for (int y = 0; y < bitmapHeight; ++y)
    {
        const float py = static_cast<float>(y) + 0.5f;

        for (int x = 0; x < bitmapWidth; ++x)
        {
            const float px = static_cast<float>(x) + 0.5f;
            const float distance =
                RoundedRectDistance(px, py, shape, cornerRadius_ + spread);

            const float coverage = ClampF(0.5f - distance, 0.0f, 1.0f);

            alpha[static_cast<size_t>(y) * static_cast<size_t>(bitmapWidth)
                  + static_cast<size_t>(x)] = coverage * shadowOpacity_;
        }
    }

    int radius = static_cast<int>(std::round(shadowBlur_ * 0.5f));
    if (radius < 1)
    {
        radius = 1;
    }

    for (int pass = 0; pass < 3; ++pass)
    {
        BoxBlurHorizontal(alpha.data(), bitmapWidth, bitmapHeight, radius);
        BoxBlurVertical(alpha.data(), bitmapWidth, bitmapHeight, radius);
    }

    // Black shadow: premultiplied RGB stays zero, only alpha matters.
    std::vector<uint32_t> pixels(alpha.size(), 0);
    for (size_t i = 0; i < alpha.size(); ++i)
    {
        float a = ClampF(alpha[i], 0.0f, 1.0f) * 255.0f + 0.5f;
        if (a < 0.0f)
        {
            a = 0.0f;
        }

        if (a > 255.0f)
        {
            a = 255.0f;
        }

        pixels[i] = static_cast<uint32_t>(a) << 24;
    }

    const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    if (SUCCEEDED(rt_->CreateBitmap(
            D2D1::SizeU(static_cast<UINT32>(bitmapWidth),
                        static_cast<UINT32>(bitmapHeight)),
            pixels.data(),
            static_cast<UINT32>(bitmapWidth * 4),
            &properties,
            shadow_.AddressOf())))
    {
        shadowWidth_ = bitmapWidth;
        shadowHeight_ = bitmapHeight;
        shadowExtent_ = static_cast<float>(extent);

        // The side slices must contain the whole rounded corner plus the
        // shadow spilling past it, otherwise stretching would bend them.
        shadowSegment_ = (std::min)(
            shadowExtent_ + cornerRadius_ + shadowBlur_ * 1.5f,
            static_cast<float>(bitmapWidth) * 0.45f);

        shadowDirty_ = false;
    }
}

void DockRenderer::DrawShadow(float panelX, float panelY, float panelWidth)
{
    if (!rt_ || !shadow_)
    {
        return;
    }

    const float sourceWidth = static_cast<float>(shadowWidth_);
    const float sourceHeight = static_cast<float>(shadowHeight_);

    const float left = panelX - shadowExtent_;
    const float top = panelY - shadowExtent_;
    const float width = panelWidth + shadowExtent_ * 2.0f;
    const float segment = shadowSegment_;

    if (width <= segment * 2.0f + 1.0f)
    {
        // Degenerate: just stretch the whole thing.
        rt_->DrawBitmap(
            shadow_.Get(),
            D2D1::RectF(left, top, left + width, top + sourceHeight),
            1.0f,
            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }

    // Horizontal nine slicing: the rounded ends are drawn at 1:1 and only the
    // straight middle band is stretched, so the shadow can follow the panel
    // width without being re-blurred every frame.
    D2D1_RECT_F source = D2D1::RectF(0.0f, 0.0f, segment, sourceHeight);
    rt_->DrawBitmap(
        shadow_.Get(),
        D2D1::RectF(left, top, left + segment, top + sourceHeight),
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
        &source);

    source = D2D1::RectF(segment, 0.0f, sourceWidth - segment, sourceHeight);
    rt_->DrawBitmap(
        shadow_.Get(),
        D2D1::RectF(left + segment, top,
                    left + width - segment, top + sourceHeight),
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
        &source);

    source = D2D1::RectF(sourceWidth - segment, 0.0f, sourceWidth, sourceHeight);
    rt_->DrawBitmap(
        shadow_.Get(),
        D2D1::RectF(left + width - segment, top,
                    left + width, top + sourceHeight),
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
        &source);
}

void DockRenderer::SetPanelBackground(const D2D1_COLOR_F& top,
                                      const D2D1_COLOR_F& bottom,
                                      bool custom)
{
    if (custom == panelCustom_
        && top.r == panelTop_.r && top.g == panelTop_.g
        && top.b == panelTop_.b && top.a == panelTop_.a
        && bottom.r == panelBottom_.r && bottom.g == panelBottom_.g
        && bottom.b == panelBottom_.b && bottom.a == panelBottom_.a)
    {
        return;
    }

    panelTop_ = top;
    panelBottom_ = bottom;
    panelCustom_ = custom;

    // Built-in look is plain white; with a custom gradient, average the two
    // stops. Rec.709 luma is good enough to tell "light panel" from "dark".
    const D2D1_COLOR_F& a = custom ? top : D2D1::ColorF(1.0f, 1.0f, 1.0f);
    const D2D1_COLOR_F& b = custom ? bottom : a;

    panelLuminance_ = custom
        ? 0.5f * (0.2126f * a.r + 0.7152f * a.g + 0.0722f * a.b
                  + 0.2126f * b.r + 0.7152f * b.g + 0.0722f * b.b)
        : 1.0f;

    brushDirty_ = true;
}

void DockRenderer::DrawBackground(float panelX,
                                  float panelY,
                                  float panelWidth,
                                  float backgroundOpacity,
                                  float borderOpacity,
                                  bool liquidGlassRim)
{
    lastBackgroundOpacity_ = ClampF(backgroundOpacity, 0.0f, 1.0f);
    if (!rt_ || !backgroundBrush_)
    {
        return;
    }

    const D2D1_RECT_F rect = D2D1::RectF(
        panelX, panelY, panelX + panelWidth, panelY + panelHeight_);

    const D2D1_ROUNDED_RECT panel =
        D2D1::RoundedRect(rect, cornerRadius_, cornerRadius_);

    if (panelCustom_ && panelGradient_)
    {
        panelGradient_->SetOpacity(ClampF(backgroundOpacity, 0.0f, 1.0f));
        panelGradient_->SetTransform(
            D2D1::Matrix3x2F::Translation(0.0f, panelY));

        rt_->FillRoundedRectangle(panel, panelGradient_.Get());
    }
    else if (backgroundBrush_)
    {
        backgroundBrush_->SetOpacity(ClampF(backgroundOpacity, 0.0f, 1.0f));
        rt_->FillRoundedRectangle(panel, backgroundBrush_.Get());
    }

    if (liquidGlassRim && borderOpacity > 0.005f)
    {
        // macOS 26 Liquid Glass directional specular highlight & subtle inner
        // refraction sheen (pure D2D linear gradient, zero screen-capture cost).
        const float rimStrength = ClampF(borderOpacity, 0.0f, 1.0f);
        const D2D1_GRADIENT_STOP sheenStops[] =
        {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * rimStrength)},
            {0.18f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f * rimStrength)},
            {0.82f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * rimStrength)},
        };
        ComPtr<ID2D1GradientStopCollection> sheenColl;
        ComPtr<ID2D1LinearGradientBrush> sheenBrush;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                sheenStops, ARRAYSIZE(sheenStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                sheenColl.AddressOf()))
            && SUCCEEDED(rt_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(rect.left, rect.top),
                    D2D1::Point2F(rect.left, rect.bottom)),
                sheenColl.Get(), sheenBrush.AddressOf())))
        {
            rt_->FillRoundedRectangle(panel, sheenBrush.Get());
        }

        const D2D1_GRADIENT_STOP rimStops[] =
        {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * rimStrength)},
            {0.35f, D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.36f * rimStrength)},
            {0.70f, D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.24f * rimStrength)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f * rimStrength)},
        };
        ComPtr<ID2D1GradientStopCollection> rimColl;
        ComPtr<ID2D1LinearGradientBrush> rimGrad;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                rimStops, ARRAYSIZE(rimStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                rimColl.AddressOf()))
            && SUCCEEDED(rt_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(rect.left, rect.top),
                    D2D1::Point2F(rect.left, rect.bottom)),
                rimColl.Get(), rimGrad.AddressOf())))
        {
            constexpr float outerW = 1.35f;
            const float inset = outerW * 0.5f;
            const D2D1_RECT_F stroke = D2D1::RectF(
                rect.left + inset, rect.top + inset,
                rect.right - inset, rect.bottom - inset);
            rt_->DrawRoundedRectangle(
                D2D1::RoundedRect(stroke,
                                  (std::max)(cornerRadius_ - inset, 0.0f),
                                  (std::max)(cornerRadius_ - inset, 0.0f)),
                rimGrad.Get(), outerW);

            // Subtle second inner luminous hairline for glass thickness.
            const float innerInset = 1.8f;
            const D2D1_RECT_F innerStroke = D2D1::RectF(
                rect.left + innerInset, rect.top + innerInset,
                rect.right - innerInset, rect.bottom - innerInset);
            rimGrad->SetOpacity(0.32f);
            rt_->DrawRoundedRectangle(
                D2D1::RoundedRect(innerStroke,
                                  (std::max)(cornerRadius_ - innerInset, 0.0f),
                                  (std::max)(cornerRadius_ - innerInset, 0.0f)),
                rimGrad.Get(), 0.9f);
        }
    }
    else if (edgeBrush_)
    {
        // One physical pixel on the 96-DPI offscreen render target.
        // Insets keep the entire outline inside the filled panel.
        edgeBrush_->SetOpacity(ClampF(borderOpacity, 0.0f, 1.0f));
        constexpr float borderWidth = 1.0f;
        const float inset = borderWidth * 0.5f;
        const D2D1_RECT_F stroke = D2D1::RectF(
            rect.left + inset,
            rect.top + inset,
            rect.right - inset,
            rect.bottom - inset);

        rt_->DrawRoundedRectangle(
            D2D1::RoundedRect(stroke,
                              (std::max)(cornerRadius_ - inset, 0.0f),
                              (std::max)(cornerRadius_ - inset, 0.0f)),
            edgeBrush_.Get(),
            borderWidth);
    }
}

void DockRenderer::EnsurePlateBrush(bool gradient,
                                    const D2D1_COLOR_F& top,
                                    const D2D1_COLOR_F& bottom,
                                    int gradientStyle,
                                    bool useMiddle,
                                    const D2D1_COLOR_F& middle)
{
    if (!rt_)
    {
        return;
    }

    const int normalizedStyle = (gradient && gradientStyle != 5)
        ? std::clamp(gradientStyle, 0, 4)
        : 5;
    const bool useGradient = normalizedStyle != 5;

    if (plateReady_
        && useGradient == plateGradientActive_
        && normalizedStyle == plateGradientStyle_
        && useMiddle == plateUseMiddle_
        && top.r == plateTop_.r && top.g == plateTop_.g && top.b == plateTop_.b
        && (!useMiddle || (middle.r == plateMiddle_.r && middle.g == plateMiddle_.g
                           && middle.b == plateMiddle_.b))
        && bottom.r == plateBottom_.r && bottom.g == plateBottom_.g
        && bottom.b == plateBottom_.b)
    {
        return;
    }

    plateSolid_.Reset();
    plateGradient_.Reset();
    plateRadialGradient_.Reset();
    plateReady_ = false;

    if (useGradient)
    {
        const bool isRadial = (normalizedStyle == 3 || normalizedStyle == 4);
        D2D1_GRADIENT_STOP plateStops[3]{};
        UINT32 stopCount = 2;
        if (useMiddle && !isRadial)
        {
            plateStops[0] = {0.0f, top};
            plateStops[1] = {0.5f, middle};
            plateStops[2] = {1.0f, bottom};
            stopCount = 3;
        }
        else
        {
            plateStops[0] = {0.0f, isRadial ? bottom : top};
            plateStops[1] = {1.0f, isRadial ? top : bottom};
            stopCount = 2;
        }

        ComPtr<ID2D1GradientStopCollection> collection;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                plateStops,
                stopCount,
                D2D1_GAMMA_2_2,
                D2D1_EXTEND_MODE_CLAMP,
                collection.AddressOf())))
        {
            if (isRadial)
            {
                rt_->CreateRadialGradientBrush(
                    D2D1::RadialGradientBrushProperties(
                        D2D1::Point2F(), D2D1::Point2F(), 1.0f, 1.0f),
                    collection.Get(),
                    plateRadialGradient_.AddressOf());
            }
            else
            {
                const D2D1_POINT_2F endPoint =
                    normalizedStyle == 1 ? D2D1::Point2F(1.0f, 0.0f) :
                    normalizedStyle == 2 ? D2D1::Point2F(1.0f, 1.0f) :
                                           D2D1::Point2F(0.0f, 1.0f);
                rt_->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(0.0f, 0.0f), endPoint),
                    collection.Get(),
                    plateGradient_.AddressOf());
            }
        }
    }
    else
    {
        rt_->CreateSolidColorBrush(top, plateSolid_.AddressOf());
    }

    plateTop_ = top;
    plateMiddle_ = middle;
    plateBottom_ = bottom;
    plateUseMiddle_ = useMiddle;
    plateGradientActive_ = useGradient;
    plateGradientStyle_ = normalizedStyle;
    plateReady_ = true;
}

void DockRenderer::DrawIconBackdrop(const D2D1_RECT_F& rect,
                                    float radius,
                                    float opacity,
                                    bool gradient,
                                    const D2D1_COLOR_F& top,
                                    const D2D1_COLOR_F& bottom,
                                    int gradientStyle,
                                    bool useMiddle,
                                    const D2D1_COLOR_F& middle)
{
    if (!rt_)
    {
        return;
    }

    EnsurePlateBrush(gradient, top, bottom, gradientStyle, useMiddle, middle);

    const D2D1_ROUNDED_RECT plate = D2D1::RoundedRect(rect, radius, radius);
    const float clampedOpacity = ClampF(opacity, 0.0f, 1.0f);

    if (plateGradientActive_ && plateRadialGradient_)
    {
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float cx = (rect.left + rect.right) * 0.5f;
        const bool bottomGlow = (plateGradientStyle_ == 3);
        plateRadialGradient_->SetOpacity(clampedOpacity);
        plateRadialGradient_->SetTransform(D2D1::Matrix3x2F::Identity());
        plateRadialGradient_->SetCenter(D2D1::Point2F(
            cx, bottomGlow ? rect.bottom : (rect.top + rect.bottom) * 0.5f));
        plateRadialGradient_->SetRadiusX(w * (bottomGlow ? 0.67f : 0.58f));
        plateRadialGradient_->SetRadiusY(h * (bottomGlow ? 0.49f : 0.58f));
        rt_->FillRoundedRectangle(plate, plateRadialGradient_.Get());
        return;
    }

    if (plateGradientActive_ && plateGradient_)
    {
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        plateGradient_->SetOpacity(clampedOpacity);
        plateGradient_->SetTransform(
            plateGradientStyle_ == 1
                ? D2D1::Matrix3x2F(w, 0.0f, 0.0f, 1.0f, rect.left, 0.0f)
                : plateGradientStyle_ == 2
                    ? D2D1::Matrix3x2F(w, 0.0f, 0.0f, h, rect.left, rect.top)
                    : D2D1::Matrix3x2F(1.0f, 0.0f, 0.0f, h, 0.0f, rect.top));

        rt_->FillRoundedRectangle(plate, plateGradient_.Get());
        return;
    }

    if (plateSolid_)
    {
        plateSolid_->SetOpacity(clampedOpacity);
        rt_->FillRoundedRectangle(plate, plateSolid_.Get());
    }
}

void DockRenderer::DrawIndicator(float x, float y, float diameter)
{
    if (!rt_ || !indicatorBrush_)
    {
        return;
    }

    const float radius = diameter * 0.5f;

    rt_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(x + radius, y + radius), radius, radius),
        indicatorBrush_.Get());
}

void DockRenderer::DrawDivider(float x, float top, float bottom)
{
    if (!rt_ || !indicatorBrush_ || bottom <= top)
    {
        return;
    }

    const float oldOpacity = indicatorBrush_->GetOpacity();
    indicatorBrush_->SetOpacity(0.50f);
    // The DC render target uses physical pixels; centre a 1px stroke on
    // a pixel to avoid an unintended two-column antialiased divider.
    const float alignedX = std::floor(x) + 0.5f;
    rt_->DrawLine(D2D1::Point2F(alignedX, top),
                  D2D1::Point2F(alignedX, bottom),
                  indicatorBrush_.Get(), 1.0f);
    indicatorBrush_->SetOpacity(oldOpacity);
}

void DockRenderer::DrawDownloadStack(ID2D1Bitmap* const* images, int count,
                                     const D2D1_RECT_F& bounds,
                                     bool showPaperBackdrop)
{
    if (!rt_ || !d2d_ || count < 1) return;
    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const auto face = transform.ToPhysical(bounds);
    const float size = face.right - face.left;
    const float cx = (face.left + face.right) * 0.5f;
    const float cy = (face.top + face.bottom) * 0.5f;

    auto makeDocGeometry = [&](float left, float top, float right, float bottom,
                               float r, float fold) -> ComPtr<ID2D1PathGeometry>
    {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(d2d_->CreatePathGeometry(geo.AddressOf()))
            || FAILED(geo->Open(sink.AddressOf())))
        {
            return {};
        }
        sink->BeginFigure(D2D1::Point2F(left + r, top), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(right - fold, top));
        sink->AddLine(D2D1::Point2F(right, top + fold));
        sink->AddLine(D2D1::Point2F(right, bottom - r));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(right - r, bottom),
            D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(D2D1::Point2F(left + r, bottom));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(left, bottom - r),
            D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(D2D1::Point2F(left, top + r));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(left + r, top),
            D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close())) return {};
        return geo;
    };

    auto makeFoldGeometry = [&](float right, float top, float fold, float fr) -> ComPtr<ID2D1PathGeometry>
    {
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(d2d_->CreatePathGeometry(geo.AddressOf()))
            || FAILED(geo->Open(sink.AddressOf())))
        {
            return {};
        }
        sink->BeginFigure(D2D1::Point2F(right - fold, top), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(D2D1::Point2F(right, top + fold));
        sink->AddLine(D2D1::Point2F(right - fold + fr, top + fold));
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(right - fold, top + fold - fr),
            D2D1::SizeF(fr, fr), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close())) return {};
        return geo;
    };

    for (int i = count - 1; i >= 0; --i)
    {
        const float layer = count > 1 ? float(i) / (count - 1) : 0.f;
        const float half = size * (count > 1 ? 0.42f - layer * 0.055f : 0.48f);
        const float x = cx;
        const float y = cy + (count > 1 ? size * (0.095f - 0.165f * layer) : 0.f);
        const float angle = i == 0 ? 0.f : (i == 1 ? -5.5f : 6.0f);
        rt_->SetTransform(D2D1::Matrix3x2F::Rotation(angle, D2D1::Point2F(x, y)));

        if (count > 1 && showPaperBackdrop && badgeBrush_)
        {
            const float hx = half * 0.80f;
            const float hy = half * 0.98f;
            const float left = x - hx;
            const float top = y - hy;
            const float right = x + hx;
            const float bottom = y + hy;
            const float r = (std::max)(3.0f, half * 0.17f);
            const float fold = half * 0.40f;

            // Multi-pass soft drop shadow separates stacked sheets cleanly.
            const float shY = (std::max)(1.6f, size * 0.034f);
            if (auto shGeo = makeDocGeometry(
                    left - shY * 0.35f, top + shY * 0.45f,
                    right + shY * 0.35f, bottom + shY * 1.15f, r, fold))
            {
                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.34f : 0.22f));
                rt_->FillGeometry(shGeo.Get(), badgeBrush_.Get());
            }
            if (auto shGeo2 = makeDocGeometry(
                    left - shY * 0.8f, top + shY * 0.7f,
                    right + shY * 0.8f, bottom + shY * 1.7f, r + 1.0f, fold))
            {
                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.14f : 0.09f));
                rt_->FillGeometry(shGeo2.Get(), badgeBrush_.Get());
            }

            // Document paper sheet fill & delicate border.
            if (auto docGeo = makeDocGeometry(left, top, right, bottom, r, fold))
            {
                const float shade = i == 0 ? 0.97f : (i == 1 ? 0.88f : 0.80f);
                badgeBrush_->SetColor(D2D1::ColorF(shade, shade, shade * 1.01f, 0.98f));
                rt_->FillGeometry(docGeo.Get(), badgeBrush_.Get());

                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.14f : 0.18f));
                rt_->DrawGeometry(docGeo.Get(), badgeBrush_.Get(), (std::max)(0.9f, size * 0.018f));
            }

            // Folded top-right dog-ear corner.
            if (auto foldGeo = makeFoldGeometry(right, top, fold, (std::max)(1.8f, fold * 0.22f)))
            {
                const float fShade = i == 0 ? 0.82f : (i == 1 ? 0.74f : 0.68f);
                badgeBrush_->SetColor(D2D1::ColorF(fShade, fShade, fShade * 1.02f, 0.98f));
                rt_->FillGeometry(foldGeo.Get(), badgeBrush_.Get());
            }
        }

        const auto pixels = images[i]->GetPixelSize();
        const float iconHalf = count > 1
            ? (showPaperBackdrop ? half * 0.56f : half * 0.88f)
            : half;
        const float scale = iconHalf
            / (std::max)(1u, (std::max)(pixels.width, pixels.height));
        const float w = pixels.width * scale;
        const float h = pixels.height * scale;
        const float iconY = (count > 1 && showPaperBackdrop) ? (y + half * 0.10f) : y;
        const float imgOpacity = (count > 1)
            ? (i == 0 ? 1.0f : (i == 1 ? 0.86f : 0.74f))
            : 1.0f;

        if (count > 1 && !showPaperBackdrop && badgeBrush_)
        {
            // Stacked icons fan upward (front icon sits lower, back icons peek
            // out above it). Project a silhouette shadow biased UPWARD onto the
            // peeking layer behind each front icon, while keeping the bottom
            // shadow subtle so layers separate cleanly at the top seam.
            const float shUp = (std::max)(2.0f, size * 0.050f);
            const float shDown = (std::max)(1.0f, size * 0.020f);
            const float spread = (std::max)(1.2f, size * 0.024f);
            const D2D1_ANTIALIAS_MODE prevAA = rt_->GetAntialiasMode();
            rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            if (i < count - 1)
            {
                const float baseAlpha = (i == 0) ? 0.55f : 0.46f;
                const struct { float dx; float dy; float expand; float weight; } taps[] = {
                    {0.0f,          -shUp * 1.15f, spread * 1.15f, 0.22f},
                    {-spread,       -shUp * 0.85f, spread * 0.55f, 0.20f},
                    {spread,        -shUp * 0.85f, spread * 0.55f, 0.20f},
                    {0.0f,          -shUp * 0.45f, spread * 0.25f, 0.26f},
                    {0.0f,           shDown,       spread * 0.35f, 0.12f},
                };
                for (const auto& tap : taps)
                {
                    badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, baseAlpha * tap.weight));
                    const D2D1_RECT_F shadowRect = D2D1::RectF(
                        x - w - tap.expand + tap.dx,
                        iconY - h - tap.expand + tap.dy,
                        x + w + tap.expand + tap.dx,
                        iconY + h + tap.expand + tap.dy);
                    rt_->FillOpacityMask(images[i], badgeBrush_.Get(),
                                         D2D1_OPACITY_MASK_CONTENT_GRAPHICS,
                                         &shadowRect);
                }
            }
            else
            {
                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f));
                const D2D1_RECT_F shadowRect = D2D1::RectF(
                    x - w - spread * 0.5f,
                    iconY - h - spread * 0.5f,
                    x + w + spread * 0.5f,
                    iconY + h + spread * 0.5f + shDown);
                rt_->FillOpacityMask(images[i], badgeBrush_.Get(),
                                     D2D1_OPACITY_MASK_CONTENT_GRAPHICS,
                                     &shadowRect);
            }
            rt_->SetAntialiasMode(prevAA);
        }

        rt_->DrawBitmap(images[i],
                        D2D1::RectF(x - w, iconY - h, x + w, iconY + h),
                        imgOpacity,
                        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    rt_->SetTransform(transform.Matrix());
}

void DockRenderer::DrawIcon(ID2D1Bitmap* bitmap, const D2D1_RECT_F& destination)
{
    if (!rt_ || !bitmap)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_MATRIX_3X2_F previous = transform.Matrix();
    D2D1_RECT_F rect = transform.ToPhysical(destination);
    const D2D1_SIZE_U pixels = bitmap->GetPixelSize();
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    const float scale = (std::min)(width / pixels.width, height / pixels.height);
    const float insetX = (width - pixels.width * scale) * 0.5f;
    const float insetY = (height - pixels.height * scale) * 0.5f;
    rect.left += insetX;
    rect.top += insetY;
    rect.right -= insetX;
    rect.bottom -= insetY;

    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->DrawBitmap(bitmap, rect, 1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt_->SetTransform(previous);
}

void DockRenderer::DrawAttentionBadge(const D2D1_RECT_F& iconLogicalRect,
                                      float dpiScale,
                                      float presence,
                                      int unreadCount)
{
    if (!rt_ || !badgeBrush_ || presence <= 0.005f)
    {
        return;
    }

    presence = ClampF(presence, 0.0f, 1.0f);

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_MATRIX_3X2_F previous = transform.Matrix();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const float iconW = (std::max)(0.0f, physical.right - physical.left);
    const float ring = 1.35f * dpiScale;

    if (unreadCount > 0 && dwrite_)
    {
        const std::wstring text = unreadCount > 99
            ? L"99+" : std::to_wstring(unreadCount);
        const float animScale = 0.55f + 0.45f * presence;
        const float pillH = ClampF(iconW * 0.34f, 14.0f * dpiScale, 22.0f * dpiScale) * animScale;
        const float fontSize = pillH * 0.64f;
        const float extraW = text.size() > 1
            ? static_cast<float>(text.size() - 1) * fontSize * 0.58f : 0.0f;
        const float pillW = (std::max)(pillH, pillH + extraW);
        const float radius = pillH * 0.5f;
        const float cx = physical.right - pillH * 0.30f;
        const float cy = physical.top + pillH * 0.30f;

        const D2D1_RECT_F pill = D2D1::RectF(
            cx - pillW * 0.5f, cy - pillH * 0.5f,
            cx + pillW * 0.5f, cy + pillH * 0.5f);
        const D2D1_RECT_F shadowPill = D2D1::RectF(
            pill.left - ring, pill.top - ring + 1.1f * dpiScale,
            pill.right + ring, pill.bottom + ring + 1.1f * dpiScale);
        const D2D1_RECT_F ringPill = D2D1::RectF(
            pill.left - ring, pill.top - ring,
            pill.right + ring, pill.bottom + ring);

        badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f * presence));
        rt_->FillRoundedRectangle(
            D2D1::RoundedRect(shadowPill, radius + ring, radius + ring),
            badgeBrush_.Get());

        badgeBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * presence));
        rt_->FillRoundedRectangle(
            D2D1::RoundedRect(ringPill, radius + ring, radius + ring),
            badgeBrush_.Get());

        badgeBrush_->SetColor(D2D1::ColorF(1.0f, 0.231f, 0.188f, presence));
        rt_->FillRoundedRectangle(
            D2D1::RoundedRect(pill, radius, radius),
            badgeBrush_.Get());

        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(dwrite_->CreateTextFormat(
                L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                fontSize, L"", fmt.AddressOf())))
        {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            badgeBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, presence));
            rt_->DrawText(text.c_str(), static_cast<UINT32>(text.size()),
                          fmt.Get(), pill, badgeBrush_.Get());
        }

        rt_->SetTransform(previous);
        return;
    }

    const float baseRadius = ClampF(
        iconW * 0.135f, 4.2f * dpiScale, 9.0f * dpiScale);
    const float r = baseRadius * (0.45f + 0.55f * presence);
    const float cx = physical.right - baseRadius * 0.45f;
    const float cy = physical.top + baseRadius * 0.45f;

    badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f * presence));
    rt_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy + 1.1f * dpiScale), r + ring, r + ring),
        badgeBrush_.Get());

    badgeBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f * presence));
    rt_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy), r + ring, r + ring),
        badgeBrush_.Get());

    badgeBrush_->SetColor(D2D1::ColorF(1.0f, 0.231f, 0.188f, presence));
    rt_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r),
        badgeBrush_.Get());

    rt_->SetTransform(previous);
}

void DockRenderer::CreateClockDigits()
{
    using clock_digits::Op;
    static_assert(std::size(clock_digits::kPaths) == std::tuple_size_v<decltype(clockDigits_)>);
    for (size_t w = 0; w < clockDigits_.size(); ++w)
    {
        for (size_t i = 0; i < clockDigits_[w].size(); ++i)
        {
            ComPtr<ID2D1PathGeometry> outline;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(d2d_->CreatePathGeometry(outline.AddressOf()))
                || FAILED(outline->Open(sink.AddressOf())))
            {
                continue;
            }

            sink->SetFillMode(D2D1_FILL_MODE_WINDING);
            for (const auto& command : clock_digits::kPaths[w][i])
            {
                switch (command.op)
                {
                case Op::Move:
                    sink->BeginFigure(command.end, D2D1_FIGURE_BEGIN_FILLED);
                    break;
                case Op::Line:
                    sink->AddLine(command.end);
                    break;
                case Op::Quadratic:
                    sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(command.control, command.end));
                    break;
                case Op::Close:
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    break;
                }
            }

            if (SUCCEEDED(sink->Close())
                && SUCCEEDED(outline->GetBounds(nullptr, &clockDigits_[w][i].bounds)))
            {
                clockDigits_[w][i].outline = std::move(outline);
            }
        }
    }
}

void DockRenderer::DrawDigitalClock(const D2D1_RECT_F& iconLogicalRect,
                                    int hour, int minute,
                                    const DigitalClockColors& colors,
                                    bool hasPlate,
                                    int digitWeight)
{
    if (!rt_ || !badgeBrush_)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_RECT_F face = transform.ToPhysical(iconLogicalRect);
    const float size = (std::min)(face.right - face.left, face.bottom - face.top);
    if (size <= 6.0f)
    {
        return;
    }

    if (!clockFaceBrush_ || clockBackground_ != colors.background || clockGlow_ != colors.glow)
    {
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, ClockColor(colors.glow)},
            {1.0f, ClockColor(colors.background)},
        };
        ComPtr<ID2D1GradientStopCollection> gradient;
        clockFaceBrush_.Reset();
        if (SUCCEEDED(rt_->CreateGradientStopCollection(stops, 2, gradient.AddressOf())))
        {
            rt_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(), D2D1::Point2F(), 1.0f, 1.0f),
                gradient.Get(), clockFaceBrush_.AddressOf());
        }
        clockBackground_ = colors.background;
        clockGlow_ = colors.glow;
    }

    const auto identity = D2D1::Matrix3x2F::Identity();
    rt_->SetTransform(identity);
    const float cx = (face.left + face.right) * 0.5f;
    const float cy = (face.top + face.bottom) * 0.5f;
    if (!hasPlate)
    {
        const float rim = size * 0.035f;
        const float inset = rim * 0.5f;
        const float radius = size * 0.215f;
        const auto frame = D2D1::RoundedRect(
            D2D1::RectF(face.left + inset, face.top + inset,
                        face.right - inset, face.bottom - inset),
            radius, radius);

        ID2D1Brush* fill = badgeBrush_.Get();
        if (clockFaceBrush_)
        {
            clockFaceBrush_->SetCenter(D2D1::Point2F(cx, face.bottom));
            clockFaceBrush_->SetRadiusX((face.right - face.left) * 0.67f);
            clockFaceBrush_->SetRadiusY(size * 0.49f);
            fill = clockFaceBrush_.Get();
        }
        else
        {
            badgeBrush_->SetColor(ClockColor(colors.background));
        }
        rt_->FillRoundedRectangle(frame, fill);
        badgeBrush_->SetColor(ClockColor(colors.border));
        rt_->DrawRoundedRectangle(frame, badgeBrush_.Get(), rim);
    }

    const float divider = size * 0.022f;
    const float dividerHalfWidth = size * 0.343f;
    D2D1_COLOR_F dividerCol = ClockColor(colors.divider);
    dividerCol.a = ClampF(colors.dividerOpacity, 0.0f, 1.0f);
    const bool wide = face.right - face.left > size * 1.5f;
    if (dividerCol.a > 0.001f)
    {
        badgeBrush_->SetColor(dividerCol);
        if (wide)
        {
            for (float dy : {-0.12f, 0.12f})
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + dy * size),
                    size * 0.046f, size * 0.046f), badgeBrush_.Get());
        }
        else
        {
            rt_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx - dividerHalfWidth, cy - divider,
                                              cx + dividerHalfWidth, cy + divider),
                                  divider, divider),
                badgeBrush_.Get());
        }
    }

    const size_t weightIndex = static_cast<size_t>(std::clamp(digitWeight, 0, 2));
    auto drawRow = [&](float x, int value, float centerY, COLORREF color)
    {
        badgeBrush_->SetColor(ClockColor(color));
        for (int column = 0; column < 2; ++column)
        {
            const ClockDigit& digit =
                clockDigits_[weightIndex][column == 0 ? value / 10 : value % 10];
            if (!digit.outline)
            {
                continue;
            }
            const auto& bounds = digit.bounds;
            const float scaleY = size * (wide ? 0.55f : 0.335f) / (bounds.bottom - bounds.top);
            const float scaleX = (std::min)(scaleY * (wide ? 1.0f : 1.27f),
                                           size * (wide ? 0.35f : 0.282f) / (bounds.right - bounds.left));
            const float centerX = x + (column == 0 ? -0.198f : 0.198f) * size;
            rt_->SetTransform(D2D1::Matrix3x2F(
                scaleX, 0.0f, 0.0f, scaleY,
                centerX - scaleX * (bounds.left + bounds.right) * 0.5f,
                centerY - scaleY * (bounds.top + bounds.bottom) * 0.5f));
            rt_->FillGeometry(digit.outline.Get(), badgeBrush_.Get());
        }
    };
    const float dx = wide ? (face.right - face.left) * 0.25f : 0.0f;
    const float dy = wide ? 0.0f : size * 0.245f;
    drawRow(cx - dx, std::clamp(hour, 0, 23), cy - dy, colors.hours);
    drawRow(cx + dx, std::clamp(minute, 0, 59), cy + dy, colors.minutes);
    rt_->SetTransform(transform.Matrix());
}

void DockRenderer::DrawAnalogClock(const D2D1_RECT_F& iconLogicalRect,
                                   int hour, int minute, int second,
                                   const D2D1_COLOR_F& inkColor,
                                   const D2D1_COLOR_F& secondHandColor,
                                   bool showSecondHand)
{
    if (!rt_ || !badgeBrush_)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    const float w = physical.right - physical.left;
    const float h = physical.bottom - physical.top;
    const float size = (std::min)(w, h);
    if (size <= 6.0f)
    {
        return;
    }
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const int safeHour = std::clamp(hour, 0, 23);
    const int safeMinute = std::clamp(minute, 0, 59);
    const int safeSecond = std::clamp(second, 0, 59);

    constexpr float kPi = 3.14159265358979323846f;
    const float cx = (physical.left + physical.right) * 0.5f;
    const float cy = (physical.top + physical.bottom) * 0.5f;

    // Rounded-square perimeter (no inner circle disc): compute exact ray
    // distance from center to the inset rounded-square boundary.
    const float half = size * 0.445f;
    const float cornerR = size * 0.19f;
    const float innerCorner = half - cornerR;

    auto rayToRoundedSquare = [&](float cosA, float sinA) -> float
    {
        const float ac = std::fabs(cosA);
        const float as = std::fabs(sinA);
        const float tx = ac > 1e-5f ? (half / ac) : 1e9f;
        const float ty = as > 1e-5f ? (half / as) : 1e9f;
        const float tBox = (std::min)(tx, ty);
        const float px = ac * tBox;
        const float py = as * tBox;
        if (px <= innerCorner || py <= innerCorner)
        {
            return tBox;
        }
        const float b = ac * innerCorner + as * innerCorner;
        const float c = 2.0f * innerCorner * innerCorner - cornerR * cornerR;
        const float disc = (std::max)(0.0f, b * b - c);
        return b + std::sqrt(disc);
    };

    // Perimeter tick marks: skip 12 / 3 / 6 / 9 positions (and 59/1 flanking 12)
    // so the larger cardinal numerals sit right in the tick ring without
    // colliding with the ticks or the hands.
    ID2D1StrokeStyle* handStyle = clockRoundStrokeStyle_.Get();
    for (int i = 0; i < 60; ++i)
    {
        if (i == 0 || i == 1 || i == 59 || i == 15 || i == 30 || i == 45)
        {
            continue;
        }
        const bool isHour = (i % 5) == 0;
        const float angle = (static_cast<float>(i) / 60.0f) * 2.0f * kPi - kPi * 0.5f;
        const float cosA = std::cos(angle);
        const float sinA = std::sin(angle);
        const float outerR = rayToRoundedSquare(cosA, sinA);
        const float tickLen = size * (isHour ? 0.105f : 0.056f);
        const float innerR = (std::max)(0.0f, outerR - tickLen);

        D2D1_COLOR_F tickColor = inkColor;
        tickColor.a = isHour ? 0.86f : 0.34f;
        badgeBrush_->SetColor(tickColor);

        const float tickW = isHour
            ? (std::max)(1.4f, size * 0.023f)
            : (std::max)(0.9f, size * 0.013f);
        rt_->DrawLine(
            D2D1::Point2F(cx + cosA * innerR, cy + sinA * innerR),
            D2D1::Point2F(cx + cosA * outerR, cy + sinA * outerR),
            badgeBrush_.Get(), tickW, handStyle);
    }

    // 4 cardinal numerals (12, 3, 6, 9) replacing their corresponding ticks.
    {
        D2D1_COLOR_F numColor = inkColor;
        numColor.a = 0.92f;
        badgeBrush_->SetColor(numColor);
        const float digitH = size * 0.175f;

        auto drawDigitAt = [&](int digitIndex, float x, float y)
        {
            const ClockDigit& d = clockDigits_[2][digitIndex];
            if (!d.outline) return;
            const auto& b = d.bounds;
            const float bh = (std::max)(1.0f, b.bottom - b.top);
            const float scale = digitH / bh;
            rt_->SetTransform(D2D1::Matrix3x2F(
                scale, 0.0f, 0.0f, scale,
                x - scale * (b.left + b.right) * 0.5f,
                y - scale * (b.top + b.bottom) * 0.5f));
            rt_->FillGeometry(d.outline.Get(), badgeBrush_.Get());
        };

        const float numOffset = size * 0.355f;
        const float pairSpacing = digitH * 0.34f;
        drawDigitAt(1, cx - pairSpacing, cy - numOffset);
        drawDigitAt(2, cx + pairSpacing, cy - numOffset);
        drawDigitAt(3, cx + numOffset, cy);
        drawDigitAt(6, cx, cy + numOffset);
        drawDigitAt(9, cx - numOffset, cy);
        rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    // Hour hand: distinctly shorter and thicker than the minute hand.
    const float hourValue = static_cast<float>(safeHour % 12)
        + static_cast<float>(safeMinute) / 60.0f;
    const float hourAngle = (hourValue / 12.0f) * 2.0f * kPi - kPi * 0.5f;
    const float hourCos = std::cos(hourAngle);
    const float hourSin = std::sin(hourAngle);
    D2D1_COLOR_F hourInk = inkColor;
    hourInk.a = 0.98f;
    badgeBrush_->SetColor(hourInk);
    rt_->DrawLine(
        D2D1::Point2F(cx - hourCos * (size * 0.035f), cy - hourSin * (size * 0.035f)),
        D2D1::Point2F(cx + hourCos * (size * 0.225f), cy + hourSin * (size * 0.225f)),
        badgeBrush_.Get(), (std::max)(2.5f, size * 0.056f), handStyle);

    // Minute hand: distinctly longer and slimmer than the hour hand.
    const float minValue = static_cast<float>(safeMinute)
        + static_cast<float>(safeSecond) / 60.0f;
    const float minAngle = (minValue / 60.0f) * 2.0f * kPi - kPi * 0.5f;
    const float minCos = std::cos(minAngle);
    const float minSin = std::sin(minAngle);
    D2D1_COLOR_F minInk = inkColor;
    minInk.a = 0.94f;
    badgeBrush_->SetColor(minInk);
    rt_->DrawLine(
        D2D1::Point2F(cx - minCos * (size * 0.045f), cy - minSin * (size * 0.045f)),
        D2D1::Point2F(cx + minCos * (size * 0.34f), cy + minSin * (size * 0.34f)),
        badgeBrush_.Get(), (std::max)(1.6f, size * 0.031f), handStyle);

    // Second hand: crisp thin needle with counterweight tail (optional).
    const float hubR = (std::max)(2.2f, size * 0.034f);
    if (showSecondHand)
    {
        const float secAngle = (static_cast<float>(safeSecond) / 60.0f) * 2.0f * kPi - kPi * 0.5f;
        const float secCos = std::cos(secAngle);
        const float secSin = std::sin(secAngle);
        D2D1_COLOR_F secCol = secondHandColor;
        secCol.a = 0.98f;
        badgeBrush_->SetColor(secCol);
        rt_->DrawLine(
            D2D1::Point2F(cx - secCos * (size * 0.08f), cy - secSin * (size * 0.08f)),
            D2D1::Point2F(cx + secCos * (size * 0.38f), cy + secSin * (size * 0.38f)),
            badgeBrush_.Get(), (std::max)(1.0f, size * 0.015f), handStyle);

        // Center hub + second-hand ring + pin dot.
        badgeBrush_->SetColor(hourInk);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hubR, hubR), badgeBrush_.Get());
        badgeBrush_->SetColor(secCol);
        const float innerHubR = hubR * 0.62f;
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), innerHubR, innerHubR), badgeBrush_.Get());
    }
    else
    {
        badgeBrush_->SetColor(hourInk);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), hubR, hubR), badgeBrush_.Get());
    }
    badgeBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.95f));
    const float pinR = hubR * 0.28f;
    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), pinR, pinR), badgeBrush_.Get());

    rt_->SetTransform(transform.Matrix());
}

void DockRenderer::DrawCollectionIcon(const D2D1_RECT_F& iconLogicalRect,
                                      ID2D1Bitmap* const previewBitmaps[4],
                                      bool lightPlate, const D2D1_COLOR_F& placeholder)
{
    if (!rt_ || !d2d_ || !badgeBrush_)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_MATRIX_3X2_F previous = transform.Matrix();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const float w = physical.right - physical.left;
    const float h = physical.bottom - physical.top;
    if (w <= 6.0f || h <= 6.0f)
    {
        rt_->SetTransform(previous);
        return;
    }

    const float side = (std::min)(w, h);
    const float ox = physical.left + (w - side) * 0.5f;
    const float oy = physical.top + (h - side) * 0.5f;

    const float pad = side * 0.135f;
    const float gap = side * 0.085f;
    const float cell = (side - pad * 2.0f - gap) * 0.5f;
    const float miniR = (std::max)(2.0f, cell * 0.24f);

    if (cell <= 2.0f)
    {
        rt_->SetTransform(previous);
        return;
    }

    for (int slot = 0; slot < 4; ++slot)
    {
        const int col = slot % 2;
        const int row = slot / 2;
        const float left = ox + pad + static_cast<float>(col) * (cell + gap);
        const float top = oy + pad + static_cast<float>(row) * (cell + gap);
        const D2D1_RECT_F cellRect = D2D1::RectF(left, top, left + cell, top + cell);
        const D2D1_ROUNDED_RECT miniRound = D2D1::RoundedRect(cellRect, miniR, miniR);

        (void)lightPlate;
        if (placeholder.a > 0.001f)
        {
            badgeBrush_->SetColor(placeholder);
            rt_->FillRoundedRectangle(miniRound, badgeBrush_.Get());
        }

        ID2D1Bitmap* bmp = previewBitmaps ? previewBitmaps[slot] : nullptr;
        if (bmp)
        {
            if (PushRoundedClip(miniRound))
            {
                rt_->DrawBitmap(bmp, cellRect, 1.0f,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                PopClip();
            }
        }
    }

    rt_->SetTransform(previous);
}

void DockRenderer::DrawDropTargetRing(const D2D1_RECT_F& iconLogicalRect,
                                      float cornerRadius,
                                      float dpiScale, float opacity)
{
    if (!rt_ || !badgeBrush_)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_MATRIX_3X2_F previous = transform.Matrix();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const float stroke = (std::max)(1.5f, 2.0f * dpiScale);
    const float pad = 1.75f * stroke;
    const float radius = (std::max)(cornerRadius, 0.20f * (physical.right - physical.left)) + pad;
    const auto frame = D2D1::RoundedRect(D2D1::RectF(
        physical.left - pad, physical.top - pad,
        physical.right + pad, physical.bottom + pad), radius, radius);
    badgeBrush_->SetColor(D2D1::ColorF(1, 1, 1, 0.96f * opacity));
    rt_->DrawRoundedRectangle(frame, badgeBrush_.Get(), stroke);

    rt_->SetTransform(previous);
}

bool DockRenderer::PushRoundedClip(const D2D1_ROUNDED_RECT& clip)
{
    if (!rt_ || !d2d_)
    {
        return false;
    }

    ComPtr<ID2D1PathGeometry> geometry;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2d_->CreatePathGeometry(geometry.AddressOf()))
        || FAILED(geometry->Open(sink.AddressOf())))
    {
        return false;
    }

    const D2D1_RECT_F& r = clip.rect;
    const float rx = (std::max)(0.0f, (std::min)(clip.radiusX,
                                                  (r.right - r.left) * 0.5f));
    const float ry = (std::max)(0.0f, (std::min)(clip.radiusY,
                                                  (r.bottom - r.top) * 0.5f));
    sink->BeginFigure(D2D1::Point2F(r.left + rx, r.top),
                      D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(r.right - rx, r.top));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r.right, r.top + ry),
        D2D1::SizeF(rx, ry), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r.right, r.bottom - ry));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r.right - rx, r.bottom),
        D2D1::SizeF(rx, ry), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r.left + rx, r.bottom));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r.left, r.bottom - ry),
        D2D1::SizeF(rx, ry), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r.left, r.top + ry));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r.left + rx, r.top),
        D2D1::SizeF(rx, ry), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (SUCCEEDED(sink->Close()))
    {
        rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geometry.Get()),
                       nullptr);
        return true;
    }
    return false;
}

void DockRenderer::PopClip()
{
    if (rt_)
    {
        rt_->PopLayer();
    }
}

void DockRenderer::DrawTooltip(const std::wstring& text,
                               float centerX,
                               float bottom,
                               float scale,
                               float dpiScale,
                               float cornerRadius,
                               float opacity,
                               bool arrowUp)
{
    if (!rt_ || !dwrite_ || text.empty())
    {
        return;
    }

    const float safeScale = ClampF(scale, 0.5f, 2.0f);
    const float fontSize = 14.0f * dpiScale * safeScale;
    const float padX = 12.0f * dpiScale * safeScale;
    const float padY = 7.0f * dpiScale * safeScale;
    const float tail = 8.0f * dpiScale * safeScale;
    const float sideTail = 9.0f * dpiScale * safeScale;
    const float sideGap = 14.0f * dpiScale * safeScale;

    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwrite_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            fontSize, L"", format.AddressOf())))
    {
        return;
    }

    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format.Get(),
            1600.0f, 400.0f, layout.AddressOf())))
    {
        return;
    }

    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics)))
    {
        return;
    }

    // Constrain the drawable layout to the measured width; otherwise its
    // 1600px alignment box centres the text far outside the visible bubble.
    const float textWidth = (std::max)(metrics.width, 1.0f);
    const float textHeight = (std::max)(metrics.height, 1.0f);
    layout->SetMaxWidth(textWidth);
    layout->SetMaxHeight(textHeight);

    const float width = textWidth + padX * 2.0f;
    const float height = textHeight + padY * 2.0f;
    const bool vertical = edge_ == DockEdge::Left || edge_ == DockEdge::Right;
    const float bodyBottom = arrowUp ? bottom : bottom - tail;
    D2D1_RECT_F body{};
    float bubbleCenterX = centerX;
    float bubbleCenterY = bodyBottom - height * 0.5f;
    if (vertical)
    {
        const float anchorX = edge_ == DockEdge::Left
            ? bottom + sideGap : logicalHeight_ - bottom - sideGap;
        bubbleCenterX = edge_ == DockEdge::Left
            ? anchorX + sideTail + width * 0.5f
            : anchorX - sideTail - width * 0.5f;
        bubbleCenterY = centerX;
        body = D2D1::RectF(bubbleCenterX - width * 0.5f,
                           bubbleCenterY - height * 0.5f,
                           bubbleCenterX + width * 0.5f,
                           bubbleCenterY + height * 0.5f);
    }
    else if (arrowUp)
    {
        body = D2D1::RectF(centerX - width * 0.5f,
                           bottom + tail,
                           centerX + width * 0.5f,
                           bottom + tail + height);
    }
    else
    {
        body = D2D1::RectF(centerX - width * 0.5f,
                           bodyBottom - height,
                           centerX + width * 0.5f,
                           bodyBottom);
    }

    ComPtr<ID2D1SolidColorBrush> fill;
    ComPtr<ID2D1SolidColorBrush> border;
    ComPtr<ID2D1SolidColorBrush> ink;
    const float alpha = ClampF(opacity, 0.0f, 1.0f);
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.96f, 0.98f, 1.0f, 0.92f * alpha), fill.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.72f, 0.78f, 0.84f, 0.95f * alpha), border.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.10f, 0.14f, 0.18f, 0.96f * alpha), ink.AddressOf());

    if (!fill || !border || !ink)
    {
        return;
    }

    if (vertical)
    {
        rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    // Match the dock panel's global corner radius rather than using an
    // oversized pill shape of our own. Body and tail are one figure: filling
    // them separately left a visible seam where the translucent fills and
    // the body outline overlapped.
    const float radius = ClampF(cornerRadius, 0.0f,
        (std::min)(width, height) * 0.5f);

    TailSide side = TailSide::Bottom;
    D2D1_POINT_2F tip = D2D1::Point2F(centerX, bodyBottom + tail);
    float halfBase = tail;
    if (vertical)
    {
        halfBase = sideTail;
        if (edge_ == DockEdge::Left)
        {
            side = TailSide::Left;
            tip = D2D1::Point2F(bottom + sideGap, bubbleCenterY);
        }
        else
        {
            side = TailSide::Right;
            tip = D2D1::Point2F(logicalHeight_ - bottom - sideGap,
                                bubbleCenterY);
        }
    }
    else if (arrowUp)
    {
        side = TailSide::Top;
        tip = D2D1::Point2F(centerX, bottom);
    }

    ComPtr<ID2D1PathGeometry> bubble =
        CreateBubbleGeometry(d2d_.Get(), body, radius, side, tip, halfBase);
    if (bubble)
    {
        FillAndStrokeBubble(bubble.Get(), fill.Get(), border.Get(),
                            1.0f * dpiScale);
    }

    const D2D1_RECT_F textRect = D2D1::RectF(
        body.left + padX, body.top + padY,
        body.right - padX, body.bottom - padY);
    rt_->DrawTextLayout(
        D2D1::Point2F(textRect.left, textRect.top), layout.Get(), ink.Get(),
        D2D1_DRAW_TEXT_OPTIONS_CLIP);

    if (vertical)
    {
        rt_->SetTransform(DockTransform(edge_, logicalWidth_, logicalHeight_)
                              .Matrix());
    }
}

ComPtr<ID2D1PathGeometry> DockRenderer::CreateBubbleGeometry(
    ID2D1Factory* factory, const D2D1_RECT_F& body, float radius, TailSide side,
    D2D1_POINT_2F tip, float halfBase)
{
    ComPtr<ID2D1PathGeometry> geometry;
    if (!factory || body.right <= body.left || body.bottom <= body.top
        || FAILED(factory->CreatePathGeometry(geometry.AddressOf())))
    {
        return {};
    }

    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(sink.AddressOf())))
    {
        return {};
    }

    const float l = body.left;
    const float t = body.top;
    const float r = body.right;
    const float b = body.bottom;
    const float rad = ClampF(radius, 0.0f,
        (std::min)(r - l, b - t) * 0.5f);

    // Keep the tail on the straight part of its edge so it never cuts into
    // a rounded corner.
    auto clampAlong = [halfBase, rad](float value, float from, float to)
    {
        const float lo = from + rad + halfBase;
        const float hi = to - rad - halfBase;
        return lo <= hi ? ClampF(value, lo, hi) : (from + to) * 0.5f;
    };

    auto corner = [&](float x, float y)
    {
        if (rad > 0.0f)
        {
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(x, y), D2D1::SizeF(rad, rad), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        }
        else
        {
            sink->AddLine(D2D1::Point2F(x, y));
        }
    };

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(D2D1::Point2F(l + rad, t), D2D1_FIGURE_BEGIN_FILLED);

    if (side == TailSide::Top)
    {
        const float cx = clampAlong(tip.x, l, r);
        sink->AddLine(D2D1::Point2F(cx - halfBase, t));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(cx + halfBase, t));
    }
    sink->AddLine(D2D1::Point2F(r - rad, t));
    corner(r, t + rad);

    if (side == TailSide::Right)
    {
        const float cy = clampAlong(tip.y, t, b);
        sink->AddLine(D2D1::Point2F(r, cy - halfBase));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(r, cy + halfBase));
    }
    sink->AddLine(D2D1::Point2F(r, b - rad));
    corner(r - rad, b);

    if (side == TailSide::Bottom)
    {
        const float cx = clampAlong(tip.x, l, r);
        sink->AddLine(D2D1::Point2F(cx + halfBase, b));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(cx - halfBase, b));
    }
    sink->AddLine(D2D1::Point2F(l + rad, b));
    corner(l, b - rad);

    if (side == TailSide::Left)
    {
        const float cy = clampAlong(tip.y, t, b);
        sink->AddLine(D2D1::Point2F(l, cy + halfBase));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(l, cy - halfBase));
    }
    sink->AddLine(D2D1::Point2F(l, t + rad));
    corner(l + rad, t);

    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close()))
    {
        return {};
    }
    return geometry;
}

void DockRenderer::FillAndStrokeBubble(ID2D1Geometry* geometry,
                                       ID2D1Brush* fill,
                                       ID2D1Brush* border,
                                       float strokeWidth)
{
    if (!rt_ || !geometry)
    {
        return;
    }

    if (fill)
    {
        rt_->FillGeometry(geometry, fill);
    }

    if (border && strokeWidth > 0.0f)
    {
        // Round joins keep the tail tip and its base soft instead of
        // producing sharp miter spikes.
        ComPtr<ID2D1StrokeStyle> style;
        if (d2d_)
        {
            d2d_->CreateStrokeStyle(
                D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                nullptr, 0, style.AddressOf());
        }
        rt_->DrawGeometry(geometry, border, strokeWidth, style.Get());
    }
}

void DockRenderer::DrawPreviewBubble(const D2D1_RECT_F& body,
                                     const D2D1_RECT_F& hole,
                                     D2D1_POINT_2F tip,
                                     DockEdge edge,
                                     float scale,
                                     float cornerRadius)
{
    if (!rt_ || !d2d_ || body.right <= body.left || body.bottom <= body.top)
    {
        return;
    }

    const D2D1_MATRIX_3X2_F previous =
        DockTransform(edge_, logicalWidth_, logicalHeight_).Matrix();
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const float safeScale = ClampF(scale, 0.5f, 4.0f);
    const float halfBase = 8.0f * safeScale;

    // Opaque, and exactly the preview window's background colour
    // RGB(245, 250, 255), so the window blends into the bubble.
    ComPtr<ID2D1SolidColorBrush> fill;
    ComPtr<ID2D1SolidColorBrush> border;
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(245.0f / 255.0f, 250.0f / 255.0f, 1.0f, 1.0f),
        fill.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(184.0f / 255.0f, 199.0f / 255.0f, 214.0f / 255.0f, 1.0f),
        border.AddressOf());

    TailSide side = TailSide::Bottom;
    switch (edge)
    {
    case DockEdge::Top: side = TailSide::Top; break;
    case DockEdge::Left: side = TailSide::Left; break;
    case DockEdge::Right: side = TailSide::Right; break;
    case DockEdge::Bottom:
    default: side = TailSide::Bottom; break;
    }

    ComPtr<ID2D1PathGeometry> bubble =
        CreateBubbleGeometry(d2d_.Get(), body, cornerRadius, side, tip, halfBase);
    if (bubble && fill && border)
    {
        // Fill only the ring around the preview window, then outline the
        // whole bubble.
        const float strokeWidth = (std::max)(1.0f, safeScale / 0.8f);
        ComPtr<ID2D1RectangleGeometry> holeGeometry;
        ComPtr<ID2D1PathGeometry> ring;
        ComPtr<ID2D1GeometrySink> sink;
        if (hole.right > hole.left && hole.bottom > hole.top
            && SUCCEEDED(d2d_->CreateRectangleGeometry(
                hole, holeGeometry.AddressOf()))
            && SUCCEEDED(d2d_->CreatePathGeometry(ring.AddressOf()))
            && SUCCEEDED(ring->Open(sink.AddressOf()))
            && SUCCEEDED(bubble->CombineWithGeometry(
                holeGeometry.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr,
                sink.Get()))
            && SUCCEEDED(sink->Close()))
        {
            rt_->FillGeometry(ring.Get(), fill.Get());
            FillAndStrokeBubble(bubble.Get(), nullptr, border.Get(),
                                strokeWidth);
        }
        else
        {
            FillAndStrokeBubble(bubble.Get(), fill.Get(), border.Get(),
                                strokeWidth);
        }
    }

    rt_->SetTransform(previous);
}

void DockRenderer::DrawWindowMenu(
    const D2D1_RECT_F& rect,
    const std::vector<std::wstring>& titles,
    const std::vector<bool>& active,
    const std::vector<bool>& minimized,
    int hoveredRow,
    float dpiScale,
    float opacity)
{
    if (!rt_ || !dwrite_ || titles.empty()
        || rect.right <= rect.left || rect.bottom <= rect.top)
    {
        return;
    }

    const D2D1_MATRIX_3X2_F previous =
        DockTransform(edge_, logicalWidth_, logicalHeight_).Matrix();
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());

    const float alpha = ClampF(opacity, 0.0f, 1.0f);
    const float radius = 10.0f * dpiScale;
    const float rowHeight =
        (rect.bottom - rect.top) / static_cast<float>(titles.size());

    ComPtr<ID2D1SolidColorBrush> fill;
    ComPtr<ID2D1SolidColorBrush> border;
    ComPtr<ID2D1SolidColorBrush> ink;
    ComPtr<ID2D1SolidColorBrush> mutedInk;
    ComPtr<ID2D1SolidColorBrush> hover;
    ComPtr<ID2D1SolidColorBrush> activeDot;

    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.10f, 0.11f, 0.13f, 0.96f * alpha),
        fill.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f * alpha),
        border.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.98f * alpha),
        ink.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.76f, 0.79f, 0.84f, 0.72f * alpha),
        mutedInk.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f * alpha),
        hover.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.22f, 0.68f, 1.0f, 0.95f * alpha),
        activeDot.AddressOf());

    if (!fill || !border || !ink || !mutedInk || !hover || !activeDot)
    {
        rt_->SetTransform(previous);
        return;
    }

    const D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(rect, radius, radius);
    rt_->FillRoundedRectangle(panel, fill.Get());
    rt_->DrawRoundedRectangle(panel, border.Get(), 1.0f * dpiScale);

    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwrite_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            16.0f * dpiScale, L"", format.AddressOf())))
    {
        rt_->SetTransform(previous);
        return;
    }

    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    DWRITE_TRIMMING trimming{};
    trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(
            format.Get(), ellipsis.AddressOf())))
    {
        format->SetTrimming(&trimming, ellipsis.Get());
    }

    const float padX = 16.0f * dpiScale;
    const float dotRadius = 3.0f * dpiScale;
    const float dotX = rect.left + 10.0f * dpiScale;

    for (size_t i = 0; i < titles.size(); ++i)
    {
        const float top = rect.top + rowHeight * static_cast<float>(i);
        const float bottom = top + rowHeight;
        const D2D1_RECT_F row = D2D1::RectF(
            rect.left + 4.0f * dpiScale,
            top + 2.0f * dpiScale,
            rect.right - 4.0f * dpiScale,
            bottom - 2.0f * dpiScale);

        if (static_cast<int>(i) == hoveredRow)
        {
            rt_->FillRoundedRectangle(
                D2D1::RoundedRect(row, 7.0f * dpiScale, 7.0f * dpiScale),
                hover.Get());
        }

        if (i < active.size() && active[i])
        {
            rt_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(dotX, top + rowHeight * 0.5f),
                              dotRadius, dotRadius),
                activeDot.Get());
        }

        const float textLeft = rect.left + padX + 4.0f * dpiScale;
        const float textWidth =
            (std::max)(1.0f, rect.right - 12.0f * dpiScale - textLeft);

        ComPtr<IDWriteTextLayout> textLayout;
        if (SUCCEEDED(dwrite_->CreateTextLayout(
                titles[i].c_str(), static_cast<UINT32>(titles[i].size()),
                format.Get(), textWidth, rowHeight,
                textLayout.AddressOf())))
        {
            rt_->DrawTextLayout(
                D2D1::Point2F(textLeft, top),
                textLayout.Get(),
                (i < minimized.size() && minimized[i])
                    ? mutedInk.Get() : ink.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    rt_->SetTransform(previous);
}

void DockRenderer::DrawPlateRim(const D2D1_RECT_F& rect,
                                float radius,
                                float opacity,
                                float thickness,
                                const D2D1_COLOR_F& color)
{
    if (!rt_ || thickness <= 0.0f)
    {
        return;
    }

    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;

    if (width < 3.0f || height < 3.0f)
    {
        return;
    }

    const float widthPx = ClampF(thickness, 0.1f, 8.0f);
    const float inset = widthPx * 0.5f;
    const float r = (std::max)(radius - inset, 0.0f);
    if (!rimBrush_)
    {
        return;
    }
    rimBrush_->SetColor(color);
    rimBrush_->SetOpacity(ClampF(opacity, 0.0f, 1.0f));
    const D2D1_RECT_F stroke = D2D1::RectF(
        rect.left + inset, rect.top + inset,
        rect.right - inset, rect.bottom - inset);
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(stroke, r, r),
                              rimBrush_.Get(), widthPx);
}

} // namespace ld
