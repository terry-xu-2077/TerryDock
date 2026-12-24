#pragma once

#include "Common.h"

#include <string>
#include <vector>

namespace ld
{

/// Everything extracted from a file the user dropped into the dock.
struct AppInfo
{
    std::wstring name;
    std::wstring resolvedPath;
    std::wstring arguments;
    std::wstring processName;

    /// Null when no icon could be extracted.
    ComPtr<IWICBitmap> icon;
};

/// Bounds of visible pixels in a premultiplied BGRA icon.
/// Returns an empty rectangle for a transparent or unreadable bitmap.
WICRect GetIconContentBounds(IWICBitmap* source);

class IconLoader
{
public:
    IconLoader();

    bool Initialize();

    IWICImagingFactory* Factory() const { return wic_.Get(); }

    /// Resolves shortcuts, reads the display name and extracts the icon.
    AppInfo Inspect(const std::wstring& path, unsigned int iconSize);

    /// Loads a cached icon from disk.
    ComPtr<IWICBitmap> LoadFromCache(const std::wstring& file);

    /// Decodes a standalone image or multi-resolution .ico file, picking the
    /// highest-resolution frame and aspect-fitting it into targetSize.
    ComPtr<IWICBitmap> LoadImageFile(const std::wstring& path,
                                     unsigned int targetSize = 256);

    /// Decodes an image from an in-memory buffer (PNG/ICO/BMP/JPG/WebP/etc.)
    /// and aspect-fits it into a square targetSize bitmap.
    ComPtr<IWICBitmap> LoadImageFromMemory(const void* data,
                                           size_t byteSize,
                                           unsigned int targetSize = 256);

    /// Reads an image or copied file path(s) from the Windows clipboard.
    /// When `outFilePaths` is non-null and the clipboard holds CF_HDROP (or a
    /// local file path string), populates `outFilePaths` and returns null so
    /// callers can batch-import every file.
    ComPtr<IWICBitmap> LoadImageFromClipboard(
        HWND owner,
        unsigned int targetSize = 256,
        std::vector<std::wstring>* outFilePaths = nullptr,
        std::wstring* outLabel = nullptr);

    /// Renders a color Windows emoji ("Segoe UI Emoji") into a transparent
    /// normalized WIC bitmap.
    ComPtr<IWICBitmap> RenderEmojiIcon(const std::wstring& emoji,
                                       unsigned int size = 256);

    /// Resolves the icon that Windows Shell uses for an AppsFolder/AUMID
    /// application. This is the right source for packaged/UWP apps whose
    /// visible taskbar window is hosted by ApplicationFrameHost.exe.
    ComPtr<IWICBitmap> LoadShellApplicationIcon(
        const std::wstring& appUserModelId,
        unsigned int size);

    /// Reads the HICON Windows exposes on a running top-level window. This is
    /// usually the same unplated artwork the taskbar uses, which avoids the
    /// tiny glyph-inside-a-tile result AppsFolder can return for packaged apps.
    // When explicitOnly is true, ignore icons inherited from the window
    // class. A per-window WM_SETICON override can differ from the EXE icon
    // (for example, a Tk application hosted by pythonw.exe).
    ComPtr<IWICBitmap> LoadWindowIcon(HWND hwnd, unsigned int size,
                                      bool explicitOnly = false);

    /// Loads the native Windows Recycle Bin icon (empty or full) via the
    /// shell stock icon / jumbo image list.
    ComPtr<IWICBitmap> LoadRecycleBinIcon(bool full, unsigned int size);
    ComPtr<IWICBitmap> LoadDownloadsIcon(unsigned int size);
    ComPtr<IWICBitmap> LoadMediaThumbnail(const std::wstring& path, unsigned int size);

    /// Stores an icon in the cache directory as PNG.
    bool SaveToCache(IWICBitmap* bitmap, const std::wstring& file);

    /// Saves a WIC bitmap as a PNG file, creating its parent directory if needed.
    bool SaveToPng(IWICBitmap* bitmap, const std::wstring& file);

    /// Returns true when the alpha silhouette is a near-perfect circle.
    /// Used only when an app is first added so LightDock can choose sensible
    /// automatic plate defaults without overriding later user customization.
    bool IsCircularIcon(IWICBitmap* source) const;

private:
    ComPtr<IWICBitmap> ExtractIconBitmap(const std::wstring& path,
                                         unsigned int size);

    /// Best source for 256px icons: the shell's jumbo image list. May also
    /// return an upscaled tiny bitmap, which ExtractIconBitmap scores out.
    ComPtr<IWICBitmap> ExtractViaJumboList(const std::wstring& path,
                                           unsigned int size);

    ComPtr<IWICBitmap> ExtractViaShellItem(const std::wstring& path,
                                           unsigned int size, bool thumbnail = false);

    /// Direct resource extraction without the shell image list.
    ComPtr<IWICBitmap> ExtractViaPrivateIcons(const std::wstring& path,
                                              unsigned int size);

    ComPtr<IWICBitmap> ExtractViaIconHandle(const std::wstring& path,
                                            unsigned int size);

    /// Renders an HICON into a transparent 32bpp DIB and wraps it in WIC.
    ComPtr<IWICBitmap> BitmapFromHIcon(HICON icon, unsigned int size);

    ComPtr<IWICBitmap> BitmapFromHBitmap(HBITMAP bitmap);

    ComPtr<IWICBitmap> FitBitmapSource(IWICBitmapSource* source,
                                       unsigned int targetSize);

    /// Shell happily hands back a 256x256 canvas with a 48px icon sitting in
    /// the middle of it. This measures the opaque content, crops to it and
    /// scales it back up, so a small source icon still fills the dock slot.
    ComPtr<IWICBitmap> NormalizeContent(IWICBitmap* source,
                                        unsigned int targetSize,
                                        bool tight = false);

    ComPtr<IWICImagingFactory> wic_;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dwrite_;
};

/// Resolves a .lnk to its target. Returns the input unchanged for other files.
bool ResolveShortcut(const std::wstring& linkPath,
                     std::wstring& targetPath,
                     std::wstring& arguments);

/// Shell display name ("After Effects"), falling back to the file stem.
std::wstring GetShellDisplayName(const std::wstring& path);

} // namespace ld
