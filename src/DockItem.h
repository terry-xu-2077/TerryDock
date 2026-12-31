#pragma once

#include "Animation.h"
#include "Common.h"
#include "Config.h"

#include <chrono>
#include <string>

namespace ld
{

enum class DockItemKind
{
    /// User configured/persisted launcher.
    Pinned,

    /// Grouped stack icon (folder mirror or custom items) that opens a popup menu.
    Collection,

    /// Built-in Windows shell shortcuts and Dock widgets.
    StartButton,
    SearchButton,
    ClockWidget,
    DownloadsWidget,
    TrashWidget,
    SystemTray,
    SystemSettings,
    FileExplorer,
    ImeSwitcher,

    /// Temporary icon for an unpinned app that currently owns taskbar windows.
    RunningTransient,
};

inline bool IsBuiltInDockKind(DockItemKind kind)
{
    return kind == DockItemKind::StartButton
        || kind == DockItemKind::SearchButton
        || kind == DockItemKind::ClockWidget
        || kind == DockItemKind::DownloadsWidget
        || kind == DockItemKind::TrashWidget
        || kind == DockItemKind::SystemTray
        || kind == DockItemKind::SystemSettings
        || kind == DockItemKind::FileExplorer
        || kind == DockItemKind::ImeSwitcher;
}

inline bool IsPersistentDockKind(DockItemKind kind)
{
    return kind != DockItemKind::RunningTransient;
}

struct DockWindowEntry
{
    HWND hwnd = nullptr;
    std::wstring title;
    bool minimized = false;
    bool active = false;
};

/// A single entry in the dock.
///
/// The transform applied when drawing is intentionally composed of three
/// independent parts so that hover magnification and launch bounce never
/// overwrite each other:
///
///     final position = layout position (x / baselineBottom)
///                    + bounce offset (vertical only)
///                    + scale (bottom anchored growth)
struct DockItem
{
    DockItemKind kind = DockItemKind::Pinned;

    std::wstring id;
    std::wstring name;

    /// Path the user picked (.exe or .lnk). This is what gets launched.
    std::wstring targetPath;

    /// Real executable behind a shortcut.
    std::wstring resolvedPath;

    std::wstring arguments;
    std::wstring processName;

    /// Persistent AUMID used when launching pinned Windows-packaged apps.
    std::wstring appUserModelId;

    /// Exact top-level window represented by a transient running item.
    /// Null for pinned launchers and built-in Start/Search buttons.
    HWND windowHandle = nullptr;

    /// Current window title used by legacy/single-window transient state.
    std::wstring windowTitle;

    /// Localized application display name reported by the Windows shell for
    /// the current running window (for example "照片" instead of the executable
    /// file description "Photos"). Runtime-only; never overwrites the user's
    /// configured launcher name.
    std::wstring runtimeApplicationName;

    /// Runtime AppUserModelID. This is especially important for UWP/packaged
    /// apps hosted by ApplicationFrameHost.exe: several unrelated apps can
    /// share the same host executable, while the AUMID remains the real
    /// taskbar identity.
    std::wstring runtimeAppUserModelId;

    /// Whether iconSource came directly from the running taskbar window's
    /// HICON. Window icons usually correspond to the taskbar's unplated asset
    /// and are preferable to AppsFolder's sometimes heavily padded tile.
    bool runtimeWindowIconLoaded = false;

    /// Top-level windows currently owned by this application. Dock rendering
    /// stays one-icon-per-application; this list powers the hover window menu.
    std::vector<DockWindowEntry> windows;

    /// Icon cache file (relative to the icon cache directory).
    std::wstring iconFile;

    /// Collection (stack) state and 2x2 preview tile cache.
    bool collectionIsFolder = false;
    bool IsDownloads() const { return kind == DockItemKind::DownloadsWidget; }

    enum class Group { Launchers, Running, Utilities };
    Group group() const
    {
        if (kind == DockItemKind::TrashWidget || IsDownloads()) return Group::Utilities;
        return kind == DockItemKind::RunningTransient ? Group::Running : Group::Launchers;
    }
    CollectionColors collectionColors;
    ULONGLONG collectionFolderStamp = 0;
    std::vector<CollectionEntry> collectionEntries;
    ComPtr<IWICBitmap> collectionPreviewSources[4];
    ComPtr<ID2D1Bitmap> collectionPreviewBitmaps[4];
    ID2D1RenderTarget* collectionBitmapTarget = nullptr;
    unsigned int collectionBitmapSize = 0;

    /// Look overrides; inherits from the global backdrop while `custom` is
    /// false, so only entries the user actually tweaked differ.
    PlateStyle plate;

    /// Decoded icon kept on the CPU side so it survives render target resets.
    ComPtr<IWICBitmap> iconSource;

    /// Render target bound bitmap, rebuilt whenever the surface is resized.
    ComPtr<ID2D1Bitmap> icon;

    /// Visible artwork cached for the current source, including transparent
    /// border removal for application icons.
    ComPtr<IWICBitmap> iconArtworkSource;
    ComPtr<IWICBitmapClipper> iconArtworkClip;
    bool iconIsFullBleed = false;

    /// The corner fraction the cached bitmap was masked with. Part of the
    /// cache key: two items can sit at the same size but different radii.
    float iconCornerFraction = -1.0f;
    float iconBitmapScale = 0.0f;
    unsigned int cachedIconDisplaySize = 0;
    ID2D1RenderTarget* cachedIconTarget = nullptr;

    // --- state -------------------------------------------------------------
    bool running = false;
    bool launching = false;
    bool hasAttention = false;
    bool attentionBounceActive = false;
    int unreadCount = 0;

    /// Seconds since the launch was requested.
    double launchElapsed = 0.0;
    double attentionBounceElapsed = 0.0;
    float attentionBadgePresence = 0.0f;
    std::chrono::steady_clock::time_point lastFlashAt{};
    std::chrono::steady_clock::time_point lastBounceStartedAt{};

    // --- layout (surface pixels) -------------------------------------------
    /// Left edge of the rendered icon.
    float x = 0.0f;

    /// Rendered icon size (iconSize * scale).
    float size = 0.0f;
    bool wideClock = false;
    float width = 0.0f;

    /// Horizontal centre of the rendered icon.
    float centerX = 0.0f;

    /// Horizontal centre this icon would have at scale 1.0.
    ///
    /// Magnification is measured against this fixed point, never against the
    /// animated position: measuring against the moving centre creates a
    /// feedback loop and the icons visibly jitter under the cursor.
    float baseCenterX = 0.0f;

    /// Bottom edge of the icon at scale 1.0. Icons grow upwards from here.
    float baselineBottom = 0.0f;

    // --- animation ---------------------------------------------------------
    Spring scaleSpring;
    Spring bounceSpring;
    Spring dropFeedback;
    bool showDropRing = false;

    float scale = 1.0f;

    /// Vertical offset in pixels, negative moves the icon up.
    float bounceOffset = 0.0f;

    /// Countdown to the next bounce impulse while launching.
    float bounceTimer = 0.0f;
    int launchBouncesRemaining = 0;

    /// Rebuilds `icon` from `iconSource` at the requested display size.
    ///
    /// @param cornerFraction corner radius as a fraction of the bitmap width.
    ///                       Pass 0 to leave the icon shape untouched.
    bool EnsureIconBitmap(ID2D1RenderTarget* target,
                          IWICImagingFactory* wic,
                          unsigned int displaySize,
                          float cornerFraction,
                          float bitmapScale = 1.0f);

    void ResetCollectionBitmaps();
    void EnsureCollectionBitmaps(ID2D1RenderTarget* target,
                                 IWICImagingFactory* wic,
                                 unsigned int miniDisplaySize);
};

} // namespace ld
