#pragma once

// Launcher: LightDock's own Start and Search popups.
//
// Windows 11 draws its Start menu and search flyout in the shell's
// composition layer and ignores attempts to move them, so they can never
// open next to a Dock icon. The launcher reads the same "All apps" list
// (shell:AppsFolder: desktop shortcuts and packaged apps) for both panels.
//
//   * Start  - search field + Start menu folders + settings/power footer.
//   * Search - Spotlight style: a large search field with ranked results.
//
// Drawn with Direct2D on a layered window, matching MacUi menus.
// Preedit text stays inline and separate from the committed query.
// Windows owns candidate selection and the candidate window.

#include "Animation.h"
#include "Common.h"
#include "Config.h"
#include "FileSearch.h"
#include "GlassLayer.h"

#include <future>
#include <type_traits>
#include "MacUi.h"

#include <shobjidl.h>

#include <string>
#include <unordered_set>
#include <vector>

namespace ld
{

/// The "All apps" list as the Start menu sees it.
class AppCatalog
{
public:
    struct App
    {
        std::wstring name;
        std::wstring lowerName;
        std::wstring parsingName;   // shell:AppsFolder\<parsingName>
        std::wstring targetPath;    // .exe behind a desktop shortcut, if any
        std::wstring lowerTarget;   // file name of targetPath, lower case
        ComPtr<IShellItem> item;
        ComPtr<IWICBitmapSource> icon;
        bool iconLoaded = false;
        std::wstring folder;       // Start menu folder, empty for ungrouped apps

        // Icon analysis (see AppCatalog::Icon).
        bool tile = false;          // already a full-bleed square tile
        bool lightGlyph = false;    // mostly white artwork: use a dark plate
        bool coloredPlate = false;  // logo on its own solid tile colour
        D2D1_COLOR_F plateColor{};
        WICRect crop{};             // bounds of the visible artwork
    };

    /// Re-enumerates when stale (or always when `force`). Keeps already
    /// loaded icons for apps that are still present.
    void Refresh(bool force = false);

    std::vector<App>& Apps() { return apps_; }
    void Adopt(std::vector<App> apps);
    bool Stale() const { return apps_.empty() || GetTickCount64() - refreshedAt_ > 30000; }

    /// Loads (once) and returns the app's icon.
    IWICBitmapSource* Icon(App& app);
    IWICBitmapSource* DecodeIcon(App& app, HBITMAP bitmap);

    static bool Launch(const App& app, bool elevated = false);

    IWICImagingFactory* Wic()
    {
        if (!wic_) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&wic_));
        return wic_.Get();
    }

private:
    std::vector<App> apps_;
    ULONGLONG refreshedAt_ = 0;
    ComPtr<IWICImagingFactory> wic_;
};

class Launcher
{
public:
    enum class Mode
    {
        Start,
        Search,
    };

    struct DockStyle
    {
        D2D1_COLOR_F top = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
        D2D1_COLOR_F bottom = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
        bool gradient = false;
        float backgroundOpacity = 0.12f;
        float borderOpacity = 0.45f;
        bool frostedGlass = true;
    };

    class Host
    {
    public:
        virtual ~Host() = default;
        virtual const wchar_t* LauncherText(const wchar_t* chinese) const = 0;
        virtual DockStyle LauncherDockStyle() const { return {}; }
        virtual void OnLauncherPin(const std::wstring& path) = 0;
        virtual void OnLauncherSystemStart() = 0;
        virtual void OnLauncherVisibilityChanged(bool visible) = 0;

        /// Start panel pinned row (AppsFolder parsing names, in order).
        virtual std::vector<std::wstring> LauncherPins() const = 0;
        virtual void SetLauncherPins(const std::vector<std::wstring>& pins) = 0;

        /// Apps hidden from the groups (shown in the collapsed "Hidden" row).
        virtual std::vector<std::wstring> LauncherHidden() const = 0;
        virtual void SetLauncherHidden(const std::vector<std::wstring>& hidden) = 0;
    };

    Launcher() = default;
    ~Launcher();

    Launcher(const Launcher&) = delete;
    Launcher& operator=(const Launcher&) = delete;

    void Initialize(HWND owner, Host* host, const SearchOptions& options = {});
    void ConfigureSearch(const SearchOptions& options);
    void Shutdown();

    /// Start points to the Dock icon. Search centers on the icon's monitor.
    void Show(Mode mode, const RECT& icon, DockEdge edge);
    void Hide();

    bool Visible() const { return visible_; }
    Mode CurrentMode() const { return mode_; }

    /// When the popup last closed (GetTickCount64). Lets the Dock tell a
    /// "click the icon again to close" from a fresh open.
    ULONGLONG HiddenAt() const { return hiddenAt_; }

private:
    enum class Target
    {
        None,
        Field,
        Item,
        SystemStart,
        Settings,
        Power,
        PinToggle,
        GroupHeader,
    };

    struct Hit
    {
        Target target = Target::None;
        int index = -1;
        bool operator==(const Hit& o) const
        {
            return target == o.target && index == o.index;
        }
    };

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message,
                                       WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    const wchar_t* T(const wchar_t* chinese) const;

    bool GridMode() const;
    void UpdateResults();
    void PrepareWindow();
    void WarmApplications();
    void LoadSearchIcons();
    void ApplyFiles();
    void PollWeb();
    // Keep web second even if there are no application matches.
    bool FeaturedFile() const { return results_.empty() && !webRows_.empty() && !files_.empty(); }
    int WebStart() const { return static_cast<int>(results_.size()) + FeaturedFile(); }
    int FileOffset() const { return static_cast<int>(results_.size() + webRows_.size()); }
    bool WebAt(int i) const { return i >= WebStart() && i < WebStart() + static_cast<int>(webRows_.size()); }
    int FileAt(int i) const;
    int FileRow(int i) const { return i == 0 && FeaturedFile() ? 0 : i + FileOffset(); }
    void PrepareFileLabels();
    void DrawSearchIcon(int index, const D2D1_RECT_F& rect);
    void DrawSearchList(float viewH);
    void DrawFile(int index, const D2D1_RECT_F& row, bool selected);
    void ComputeLayout();
    void Place();
    void RefreshTheme();
    void FinishHide();
    void SyncBackdrop();
    bool EnsureSurface();
    void Render();
    void Present();

    void DrawField();
    void DrawGrid();
    void DrawList();
    void DrawFooter();
    void DrawIcon(AppCatalog::App& app, const D2D1_RECT_F& rect);
    ID2D1Bitmap* ScaledIcon(AppCatalog::App& app, int pixels);
    D2D1_RECT_F SnapToPixels(const D2D1_RECT_F& rect) const;
    void LayoutFooter();

    struct Cell
    {
        int app = -1;              // index into catalog_.Apps()
        D2D1_RECT_F rect{};        // content coordinates
        bool pinned = false;
    };

    /// A titled block of the grid. The pinned row has a plain title; groups
    /// (and "Hidden") have a clickable header row and start collapsed.
    struct Section
    {
        std::wstring title;
        float top = 0.0f;
        std::wstring groupKey;     // Empty for the pinned row.
        bool expanded = true;
        int count = 0;
        D2D1_RECT_F header{};      // content coordinates (groups only)
    };

    bool IsHidden(int app) const;
    void ToggleHidden(int app);
    void ToggleGroup(int section, bool fromSticky);
    int StickySection() const;
    void DrawGroupHeader(const Section& section, const D2D1_RECT_F& rect,
                         bool hot);

    void BuildGrid();
    std::vector<int> PinnedApps() const;
    bool IsPinned(int app) const;
    void TogglePin(int app);
    D2D1_RECT_F PinButtonRect(int index) const;
    void UpdateDrag(float contentX, float contentY);
    void FinishDrag();
    int AppAt(int index) const;

    D2D1_RECT_F ContentRect() const;
    D2D1_RECT_F ItemRect(int index) const;   // content coordinates
    int VisibleCount() const;
    float ContentHeight() const;
    void Scroll(float delta);
    void EnsureSelectionVisible();
    Hit HitTest(float x, float y) const;

    void MoveSelection(int dx, int dy);
    void LaunchSelected(bool elevated = false);
    void ShowItemMenu(int index, POINT screen);
    void ShowPowerMenu();
    void InsertText(const std::wstring& text);
    void Backspace();
    void UpdateComposition(LPARAM flags);
    void PositionCandidates(DWORD mask = 1);
    void CancelComposition();

    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    Host* host_ = nullptr;

    GlassLayer backdrop_;
    AppCatalog catalog_;
    std::future<std::vector<AppCatalog::App>> applications_;
    using Artwork = std::pair<std::wstring, std::shared_ptr<std::remove_pointer_t<HBITMAP>>>;
    std::future<std::vector<Artwork>> artwork_;
    SearchOptions options_;
    AppCatalog::App folderIcon_;
    FileSearch search_;
    std::vector<std::wstring> webRows_;
    std::future<std::vector<std::wstring>> suggestions_;
    uint64_t webGeneration_ = 0, fetching_ = 0;
    ULONGLONG webDue_ = 0;
    struct FileLabel { std::wstring title, parent; };
    std::vector<FileLabel> labels_;
    std::vector<int> results_;      // Apps, then webRows_, then files_
    std::vector<FileSearch::Hit> files_;
    // Headers take space but are never selectable. Row indices match the
    // flat sequence used by the keyboard, pointer and context menus.
    struct SearchRow
    {
        float top, bottom;
        const wchar_t* heading;
    };
    std::vector<SearchRow> searchRows_;
    bool searching_ = false;
    bool indexing_ = false;

    // Start grid: pinned row + Start menu folders.
    std::vector<std::wstring> pins_;
    std::vector<std::wstring> hidden_;
    /// Expanded groups (session only; everything starts collapsed).
    std::unordered_set<std::wstring> expanded_;
    std::vector<Cell> cells_;
    std::vector<Section> sections_;
    D2D1_RECT_F pinnedArea_{};      // content coordinates
    D2D1_RECT_F pinHint_{};
    float gridHeight_ = 0.0f;

    // Dragging a cell into / within the pinned row.
    bool dragging_ = false;
    int dragApp_ = -1;
    bool dragFromPinned_ = false;
    int dragSlot_ = -1;
    D2D1_POINT_2F pressPoint_{};    // content coordinates
    D2D1_POINT_2F dragPoint_{};     // content coordinates
    std::wstring query_;
    struct Composition
    {
        bool active = false;
        std::wstring text;
        UINT32 cursor = 0;
        RECT line{};        // Visible edit line, in physical client pixels
        POINT start{};      // Anchor for the candidate list
        POINT caret{};
        float origin = 0;   // Shifted layout origin, in client DIPs
        ComPtr<IDWriteTextLayout> layout;
    } ime_;
    int selected_ = 0;
    float scroll_ = 0.0f;
    Hit hover_;
    Hit pressed_;

    Mode mode_ = Mode::Start;
    DockEdge edge_ = DockEdge::Bottom;
    RECT icon_{};
    bool visible_ = false;
    bool dark_ = false;
    const ui::Palette* palette_ = nullptr;
    DockStyle dockStyle_{};
    float backdropLuminance_ = 0.25f;
    enum class AnimState
    {
        Hidden,
        Showing,
        Open,
        Hiding,
    };
    AnimState animState_ = AnimState::Hidden;
    Spring scaleSpring_{};
    float animScale_ = 1.0f;
    float animOffsetY_ = 0.0f;
    ULONGLONG animTick_ = 0;
    ULONGLONG hidingAt_ = 0;
    BYTE hideStartAlpha_ = 255;
    float hideStartScale_ = 1.0f;
    ULONGLONG hiddenAt_ = 0;
    ULONGLONG shownAt_ = 0;
    BYTE alpha_ = 0;
    bool caretOn_ = true;
    bool iconsPending_ = false;
    int iconBudget_ = 0;
    bool menuOpen_ = false;

    // Geometry (DIPs unless noted).
    float scale_ = 1.0f;
    float bodyW_ = 0.0f;
    float bodyH_ = 0.0f;
    D2D1_RECT_F body_{};           // in window DIPs
    D2D1_POINT_2F tip_{};          // in window DIPs
    POINT windowPos_{};            // physical
    SIZE windowSize_{};            // physical

    HDC surfaceDc_ = nullptr;
    HBITMAP surfaceBitmap_ = nullptr;
    HGDIOBJ surfaceOld_ = nullptr;
    SIZE surfaceSize_{};
    ComPtr<ID2D1DCRenderTarget> target_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    struct ScaledBitmap
    {
        IWICBitmapSource* source = nullptr;
        int pixels = 0;
        ComPtr<ID2D1Bitmap> bitmap;
    };
    std::vector<ScaledBitmap> bitmaps_;

    // Footer buttons (body coordinates).
    D2D1_RECT_F systemButton_{};
    D2D1_RECT_F settingsButton_{};
    D2D1_RECT_F powerButton_{};

    ComPtr<IDWriteTextFormat> fieldFormat_;
    ComPtr<IDWriteTextFormat> bigFieldFormat_;
    ComPtr<IDWriteTextFormat> searchHintFormat_;
    ComPtr<IDWriteTextFormat> searchDetailFormat_;
    ComPtr<IDWriteTextFormat> searchHeadingFormat_;
    ComPtr<IDWriteTextFormat> fileBadgeFormat_;
    ComPtr<IDWriteTextFormat> itemFormat_;
    ComPtr<IDWriteTextFormat> gridFormat_;
    ComPtr<IDWriteTextFormat> sectionFormat_;
    ComPtr<IDWriteTextFormat> smallFormat_;
    ComPtr<IDWriteTextFormat> glyphFormat_;
    ComPtr<IDWriteTextFormat> bigGlyphFormat_;
    ComPtr<IDWriteTextFormat> pinGlyphFormat_;
    ComPtr<IDWriteTextFormat> groupFormat_;
    ComPtr<IDWriteTextFormat> countFormat_;
};

} // namespace ld
