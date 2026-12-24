#include "IconLoader.h"

#include <string_view>
#include "Utils.h"

#include <ocidl.h>
#include <shlobj.h>
#include <commoncontrols.h>

namespace ld
{

namespace
{

constexpr unsigned int kPreferredIconSize = 256;

/// Windows ships PrivateExtractIconsW without a public header.
extern "C" __declspec(dllimport) UINT __stdcall PrivateExtractIconsW(
    const wchar_t* fileName, int iconIndex, int cxIcon, int cyIcon,
    HICON* phicon, UINT* piconid, UINT nIcons, UINT flags);

std::wstring FallbackName(const std::wstring& path)
{
    std::wstring name = GetFileStem(path);
    return name.empty() ? path : name;
}

void StripMatchingPathExtension(std::wstring& name,
                                const std::wstring& resolvedPath,
                                const std::wstring& originalPath)
{
    if (name.empty())
    {
        return;
    }

    const std::wstring nameExtension = GetFileExtension(name);
    if (nameExtension.empty())
    {
        return;
    }

    const std::wstring resolvedExtension = GetFileExtension(resolvedPath);
    const std::wstring originalExtension = GetFileExtension(originalPath);

    if ((!resolvedExtension.empty()
         && EqualsIgnoreCase(nameExtension, resolvedExtension))
        || (!originalExtension.empty()
            && EqualsIgnoreCase(nameExtension, originalExtension)))
    {
        name = GetFileStem(name);
    }
}

} // namespace

WICRect GetIconContentBounds(IWICBitmap* source)
{
    if (!source)
    {
        return {};
    }

    unsigned int width = 0;
    unsigned int height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0)
    {
        return {};
    }

    WICPixelFormatGUID format{};
    if (FAILED(source->GetPixelFormat(&format))
        || format != GUID_WICPixelFormat32bppPBGRA)
    {
        return {};
    }

    WICRect whole{0, 0, static_cast<INT>(width), static_cast<INT>(height)};

    ComPtr<IWICBitmapLock> lock;
    if (FAILED(source->Lock(&whole, WICBitmapLockRead, lock.AddressOf())))
    {
        return {};
    }

    unsigned int stride = 0;
    unsigned char* data = nullptr;
    unsigned int dataSize = 0;

    if (FAILED(lock->GetStride(&stride))
        || FAILED(lock->GetDataPointer(&dataSize, &data)))
    {
        return {};
    }

    int minX = static_cast<int>(width);
    int minY = static_cast<int>(height);
    int maxX = -1;
    int maxY = -1;

    for (unsigned int y = 0; y < height; ++y)
    {
        const unsigned char* row = data + static_cast<size_t>(y) * stride;

        for (unsigned int x = 0; x < width; ++x)
        {
            if (row[x * 4 + 3] > 12)
            {
                if (static_cast<int>(x) < minX)
                {
                    minX = static_cast<int>(x);
                }

                if (static_cast<int>(x) > maxX)
                {
                    maxX = static_cast<int>(x);
                }

                if (static_cast<int>(y) < minY)
                {
                    minY = static_cast<int>(y);
                }

                if (static_cast<int>(y) > maxY)
                {
                    maxY = static_cast<int>(y);
                }
            }
        }
    }

    if (maxX < 0 || maxY < 0)
    {
        return {};
    }

    return WICRect{minX, minY, maxX - minX + 1, maxY - minY + 1};
}

namespace
{

/// Measures the actual artwork inside a shell icon's padded canvas.
unsigned int OpaqueContentSize(IWICBitmap* source)
{
    const WICRect bounds = GetIconContentBounds(source);
    return static_cast<unsigned int>((std::max)(bounds.Width, bounds.Height));
}

/// Side length of an HICON's colour bitmap, via GetIconInfo.
unsigned int HiconNativeSize(HICON icon)
{
    ICONINFO info{};
    if (!GetIconInfo(icon, &info))
    {
        return 0;
    }

    BITMAP bm{};
    unsigned int native = 0;

    if (info.hbmColor
        && GetObjectW(info.hbmColor, sizeof(bm), &bm) == sizeof(bm))
    {
        native = static_cast<unsigned int>(bm.bmWidth);
    }

    if (info.hbmColor)
    {
        DeleteObject(info.hbmColor);
    }

    if (info.hbmMask)
    {
        DeleteObject(info.hbmMask);
    }

    return native;
}

} // namespace

IconLoader::IconLoader() = default;

bool IconLoader::Initialize()
{
    if (wic_)
    {
        return true;
    }

    const HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(wic_.AddressOf()));

    return SUCCEEDED(hr);
}

bool IconLoader::IsCircularIcon(IWICBitmap* source) const
{
    if (!source)
    {
        return false;
    }

    unsigned int width = 0;
    unsigned int height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width < 8 || height < 8)
    {
        return false;
    }

    WICRect whole{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    ComPtr<IWICBitmapLock> lock;
    if (FAILED(source->Lock(&whole, WICBitmapLockRead, lock.AddressOf())))
    {
        return false;
    }

    unsigned int stride = 0;
    unsigned char* data = nullptr;
    unsigned int dataSize = 0;
    if (FAILED(lock->GetStride(&stride))
        || FAILED(lock->GetDataPointer(&dataSize, &data)))
    {
        return false;
    }

    constexpr unsigned char kAlphaThreshold = 28;
    int minX = static_cast<int>(width);
    int minY = static_cast<int>(height);
    int maxX = -1;
    int maxY = -1;

    for (unsigned int y = 0; y < height; ++y)
    {
        const unsigned char* row = data + static_cast<size_t>(y) * stride;
        for (unsigned int x = 0; x < width; ++x)
        {
            if (row[x * 4 + 3] <= kAlphaThreshold)
            {
                continue;
            }

            minX = (std::min)(minX, static_cast<int>(x));
            minY = (std::min)(minY, static_cast<int>(y));
            maxX = (std::max)(maxX, static_cast<int>(x));
            maxY = (std::max)(maxY, static_cast<int>(y));
        }
    }

    if (maxX < minX || maxY < minY)
    {
        return false;
    }

    const float boxWidth = static_cast<float>(maxX - minX + 1);
    const float boxHeight = static_cast<float>(maxY - minY + 1);
    const float aspect = boxWidth / boxHeight;
    if (aspect < 0.92f || aspect > 1.08f)
    {
        return false;
    }

    const float centerX = (static_cast<float>(minX + maxX) + 1.0f) * 0.5f;
    const float centerY = (static_cast<float>(minY + maxY) + 1.0f) * 0.5f;
    const float radiusX = boxWidth * 0.5f;
    const float radiusY = boxHeight * 0.5f;

    constexpr int kBins = 72;
    float radialMax[kBins]{};

    for (int y = minY; y <= maxY; ++y)
    {
        const unsigned char* row =
            data + static_cast<size_t>(y) * stride;

        for (int x = minX; x <= maxX; ++x)
        {
            if (row[x * 4 + 3] <= kAlphaThreshold)
            {
                continue;
            }

            const float nx =
                (static_cast<float>(x) + 0.5f - centerX) / radiusX;
            const float ny =
                (static_cast<float>(y) + 0.5f - centerY) / radiusY;
            const float radius = std::sqrt(nx * nx + ny * ny);
            float angle = std::atan2(ny, nx);
            if (angle < 0.0f)
            {
                angle += 2.0f * kPi;
            }

            int bin = static_cast<int>(
                angle / (2.0f * kPi) * static_cast<float>(kBins));
            bin = (std::clamp)(bin, 0, kBins - 1);
            radialMax[bin] = (std::max)(radialMax[bin], radius);
        }
    }

    float sum = 0.0f;
    float minRadius = std::numeric_limits<float>::max();
    float maxRadius = 0.0f;

    for (float radius : radialMax)
    {
        // Missing directions mean the outer silhouette is not a closed circle.
        if (radius < 0.78f)
        {
            return false;
        }

        sum += radius;
        minRadius = (std::min)(minRadius, radius);
        maxRadius = (std::max)(maxRadius, radius);
    }

    const float mean = sum / static_cast<float>(kBins);
    float variance = 0.0f;
    for (float radius : radialMax)
    {
        const float delta = radius - mean;
        variance += delta * delta;
    }
    variance /= static_cast<float>(kBins);
    const float deviation = std::sqrt(variance);

    // A rasterised circle stays close to radius 1 in every direction.
    // Rounded squares and arbitrary logos show much larger angular variation.
    return mean >= 0.90f && mean <= 1.10f
        && deviation <= 0.065f
        && (maxRadius - minRadius) <= 0.20f;
}

AppInfo IconLoader::Inspect(const std::wstring& path, unsigned int iconSize)
{
    AppInfo info;
    info.resolvedPath = path;

    const std::wstring extension = GetFileExtension(path);
    std::wstring shortcutName;

    if (extension == L".lnk")
    {
        std::wstring target;
        std::wstring arguments;

        if (ResolveShortcut(path, target, arguments) && !target.empty())
        {
            info.resolvedPath = target;
            info.arguments = arguments;
            // For shortcuts, the label belongs to the shortcut the user
            // dragged in, not the executable it points to.
            shortcutName = GetFileStem(path);
        }
    }

    info.processName = GetFileName(info.resolvedPath);

    // Prefer the localized description baked into the executable's version
    // resource ("文件资源管理器" beats "explorer.exe"); the shell display
    // name is only the file name for plain executables.
    info.name = shortcutName;

    if (info.name.empty())
    {
        info.name = GetFileDescription(info.resolvedPath);
    }

    if (info.name.empty())
    {
        info.name = GetShellDisplayName(info.resolvedPath);
    }

    if (info.name.empty())
    {
        info.name = FallbackName(info.resolvedPath);
    }

    // Shell display names and some version resources return the literal
    // filename (for example "VideoComp.exe"). Keep the friendly name, but
    // remove a suffix when it matches the selected/target file extension.
    StripMatchingPathExtension(info.name, info.resolvedPath, path);

    const unsigned int size = iconSize == 0 ? kPreferredIconSize : iconSize;
    ComPtr<IWICBitmap> icon = ExtractIconBitmap(info.resolvedPath, size);

    if (!icon)
    {
        // A shortcut pointing at something exotic: fall back to the shortcut.
        icon = ExtractIconBitmap(path, size);
    }

    if (icon)
    {
        icon = NormalizeContent(icon.Get(), size);

        // Circular icons look best without a backing plate. Tighten their
        // remaining transparent margin so the visible outer circle, rather
        // than the original ICO canvas, defines the display size.
        if (icon && IsCircularIcon(icon.Get()))
        {
            icon = NormalizeContent(icon.Get(), size, true);
        }
    }

    info.icon = std::move(icon);

    return info;
}

ComPtr<IWICBitmap> IconLoader::NormalizeContent(IWICBitmap* source,
                                                unsigned int targetSize,
                                                bool tight)
{
    if (!wic_ || !source || targetSize == 0)
    {
        return {};
    }

    unsigned int width = 0;
    unsigned int height = 0;
    if (FAILED(source->GetSize(&width, &height)) || width == 0 || height == 0)
    {
        return {};
    }

    const WICRect bounds = GetIconContentBounds(source);
    if (bounds.Width == 0 || bounds.Height == 0)
    {
        return {};
    }

    const int contentWidth = bounds.Width;
    const int contentHeight = bounds.Height;

    // Ordinary icons keep a small source-defined margin. Circular icons
    // use a tighter threshold so their alpha contour can sit naturally near
    // the edge of the dock slot instead of inheriting ICO canvas padding.
    const int fillPercent = tight ? 98 : 88;
    if (contentWidth >= static_cast<int>(width * fillPercent / 100)
        && contentHeight >= static_cast<int>(height * fillPercent / 100))
    {
        ComPtr<IWICBitmap> keep;
        wic_->CreateBitmapFromSource(
            source, WICBitmapCacheOnLoad, keep.AddressOf());
        return keep;
    }

    // --- crop, then scale back up ----------------------------------------
    // Keep the crop square so the icon is not stretched later: centre the
    // content in a side x side window.
    int side = (std::max)(contentWidth, contentHeight);
    side = (std::min)(side, static_cast<int>((std::min)(width, height)));

    const int centerContentX = bounds.X + contentWidth / 2;
    const int centerContentY = bounds.Y + contentHeight / 2;

    int cropX = centerContentX - side / 2;
    int cropY = centerContentY - side / 2;

    cropX = (std::max)(0, (std::min)(cropX, static_cast<int>(width) - side));
    cropY = (std::max)(0, (std::min)(cropY, static_cast<int>(height) - side));

    WICRect crop{cropX, cropY, side, side};

    ComPtr<IWICBitmapClipper> clipper;
    if (FAILED(wic_->CreateBitmapClipper(clipper.AddressOf()))
        || FAILED(clipper->Initialize(source, &crop)))
    {
        return {};
    }

    if (side == static_cast<int>(targetSize))
    {
        ComPtr<IWICBitmap> cropped;
        wic_->CreateBitmapFromSource(
            clipper.Get(), WICBitmapCacheOnLoad, cropped.AddressOf());
        return cropped;
    }

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic_->CreateBitmapScaler(scaler.AddressOf()))
        || FAILED(scaler->Initialize(
            clipper.Get(),
            targetSize,
            targetSize,
            WICBitmapInterpolationModeFant)))
    {
        return {};
    }

    ComPtr<IWICBitmap> result;
    wic_->CreateBitmapFromSource(
        scaler.Get(), WICBitmapCacheOnLoad, result.AddressOf());

    return result;
}

ComPtr<IWICBitmap> IconLoader::ExtractIconBitmap(const std::wstring& path,
                                                 unsigned int size)
{
    // Prefer native resource pixels: PrivateExtractIconsW probes descending
    // standard sizes and only accepts a hit when the returned bitmap is
    // exactly the requested size, so a legacy 32px icon comes back as crisp
    // 32px artwork (NormalizeContent upscales it with WIC) instead of the
    // image list's blurry GDI stretch onto a 256px canvas.
    if (ComPtr<IWICBitmap> native = ExtractViaPrivateIcons(path, size))
    {
        if (OpaqueContentSize(native.Get()) >= 16)
        {
            return native;
        }
    }

    // Modern applications carry real 256px art; the shell paths deliver it.
    // A stretched small bitmap (opaque artwork far below the canvas) is
    // rejected here so the native pixels above win instead.
    if (ComPtr<IWICBitmap> jumbo = ExtractViaJumboList(path, size))
    {
        if (OpaqueContentSize(jumbo.Get()) >= 96)
        {
            return jumbo;
        }
    }

    if (ComPtr<IWICBitmap> shell = ExtractViaShellItem(path, size))
    {
        return shell;
    }

    if (ComPtr<IWICBitmap> handle = ExtractViaIconHandle(path, size))
    {
        return handle;
    }

    return ExtractViaPrivateIcons(path, size);
}

ComPtr<IWICBitmap> IconLoader::ExtractViaPrivateIcons(const std::wstring& path,
                                                      unsigned int size)
{
    if (!wic_ || path.empty() || size == 0)
    {
        return {};
    }

    // Probe the standard icon sizes from large to small. When a size is
    // missing PrivateExtractIconsW silently scales a neighbour, so a probe
    // only counts as a native hit when the returned HICON matches exactly.
    static const int kSizes[] = {256, 128, 96, 64, 48, 32};

    for (int probe : kSizes)
    {
        if (probe > static_cast<int>(size))
        {
            continue;
        }

        HICON icon = nullptr;
        UINT id = 0;

        if (PrivateExtractIconsW(path.c_str(), 0, probe, probe,
                                 &icon, &id, 1, 0) != 1 || icon == nullptr)
        {
            continue;
        }

        const unsigned int native = HiconNativeSize(icon);
        DestroyIcon(icon);

        if (native != static_cast<unsigned int>(probe))
        {
            continue;
        }

        HICON exact = nullptr;
        if (PrivateExtractIconsW(path.c_str(), 0, probe, probe,
                                 &exact, &id, 1, 0) != 1 || exact == nullptr)
        {
            continue;
        }

        ComPtr<IWICBitmap> bitmap = BitmapFromHIcon(exact, native);
        DestroyIcon(exact);

        if (bitmap)
        {
            return bitmap;
        }
    }

    return {};
}

ComPtr<IWICBitmap> IconLoader::ExtractViaJumboList(const std::wstring& path,
                                                   unsigned int size)
{
    if (!wic_ || path.empty())
    {
        return {};
    }

    ComPtr<IImageList> imageList;
    if (FAILED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(imageList.AddressOf()))))
    {
        return {};
    }

    SHFILEINFOW info{};
    if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info),
                       SHGFI_SYSICONINDEX) == 0)
    {
        return {};
    }

    HICON icon = nullptr;
    if (FAILED(imageList->GetIcon(info.iIcon,
                                  ILD_TRANSPARENT | ILD_SCALE, &icon))
        || icon == nullptr)
    {
        return {};
    }

    ComPtr<IWICBitmap> bitmap = BitmapFromHIcon(icon, size);
    DestroyIcon(icon);

    return bitmap;
}

ComPtr<IWICBitmap> IconLoader::LoadDownloadsIcon(unsigned int size)
{
    return ExtractViaShellItem(L"shell:Downloads", size);
}

ComPtr<IWICBitmap> IconLoader::LoadMediaThumbnail(const std::wstring& path, unsigned int size)
{
    const auto ext = GetFileExtension(path);
    if (ext.empty()) return {};
    const std::wstring key = L"|" + ext + L"|";
    constexpr std::wstring_view images =
        L"|.jpg|.jpeg|.jfif|.png|.gif|.webp|.bmp|.tif|.tiff|.heic|.heif|.avif|.ico|.svg|.jxl|.dng|.cr2|.nef|.arw|";
    constexpr std::wstring_view videos =
        L"|.mp4|.mov|.avi|.mkv|.webm|.wmv|.m4v|.mpg|.mpeg|.flv|.ts|.mts|.m2ts|.3gp|.ogv|.vob|.mxf|";
    const bool image = images.find(key) != std::wstring_view::npos;
    if (!image && videos.find(key) == std::wstring_view::npos) return {};
    auto preview = ExtractViaShellItem(path, size, true);
    if (!preview && image) return LoadImageFile(path, size);
    return preview;
}

ComPtr<IWICBitmap> IconLoader::ExtractViaShellItem(const std::wstring& path,
                                                   unsigned int size, bool thumbnail)
{
    if (!wic_ || path.empty())
    {
        return {};
    }

    ComPtr<IShellItem> shellItem;
    if (FAILED(SHCreateItemFromParsingName(
            path.c_str(), nullptr, IID_PPV_ARGS(shellItem.AddressOf()))))
    {
        return {};
    }

    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(shellItem->QueryInterface(IID_PPV_ARGS(factory.AddressOf()))))
    {
        return {};
    }

    HBITMAP native = nullptr;
    const SIZE request{static_cast<LONG>(size), static_cast<LONG>(size)};

    const auto flags = thumbnail ? SIIGBF_THUMBNAILONLY
                                 : (SIIGBF_BIGGERSIZEOK | SIIGBF_ICONONLY);
    const HRESULT hr = factory->GetImage(request, flags, &native);

    if (FAILED(hr) || native == nullptr)
    {
        if (native)
        {
            DeleteObject(native);
        }

        return {};
    }

    ComPtr<IWICBitmap> bitmap = BitmapFromHBitmap(native);
    DeleteObject(native);

    return bitmap;
}

ComPtr<IWICBitmap> IconLoader::BitmapFromHIcon(HICON icon, unsigned int size)
{
    if (!wic_ || !icon || size == 0)
    {
        return {};
    }

    HDC screen = GetDC(nullptr);
    if (!screen)
    {
        return {};
    }

    HDC memory = CreateCompatibleDC(screen);

    ComPtr<IWICBitmap> bitmap;

    if (memory)
    {
        BITMAPINFO header{};
        header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        header.bmiHeader.biWidth = static_cast<LONG>(size);
        header.bmiHeader.biHeight = -static_cast<LONG>(size);
        header.bmiHeader.biPlanes = 1;
        header.bmiHeader.biBitCount = 32;
        header.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(
            memory, &header, DIB_RGB_COLORS, &bits, nullptr, 0);

        if (dib)
        {
            HGDIOBJ previous = SelectObject(memory, dib);

            // Zero the surface first so untouched pixels stay transparent.
            if (bits)
            {
                std::memset(bits, 0, static_cast<size_t>(size) * size * 4);
            }

            DrawIconEx(memory, 0, 0, icon,
                       static_cast<int>(size), static_cast<int>(size),
                       0, nullptr, DI_NORMAL);

            SelectObject(memory, previous);
            bitmap = BitmapFromHBitmap(dib);
            DeleteObject(dib);
        }

        DeleteDC(memory);
    }

    ReleaseDC(nullptr, screen);

    return bitmap;
}

ComPtr<IWICBitmap> IconLoader::ExtractViaIconHandle(const std::wstring& path,
                                                    unsigned int size)
{
    if (!wic_ || path.empty())
    {
        return {};
    }

    SHFILEINFOW info{};
    const DWORD_PTR result = SHGetFileInfoW(
        path.c_str(),
        0,
        &info,
        sizeof(info),
        SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES);

    if (result == 0 || info.hIcon == nullptr)
    {
        return {};
    }

    ComPtr<IWICBitmap> bitmap = BitmapFromHIcon(info.hIcon, size);

    DestroyIcon(info.hIcon);

    return bitmap;
}

ComPtr<IWICBitmap> IconLoader::BitmapFromHBitmap(HBITMAP bitmap)
{
    if (!wic_ || !bitmap)
    {
        return {};
    }

    ComPtr<IWICBitmap> source;
    const HRESULT hr = wic_->CreateBitmapFromHBITMAP(
        bitmap, nullptr, WICBitmapUsePremultipliedAlpha, source.AddressOf());

    if (FAILED(hr) || !source)
    {
        return {};
    }

    // Normalise to premultiplied BGRA so D2D can consume it directly.
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_->CreateFormatConverter(converter.AddressOf())))
    {
        return source;
    }

    if (FAILED(converter->Initialize(
            source.Get(),
            format,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeMedianCut)))
    {
        return source;
    }

    ComPtr<IWICBitmap> normalized;
    if (FAILED(wic_->CreateBitmapFromSource(
            converter.Get(), WICBitmapCacheOnLoad, normalized.AddressOf())))
    {
        return source;
    }

    return normalized;
}

ComPtr<IWICBitmap> IconLoader::LoadWindowIcon(
    HWND hwnd,
    unsigned int size,
    bool explicitOnly)
{
    if (!wic_ || !hwnd || !IsWindow(hwnd) || size == 0)
    {
        return {};
    }

    auto queryWindowIcon = [&](WPARAM kind) -> HICON
    {
        DWORD_PTR value = 0;
        if (SendMessageTimeoutW(
                hwnd,
                WM_GETICON,
                kind,
                0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK,
                60,
                &value) != 0
            && value != 0)
        {
            return reinterpret_cast<HICON>(value);
        }
        return nullptr;
    };

    const HICON classBig = reinterpret_cast<HICON>(
        GetClassLongPtrW(hwnd, GCLP_HICON));
    const HICON classSmall = reinterpret_cast<HICON>(
        GetClassLongPtrW(hwnd, GCLP_HICONSM));

    auto explicitIcon = [&](WPARAM kind) -> HICON
    {
        HICON candidate = queryWindowIcon(kind);
        if (explicitOnly
            && (candidate == classBig || candidate == classSmall))
        {
            return nullptr;
        }
        return candidate;
    };

    auto iconPixelSize = [](HICON candidate) -> int
    {
        if (!candidate) return 0;
        ICONINFO ii{};
        if (!GetIconInfo(candidate, &ii)) return 0;
        int dim = 0;
        BITMAP bm{};
        if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) > 0)
        {
            dim = (std::max)(static_cast<int>(bm.bmWidth),
                             static_cast<int>(std::abs(bm.bmHeight)));
        }
        else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm) > 0)
        {
            dim = (std::max)(static_cast<int>(bm.bmWidth),
                             static_cast<int>(std::abs(bm.bmHeight) / 2));
        }
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return dim;
    };

    HICON icon = nullptr;
    int bestDim = 0;
    auto consider = [&](HICON candidate)
    {
        if (!candidate) return;
        const int dim = iconPixelSize(candidate);
        if (!icon || dim > bestDim)
        {
            icon = candidate;
            bestDim = dim;
        }
    };

    consider(explicitIcon(ICON_BIG));
#ifdef ICON_SMALL2
    consider(explicitIcon(ICON_SMALL2));
#endif
    consider(explicitIcon(ICON_SMALL));
    if (!explicitOnly)
    {
        consider(classBig);
        consider(classSmall);
    }

    if (!icon || (explicitOnly && bestDim > 0 && bestDim <= 24))
    {
        return {};
    }

    ComPtr<IWICBitmap> bitmap = BitmapFromHIcon(icon, size);
    if (!bitmap)
    {
        return {};
    }

    // Taskbar HICONs are commonly delivered on a standard square canvas with
    // transparent padding. Crop that padding aggressively, then scale the
    // actual artwork back to the requested size.
    return NormalizeContent(bitmap.Get(), size, true);
}

ComPtr<IWICBitmap> IconLoader::LoadShellApplicationIcon(
    const std::wstring& appUserModelId,
    unsigned int size)
{
    if (!wic_ || appUserModelId.empty() || size == 0)
    {
        return {};
    }

    const std::wstring parsingName =
        L"shell:AppsFolder\\" + appUserModelId;

    ComPtr<IShellItem> shellItem;
    if (FAILED(SHCreateItemFromParsingName(
            parsingName.c_str(), nullptr,
            IID_PPV_ARGS(shellItem.AddressOf())))
        || !shellItem)
    {
        return {};
    }

    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(shellItem->QueryInterface(
            IID_PPV_ARGS(factory.AddressOf())))
        || !factory)
    {
        return {};
    }

    HBITMAP native = nullptr;
    const SIZE request{
        static_cast<LONG>(size),
        static_cast<LONG>(size)};

    const HRESULT hr = factory->GetImage(
        request,
        SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK | SIIGBF_ICONONLY,
        &native);

    if (FAILED(hr) || !native)
    {
        if (native)
        {
            DeleteObject(native);
        }
        return {};
    }

    ComPtr<IWICBitmap> bitmap = BitmapFromHBitmap(native);
    DeleteObject(native);

    if (!bitmap)
    {
        return {};
    }

    // AppsFolder often returns a large icon canvas around comparatively
    // small artwork. Packaged-app fallback icons therefore use the tight
    // normalization path unconditionally; ordinary executable icons keep
    // their existing normalization behaviour elsewhere.
    return NormalizeContent(bitmap.Get(), size, true);
}

ComPtr<IWICBitmap> IconLoader::LoadRecycleBinIcon(bool full, unsigned int size)
{
    if (!wic_)
    {
        return {};
    }

    const SHSTOCKICONID stockId = full ? SIID_RECYCLERFULL : SIID_RECYCLER;

    ComPtr<IWICBitmap> bitmap;
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(stockId, SHGSI_SYSICONINDEX, &sii)))
    {
        ComPtr<IImageList> imageList;
        if (SUCCEEDED(SHGetImageList(
                SHIL_JUMBO, IID_PPV_ARGS(imageList.AddressOf())))
            && imageList)
        {
            HICON icon = nullptr;
            if (SUCCEEDED(imageList->GetIcon(
                    sii.iSysImageIndex,
                    ILD_TRANSPARENT | ILD_SCALE, &icon))
                && icon)
            {
                bitmap = BitmapFromHIcon(icon, size);
                DestroyIcon(icon);
            }
        }
    }

    if (!bitmap)
    {
        SHSTOCKICONINFO fallback{};
        fallback.cbSize = sizeof(fallback);
        if (SUCCEEDED(SHGetStockIconInfo(
                stockId, SHGSI_ICON | SHGSI_LARGEICON, &fallback))
            && fallback.hIcon)
        {
            bitmap = BitmapFromHIcon(fallback.hIcon, size);
            DestroyIcon(fallback.hIcon);
        }
    }

    return bitmap ? NormalizeContent(bitmap.Get(), size, true) : ComPtr<IWICBitmap>{};
}

ComPtr<IWICBitmap> IconLoader::LoadFromCache(const std::wstring& file)
{
    if (!wic_ || file.empty() || !FileExists(file))
    {
        return {};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_->CreateDecoderFromFilename(
            file.c_str(),
            nullptr,
            GENERIC_READ,
            WICDecodeMetadataCacheOnLoad,
            decoder.AddressOf())))
    {
        return {};
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.AddressOf())))
    {
        return {};
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_->CreateFormatConverter(converter.AddressOf())))
    {
        return {};
    }

    if (FAILED(converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeMedianCut)))
    {
        return {};
    }

    ComPtr<IWICBitmap> bitmap;
    wic_->CreateBitmapFromSource(
        converter.Get(), WICBitmapCacheOnLoad, bitmap.AddressOf());

    return bitmap;
}

ComPtr<IWICBitmap> IconLoader::FitBitmapSource(IWICBitmapSource* source,
                                               unsigned int targetSize)
{
    if (!wic_ || !source)
    {
        return {};
    }

    unsigned int bestW = 0;
    unsigned int bestH = 0;
    if (FAILED(source->GetSize(&bestW, &bestH)) || bestW == 0 || bestH == 0)
    {
        return {};
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_->CreateFormatConverter(converter.AddressOf())))
    {
        return {};
    }

    if (FAILED(converter->Initialize(
            source,
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeMedianCut)))
    {
        return {};
    }

    if (targetSize == 0 || (bestW == targetSize && bestH == targetSize))
    {
        ComPtr<IWICBitmap> bitmap;
        wic_->CreateBitmapFromSource(
            converter.Get(), WICBitmapCacheOnLoad, bitmap.AddressOf());
        return bitmap;
    }

    if (bestW == bestH)
    {
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic_->CreateBitmapScaler(scaler.AddressOf()))
            || FAILED(scaler->Initialize(
                converter.Get(), targetSize, targetSize,
                WICBitmapInterpolationModeFant)))
        {
            return {};
        }
        ComPtr<IWICBitmap> bitmap;
        wic_->CreateBitmapFromSource(
            scaler.Get(), WICBitmapCacheOnLoad, bitmap.AddressOf());
        return bitmap;
    }

    const float scale = (std::min)(
        static_cast<float>(targetSize) / static_cast<float>(bestW),
        static_cast<float>(targetSize) / static_cast<float>(bestH));
    const unsigned int scaledW = (std::max)(
        1u, (std::min)(targetSize,
            static_cast<unsigned int>(std::lround(bestW * scale))));
    const unsigned int scaledH = (std::max)(
        1u, (std::min)(targetSize,
            static_cast<unsigned int>(std::lround(bestH * scale))));

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic_->CreateBitmapScaler(scaler.AddressOf()))
        || FAILED(scaler->Initialize(
            converter.Get(), scaledW, scaledH,
            WICBitmapInterpolationModeFant)))
    {
        return {};
    }

    ComPtr<IWICBitmap> scaledBmp;
    if (FAILED(wic_->CreateBitmapFromSource(
            scaler.Get(), WICBitmapCacheOnLoad, scaledBmp.AddressOf()))
        || !scaledBmp)
    {
        return {};
    }

    ComPtr<IWICBitmap> canvas;
    if (FAILED(wic_->CreateBitmap(
            targetSize, targetSize, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad, canvas.AddressOf()))
        || !canvas)
    {
        return {};
    }

    const unsigned int offsetX = (targetSize - scaledW) / 2;
    const unsigned int offsetY = (targetSize - scaledH) / 2;

    WICRect srcRect{0, 0, static_cast<INT>(scaledW), static_cast<INT>(scaledH)};
    WICRect dstRect{0, 0, static_cast<INT>(targetSize), static_cast<INT>(targetSize)};
    ComPtr<IWICBitmapLock> srcLock;
    ComPtr<IWICBitmapLock> dstLock;
    if (SUCCEEDED(scaledBmp->Lock(&srcRect, WICBitmapLockRead, srcLock.AddressOf()))
        && SUCCEEDED(canvas->Lock(&dstRect, WICBitmapLockWrite, dstLock.AddressOf())))
    {
        unsigned int srcStride = 0;
        unsigned char* srcData = nullptr;
        unsigned int srcSize = 0;
        unsigned int dstStride = 0;
        unsigned char* dstData = nullptr;
        unsigned int dstSize = 0;
        if (SUCCEEDED(srcLock->GetStride(&srcStride))
            && SUCCEEDED(srcLock->GetDataPointer(&srcSize, &srcData))
            && SUCCEEDED(dstLock->GetStride(&dstStride))
            && SUCCEEDED(dstLock->GetDataPointer(&dstSize, &dstData)))
        {
            std::memset(dstData, 0, static_cast<size_t>(dstStride) * targetSize);
            const size_t rowBytes = static_cast<size_t>(scaledW) * 4;
            for (unsigned int y = 0; y < scaledH; ++y)
            {
                std::memcpy(
                    dstData + static_cast<size_t>(offsetY + y) * dstStride
                        + static_cast<size_t>(offsetX) * 4,
                    srcData + static_cast<size_t>(y) * srcStride,
                    rowBytes);
            }
        }
    }

    return canvas;
}

ComPtr<IWICBitmap> IconLoader::LoadImageFile(const std::wstring& path,
                                             unsigned int targetSize)
{
    if (!wic_ || path.empty() || !FileExists(path))
    {
        return {};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_->CreateDecoderFromFilename(
            path.c_str(),
            nullptr,
            GENERIC_READ,
            WICDecodeMetadataCacheOnLoad,
            decoder.AddressOf())))
    {
        return {};
    }

    UINT frameCount = 0;
    if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0)
    {
        return {};
    }

    ComPtr<IWICBitmapFrameDecode> bestFrame;
    unsigned int bestDim = 0;

    for (UINT i = 0; i < frameCount; ++i)
    {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, frame.AddressOf())) || !frame)
        {
            continue;
        }
        unsigned int fw = 0;
        unsigned int fh = 0;
        if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0)
        {
            continue;
        }
        const unsigned int dim = (std::max)(fw, fh);
        if (!bestFrame || dim >= bestDim)
        {
            bestFrame = std::move(frame);
            bestDim = dim;
        }
    }

    return FitBitmapSource(bestFrame.Get(), targetSize);
}

ComPtr<IWICBitmap> IconLoader::LoadImageFromMemory(const void* data,
                                                   size_t byteSize,
                                                   unsigned int targetSize)
{
    if (!wic_ || !data || byteSize == 0 || byteSize > 64u * 1024u * 1024u)
    {
        return {};
    }

    ComPtr<IWICStream> stream;
    if (FAILED(wic_->CreateStream(stream.AddressOf())) || !stream)
    {
        return {};
    }

    if (FAILED(stream->InitializeFromMemory(
            static_cast<BYTE*>(const_cast<void*>(data)),
            static_cast<DWORD>(byteSize))))
    {
        return {};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnLoad,
            decoder.AddressOf()))
        || !decoder)
    {
        return {};
    }

    UINT frameCount = 0;
    if (FAILED(decoder->GetFrameCount(&frameCount)) || frameCount == 0)
    {
        return {};
    }

    ComPtr<IWICBitmapFrameDecode> bestFrame;
    unsigned int bestDim = 0;
    for (UINT i = 0; i < frameCount; ++i)
    {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, frame.AddressOf())) || !frame)
        {
            continue;
        }
        unsigned int fw = 0;
        unsigned int fh = 0;
        if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0)
        {
            continue;
        }
        const unsigned int dim = (std::max)(fw, fh);
        if (!bestFrame || dim >= bestDim)
        {
            bestFrame = std::move(frame);
            bestDim = dim;
        }
    }

    return FitBitmapSource(bestFrame.Get(), targetSize);
}

ComPtr<IWICBitmap> IconLoader::LoadImageFromClipboard(
    HWND owner,
    unsigned int targetSize,
    std::vector<std::wstring>* outFilePaths,
    std::wstring* outLabel)
{
    if (!wic_ || !OpenClipboard(owner))
    {
        return {};
    }

    struct ClipboardGuard
    {
        ~ClipboardGuard() { CloseClipboard(); }
    } guard;

    // 1. Copied files from Explorer (CF_HDROP).
    if (IsClipboardFormatAvailable(CF_HDROP))
    {
        HANDLE hDrop = GetClipboardData(CF_HDROP);
        if (hDrop)
        {
            std::vector<std::wstring> paths;
            const HDROP drop = static_cast<HDROP>(hDrop);
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
            for (UINT i = 0; i < count; ++i)
            {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (len > 0)
                {
                    std::wstring p(len + 1, L'\0');
                    DragQueryFileW(drop, i, p.data(), len + 1);
                    p.resize(len);
                    paths.push_back(std::move(p));
                }
            }
            if (!paths.empty())
            {
                if (outFilePaths)
                {
                    *outFilePaths = std::move(paths);
                    return {};
                }
                for (const std::wstring& p : paths)
                {
                    ComPtr<IWICBitmap> bmp = LoadImageFile(p, targetSize);
                    if (!bmp)
                    {
                        bmp = Inspect(p, targetSize).icon;
                    }
                    if (bmp)
                    {
                        if (outLabel)
                        {
                            *outLabel = GetFileName(p);
                        }
                        return bmp;
                    }
                }
            }
        }
    }

    // 2. Registered "PNG" format (preserves alpha from browsers/design tools).
    const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    if (pngFmt != 0 && IsClipboardFormatAvailable(pngFmt))
    {
        HANDLE hMem = GetClipboardData(pngFmt);
        if (hMem)
        {
            const SIZE_T bytes = GlobalSize(hMem);
            const void* ptr = GlobalLock(hMem);
            ComPtr<IWICBitmap> bmp;
            if (ptr && bytes > 0)
            {
                bmp = LoadImageFromMemory(ptr, static_cast<size_t>(bytes), targetSize);
            }
            if (ptr)
            {
                GlobalUnlock(hMem);
            }
            if (bmp)
            {
                return bmp;
            }
        }
    }

    // 3. CF_DIBV5 / CF_DIB (Windows screenshots, Snipping Tool, browsers, Paint).
    const UINT dibFormats[] = {CF_DIBV5, CF_DIB};
    for (UINT fmt : dibFormats)
    {
        if (!IsClipboardFormatAvailable(fmt))
        {
            continue;
        }
        HANDLE hMem = GetClipboardData(fmt);
        if (!hMem)
        {
            continue;
        }
        const SIZE_T bytes = GlobalSize(hMem);
        const auto* raw = static_cast<const unsigned char*>(GlobalLock(hMem));
        ComPtr<IWICBitmap> bmp;
        if (raw && bytes >= sizeof(BITMAPINFOHEADER))
        {
            const auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(raw);
            if (bih->biSize >= sizeof(BITMAPINFOHEADER)
                && bih->biSize <= bytes
                && bih->biWidth > 0
                && bih->biHeight != 0)
            {
                DWORD colorTableBytes = 0;
                if (bih->biBitCount <= 8)
                {
                    const DWORD used = bih->biClrUsed ? bih->biClrUsed : (1u << bih->biBitCount);
                    colorTableBytes = used * sizeof(RGBQUAD);
                }
                else if (bih->biCompression == BI_BITFIELDS
                         && bih->biSize == sizeof(BITMAPINFOHEADER))
                {
                    colorTableBytes = 3u * sizeof(DWORD);
                }

                const size_t pixelOffset = bih->biSize + colorTableBytes;
                if (pixelOffset < bytes)
                {
                    // Wrap DIB in a BITMAPFILEHEADER so WIC decodes all bit depths
                    // and BITMAPV5HEADER alpha masks cleanly.
                    std::vector<unsigned char> fileBuf(sizeof(BITMAPFILEHEADER) + bytes);
                    BITMAPFILEHEADER bfh{};
                    bfh.bfType = 0x4D42; // 'BM'
                    bfh.bfSize = static_cast<DWORD>(fileBuf.size());
                    bfh.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + pixelOffset);
                    std::memcpy(fileBuf.data(), &bfh, sizeof(bfh));
                    std::memcpy(fileBuf.data() + sizeof(bfh), raw, bytes);
                    bmp = LoadImageFromMemory(fileBuf.data(), fileBuf.size(), targetSize);
                }
            }
        }
        if (raw)
        {
            GlobalUnlock(hMem);
        }
        if (bmp)
        {
            return bmp;
        }
    }

    // 4. CF_BITMAP fallback.
    if (IsClipboardFormatAvailable(CF_BITMAP))
    {
        HBITMAP hbmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hbmp)
        {
            ComPtr<IWICBitmap> raw = BitmapFromHBitmap(hbmp);
            if (raw)
            {
                return FitBitmapSource(raw.Get(), targetSize);
            }
        }
    }

    // 5. Local file path copied as text.
    if (IsClipboardFormatAvailable(CF_UNICODETEXT))
    {
        HANDLE hText = GetClipboardData(CF_UNICODETEXT);
        if (hText)
        {
            const wchar_t* text = static_cast<const wchar_t*>(GlobalLock(hText));
            std::wstring candidate;
            if (text)
            {
                candidate = text;
                GlobalUnlock(hText);
            }
            while (!candidate.empty()
                   && (candidate.front() == L' ' || candidate.front() == L'\t'
                       || candidate.front() == L'\r' || candidate.front() == L'\n'
                       || candidate.front() == L'"'))
            {
                candidate.erase(candidate.begin());
            }
            while (!candidate.empty()
                   && (candidate.back() == L' ' || candidate.back() == L'\t'
                       || candidate.back() == L'\r' || candidate.back() == L'\n'
                       || candidate.back() == L'"'))
            {
                candidate.pop_back();
            }
            if (!candidate.empty() && FileExists(candidate))
            {
                if (outFilePaths)
                {
                    outFilePaths->push_back(candidate);
                    return {};
                }
                ComPtr<IWICBitmap> bmp = LoadImageFile(candidate, targetSize);
                if (!bmp)
                {
                    bmp = Inspect(candidate, targetSize).icon;
                }
                if (bmp)
                {
                    if (outLabel)
                    {
                        *outLabel = GetFileName(candidate);
                    }
                    return bmp;
                }
            }
        }
    }

    return {};
}

ComPtr<IWICBitmap> IconLoader::RenderEmojiIcon(const std::wstring& emoji,
                                               unsigned int size)
{
    if (!wic_ || emoji.empty() || size == 0)
    {
        return {};
    }

    if (!d2d_)
    {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                          __uuidof(ID2D1Factory), nullptr,
                          reinterpret_cast<void**>(d2d_.AddressOf()));
    }
    if (!dwrite_)
    {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(dwrite_.AddressOf()));
    }
    if (!d2d_ || !dwrite_)
    {
        return {};
    }

    ComPtr<IWICBitmap> canvas;
    if (FAILED(wic_->CreateBitmap(
            size, size, GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad, canvas.AddressOf()))
        || !canvas)
    {
        return {};
    }

    ComPtr<ID2D1RenderTarget> rt;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(d2d_->CreateWicBitmapRenderTarget(canvas.Get(), &props, rt.AddressOf()))
        || !rt)
    {
        return {};
    }

    ComPtr<IDWriteTextFormat> format;
    if (FAILED(dwrite_->CreateTextFormat(
            L"Segoe UI Emoji", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, static_cast<float>(size) * 0.72f,
            L"", format.AddressOf()))
        || !format)
    {
        return {};
    }
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                                         brush.AddressOf()))
        || !brush)
    {
        return {};
    }

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    const D2D1_RECT_F layout = D2D1::RectF(
        0.0f, 0.0f, static_cast<float>(size), static_cast<float>(size));
    rt->DrawText(
        emoji.c_str(), static_cast<UINT32>(emoji.size()),
        format.Get(), layout, brush.Get(),
        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    const HRESULT hr = rt->EndDraw();

    brush.Reset();
    rt.Reset();

    if (FAILED(hr))
    {
        return {};
    }

    ComPtr<IWICBitmap> normalized = NormalizeContent(canvas.Get(), size, false);
    return normalized ? normalized : canvas;
}

bool IconLoader::SaveToCache(IWICBitmap* bitmap, const std::wstring& file)
{
    EnsureDirectoryExists(GetIconCacheDir());
    return SaveToPng(bitmap, file);
}

bool IconLoader::SaveToPng(IWICBitmap* bitmap, const std::wstring& file)
{
    if (!wic_ || !bitmap || file.empty())
    {
        return false;
    }

    std::wstring parent = GetParentDirectory(file);
    while (parent.size() > 3
           && (parent.back() == L'\\' || parent.back() == L'/'))
    {
        parent.pop_back();
    }
    if (!parent.empty())
    {
        EnsureDirectoryExists(parent);
    }

    ComPtr<IWICStream> stream;
    if (FAILED(wic_->CreateStream(stream.AddressOf())))
    {
        return false;
    }

    if (FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)))
    {
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic_->CreateEncoder(
            GUID_ContainerFormatPng, nullptr, encoder.AddressOf())))
    {
        return false;
    }

    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
    {
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frameEncode;
    ComPtr<IPropertyBag2> options;
    if (FAILED(encoder->CreateNewFrame(frameEncode.AddressOf(), options.AddressOf())))
    {
        return false;
    }

    if (FAILED(frameEncode->Initialize(options.Get())))
    {
        return false;
    }

    unsigned int width = 0;
    unsigned int height = 0;
    bitmap->GetSize(&width, &height);

    if (FAILED(frameEncode->SetSize(width, height)))
    {
        return false;
    }

    WICPixelFormatGUID format = GUID_WICPixelFormat32bppPBGRA;
    if (FAILED(frameEncode->SetPixelFormat(&format)))
    {
        return false;
    }

    if (FAILED(frameEncode->WriteSource(bitmap, nullptr)))
    {
        return false;
    }

    if (FAILED(frameEncode->Commit()))
    {
        return false;
    }

    return SUCCEEDED(encoder->Commit());
}

bool ResolveShortcut(const std::wstring& linkPath,
                     std::wstring& targetPath,
                     std::wstring& arguments)
{
    ComPtr<IShellLinkW> shellLink;
    if (FAILED(CoCreateInstance(
            CLSID_ShellLink,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(shellLink.AddressOf()))))
    {
        return false;
    }

    ComPtr<IPersistFile> persistFile;
    if (FAILED(shellLink->QueryInterface(IID_PPV_ARGS(persistFile.AddressOf()))))
    {
        return false;
    }

    if (FAILED(persistFile->Load(linkPath.c_str(), STGM_READ)))
    {
        return false;
    }

    wchar_t target[MAX_PATH * 2]{};
    if (SUCCEEDED(shellLink->GetPath(target, ARRAYSIZE(target), nullptr, 0))
        && target[0] != L'\0')
    {
        targetPath = target;
    }

    wchar_t args[MAX_PATH * 2]{};
    if (SUCCEEDED(shellLink->GetArguments(args, ARRAYSIZE(args))))
    {
        arguments = args;
    }

    return !targetPath.empty();
}

std::wstring GetShellDisplayName(const std::wstring& path)
{
    if (path.empty())
    {
        return {};
    }

    // Shell's "normal display" name is the friendly product name when the
    // executable advertises one, otherwise the file name.
    ComPtr<IShellItem> shellItem;
    if (SUCCEEDED(SHCreateItemFromParsingName(
            path.c_str(), nullptr, IID_PPV_ARGS(shellItem.AddressOf()))))
    {
        wchar_t* displayName = nullptr;
        if (SUCCEEDED(shellItem->GetDisplayName(SIGDN_NORMALDISPLAY, &displayName))
            && displayName != nullptr)
        {
            std::wstring result(displayName);
            CoTaskMemFree(displayName);

            if (!result.empty())
            {
                return result;
            }
        }
    }

    SHFILEINFOW info{};
    if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info),
                       SHGFI_DISPLAYNAME) != 0)
    {
        if (info.szDisplayName[0] != L'\0')
        {
            return std::wstring(info.szDisplayName);
        }
    }

    return FallbackName(path);
}

} // namespace ld
