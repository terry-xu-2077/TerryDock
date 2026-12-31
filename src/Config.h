#pragma once

#include "Common.h"
#include "SearchOptions.h"

#include <array>
#include <string>
#include <vector>

namespace ld
{

/// The plate look of a single dock entry.
///
/// The corner radius (and therefore the rounded clipping of full bleed
/// icons) always follows the global backdrop, matching macOS where the
/// tile shape is a dock-wide constant. Icon scale and plate opacity can
/// optionally override their global defaults per icon.
struct PlateStyle
{
    /// Whether this icon draws its rounded background at all.
    bool enabled = true;

    /// Whether this icon overrides the global icon background style.
    /// When false, colors, gradient, scale, opacity and border follow
    /// `DockSettings::backdrop`.
    bool custom = false;

    /// Icon-to-plate ratio; 0 follows the global backdrop default.
    float iconScale = 0.0f;

    /// Negative inherits the global plate opacity; otherwise 0..1.
    float opacity = -1.0f;

    /// When false the gradient's second colour is derived from `top`
    /// automatically (a slightly darker offset). When true `bottom` is used.
    bool customBottom = true;

    /// "#RGB", "#RRGGBB" or "#RRGGBBAA".
    std::wstring top = L"#FFFFFF";

    /// Only used while `customBottom` is true.
    std::wstring bottom = L"#BECAD6";

    /// 0 = vertical, 1 = horizontal, 2 = diagonal, 3 = radial bottom glow,
    /// 4 = radial center glow, 5 = solid.
    int gradientStyle = 0;

    /// Optional per-icon override for the plate's inner rim. Empty uses white.
    std::wstring strokeColor;

    /// Negative inherits the global rim opacity; otherwise 0..1.
    float strokeOpacity = -1.0f;
};

struct CollectionEntry
{
    std::wstring name;
    std::wstring path;
    std::wstring resolvedPath;
    std::wstring arguments;
    std::wstring appUserModelId;
    std::wstring iconFile;
    FILETIME created{};
};

struct CollectionColors
{
    std::wstring placeholder = L"#FFFFFF";
    float placeholderOpacity = 0.13f;
    std::wstring menu; // Empty inherits the icon plate.
    float menuOpacity = 0.92f;
};

struct AppEntry
{
    std::wstring id;
    std::wstring name;

    /// Original path selected by the user: an .exe or a .lnk.
    std::wstring targetPath;

    /// Resolved executable (for .lnk this is the shortcut target).
    std::wstring resolvedPath;

    std::wstring arguments;
    std::wstring processName;

    /// Persistent packaged-app identity, independent of the versioned EXE.
    /// Empty for normal desktop executables/shortcuts.
    std::wstring appUserModelId;

    /// Icon cache file name inside %APPDATA%\LightDock\icons.
    std::wstring iconFile;

    /// Collection (stack) metadata: a folder mirror or custom grouped entries.
    bool isCollection = false;
    bool collectionIsFolder = false;
    CollectionColors collectionColors;
    std::vector<CollectionEntry> collectionItems;

    /// Look overrides for this entry's icon plate.
    PlateStyle plate;
};

/// How the panel reacts while the icons are magnified.
enum class PanelMode
{
    /// The panel hugs the icon row, so it grows and shrinks continuously
    /// with the magnification.
    Elastic,

    /// macOS behaviour: as soon as the pointer enters the dock the panel
    /// expands once to the width the fully magnified row needs, the icons
    /// then scale strictly inside it, and the panel collapses again when
    /// the pointer leaves.
    Fixed,
    Static,
};

/// Screen edge where the dock is anchored.
enum class DockEdge
{
    Bottom,
    Top,
    Left,
    Right,
};

/// Shared plate parameters. Deliberately has no colours: the plate colour
/// belongs to each icon (the global layer only shapes the tiles), and no
/// on/off switch either — that lives on every icon itself.
struct IconBackdrop
{
    /// Corner radius in design pixels (scaled by DPI like everything else).
    float cornerRadius = 14.0f;

    float opacity = 1.0f;
    float strokeWidth = 2.0f;
    float strokeOpacity = 0.50f;

    /// How much of the plate the icon itself occupies by default. Below 1.0
    /// the plate shows as a border around the icon.
    float iconScale = 1.0f;

    /// Global default icon background colours & gradient, inherited by every
    /// icon whose `PlateStyle::custom` is false.
    std::wstring top = L"#FFFFFF";
    bool customBottom = true;
    int gradientStyle = 0;
    std::wstring bottom = L"#BECAD6";
    std::wstring strokeColor = L"#FFFFFF";
};

struct DigitalClockColors
{
    COLORREF background = RGB(0x1D, 0x1D, 0x1D);
    COLORREF glow = RGB(0x1B, 0x32, 0x81);
    COLORREF border = RGB(0x42, 0x42, 0x42);
    COLORREF divider = RGB(0xFF, 0xFF, 0xFF);
    float dividerOpacity = 0.70f;
    COLORREF hours = RGB(0x5B, 0x5B, 0x5B);
    COLORREF minutes = RGB(0x42, 0x42, 0x42);
};

struct AnalogClockColors
{
    COLORREF top = RGB(0xFC, 0xFC, 0xFC);
    bool customBottom = true;
    int gradientStyle = 3;
    COLORREF bottom = RGB(0xBC, 0xC1, 0xCB);
    COLORREF ink = RGB(0x3D, 0x3D, 0x3D);
    COLORREF secondHand = RGB(0xF2, 0x87, 0x29);
    COLORREF border = RGB(0xFF, 0xFF, 0xFF);
    float opacity = 1.0f;
    float borderOpacity = 0.35f;
    bool showSecondHand = false;
};

struct ClockTimeTheme
{
    int startMinute = 9 * 60; // Minute of day (0..1439)
    COLORREF top = RGB(0x3E, 0x57, 0xA6);
    bool useMiddle = true;
    COLORREF middle = RGB(0x60, 0x92, 0xE1);
    COLORREF bottom = RGB(0xBE, 0xF1, 0xF9);
    COLORREF text = RGB(0xFF, 0xFF, 0xFF);
    COLORREF border = RGB(0xFF, 0xFF, 0xFF);
};

inline std::array<ClockTimeTheme, 6> DefaultClockThemes()
{
    return {{
        // 0: 早晨 (09:00)
        {9 * 60, RGB(0x3E, 0x57, 0xA6), true, RGB(0x60, 0x92, 0xE1), RGB(0xBE, 0xF1, 0xF9),
         RGB(0xFF, 0xFF, 0xFF), RGB(0xFF, 0xFF, 0xFF)},
        // 1: 上午 (10:00)
        {10 * 60, RGB(0x1E, 0x6F, 0xD9), true, RGB(0x42, 0xB0, 0xFF), RGB(0xEC, 0xFD, 0xFE),
         RGB(0xFF, 0xFF, 0xFF), RGB(0xFF, 0xFF, 0xFF)},
        // 2: 中午 (12:00)
        {12 * 60, RGB(0xF9, 0xE1, 0xAE), true, RGB(0xFF, 0xF4, 0xD6), RGB(0xFE, 0xFB, 0xF6),
         RGB(0x32, 0x42, 0x86), RGB(0xFF, 0xFF, 0xFF)},
        // 3: 下午 (14:00)
        {14 * 60, RGB(0xFF, 0xB7, 0x52), true, RGB(0xFE, 0xBC, 0x86), RGB(0xFF, 0xD4, 0xC2),
         RGB(0x5A, 0x31, 0x1C), RGB(0xFF, 0xFF, 0xFF)},
        // 4: 傍晚 (17:00)
        {17 * 60, RGB(0x39, 0x2B, 0x7D), true, RGB(0xAD, 0x58, 0x88), RGB(0xFF, 0xB9, 0x94),
         RGB(0xFF, 0xFF, 0xFF), RGB(0xFF, 0xFF, 0xFF)},
        // 5: 午夜 (22:00)
        {22 * 60, RGB(0x08, 0x0C, 0x2B), true, RGB(0x1B, 0x24, 0x64), RGB(0x40, 0x44, 0x8C),
         RGB(0xFF, 0xFF, 0xFF), RGB(0xFF, 0xFF, 0xFF)},
    }};
}

struct DockSettings
{
    int   iconSize = 50;
    static constexpr int iconSpacing = 14;
    float overallScale = 0.80f;
    /// When enabled, the dock overlays the desktop instead of reserving
    /// its bottom strip. Fullscreen apps hide the dock regardless.
    bool autoHide = false;
    /// Overlay mode that keeps the dock visible without reserving desktop
    /// work area and lets the user slide its position along the edge.
    bool floatingMode = false;
    /// Normalized position along the docked edge (0 = start, 0.5 = center, 1 = end).
    float dockPosition = 0.5f;
    /// Extra distance in logical pixels from the docked edge in floating mode.
    int dockEdgeOffset = 0;
    int autoHideDelayMs = 531;
    int autoHideAnimationMs = 381;
    std::wstring hideIndicatorColor = L"#FFFFFF";
    float hideIndicatorOpacity = 0.45f;
    bool notifyAttention = true;
    bool showUnreadBadges = true;
    bool multiWindowDots = false;
    bool liquidGlassRim = true;
    bool showOverFullscreen = false;
    std::wstring fullscreenExclusions = L"DingTalk.exe";
    bool genieMinimize = true;
    std::wstring searchHotkey = L"Win+F";
    bool blockBottomTaskbar = true;
    bool trayCornerHotzone = true;
    bool launchAtStartup = true;
    bool startButtonSystemMenu = false;
    bool dockAppsInitialized = false;
    bool trashAppInitialized = false;
    bool downloadsInitialized = false;
    std::vector<std::wstring> downloadFolders;
    int downloadDisplay = 2; // System icon, latest file, stack.
    bool downloadStackPaper = true;
    bool trayAppInitialized = false;
    bool builtInPlatesInitialized = false;
    bool clockAnalog = true;
    bool clockWide = false;
    int clockDigitWeight = 1; // 0 = light, 1 = regular, 2 = bold
    bool clockAutoColor = false; // Reserved for future reuse with DefaultClockThemes / EvaluateClockTheme.
    std::array<ClockTimeTheme, 6> clockThemes = DefaultClockThemes();
    DigitalClockColors digitalClockColors;
    AnalogClockColors analogClockColors;
    COLORREF searchGlyphColor = RGB(0x6A, 0x6A, 0x6A);
    COLORREF controlCenterGlyphColor = RGB(0x2D, 0x35, 0x40);
    std::wstring trashEmptyIconFile;
    std::wstring trashFullIconFile;
    float magnification = 1.8f;
    float tooltipOpacity = 0.95f;
    float tooltipFadeSeconds = 0.126f;
    float tooltipScale = 1.0f;
    bool englishLanguage = false;
    float tooltipCornerRadius = 10.0f;

    IconBackdrop backdrop;

    PanelMode panelMode = PanelMode::Static;
    DockEdge dockEdge = DockEdge::Bottom;

    bool frostedGlass = true;
    float backgroundOpacity = 0.12f;
    float cornerRadius = 20.0f;
    float borderOpacity = 0.45f;
    float shadowOpacity = 0.30f;

    /// Panel background. Empty colours keep the built-in white look;
    /// when both are set the panel blends vertically from `backgroundTop`
    /// to `backgroundBottom`.
    std::wstring backgroundTop = L"#FFFFFF";
    std::wstring backgroundBottom;

    /// Device name of the display the dock lives on. Empty = primary.
    std::wstring monitor;
};

struct DockConfig
{
    DockSettings settings;
    SearchOptions search;
    std::vector<AppEntry> apps;

    /// Start panel "pinned" row: shell:AppsFolder parsing names, in order.
    std::vector<std::wstring> launcherPins;

    /// Apps the user hid from the Start panel groups.
    std::vector<std::wstring> launcherHidden;
};

class Config
{
public:
    /// Directory that holds config.json (created when missing).
    static std::wstring Directory();

    static std::wstring FilePath();

    /// Loads the config, falling back to defaults when the file is missing
    /// or malformed.
    static DockConfig Load();

    static bool Save(const DockConfig& config);
};

} // namespace ld
