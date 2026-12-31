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
            D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(d2d1_.AddressOf()))))
    {
        if (FAILED(D2D1CreateFactory(
                D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(d2d_.AddressOf()))))
        {
            return false;
        }
    }
    else
    {
        d2d_.Reset();
        d2d1_->QueryInterface(IID_PPV_ARGS(d2d_.AddressOf()));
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

    const D2D1_STROKE_STYLE_PROPERTIES joinProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND);
    d2d_->CreateStrokeStyle(&joinProps, nullptr, 0, roundJoinStrokeStyle_.AddressOf());

    // Create hardware D3D11 + D2D1.1 + DirectComposition device stack.
    if (d2d1_)
    {
        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            kLevels,
            ARRAYSIZE(kLevels),
            D3D11_SDK_VERSION,
            d3dDevice_.AddressOf(),
            &level,
            d3dContext_.AddressOf());
        if (FAILED(hr))
        {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                kLevels,
                ARRAYSIZE(kLevels),
                D3D11_SDK_VERSION,
                d3dDevice_.AddressOf(),
                &level,
                d3dContext_.AddressOf());
        }
        if (SUCCEEDED(hr) && d3dDevice_)
        {
            if (SUCCEEDED(d3dDevice_->QueryInterface(IID_PPV_ARGS(dxgiDevice_.AddressOf())))
                && dxgiDevice_)
            {
                dxgiDevice_->SetMaximumFrameLatency(1);
                ComPtr<IDXGIAdapter> adapter;
                if (SUCCEEDED(dxgiDevice_->GetAdapter(adapter.AddressOf())) && adapter)
                {
                    adapter->GetParent(IID_PPV_ARGS(dxgiFactory_.AddressOf()));
                }
                if (SUCCEEDED(d2d1_->CreateDevice(dxgiDevice_.Get(), d2dDevice_.AddressOf()))
                    && d2dDevice_)
                {
                    d2dDevice_->CreateDeviceContext(
                        D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc_.AddressOf());
                }
                DCompositionCreateDevice(
                    dxgiDevice_.Get(),
                    __uuidof(IDCompositionDevice),
                    reinterpret_cast<void**>(dcompDevice_.AddressOf()));
            }
        }
    }

    screenDC_ = GetDC(nullptr);
    return d2d_ && wic_;
}

bool DockRenderer::BindWindow(HWND hwnd)
{
    boundHwnd_ = hwnd;
    dcompActive_ = false;
    if (!hwnd || !dcompDevice_ || !dc_ || !dxgiFactory_)
    {
        return false;
    }

    bubbleVisual_.Reset();
    dockVisual_.Reset();
    rootVisual_.Reset();
    dcompTarget_.Reset();

    if (FAILED(dcompDevice_->CreateTargetForHwnd(hwnd, TRUE, dcompTarget_.AddressOf()))
        || !dcompTarget_
        || FAILED(dcompDevice_->CreateVisual(rootVisual_.AddressOf()))
        || !rootVisual_
        || FAILED(dcompDevice_->CreateVisual(dockVisual_.AddressOf()))
        || !dockVisual_
        || FAILED(dcompDevice_->CreateVisual(bubbleVisual_.AddressOf()))
        || !bubbleVisual_)
    {
        bubbleVisual_.Reset();
        dockVisual_.Reset();
        rootVisual_.Reset();
        dcompTarget_.Reset();
        return false;
    }

    if (FAILED(rootVisual_->AddVisual(dockVisual_.Get(), FALSE, nullptr))
        || FAILED(dcompTarget_->SetRoot(rootVisual_.Get())))
    {
        bubbleVisual_.Reset();
        dockVisual_.Reset();
        rootVisual_.Reset();
        dcompTarget_.Reset();
        return false;
    }

    dc_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    dc_->SetDpi(96.0f, 96.0f);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_.Reset();
    dc_->QueryInterface(IID_PPV_ARGS(rt_.AddressOf()));
    dcompActive_ = true;
    bubbleVisibleInTree_ = false;
    lastDockOffsetX_ = -1e9f;
    lastDockOffsetY_ = -1e9f;
    lastBubbleOffsetX_ = -1e9f;
    lastBubbleOffsetY_ = -1e9f;
    dcompNeedsCommit_ = true;
    return true;
}

void DockRenderer::ReleaseDeviceResources()
{
    if (dc_)
    {
        dc_->SetTarget(nullptr);
    }
    bubbleTargetBitmap_.Reset();
    bubbleSwapChain_.Reset();
    bubbleSwapW_ = 0;
    bubbleSwapH_ = 0;
    bubbleVisibleInTree_ = false;
    bubbleNeedsPresent_ = false;

    dockTargetBitmap_.Reset();
    dockSwapChain_.Reset();
    dockStripW_ = 0;
    dockStripH_ = 0;
    dockNeedsPresent_ = false;

    bubbleVisual_.Reset();
    dockVisual_.Reset();
    rootVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    dc_.Reset();
    d2dDevice_.Reset();
    dxgiFactory_.Reset();
    dxgiDevice_.Reset();
    d3dContext_.Reset();
    d3dDevice_.Reset();
    dcompActive_ = false;
}

void DockRenderer::Shutdown()
{
    ReleaseSurface();
    ReleaseDeviceResources();

    if (screenDC_)
    {
        ReleaseDC(nullptr, screenDC_);
        screenDC_ = nullptr;
    }

    tooltipTextLayout_.Reset();
    tooltipTextFormat_.Reset();
    badgeTextFormat_.Reset();
    roundJoinStrokeStyle_.Reset();
    clockRoundStrokeStyle_.Reset();
    clockDigits_ = {};
    shadow_.Reset();
    dcRt_.Reset();
    rt_.Reset();
    dwrite_.Reset();
    d2d1_.Reset();
    d2d_.Reset();
    wic_.Reset();
}

void DockRenderer::SetActiveBarRect(const RECT& barPhysicalRect)
{
    if (barPhysicalRect.right <= barPhysicalRect.left
        || barPhysicalRect.bottom <= barPhysicalRect.top)
    {
        hasActiveBarRect_ = false;
        return;
    }
    activeBarRect_ = barPhysicalRect;
    hasActiveBarRect_ = true;
}

bool DockRenderer::EnsureDockSwapChain(int stripW, int stripH)
{
    if (!dcompActive_ || !dc_ || !dxgiFactory_ || !dockVisual_ || stripW <= 0 || stripH <= 0)
    {
        return false;
    }

    stripW = (stripW + 15) & ~15;
    stripH = (stripH + 7) & ~7;

    if (dockSwapChain_ && dockTargetBitmap_
        && stripW == dockStripW_ && stripH == dockStripH_)
    {
        return true;
    }

    dc_->SetTarget(nullptr);
    dockTargetBitmap_.Reset();

    if (!dockSwapChain_)
    {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = static_cast<UINT>(stripW);
        desc.Height = static_cast<UINT>(stripH);
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.Stereo = FALSE;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = static_cast<DXGI_SWAP_EFFECT>(4); // DXGI_SWAP_EFFECT_FLIP_DISCARD
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        desc.Flags = 0;

        if (FAILED(dxgiFactory_->CreateSwapChainForComposition(
                dxgiDevice_.Get(), &desc, nullptr, dockSwapChain_.AddressOf()))
            || !dockSwapChain_)
        {
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            if (FAILED(dxgiFactory_->CreateSwapChainForComposition(
                    dxgiDevice_.Get(), &desc, nullptr, dockSwapChain_.AddressOf()))
                || !dockSwapChain_)
            {
                return false;
            }
        }
        dockVisual_->SetContent(dockSwapChain_.Get());
        dcompNeedsCommit_ = true;
    }
    else
    {
        if (FAILED(dockSwapChain_->ResizeBuffers(
                2, static_cast<UINT>(stripW), static_cast<UINT>(stripH),
                DXGI_FORMAT_B8G8R8A8_UNORM, 0)))
        {
            dockSwapChain_.Reset();
            return false;
        }
    }

    ComPtr<IDXGISurface> backBuffer;
    if (FAILED(dockSwapChain_->GetBuffer(0, IID_PPV_ARGS(backBuffer.AddressOf())))
        || !backBuffer)
    {
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(
            backBuffer.Get(), &bp, dockTargetBitmap_.AddressOf()))
        || !dockTargetBitmap_)
    {
        return false;
    }

    dockStripW_ = stripW;
    dockStripH_ = stripH;
    return true;
}

bool DockRenderer::EnsureBubbleSwapChain(int reqW, int reqH)
{
    if (!dcompActive_ || !dc_ || !dxgiFactory_ || !bubbleVisual_ || reqW <= 0 || reqH <= 0)
    {
        return false;
    }

    const int allocW = (std::max)(64, (reqW + 31) & ~31);
    const int allocH = (std::max)(32, (reqH + 15) & ~15);

    if (bubbleSwapChain_ && bubbleTargetBitmap_
        && allocW <= bubbleSwapW_ && allocH <= bubbleSwapH_
        && allocW >= bubbleSwapW_ / 2 && allocH >= bubbleSwapH_ / 2)
    {
        return true;
    }

    dc_->SetTarget(nullptr);
    bubbleTargetBitmap_.Reset();

    if (!bubbleSwapChain_)
    {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = static_cast<UINT>(allocW);
        desc.Height = static_cast<UINT>(allocH);
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.Stereo = FALSE;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = static_cast<DXGI_SWAP_EFFECT>(4); // DXGI_SWAP_EFFECT_FLIP_DISCARD
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(dxgiFactory_->CreateSwapChainForComposition(
                dxgiDevice_.Get(), &desc, nullptr, bubbleSwapChain_.AddressOf()))
            || !bubbleSwapChain_)
        {
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            if (FAILED(dxgiFactory_->CreateSwapChainForComposition(
                    dxgiDevice_.Get(), &desc, nullptr, bubbleSwapChain_.AddressOf()))
                || !bubbleSwapChain_)
            {
                return false;
            }
        }
        bubbleVisual_->SetContent(bubbleSwapChain_.Get());
        dcompNeedsCommit_ = true;
    }
    else
    {
        if (FAILED(bubbleSwapChain_->ResizeBuffers(
                2, static_cast<UINT>(allocW), static_cast<UINT>(allocH),
                DXGI_FORMAT_B8G8R8A8_UNORM, 0)))
        {
            bubbleSwapChain_.Reset();
            return false;
        }
    }

    ComPtr<IDXGISurface> backBuffer;
    if (FAILED(bubbleSwapChain_->GetBuffer(0, IID_PPV_ARGS(backBuffer.AddressOf())))
        || !backBuffer)
    {
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(
            backBuffer.Get(), &bp, bubbleTargetBitmap_.AddressOf()))
        || !bubbleTargetBitmap_)
    {
        return false;
    }

    bubbleSwapW_ = allocW;
    bubbleSwapH_ = allocH;
    cachedBubbleText_.clear();
    cachedBubbleIsTooltip_ = false;
    return true;
}

void DockRenderer::ReleaseSurface()
{
    if (dc_)
    {
        dc_->SetTarget(nullptr);
    }
    dockTargetBitmap_.Reset();
    dockStripW_ = 0;
    dockStripH_ = 0;
    dockNeedsPresent_ = false;

    dcRt_.Reset();
    if (!dcompActive_)
    {
        rt_.Reset();
    }

    backgroundBrush_.Reset();
    panelGradient_.Reset();
    liquidSheenBrush_.Reset();
    liquidRimBrush_.Reset();
    edgeBrush_.Reset();
    rimBrush_.Reset();
    indicatorBrush_.Reset();
    badgeBrush_.Reset();
    tooltipFillBrush_.Reset();
    tooltipBorderBrush_.Reset();
    tooltipInkBrush_.Reset();
    previewFillBrush_.Reset();
    previewBorderBrush_.Reset();
    clockFaceBrush_.Reset();
    plateBrushCache_ = {};
    activePlateSlot_ = -1;
    cachedDownloadGeo_ = {};
    shadow_.Reset();
    cachedBubbleText_.clear();
    cachedBubbleIsTooltip_ = false;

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

    if (dcompActive_ && dc_)
    {
        const RECT bar = hasActiveBarRect_
            ? activeBarRect_ : RECT{0, 0, width, height};
        const int stripW = (std::max)(16, static_cast<int>(bar.right - bar.left));
        const int stripH = (std::max)(16, static_cast<int>(bar.bottom - bar.top));
        if (!EnsureDockSwapChain(stripW, stripH))
        {
            return false;
        }
        if (rt_.Get() != dc_.Get())
        {
            rt_.Reset();
            dc_->QueryInterface(IID_PPV_ARGS(rt_.AddressOf()));
        }
        if (width != width_ || height != height_)
        {
            width_ = width;
            height_ = height;
            shadowDirty_ = true;
        }
        return true;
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

    if (FAILED(d2d_->CreateDCRenderTarget(&properties, dcRt_.AddressOf())) || !dcRt_)
    {
        ReleaseSurface();
        return false;
    }

    const RECT surface{0, 0, width, height};
    if (FAILED(dcRt_->BindDC(memoryDC_, &surface)))
    {
        ReleaseSurface();
        return false;
    }

    rt_.Reset();
    dcRt_->QueryInterface(IID_PPV_ARGS(rt_.AddressOf()));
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

    pendingTooltip_.active = false;
    pendingPreview_.active = false;

    if (dcompActive_ && dc_)
    {
        const RECT bar = hasActiveBarRect_
            ? activeBarRect_ : RECT{0, 0, width_, height_};
        const int stripW = (std::max)(16, static_cast<int>(bar.right - bar.left));
        const int stripH = (std::max)(16, static_cast<int>(bar.bottom - bar.top));
        if (!EnsureDockSwapChain(stripW, stripH) || !dockTargetBitmap_)
        {
            return false;
        }
        renderOffsetX_ = static_cast<float>(bar.left);
        renderOffsetY_ = static_cast<float>(bar.top);
        dc_->SetTarget(dockTargetBitmap_.Get());
    }
    else
    {
        renderOffsetX_ = 0.0f;
        renderOffsetY_ = 0.0f;
    }

    rt_->BeginDraw();
    rt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt_->SetTransform(LogicalTransform());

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

    if (hr == kRecreateTarget
        || hr == DXGI_ERROR_DEVICE_REMOVED
        || hr == DXGI_ERROR_DEVICE_RESET)
    {
        const int width = width_;
        const int height = height_;
        const HWND hwnd = boundHwnd_;
        ReleaseSurface();
        if (dcompActive_)
        {
            ReleaseDeviceResources();
            Initialize();
            if (hwnd)
            {
                BindWindow(hwnd);
            }
        }
        return Resize(width, height);
    }

    if (FAILED(hr))
    {
        return false;
    }

    if (dcompActive_ && dc_)
    {
        dc_->SetTarget(nullptr);
        dockNeedsPresent_ = true;
        RenderBubbleOverlay();
    }

    return true;
}

bool DockRenderer::PresentComposition(POINT sourceOrigin)
{
    if (!dcompActive_ || !dcompDevice_ || !dockVisual_)
    {
        return false;
    }

    const RECT bar = hasActiveBarRect_
        ? activeBarRect_ : RECT{0, 0, width_, height_};
    const float dockOffX = static_cast<float>(bar.left - sourceOrigin.x);
    const float dockOffY = static_cast<float>(bar.top - sourceOrigin.y);
    if (std::fabs(dockOffX - lastDockOffsetX_) > 0.01f
        || std::fabs(dockOffY - lastDockOffsetY_) > 0.01f)
    {
        dockVisual_->SetOffsetX(dockOffX);
        dockVisual_->SetOffsetY(dockOffY);
        lastDockOffsetX_ = dockOffX;
        lastDockOffsetY_ = dockOffY;
        dcompNeedsCommit_ = true;
    }

    if (bubbleVisibleInTree_ && bubbleVisual_)
    {
        const float bubOffX = bubblePosX_ - static_cast<float>(sourceOrigin.x);
        const float bubOffY = bubblePosY_ - static_cast<float>(sourceOrigin.y);
        if (std::fabs(bubOffX - lastBubbleOffsetX_) > 0.01f
            || std::fabs(bubOffY - lastBubbleOffsetY_) > 0.01f)
        {
            bubbleVisual_->SetOffsetX(bubOffX);
            bubbleVisual_->SetOffsetY(bubOffY);
            lastBubbleOffsetX_ = bubOffX;
            lastBubbleOffsetY_ = bubOffY;
            dcompNeedsCommit_ = true;
        }
    }

    if (dockNeedsPresent_ && dockSwapChain_)
    {
        DXGI_PRESENT_PARAMETERS params{};
        const HRESULT hr = dockSwapChain_->Present1(0, 0, &params);
        dockNeedsPresent_ = false;
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            return false;
        }
        dcompNeedsCommit_ = true;
    }

    if (bubbleNeedsPresent_ && bubbleSwapChain_)
    {
        DXGI_PRESENT_PARAMETERS params{};
        bubbleSwapChain_->Present1(0, 0, &params);
        bubbleNeedsPresent_ = false;
        dcompNeedsCommit_ = true;
    }

    if (dcompNeedsCommit_)
    {
        dcompDevice_->Commit();
        dcompNeedsCommit_ = false;
    }

    return true;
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
    liquidSheenBrush_.Reset();
    liquidRimBrush_.Reset();
    edgeBrush_.Reset();
    rimBrush_.Reset();
    indicatorBrush_.Reset();
    badgeBrush_.Reset();
    tooltipFillBrush_.Reset();
    tooltipBorderBrush_.Reset();
    tooltipInkBrush_.Reset();
    previewFillBrush_.Reset();
    previewBorderBrush_.Reset();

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

    {
        const D2D1_GRADIENT_STOP sheenStops[] =
        {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f)},
            {0.18f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.04f)},
            {0.82f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f)},
        };
        ComPtr<ID2D1GradientStopCollection> sheenColl;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                sheenStops, ARRAYSIZE(sheenStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                sheenColl.AddressOf())))
        {
            rt_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, 0.0f),
                    D2D1::Point2F(0.0f, (std::max)(1.0f, panelHeight_))),
                sheenColl.Get(), liquidSheenBrush_.AddressOf());
        }

        const D2D1_GRADIENT_STOP rimStops[] =
        {
            {0.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f)},
            {0.35f, D2D1::ColorF(0.95f, 0.97f, 1.0f, 0.36f)},
            {0.70f, D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.24f)},
            {1.00f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.68f)},
        };
        ComPtr<ID2D1GradientStopCollection> rimColl;
        if (SUCCEEDED(rt_->CreateGradientStopCollection(
                rimStops, ARRAYSIZE(rimStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                rimColl.AddressOf())))
        {
            rt_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, 0.0f),
                    D2D1::Point2F(0.0f, (std::max)(1.0f, panelHeight_))),
                rimColl.Get(), liquidRimBrush_.AddressOf());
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

    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.96f, 0.98f, 1.0f, 1.0f), tooltipFillBrush_.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.72f, 0.78f, 0.84f, 1.0f), tooltipBorderBrush_.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(0.10f, 0.14f, 0.18f, 1.0f), tooltipInkBrush_.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(245.0f / 255.0f, 250.0f / 255.0f, 1.0f, 1.0f),
        previewFillBrush_.AddressOf());
    rt_->CreateSolidColorBrush(
        D2D1::ColorF(184.0f / 255.0f, 199.0f / 255.0f, 214.0f / 255.0f, 1.0f),
        previewBorderBrush_.AddressOf());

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
        // refraction sheen using cached linear gradient brushes (zero per-frame allocations).
        const float rimStrength = ClampF(borderOpacity, 0.0f, 1.0f);
        if (liquidSheenBrush_)
        {
            liquidSheenBrush_->SetStartPoint(D2D1::Point2F(rect.left, rect.top));
            liquidSheenBrush_->SetEndPoint(D2D1::Point2F(rect.left, rect.bottom));
            liquidSheenBrush_->SetOpacity(rimStrength);
            rt_->FillRoundedRectangle(panel, liquidSheenBrush_.Get());
        }

        if (liquidRimBrush_)
        {
            liquidRimBrush_->SetStartPoint(D2D1::Point2F(rect.left, rect.top));
            liquidRimBrush_->SetEndPoint(D2D1::Point2F(rect.left, rect.bottom));
            liquidRimBrush_->SetOpacity(rimStrength);

            constexpr float outerW = 1.35f;
            const float inset = outerW * 0.5f;
            const D2D1_RECT_F stroke = D2D1::RectF(
                rect.left + inset, rect.top + inset,
                rect.right - inset, rect.bottom - inset);
            rt_->DrawRoundedRectangle(
                D2D1::RoundedRect(stroke,
                                  (std::max)(cornerRadius_ - inset, 0.0f),
                                  (std::max)(cornerRadius_ - inset, 0.0f)),
                liquidRimBrush_.Get(), outerW);

            // Subtle second inner luminous hairline for glass thickness.
            const float innerInset = 1.8f;
            const D2D1_RECT_F innerStroke = D2D1::RectF(
                rect.left + innerInset, rect.top + innerInset,
                rect.right - innerInset, rect.bottom - innerInset);
            liquidRimBrush_->SetOpacity(rimStrength * 0.32f);
            rt_->DrawRoundedRectangle(
                D2D1::RoundedRect(innerStroke,
                                  (std::max)(cornerRadius_ - innerInset, 0.0f),
                                  (std::max)(cornerRadius_ - innerInset, 0.0f)),
                liquidRimBrush_.Get(), 0.9f);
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
    activePlateSlot_ = -1;
    if (!rt_)
    {
        return;
    }

    const int normalizedStyle = (gradient && gradientStyle != 5)
        ? std::clamp(gradientStyle, 0, 4)
        : 5;
    const bool useGradient = normalizedStyle != 5;
    ++plateBrushClock_;

    int targetIdx = -1;
    uint64_t oldestTick = UINT64_MAX;
    int lruIdx = 0;

    for (int i = 0; i < static_cast<int>(plateBrushCache_.size()); ++i)
    {
        PlateBrushSlot& slot = plateBrushCache_[static_cast<size_t>(i)];
        if (slot.valid
            && useGradient == slot.gradientActive
            && normalizedStyle == slot.gradientStyle
            && useMiddle == slot.useMiddle
            && top.r == slot.top.r && top.g == slot.top.g && top.b == slot.top.b
            && (!useMiddle || (middle.r == slot.middle.r && middle.g == slot.middle.g
                               && middle.b == slot.middle.b))
            && bottom.r == slot.bottom.r && bottom.g == slot.bottom.g
            && bottom.b == slot.bottom.b)
        {
            slot.lastUsedTick = plateBrushClock_;
            activePlateSlot_ = i;
            return;
        }
        if (!slot.valid && targetIdx < 0)
        {
            targetIdx = i;
        }
        if (slot.lastUsedTick < oldestTick)
        {
            oldestTick = slot.lastUsedTick;
            lruIdx = i;
        }
    }

    if (targetIdx < 0)
    {
        targetIdx = lruIdx;
    }

    PlateBrushSlot& slot = plateBrushCache_[static_cast<size_t>(targetIdx)];
    slot.solid.Reset();
    slot.linear.Reset();
    slot.radial.Reset();
    slot.valid = false;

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
                    slot.radial.AddressOf());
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
                    slot.linear.AddressOf());
            }
        }
    }
    else
    {
        rt_->CreateSolidColorBrush(top, slot.solid.AddressOf());
    }

    slot.top = top;
    slot.middle = middle;
    slot.bottom = bottom;
    slot.useMiddle = useMiddle;
    slot.gradientActive = useGradient;
    slot.gradientStyle = normalizedStyle;
    slot.lastUsedTick = plateBrushClock_;
    slot.valid = true;
    activePlateSlot_ = targetIdx;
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
    if (activePlateSlot_ < 0)
    {
        return;
    }
    PlateBrushSlot& slot = plateBrushCache_[static_cast<size_t>(activePlateSlot_)];

    const D2D1_ROUNDED_RECT plate = D2D1::RoundedRect(rect, radius, radius);
    const float clampedOpacity = ClampF(opacity, 0.0f, 1.0f);

    if (slot.gradientActive && slot.radial)
    {
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        const float cx = (rect.left + rect.right) * 0.5f;
        const bool bottomGlow = (slot.gradientStyle == 3);
        slot.radial->SetOpacity(clampedOpacity);
        slot.radial->SetTransform(D2D1::Matrix3x2F::Identity());
        slot.radial->SetCenter(D2D1::Point2F(
            cx, bottomGlow ? rect.bottom : (rect.top + rect.bottom) * 0.5f));
        slot.radial->SetRadiusX(w * (bottomGlow ? 0.67f : 0.58f));
        slot.radial->SetRadiusY(h * (bottomGlow ? 0.49f : 0.58f));
        rt_->FillRoundedRectangle(plate, slot.radial.Get());
        return;
    }

    if (slot.gradientActive && slot.linear)
    {
        const float w = rect.right - rect.left;
        const float h = rect.bottom - rect.top;
        slot.linear->SetOpacity(clampedOpacity);
        slot.linear->SetTransform(
            slot.gradientStyle == 1
                ? D2D1::Matrix3x2F(w, 0.0f, 0.0f, 1.0f, rect.left, 0.0f)
                : slot.gradientStyle == 2
                    ? D2D1::Matrix3x2F(w, 0.0f, 0.0f, h, rect.left, rect.top)
                    : D2D1::Matrix3x2F(1.0f, 0.0f, 0.0f, h, 0.0f, rect.top));

        rt_->FillRoundedRectangle(plate, slot.linear.Get());
        return;
    }

    if (slot.solid)
    {
        slot.solid->SetOpacity(clampedOpacity);
        rt_->FillRoundedRectangle(plate, slot.solid.Get());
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

    if (count > 1 && showPaperBackdrop)
    {
        const float sizeSnap = std::round(size * 4.0f) * 0.25f;
        if (std::fabs(cachedDownloadGeo_.sizeKey - sizeSnap) > 0.01f)
        {
            cachedDownloadGeo_ = {};
            cachedDownloadGeo_.sizeKey = sizeSnap;
            for (int k = 0; k < count && k < 3; ++k)
            {
                const float layer = float(k) / (count - 1);
                const float half = sizeSnap * (0.42f - layer * 0.055f);
                const float hx = half * 0.80f;
                const float hy = half * 0.98f;
                const float r = (std::max)(3.0f, half * 0.17f);
                const float fold = half * 0.40f;
                const float shY = (std::max)(1.6f, sizeSnap * 0.034f);

                cachedDownloadGeo_.shadow1[k] = makeDocGeometry(
                    -hx - shY * 0.35f, -hy + shY * 0.45f,
                    hx + shY * 0.35f, hy + shY * 1.15f, r, fold);
                cachedDownloadGeo_.shadow2[k] = makeDocGeometry(
                    -hx - shY * 0.8f, -hy + shY * 0.7f,
                    hx + shY * 0.8f, hy + shY * 1.7f, r + 1.0f, fold);
                cachedDownloadGeo_.sheet[k] = makeDocGeometry(-hx, -hy, hx, hy, r, fold);
                cachedDownloadGeo_.fold[k] = makeFoldGeometry(
                    hx, -hy, fold, (std::max)(1.8f, fold * 0.22f));
            }
        }
    }

    for (int i = count - 1; i >= 0; --i)
    {
        const float layer = count > 1 ? float(i) / (count - 1) : 0.f;
        const float half = size * (count > 1 ? 0.42f - layer * 0.055f : 0.48f);
        const float x = cx;
        const float y = cy + (count > 1 ? size * (0.095f - 0.165f * layer) : 0.f);
        const float angle = i == 0 ? 0.f : (i == 1 ? -5.5f : 6.0f);

        if (count > 1 && showPaperBackdrop && badgeBrush_ && i < 3)
        {
            rt_->SetTransform(
                D2D1::Matrix3x2F::Translation(x, y)
                * D2D1::Matrix3x2F::Rotation(angle, D2D1::Point2F(x, y))
                * BasePhysicalTransform());

            if (ID2D1PathGeometry* shGeo = cachedDownloadGeo_.shadow1[i].Get())
            {
                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.34f : 0.22f));
                rt_->FillGeometry(shGeo, badgeBrush_.Get());
            }
            if (ID2D1PathGeometry* shGeo2 = cachedDownloadGeo_.shadow2[i].Get())
            {
                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.14f : 0.09f));
                rt_->FillGeometry(shGeo2, badgeBrush_.Get());
            }
            if (ID2D1PathGeometry* docGeo = cachedDownloadGeo_.sheet[i].Get())
            {
                const float shade = i == 0 ? 0.97f : (i == 1 ? 0.88f : 0.80f);
                badgeBrush_->SetColor(D2D1::ColorF(shade, shade, shade * 1.01f, 0.98f));
                rt_->FillGeometry(docGeo, badgeBrush_.Get());

                badgeBrush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, i == 0 ? 0.14f : 0.18f));
                rt_->DrawGeometry(docGeo, badgeBrush_.Get(), (std::max)(0.9f, size * 0.018f));
            }
            if (ID2D1PathGeometry* foldGeo = cachedDownloadGeo_.fold[i].Get())
            {
                const float fShade = i == 0 ? 0.82f : (i == 1 ? 0.74f : 0.68f);
                badgeBrush_->SetColor(D2D1::ColorF(fShade, fShade, fShade * 1.02f, 0.98f));
                rt_->FillGeometry(foldGeo, badgeBrush_.Get());
            }
        }

        rt_->SetTransform(D2D1::Matrix3x2F::Rotation(angle, D2D1::Point2F(x, y))
                          * BasePhysicalTransform());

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
    rt_->SetTransform(LogicalTransform());
}

void DockRenderer::DrawIcon(ID2D1Bitmap* bitmap, const D2D1_RECT_F& destination)
{
    if (!rt_ || !bitmap)
    {
        return;
    }

    const DockTransform transform(edge_, logicalWidth_, logicalHeight_);
    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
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

    rt_->SetTransform(BasePhysicalTransform());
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
    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(BasePhysicalTransform());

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

        const int fontKey = static_cast<int>(std::lround(fontSize * 20.0f));
        if (!badgeTextFormat_ || badgeTextFontKey_ != fontKey)
        {
            badgeTextFormat_.Reset();
            if (SUCCEEDED(dwrite_->CreateTextFormat(
                    L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    static_cast<float>(fontKey) / 20.0f, L"",
                    badgeTextFormat_.AddressOf())))
            {
                badgeTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                badgeTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                badgeTextFontKey_ = fontKey;
            }
        }
        if (badgeTextFormat_)
        {
            badgeBrush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, presence));
            rt_->DrawText(text.c_str(), static_cast<UINT32>(text.size()),
                          badgeTextFormat_.Get(), pill, badgeBrush_.Get());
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

    const auto basePhys = BasePhysicalTransform();
    rt_->SetTransform(basePhys);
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
                centerY - scaleY * (bounds.top + bounds.bottom) * 0.5f) * basePhys);
            rt_->FillGeometry(digit.outline.Get(), badgeBrush_.Get());
        }
    };
    const float dx = wide ? (face.right - face.left) * 0.25f : 0.0f;
    const float dy = wide ? 0.0f : size * 0.245f;
    drawRow(cx - dx, std::clamp(hour, 0, 23), cy - dy, colors.hours);
    drawRow(cx + dx, std::clamp(minute, 0, 59), cy + dy, colors.minutes);
    rt_->SetTransform(LogicalTransform());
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
    const auto basePhys = BasePhysicalTransform();
    rt_->SetTransform(basePhys);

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
                y - scale * (b.top + b.bottom) * 0.5f) * basePhys);
            rt_->FillGeometry(d.outline.Get(), badgeBrush_.Get());
        };

        const float numOffset = size * 0.355f;
        const float pairSpacing = digitH * 0.34f;
        drawDigitAt(1, cx - pairSpacing, cy - numOffset);
        drawDigitAt(2, cx + pairSpacing, cy - numOffset);
        drawDigitAt(3, cx + numOffset, cy);
        drawDigitAt(6, cx, cy + numOffset);
        drawDigitAt(9, cx - numOffset, cy);
        rt_->SetTransform(basePhys);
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

    rt_->SetTransform(LogicalTransform());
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
    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(BasePhysicalTransform());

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
            // Mini preview bitmaps already carry a pre-baked 0.24f rounded alpha mask.
            rt_->DrawBitmap(bmp, cellRect, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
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
    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
    const D2D1_RECT_F physical = transform.ToPhysical(iconLogicalRect);
    rt_->SetTransform(BasePhysicalTransform());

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

bool DockRenderer::MeasureAndLayoutTooltip(const std::wstring& text,
                                           float centerX,
                                           float bottom,
                                           float scale,
                                           float dpiScale,
                                           bool arrowUp,
                                           D2D1_RECT_F& outBody,
                                           D2D1_POINT_2F& outTip,
                                           TailSide& outSide,
                                           float& outHalfBase,
                                           float& outPadX,
                                           float& outPadY)
{
    if (!dwrite_ || text.empty())
    {
        return false;
    }

    const float safeScale = ClampF(scale, 0.5f, 2.0f);
    const float fontSize = 14.0f * dpiScale * safeScale;
    outPadX = 12.0f * dpiScale * safeScale;
    outPadY = 7.0f * dpiScale * safeScale;
    const float tail = 8.0f * dpiScale * safeScale;
    const float sideTail = 9.0f * dpiScale * safeScale;
    const float sideGap = 14.0f * dpiScale * safeScale;

    const int fontKey = static_cast<int>(std::lround(fontSize * 20.0f));
    if (!tooltipTextFormat_ || tooltipTextFontKey_ != fontKey)
    {
        tooltipTextFormat_.Reset();
        tooltipTextLayout_.Reset();
        if (FAILED(dwrite_->CreateTextFormat(
                L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                static_cast<float>(fontKey) / 20.0f, L"",
                tooltipTextFormat_.AddressOf())) || !tooltipTextFormat_)
        {
            return false;
        }
        tooltipTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        tooltipTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        tooltipTextFontKey_ = fontKey;
    }

    if (!tooltipTextLayout_ || tooltipLayoutFontKey_ != fontKey || tooltipLayoutText_ != text)
    {
        tooltipTextLayout_.Reset();
        if (FAILED(dwrite_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()),
                tooltipTextFormat_.Get(), 1600.0f, 400.0f,
                tooltipTextLayout_.AddressOf())) || !tooltipTextLayout_)
        {
            return false;
        }
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(tooltipTextLayout_->GetMetrics(&metrics)))
        {
            tooltipTextLayout_.Reset();
            return false;
        }
        tooltipTextW_ = (std::max)(metrics.width, 1.0f);
        tooltipTextH_ = (std::max)(metrics.height, 1.0f);
        tooltipTextLayout_->SetMaxWidth(tooltipTextW_);
        tooltipTextLayout_->SetMaxHeight(tooltipTextH_);
        tooltipLayoutText_ = text;
        tooltipLayoutFontKey_ = fontKey;
    }

    const float width = tooltipTextW_ + outPadX * 2.0f;
    const float height = tooltipTextH_ + outPadY * 2.0f;
    const bool vertical = edge_ == DockEdge::Left || edge_ == DockEdge::Right;
    const float bodyBottom = arrowUp ? bottom : bottom - tail;
    float bubbleCenterY = bodyBottom - height * 0.5f;

    if (vertical)
    {
        const float anchorX = edge_ == DockEdge::Left
            ? bottom + sideGap : logicalHeight_ - bottom - sideGap;
        const float bubbleCenterX = edge_ == DockEdge::Left
            ? anchorX + sideTail + width * 0.5f
            : anchorX - sideTail - width * 0.5f;
        bubbleCenterY = centerX;
        outBody = D2D1::RectF(bubbleCenterX - width * 0.5f,
                              bubbleCenterY - height * 0.5f,
                              bubbleCenterX + width * 0.5f,
                              bubbleCenterY + height * 0.5f);
    }
    else if (arrowUp)
    {
        outBody = D2D1::RectF(centerX - width * 0.5f,
                              bottom + tail,
                              centerX + width * 0.5f,
                              bottom + tail + height);
    }
    else
    {
        outBody = D2D1::RectF(centerX - width * 0.5f,
                              bodyBottom - height,
                              centerX + width * 0.5f,
                              bodyBottom);
    }

    outSide = TailSide::Bottom;
    outTip = D2D1::Point2F(centerX, bodyBottom + tail);
    outHalfBase = tail;
    if (vertical)
    {
        outHalfBase = sideTail;
        if (edge_ == DockEdge::Left)
        {
            outSide = TailSide::Left;
            outTip = D2D1::Point2F(bottom + sideGap, bubbleCenterY);
        }
        else
        {
            outSide = TailSide::Right;
            outTip = D2D1::Point2F(logicalHeight_ - bottom - sideGap, bubbleCenterY);
        }
    }
    else if (arrowUp)
    {
        outSide = TailSide::Top;
        outTip = D2D1::Point2F(centerX, bottom);
    }
    return true;
}

void DockRenderer::DrawTooltipImmediate(const std::wstring& text,
                                        float centerX,
                                        float bottom,
                                        float scale,
                                        float dpiScale,
                                        float cornerRadius,
                                        float opacity,
                                        bool arrowUp)
{
    if (!rt_ || !dwrite_ || text.empty()
        || !tooltipFillBrush_ || !tooltipBorderBrush_ || !tooltipInkBrush_)
    {
        return;
    }

    D2D1_RECT_F body{};
    D2D1_POINT_2F tip{};
    TailSide side = TailSide::Bottom;
    float halfBase = 8.0f;
    float padX = 12.0f;
    float padY = 7.0f;
    if (!MeasureAndLayoutTooltip(text, centerX, bottom, scale, dpiScale, arrowUp,
                                 body, tip, side, halfBase, padX, padY)
        || !tooltipTextLayout_)
    {
        return;
    }

    const float alpha = ClampF(opacity, 0.0f, 1.0f);
    tooltipFillBrush_->SetOpacity(0.92f * alpha);
    tooltipBorderBrush_->SetOpacity(0.95f * alpha);
    tooltipInkBrush_->SetOpacity(0.96f * alpha);

    rt_->SetTransform(BasePhysicalTransform());

    const float width = body.right - body.left;
    const float height = body.bottom - body.top;
    const float radius = ClampF(cornerRadius, 0.0f, (std::min)(width, height) * 0.5f);

    ComPtr<ID2D1PathGeometry> bubble =
        CreateBubbleGeometry(d2d_.Get(), body, radius, side, tip, halfBase);
    if (bubble)
    {
        FillAndStrokeBubble(bubble.Get(), tooltipFillBrush_.Get(),
                            tooltipBorderBrush_.Get(), 1.0f * dpiScale);
    }

    rt_->DrawTextLayout(
        D2D1::Point2F(body.left + padX, body.top + padY),
        tooltipTextLayout_.Get(), tooltipInkBrush_.Get(),
        D2D1_DRAW_TEXT_OPTIONS_CLIP);

    rt_->SetTransform(LogicalTransform());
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
    if (text.empty() || opacity <= 0.003f)
    {
        return;
    }

    if (dcompActive_)
    {
        pendingTooltip_.active = true;
        pendingTooltip_.text = text;
        pendingTooltip_.centerX = centerX;
        pendingTooltip_.bottom = bottom;
        pendingTooltip_.scale = scale;
        pendingTooltip_.dpiScale = dpiScale;
        pendingTooltip_.cornerRadius = cornerRadius;
        pendingTooltip_.opacity = opacity;
        pendingTooltip_.arrowUp = arrowUp;
        return;
    }

    DrawTooltipImmediate(text, centerX, bottom, scale, dpiScale,
                         cornerRadius, opacity, arrowUp);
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
        rt_->DrawGeometry(geometry, border, strokeWidth, roundJoinStrokeStyle_.Get());
    }
}

void DockRenderer::DrawPreviewBubbleImmediate(const D2D1_RECT_F& body,
                                              const D2D1_RECT_F& hole,
                                              D2D1_POINT_2F tip,
                                              DockEdge edge,
                                              float scale,
                                              float cornerRadius)
{
    if (!rt_ || !d2d_ || !previewFillBrush_ || !previewBorderBrush_
        || body.right <= body.left || body.bottom <= body.top)
    {
        return;
    }

    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
    rt_->SetTransform(BasePhysicalTransform());

    const float safeScale = ClampF(scale, 0.5f, 4.0f);
    const float halfBase = 8.0f * safeScale;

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
    if (bubble)
    {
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
            rt_->FillGeometry(ring.Get(), previewFillBrush_.Get());
            FillAndStrokeBubble(bubble.Get(), nullptr, previewBorderBrush_.Get(),
                                strokeWidth);
        }
        else
        {
            FillAndStrokeBubble(bubble.Get(), previewFillBrush_.Get(),
                                previewBorderBrush_.Get(), strokeWidth);
        }
    }

    rt_->SetTransform(previous);
}

void DockRenderer::DrawPreviewBubble(const D2D1_RECT_F& body,
                                     const D2D1_RECT_F& hole,
                                     D2D1_POINT_2F tip,
                                     DockEdge edge,
                                     float scale,
                                     float cornerRadius)
{
    if (body.right <= body.left || body.bottom <= body.top)
    {
        return;
    }

    if (dcompActive_)
    {
        pendingPreview_.active = true;
        pendingPreview_.body = body;
        pendingPreview_.hole = hole;
        pendingPreview_.tip = tip;
        pendingPreview_.edge = edge;
        pendingPreview_.scale = scale;
        pendingPreview_.cornerRadius = cornerRadius;
        return;
    }

    DrawPreviewBubbleImmediate(body, hole, tip, edge, scale, cornerRadius);
}

void DockRenderer::RenderBubbleOverlay()
{
    if (!dcompActive_ || !dc_ || !rootVisual_ || !bubbleVisual_)
    {
        return;
    }

    if (!pendingPreview_.active && !pendingTooltip_.active)
    {
        if (bubbleVisibleInTree_)
        {
            rootVisual_->RemoveVisual(bubbleVisual_.Get());
            bubbleVisibleInTree_ = false;
            lastBubbleOffsetX_ = -1e9f;
            lastBubbleOffsetY_ = -1e9f;
            dcompNeedsCommit_ = true;
        }
        return;
    }

    if (!bubbleVisibleInTree_)
    {
        rootVisual_->AddVisual(bubbleVisual_.Get(), TRUE, dockVisual_.Get());
        bubbleVisibleInTree_ = true;
        lastBubbleOffsetX_ = -1e9f;
        lastBubbleOffsetY_ = -1e9f;
        dcompNeedsCommit_ = true;
    }

    if (pendingPreview_.active)
    {
        cachedBubbleIsTooltip_ = false;
        cachedBubbleText_.clear();

        const D2D1_RECT_F& body = pendingPreview_.body;
        const D2D1_POINT_2F& tip = pendingPreview_.tip;
        const float minX = std::floor((std::min)(body.left, tip.x) - 4.0f);
        const float minY = std::floor((std::min)(body.top, tip.y) - 4.0f);
        const float maxX = std::ceil((std::max)(body.right, tip.x) + 4.0f);
        const float maxY = std::ceil((std::max)(body.bottom, tip.y) + 4.0f);
        const int reqW = (std::max)(16, static_cast<int>(maxX - minX));
        const int reqH = (std::max)(16, static_cast<int>(maxY - minY));

        if (!EnsureBubbleSwapChain(reqW, reqH) || !bubbleTargetBitmap_)
        {
            return;
        }

        bubblePosX_ = minX;
        bubblePosY_ = minY;
        renderOffsetX_ = minX;
        renderOffsetY_ = minY;

        dc_->SetTarget(bubbleTargetBitmap_.Get());
        dc_->BeginDraw();
        dc_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        DrawPreviewBubbleImmediate(body, pendingPreview_.hole, tip,
                                   pendingPreview_.edge, pendingPreview_.scale,
                                   pendingPreview_.cornerRadius);
        const HRESULT hr = dc_->EndDraw(nullptr, nullptr);
        dc_->SetTarget(nullptr);
        if (SUCCEEDED(hr))
        {
            bubbleNeedsPresent_ = true;
        }
        return;
    }

    // Tooltip path: re-rasterize ONLY when text, font size, radius, opacity,
    // or arrow orientation changes; pure cursor translation slides `bubbleVisual_`
    // in hardware with zero Direct2D / DirectWrite / swapchain work.
    D2D1_RECT_F body{};
    D2D1_POINT_2F tip{};
    TailSide side = TailSide::Bottom;
    float halfBase = 8.0f;
    float padX = 12.0f;
    float padY = 7.0f;
    if (!MeasureAndLayoutTooltip(
            pendingTooltip_.text, pendingTooltip_.centerX, pendingTooltip_.bottom,
            pendingTooltip_.scale, pendingTooltip_.dpiScale, pendingTooltip_.arrowUp,
            body, tip, side, halfBase, padX, padY))
    {
        return;
    }

    const float padLeft = (side == TailSide::Left ? (std::max)(0.0f, body.left - tip.x) : 0.0f) + 4.0f;
    const float padTop = (side == TailSide::Top ? (std::max)(0.0f, body.top - tip.y) : 0.0f) + 4.0f;
    const float padRight = (side == TailSide::Right ? (std::max)(0.0f, tip.x - body.right) : 0.0f) + 4.0f;
    const float padBottom = (side == TailSide::Bottom ? (std::max)(0.0f, tip.y - body.bottom) : 0.0f) + 4.0f;

    const float width = body.right - body.left;
    const float height = body.bottom - body.top;
    const int reqW = (std::max)(16, static_cast<int>(std::ceil(padLeft + width + padRight)));
    const int reqH = (std::max)(16, static_cast<int>(std::ceil(padTop + height + padBottom)));

    bubblePosX_ = body.left - padLeft;
    bubblePosY_ = body.top - padTop;

    const float safeScale = ClampF(pendingTooltip_.scale, 0.5f, 2.0f);
    const float fontSize = 14.0f * pendingTooltip_.dpiScale * safeScale;
    const float alpha = ClampF(pendingTooltip_.opacity, 0.0f, 1.0f);

    if (!EnsureBubbleSwapChain(reqW, reqH) || !bubbleTargetBitmap_)
    {
        return;
    }

    if (cachedBubbleIsTooltip_
        && pendingTooltip_.text == cachedBubbleText_
        && std::fabs(fontSize - cachedBubbleFontSize_) < 0.02f
        && std::fabs(pendingTooltip_.cornerRadius - cachedBubbleRadius_) < 0.02f
        && std::fabs(alpha - cachedBubbleOpacity_) < 0.004f
        && pendingTooltip_.arrowUp == cachedBubbleArrowUp_
        && edge_ == cachedBubbleEdge_)
    {
        return; // Pure hardware visual translation — zero GPU draw or Present!
    }

    renderOffsetX_ = bubblePosX_;
    renderOffsetY_ = bubblePosY_;

    dc_->SetTarget(bubbleTargetBitmap_.Get());
    dc_->BeginDraw();
    dc_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawTooltipImmediate(pendingTooltip_.text, pendingTooltip_.centerX,
                         pendingTooltip_.bottom, pendingTooltip_.scale,
                         pendingTooltip_.dpiScale, pendingTooltip_.cornerRadius,
                         pendingTooltip_.opacity, pendingTooltip_.arrowUp);
    const HRESULT hr = dc_->EndDraw(nullptr, nullptr);
    dc_->SetTarget(nullptr);
    if (SUCCEEDED(hr))
    {
        cachedBubbleIsTooltip_ = true;
        cachedBubbleText_ = pendingTooltip_.text;
        cachedBubbleFontSize_ = fontSize;
        cachedBubbleRadius_ = pendingTooltip_.cornerRadius;
        cachedBubbleOpacity_ = alpha;
        cachedBubbleArrowUp_ = pendingTooltip_.arrowUp;
        cachedBubbleEdge_ = edge_;
        bubbleNeedsPresent_ = true;
    }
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

    const D2D1_MATRIX_3X2_F previous = LogicalTransform();
    rt_->SetTransform(BasePhysicalTransform());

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
