#include "DockItem.h"
#include "IconLoader.h"

namespace ld
{

namespace
{

/// Multiplies the alpha (and premultiplied RGB) of every pixel by the outer
/// plate's rounded-rectangle coverage. Works for any `bitmapScale` (`iconFill`
/// in 0.4..1.5), including >1.0 oversized icons cropped to the plate!
ComPtr<IWICBitmap> ApplyRoundedMask(IWICImagingFactory* wic,
                                    IWICBitmapSource* source,
                                    float plateCornerFraction,
                                    float iconFill = 1.0f)
{
    if (!wic || !source)
    {
        return {};
    }

    iconFill = ClampF(iconFill, 0.4f, 1.5f);
    if (plateCornerFraction <= 0.0f && iconFill <= 1.0f)
    {
        return {};
    }

    unsigned int width = 0;
    unsigned int height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0)
    {
        return {};
    }

    const float maxDim = static_cast<float>((std::max)(width, height));
    const float plateDim = maxDim / iconFill;
    const float halfPlate = plateDim * 0.5f;
    const float r = (std::min)(
        (std::max)(0.0f, plateCornerFraction * plateDim), halfPlate);

    // Fast analytic check: if the furthest corner of the bitmap already lies
    // strictly inside the rounded plate (`dist <= -0.5f`), every pixel has
    // coverage == 1.0f so we can skip cloning and masking completely!
    {
        const float cornerDx = static_cast<float>(width) * 0.5f;
        const float cornerDy = static_cast<float>(height) * 0.5f;
        const float qx = cornerDx - (halfPlate - r);
        const float qy = cornerDy - (halfPlate - r);
        const float ox = (std::max)(qx, 0.0f);
        const float oy = (std::max)(qy, 0.0f);
        const float maxDist = std::sqrt(ox * ox + oy * oy)
            + (std::min)((std::max)(qx, qy), 0.0f) - r;
        if (maxDist <= -0.5f)
        {
            return {};
        }
    }

    ComPtr<IWICBitmap> destination;
    if (FAILED(wic->CreateBitmapFromSource(
            source, WICBitmapCacheOnLoad, destination.AddressOf())))
    {
        return {};
    }

    WICRect whole{0, 0, static_cast<INT>(width), static_cast<INT>(height)};

    ComPtr<IWICBitmapLock> lock;
    if (FAILED(destination->Lock(&whole, WICBitmapLockWrite, lock.AddressOf())))
    {
        return {};
    }

    unsigned int stride = 0;
    unsigned char* data = nullptr;
    unsigned int dataSize = 0;

    if (FAILED(lock->GetStride(&stride))
        || FAILED(lock->GetDataPointer(&dataSize, &data))
        || !data)
    {
        return {};
    }

    const float cx = static_cast<float>(width) * 0.5f;
    const float cy = static_cast<float>(height) * 0.5f;
    const float innerHalf = halfPlate - r;

    for (unsigned int y = 0; y < height; ++y)
    {
        unsigned char* row = data + static_cast<size_t>(y) * stride;
        const float qy = std::fabs((static_cast<float>(y) + 0.5f) - cy) - innerHalf;
        const float oy = (std::max)(qy, 0.0f);

        for (unsigned int x = 0; x < width; ++x)
        {
            const float qx = std::fabs((static_cast<float>(x) + 0.5f) - cx) - innerHalf;
            if (qx <= 0.0f && qy <= 0.0f && (std::max)(qx, qy) - r <= -0.5f)
            {
                continue;
            }
            const float ox = (std::max)(qx, 0.0f);
            const float dist = std::sqrt(ox * ox + oy * oy)
                + (std::min)((std::max)(qx, qy), 0.0f) - r;
            const float coverage = (std::max)(0.0f, (std::min)(1.0f, 0.5f - dist));

            if (coverage >= 1.0f)
            {
                continue;
            }

            unsigned char* pixel = row + static_cast<size_t>(x) * 4;
            if (coverage <= 0.0f)
            {
                pixel[0] = pixel[1] = pixel[2] = pixel[3] = 0;
                continue;
            }

            // Premultiplied BGRA: scaling every channel scales alpha too.
            for (int c = 0; c < 4; ++c)
            {
                pixel[c] = static_cast<unsigned char>(
                    static_cast<float>(pixel[c]) * coverage + 0.5f);
            }
        }
    }

    lock.Reset();

    return destination;
}

/// Returns true when the clipped icon artwork is already a full-bleed square or
/// rounded-square tile (e.g. Adobe Ps/Pr, WeChat, TR) so drawing a light backing
/// plate behind it would only cause edge/corner fringe bleed.
bool DetectFullBleedTile(IWICBitmap* source, const WICRect& bounds)
{
    if (!source || bounds.Width < 16 || bounds.Height < 16)
    {
        return false;
    }

    const float minSide = static_cast<float>((std::min)(bounds.Width, bounds.Height));
    const float maxSide = static_cast<float>((std::max)(bounds.Width, bounds.Height));
    if (minSide / maxSide < 0.88f)
    {
        return false;
    }

    ComPtr<IWICBitmapLock> lock;
    WICRect rc = bounds;
    if (FAILED(source->Lock(&rc, WICBitmapLockRead, lock.AddressOf())))
    {
        return false;
    }

    unsigned int stride = 0;
    unsigned char* data = nullptr;
    unsigned int dataSize = 0;
    if (FAILED(lock->GetStride(&stride))
        || FAILED(lock->GetDataPointer(&dataSize, &data))
        || !data)
    {
        return false;
    }

    auto alphaAt = [&](int x, int y) -> unsigned char
    {
        x = std::clamp(x, 0, bounds.Width - 1);
        y = std::clamp(y, 0, bounds.Height - 1);
        return data[static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4 + 3];
    };

    const int inset = (std::max)(2, static_cast<int>(minSide * 0.05f));
    const int midX = bounds.Width / 2;
    const int midY = bounds.Height / 2;
    if (alphaAt(midX, inset) < 220
        || alphaAt(midX, bounds.Height - 1 - inset) < 220
        || alphaAt(inset, midY) < 220
        || alphaAt(bounds.Width - 1 - inset, midY) < 220)
    {
        return false;
    }

    int opaqueCount = 0;
    const int total = bounds.Width * bounds.Height;
    for (int y = 0; y < bounds.Height; ++y)
    {
        const unsigned char* row = data + static_cast<size_t>(y) * stride;
        for (int x = 0; x < bounds.Width; ++x)
        {
            if (row[static_cast<size_t>(x) * 4 + 3] >= 210)
            {
                ++opaqueCount;
            }
        }
    }

    return static_cast<float>(opaqueCount) / static_cast<float>(total) >= 0.85f;
}

} // namespace

bool DockItem::EnsureIconBitmap(ID2D1RenderTarget* target,
                                IWICImagingFactory* wic,
                                unsigned int displaySize,
                                float cornerFraction,
                                float bitmapScale)
{
    if (!iconSource || !target || !wic || displaySize == 0)
    {
        return false;
    }

    if (icon && iconArtworkSource.Get() == iconSource.Get()
        && cachedIconTarget == target
        && cachedIconDisplaySize == displaySize
        && std::fabs(iconCornerFraction - cornerFraction) < 0.0005f
        && std::fabs(iconBitmapScale - bitmapScale) < 0.0005f)
    {
        return true;
    }

    if (iconArtworkSource.Get() != iconSource.Get())
    {
        icon.Reset();
        iconArtworkSource = iconSource;
        iconArtworkClip.Reset();
        iconIsFullBleed = false;
        if (kind == DockItemKind::Pinned || kind == DockItemKind::RunningTransient)
        {
            WICRect bounds = GetIconContentBounds(iconSource.Get());
            iconIsFullBleed = DetectFullBleedTile(iconSource.Get(), bounds);
            ComPtr<IWICBitmapClipper> clipper;
            if (bounds.Width > 0 && bounds.Height > 0
                && SUCCEEDED(wic->CreateBitmapClipper(clipper.AddressOf()))
                && SUCCEEDED(clipper->Initialize(iconSource.Get(), &bounds)))
            {
                iconArtworkClip = std::move(clipper);
            }
        }
    }

    IWICBitmapSource* artwork = iconArtworkClip
        ? static_cast<IWICBitmapSource*>(iconArtworkClip.Get()) : iconSource.Get();
    unsigned int sourceWidth = 0;
    unsigned int sourceHeight = 0;
    if (FAILED(artwork->GetSize(&sourceWidth, &sourceHeight))
        || sourceWidth == 0 || sourceHeight == 0)
    {
        return false;
    }

    // Never upscale: a 256px source stays 256px, a tiny source stays tiny.
    bitmapScale = ClampF(bitmapScale, 0.4f, 1.5f);
    const unsigned int sourceSize = (std::max)(sourceWidth, sourceHeight);
    const unsigned int wanted = std::clamp(
        static_cast<unsigned int>(std::lround(displaySize * bitmapScale)),
        1u, sourceSize);

    if (icon)
    {
        const D2D1_SIZE_U current = icon->GetPixelSize();
        if ((std::max)(current.width, current.height) == wanted
            && std::fabs(iconCornerFraction - cornerFraction) < 0.0005f
            && std::fabs(iconBitmapScale - bitmapScale) < 0.0005f)
        {
            return true;
        }

        icon.Reset();
    }

    iconCornerFraction = cornerFraction;
    iconBitmapScale = bitmapScale;

    ComPtr<IWICBitmap> upload;

    if (wanted < sourceSize)
    {
        // Pre-filter large icon resources with WIC's area-style Fant
        // resampler. It is noticeably cleaner than cubic for the strong
        // 256px -> ~40-100px reduction used by a 1080p dock, especially on
        // high-contrast diagonal and rounded alpha edges. The result is
        // cached as the target-bound bitmap, so this cost is not paid per
        // frame.
        const double scale = static_cast<double>(wanted) / sourceSize;
        const UINT wantedWidth = (std::max)(1u,
            static_cast<UINT>(std::lround(sourceWidth * scale)));
        const UINT wantedHeight = (std::max)(1u,
            static_cast<UINT>(std::lround(sourceHeight * scale)));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(scaler.AddressOf()))
            && SUCCEEDED(scaler->Initialize(
                artwork,
                wantedWidth,
                wantedHeight,
                WICBitmapInterpolationModeFant)))
        {
            wic->CreateBitmapFromSource(
                scaler.Get(), WICBitmapCacheOnLoad, upload.AddressOf());
        }
    }
    IWICBitmapSource* source = upload ? upload.Get() : artwork;
    ComPtr<IWICBitmap> masked = ApplyRoundedMask(
        wic, source, cornerFraction, bitmapScale);
    if (masked)
    {
        source = masked.Get();
    }

    const HRESULT hr = target->CreateBitmapFromWicBitmap(
        source, nullptr, icon.AddressOf());
    if (SUCCEEDED(hr))
    {
        cachedIconTarget = target;
        cachedIconDisplaySize = displaySize;
    }

    return SUCCEEDED(hr);
}

void DockItem::ResetCollectionBitmaps()
{
    for (auto& bmp : collectionPreviewBitmaps)
    {
        bmp.Reset();
    }
    collectionBitmapTarget = nullptr;
    collectionBitmapSize = 0;
}

void DockItem::EnsureCollectionBitmaps(ID2D1RenderTarget* target,
                                       IWICImagingFactory* wic,
                                       unsigned int miniDisplaySize)
{
    if (!target || !wic || miniDisplaySize == 0)
    {
        return;
    }

    miniDisplaySize = std::clamp(miniDisplaySize, 32u, 160u);
    if (collectionBitmapTarget != target
        || collectionBitmapSize != miniDisplaySize)
    {
        ResetCollectionBitmaps();
        collectionBitmapTarget = target;
        collectionBitmapSize = miniDisplaySize;
    }

    for (size_t i = 0; i < 4; ++i)
    {
        if (!collectionPreviewSources[i] || collectionPreviewBitmaps[i])
        {
            continue;
        }

        unsigned int srcW = 0;
        unsigned int srcH = 0;
        IWICBitmapSource* source = collectionPreviewSources[i].Get();
        ComPtr<IWICBitmap> scaled;

        if (SUCCEEDED(collectionPreviewSources[i]->GetSize(&srcW, &srcH))
            && srcW > 0 && srcH > 0 && miniDisplaySize < (std::max)(srcW, srcH))
        {
            const UINT targetW = srcW >= srcH
                ? static_cast<UINT>(miniDisplaySize)
                : (std::max)(1u, static_cast<UINT>(
                    std::lround(static_cast<double>(miniDisplaySize) * srcW / srcH)));
            const UINT targetH = srcH >= srcW
                ? static_cast<UINT>(miniDisplaySize)
                : (std::max)(1u, static_cast<UINT>(
                    std::lround(static_cast<double>(miniDisplaySize) * srcH / srcW)));

            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(wic->CreateBitmapScaler(scaler.AddressOf()))
                && SUCCEEDED(scaler->Initialize(
                    collectionPreviewSources[i].Get(), targetW, targetH,
                    WICBitmapInterpolationModeFant))
                && SUCCEEDED(wic->CreateBitmapFromSource(
                    scaler.Get(), WICBitmapCacheOnLoad, scaled.AddressOf())))
            {
                source = scaled.Get();
            }
        }

        const float miniCorner = IsDownloads() ? 0.0f : 0.24f;
        ComPtr<IWICBitmap> maskedMini = ApplyRoundedMask(wic, source, miniCorner, 1.0f);
        if (maskedMini)
        {
            source = maskedMini.Get();
        }

        target->CreateBitmapFromWicBitmap(
            source, nullptr, collectionPreviewBitmaps[i].AddressOf());
    }
}

} // namespace ld
