#include "Launcher.h"
#include "Pinyin.h"

#include "AppLauncher.h"
#include "Utils.h"

#include <thread>

#include <map>
#include <imm.h>
#include <shellapi.h>
#include <shlobj.h>

namespace ld
{

namespace
{

// Local copies so the build does not depend on which GUIDs a given MinGW
// libuuid happens to export.
const GUID kFolderIdAppsFolder =
    {0x1e87508d, 0x89c2, 0x42f0, {0x8a, 0x7e, 0x64, 0x5a, 0x0f, 0x50, 0xca, 0x58}};
const GUID kBhidEnumItems =
    {0x94f60519, 0x2850, 0x4924, {0xaa, 0x5a, 0xd1, 0x5e, 0x84, 0x86, 0x80, 0x39}};
const PROPERTYKEY kLinkTargetParsingPath =
    {{0xb9b4b3fc, 0x2b51, 0x4a42, {0xb5, 0xd8, 0x32, 0x41, 0x46, 0xaf, 0xcf, 0x25}}, 2};

constexpr wchar_t kLauncherClass[] = L"LightDock_Launcher";
constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT_PTR kCaretTimer = 2;
constexpr UINT_PTR kAppTimer = 3;
constexpr UINT_PTR kIconTimer = 4;
constexpr UINT_PTR kWebTimer = 5;
constexpr UINT kRefreshMessage = WM_APP + 1;

constexpr float kMargin = 24.0f;      // shadow room around the body
constexpr float kRadius = 14.0f;
constexpr float kTailLength = 10.0f;
constexpr float kTailHalf = 10.0f;
constexpr float kTipGap = 10.0f;
constexpr float kPad = 14.0f;

// Start layout
constexpr float kStartWidth = 560.0f;
constexpr float kStartHeight = 600.0f;
constexpr float kStartFieldH = 34.0f;
constexpr float kFooterH = 50.0f;
constexpr int kGridColumns = 5;
constexpr float kCellH = 106.0f;
constexpr float kGridTitleH = 28.0f;
constexpr float kGroupHeaderH = 40.0f;

// Search layout (+10% overall scale; font sizes stay unchanged)
constexpr float kSearchWidth = 704.0f;
constexpr float kSearchFieldH = 44.0f;
constexpr float kSearchBarH = kSearchFieldH + 20.0f;
constexpr float kSearchInset = 9.0f;
constexpr float kSearchAppH = 33.0f;
constexpr float kSearchHeadingH = 30.0f;
constexpr float kSearchMaxH = 475.0f;
constexpr float kRowH = 48.0f;
constexpr int kSearchRows = 8;

inline float SearchCornerRadius(const D2D1_RECT_F& body)
{
    const float h = body.bottom - body.top;
    // Fully rounded capsule (pill) when collapsed; generous pill-matched
    // corners when expanded with search results.
    return (std::min)(kSearchBarH * 0.5f, h * 0.5f);
}

void DrawDockStyleSearchGlyph(ID2D1RenderTarget* rt,
                              ID2D1SolidColorBrush* brush,
                              const D2D1_RECT_F& bounds,
                              float scale)
{
    if (!rt || !brush) return;
    const float bw = bounds.right - bounds.left;
    const float bh = bounds.bottom - bounds.top;
    const float s = (std::min)(bw, bh);
    if (s <= 2.0f) return;

    const float ox = bounds.left + (bw - s) * 0.5f;
    const float oy = bounds.top + (bh - s) * 0.5f;
    const float k = s / 256.0f;

    const float cx = ox + 112.0f * k;
    const float cy = oy + 110.0f * k;
    const float midR = 62.0f * k;   // average of outerR=74 and innerR=50
    const float ringW = 24.0f * k;
    const float innerR = 51.5f * k;

    // Subtle dark translucent lens interior (matching SystemDockGlyph::Search).
    brush->SetColor(D2D1::ColorF(62.0f / 255.0f, 66.0f / 255.0f, 74.0f / 255.0f, 0.22f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), innerR, innerR), brush);

    // Bold dark ring.
    brush->SetColor(D2D1::ColorF(0.24f, 0.26f, 0.30f, 0.92f));
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), midR, midR), brush, ringW);

    // Rounded diagonal handle.
    ComPtr<ID2D1StrokeStyle> roundCap;
    if (ui::Direct2D())
    {
        D2D1_STROKE_STYLE_PROPERTIES sp{};
        sp.startCap = D2D1_CAP_STYLE_ROUND;
        sp.endCap = D2D1_CAP_STYLE_ROUND;
        ui::Direct2D()->CreateStrokeStyle(sp, nullptr, 0, roundCap.AddressOf());
    }
    rt->DrawLine(
        D2D1::Point2F(ox + 158.0f * k, oy + 156.0f * k),
        D2D1::Point2F(ox + 212.0f * k, oy + 210.0f * k),
        brush, ringW, roundCap.Get());
    (void)scale;
}

std::wstring Lower(const std::wstring& text)
{
    if (text.empty())
    {
        return text;
    }
    std::wstring result(text.size(), L'\0');
    const int written = LCMapStringEx(
        LOCALE_NAME_USER_DEFAULT, LCMAP_LOWERCASE, text.c_str(),
        static_cast<int>(text.size()), result.data(),
        static_cast<int>(result.size()), nullptr, nullptr, 0);
    if (written <= 0)
    {
        return text;
    }
    result.resize(static_cast<size_t>(written));
    return result;
}

std::wstring FileNameOf(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

/// "{KNOWNFOLDERID}\rest" -> absolute path (AppsFolder parsing names of
/// desktop apps use this form).
std::wstring ExpandKnownFolderPath(const std::wstring& parsingName)
{
    if (parsingName.size() < 40 || parsingName[0] != L'{')
    {
        return {};
    }
    const size_t close = parsingName.find(L'}');
    if (close == std::wstring::npos || close + 1 >= parsingName.size()
        || parsingName[close + 1] != L'\\')
    {
        return {};
    }

    GUID id{};
    const std::wstring guid = parsingName.substr(0, close + 1);
    if (FAILED(CLSIDFromString(guid.c_str(), &id)))
    {
        return {};
    }

    PWSTR folder = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &folder)))
    {
        result = std::wstring(folder) + parsingName.substr(close + 1);
    }
    CoTaskMemFree(folder);
    return result;
}

bool IsExecutablePath(const std::wstring& path)
{
    const std::wstring lower = Lower(path);
    return lower.size() > 4
        && lower.compare(lower.size() - 4, 4, L".exe") == 0
        && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool IsWebAddress(const std::wstring& lower)
{
    return lower.rfind(L"http://", 0) == 0 || lower.rfind(L"https://", 0) == 0
        || lower.rfind(L"mailto:", 0) == 0 || lower.rfind(L"www.", 0) == 0;
}

bool HasDocumentExtension(const std::wstring& lower)
{
    static const wchar_t* const kDocuments[] =
    {
        L".pdf", L".txt", L".rtf", L".md", L".htm", L".html", L".mht",
        L".chm", L".hlp", L".doc", L".docx", L".xls", L".xlsx", L".ppt",
        L".pptx", L".xml", L".json", L".ini", L".log", L".cfg", L".nfo",
        L".url", L".website", L".lnk", L".ico", L".png", L".jpg",
    };
    const size_t dot = lower.find_last_of(L'.');
    const size_t slash = lower.find_last_of(L"\\/");
    if (dot == std::wstring::npos
        || (slash != std::wstring::npos && dot < slash))
    {
        return false;
    }
    const std::wstring extension = lower.substr(dot);
    for (const wchar_t* candidate : kDocuments)
    {
        if (extension == candidate)
        {
            return true;
        }
    }
    return false;
}

/// True for entries that start a program: packaged apps, executables and
/// app protocols (steam://...). False for manuals, readmes and web links
/// that installers also drop into the Start menu.
bool IsProgramEntry(const std::wstring& parsingName, const std::wstring& resolved)
{
    const std::wstring name = Lower(parsingName);
    const std::wstring target = Lower(resolved);

    // Folder shortcuts ("KeyShot Resources") open Explorer, not a program.
    if (!resolved.empty())
    {
        const DWORD attributes = GetFileAttributesW(resolved.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES
            && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            return false;
        }
    }

    if (IsWebAddress(name) || IsWebAddress(target))
    {
        return false;
    }

    // Internet shortcuts: keep app protocols, drop web pages.
    if (target.size() > 4 && target.compare(target.size() - 4, 4, L".url") == 0)
    {
        wchar_t buffer[2048] = {};
        GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", buffer,
                                 ARRAYSIZE(buffer), resolved.c_str());
        const std::wstring lowerUrl = Lower(buffer);
        return !lowerUrl.empty() && !IsWebAddress(lowerUrl)
            && lowerUrl.rfind(L"file:", 0) != 0;
    }

    if (HasDocumentExtension(target)
        || (target.empty() && HasDocumentExtension(name)))
    {
        return false;
    }
    return true;
}

// --- Start menu program folders ---------------------------------------------

// System.AppUserModel.BestShortcut is the Shell's absolute shortcut PIDL.
// The executable alone cannot distinguish entries such as Python tools or
// the developer prompts that all point at cmd.exe.
const PROPERTYKEY kBestShortcut =
    {{0x9f4c2855, 0x9f79, 0x4b39, {0xa8, 0xd0, 0xe1, 0xd4, 0x2d, 0xe1, 0xd5, 0xf3}}, 10};

std::wstring ProgramsRoot(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::wstring root;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &path)))
    {
        root = path;
        if (!root.ends_with(L'\\')) root += L'\\';
    }
    CoTaskMemFree(path);
    return root;
}

std::wstring FolderDisplayName(const std::wstring& path, const std::wstring& fallback)
{
    SHFILEINFOW info{};
    if (SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_DISPLAYNAME)
        && info.szDisplayName[0] && fallback != info.szDisplayName)
    {
        return info.szDisplayName;
    }

    // Some Windows program folders lose their read-only attribute. Explorer
    // then returns the English disk name despite the localized shell32 entry.
    const auto ini = path + L"\\desktop.ini";
    wchar_t resource[MAX_PATH]{};
    constexpr wchar_t shellResource[] = L"@%SystemRoot%\\system32\\shell32.dll,-";
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES
        && GetPrivateProfileStringW(L".ShellClassInfo", L"LocalizedResourceName",
                                    L"", resource, ARRAYSIZE(resource), ini.c_str())
        && _wcsnicmp(resource, shellResource, ARRAYSIZE(shellResource) - 1) == 0)
    {
        wchar_t display[MAX_PATH]{};
        if (SUCCEEDED(SHLoadIndirectString(resource, display, ARRAYSIZE(display), nullptr))
            && display[0])
        {
            return display;
        }
    }
    return fallback;
}

struct ProgramFolders
{
    const std::wstring roots[2] = {ProgramsRoot(FOLDERID_Programs),
                                   ProgramsRoot(FOLDERID_CommonPrograms)};
    std::map<std::wstring, std::wstring> names;

    std::wstring FromPath(const std::wstring& path)
    {
        for (const auto& root : roots)
        {
            if (root.empty() || _wcsnicmp(path.c_str(), root.c_str(), root.size()) != 0)
            {
                continue;
            }
            // Flatten nested shortcuts into the first folder under Programs.
            const size_t end = path.find(L'\\', root.size());
            if (end == std::wstring::npos) return {};

            const auto folder = path.substr(root.size(), end - root.size());
            auto [it, inserted] = names.try_emplace(Lower(folder), folder);
            if (inserted)
            {
                it->second = FolderDisplayName(path.substr(0, end), folder);
            }
            return it->second;
        }
        return {};
    }

    std::wstring ForApp(IShellItem2* item)
    {
        if (!item) return {};
        PROPVARIANT shortcut{};
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetProperty(kBestShortcut, &shortcut))
            && shortcut.vt == (VT_VECTOR | VT_UI1)
            && shortcut.caub.cElems >= sizeof(USHORT) && shortcut.caub.pElems)
        {
            SHGetNameFromIDList(reinterpret_cast<PCIDLIST_ABSOLUTE>(shortcut.caub.pElems),
                                SIGDN_FILESYSPATH, &path);
        }
        PropVariantClear(&shortcut);
        std::wstring folder = path ? FromPath(path) : std::wstring{};
        CoTaskMemFree(path);
        return folder;
    }
};

bool MenuNameLess(const std::wstring& a, const std::wstring& b)
{
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                           a.c_str(), -1, b.c_str(), -1, nullptr, nullptr, 0)
        == CSTR_LESS_THAN;
}

D2D1_RECT_F Inset(const D2D1_RECT_F& r, float dx, float dy)
{
    return D2D1::RectF(r.left + dx, r.top + dy, r.right - dx, r.bottom - dy);
}

std::wstring_view Extension(const FileSearch::Hit& file)
{
    const std::wstring_view path(file.path);
    const auto dot = path.find_last_of(L".\\");
    if (file.directory || dot == path.npos || path[dot] != L'.') return {};
    return path.substr(dot + 1);
}

FileKind KindOf(const FileSearch::Hit& file)
{
    return ClassifyFile(Extension(file), file.directory);
}

bool Contains(const D2D1_RECT_F& r, float x, float y)
{
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

D2D1_COLOR_F WithAlpha(D2D1_COLOR_F color, float alpha)
{
    color.a *= alpha;
    return color;
}

ComPtr<ID2D1PathGeometry> BubbleGeometry(const D2D1_RECT_F& body, float radius,
                                         DockEdge edge, D2D1_POINT_2F tip,
                                         float halfBase)
{
    ComPtr<ID2D1PathGeometry> geometry;
    ID2D1Factory* factory = ui::Direct2D();
    if (!factory || FAILED(factory->CreatePathGeometry(&geometry)))
    {
        return {};
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink)))
    {
        return {};
    }

    const float l = body.left, t = body.top, r = body.right, b = body.bottom;
    const float rad = (std::min)(radius, (std::min)(r - l, b - t) * 0.5f);
    auto along = [&](float value, float from, float to)
    {
        const float lo = from + rad + halfBase;
        const float hi = to - rad - halfBase;
        return lo <= hi ? ClampF(value, lo, hi) : (from + to) * 0.5f;
    };
    auto corner = [&](float x, float y)
    {
        sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, y),
                                      D2D1::SizeF(rad, rad), 0.0f,
                                      D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                      D2D1_ARC_SIZE_SMALL));
    };

    // The tail sits on the side facing the Dock.
    sink->BeginFigure(D2D1::Point2F(l + rad, t), D2D1_FIGURE_BEGIN_FILLED);
    if (edge == DockEdge::Top)
    {
        const float c = along(tip.x, l, r);
        sink->AddLine(D2D1::Point2F(c - halfBase, t));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(c + halfBase, t));
    }
    sink->AddLine(D2D1::Point2F(r - rad, t));
    corner(r, t + rad);
    if (edge == DockEdge::Right)
    {
        const float c = along(tip.y, t, b);
        sink->AddLine(D2D1::Point2F(r, c - halfBase));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(r, c + halfBase));
    }
    sink->AddLine(D2D1::Point2F(r, b - rad));
    corner(r - rad, b);
    if (edge == DockEdge::Bottom)
    {
        const float c = along(tip.x, l, r);
        sink->AddLine(D2D1::Point2F(c + halfBase, b));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(c - halfBase, b));
    }
    sink->AddLine(D2D1::Point2F(l + rad, b));
    corner(l, b - rad);
    if (edge == DockEdge::Left)
    {
        const float c = along(tip.y, t, b);
        sink->AddLine(D2D1::Point2F(l, c + halfBase));
        sink->AddLine(tip);
        sink->AddLine(D2D1::Point2F(l, c - halfBase));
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

void ShellOpen(const wchar_t* file, const wchar_t* parameters = nullptr,
               int show = SW_SHOWNORMAL)
{
    AllowSetForegroundWindow(ASFW_ANY);
    ShellExecuteW(nullptr, L"open", file, parameters, nullptr, show);
}

float SampleScreenLuminance(int x, int y, int width, int height)
{
    if (width <= 0 || height <= 0)
    {
        return 0.25f;
    }
    HDC screenDc = GetDC(nullptr);
    if (!screenDc)
    {
        return 0.25f;
    }
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc)
    {
        ReleaseDC(nullptr, screenDc);
        return 0.25f;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screenDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    float luminance = 0.25f;
    if (bmp && bits)
    {
        HGDIOBJ oldBmp = SelectObject(memDc, bmp);
        if (BitBlt(memDc, 0, 0, width, height, screenDc, x, y, SRCCOPY))
        {
            const auto* px = static_cast<const BYTE*>(bits);
            const int stepX = (std::max)(1, width / 64);
            const int stepY = (std::max)(1, height / 16);
            double sum = 0.0;
            int count = 0;
            for (int py = 0; py < height; py += stepY)
            {
                const BYTE* row = px + static_cast<size_t>(py) * static_cast<size_t>(width) * 4;
                for (int pxIdx = 0; pxIdx < width; pxIdx += stepX)
                {
                    const BYTE* c = row + static_cast<size_t>(pxIdx) * 4;
                    sum += (0.0722 * c[0] + 0.7152 * c[1] + 0.2126 * c[2]) / 255.0;
                    ++count;
                }
            }
            if (count > 0)
            {
                luminance = static_cast<float>(sum / count);
            }
        }
        SelectObject(memDc, oldBmp);
    }
    if (bmp)
    {
        DeleteObject(bmp);
    }
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ClampF(luminance, 0.0f, 1.0f);
}

} // namespace

// ---------------------------------------------------------------------------
// AppCatalog
// ---------------------------------------------------------------------------

void AppCatalog::Refresh(bool force)
{
    const ULONGLONG now = GetTickCount64();
    if (!force && !apps_.empty() && now - refreshedAt_ < 30000)
    {
        return;
    }

    ComPtr<IShellItem> folder;
    if (FAILED(SHGetKnownFolderItem(kFolderIdAppsFolder, KF_FLAG_DEFAULT,
                                    nullptr, IID_PPV_ARGS(&folder))))
    {
        return;
    }
    ComPtr<IEnumShellItems> items;
    if (FAILED(folder->BindToHandler(nullptr, kBhidEnumItems,
                                     IID_PPV_ARGS(&items))))
    {
        return;
    }

    ProgramFolders folders;
    std::vector<App> fresh;
    while (true)
    {
        ComPtr<IShellItem> item;
        ULONG fetched = 0;
        if (items->Next(1, &item, &fetched) != S_OK || fetched == 0)
        {
            break;
        }

        App app;
        PWSTR text = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &text)) && text)
        {
            app.name = text;
        }
        CoTaskMemFree(text);
        text = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &text)) && text)
        {
            app.parsingName = text;
        }
        CoTaskMemFree(text);

        if (app.name.empty() || app.parsingName.empty())
        {
            continue;
        }

        app.lowerName = Lower(app.name);

        // Uninstallers are listed in AppsFolder but are not apps anyone
        // wants to launch from a dock.
        if (app.lowerName.find(L"uninstall") != std::wstring::npos
            || app.name.find(L"卸载") != std::wstring::npos)
        {
            continue;
        }

        ComPtr<IShellItem2> item2;
        PWSTR target = nullptr;
        std::wstring resolved;
        if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&item2)))
            && SUCCEEDED(item2->GetString(kLinkTargetParsingPath, &target))
            && target)
        {
            resolved = target;
        }
        CoTaskMemFree(target);
        if (resolved.empty())
        {
            resolved = ExpandKnownFolderPath(app.parsingName);
        }

        // The Start menu folders also hold manuals, readmes and web links.
        // Only keep things that start a program.
        if (!IsProgramEntry(app.parsingName, resolved))
        {
            continue;
        }
        app.targetPath = IsExecutablePath(resolved) ? resolved : std::wstring();
        app.lowerTarget = Lower(FileNameOf(app.targetPath));
        app.item = item;

        app.folder = folders.ForApp(item2.Get());

        bool duplicate = false;
        for (const App& existing : fresh)
        {
            if (existing.parsingName == app.parsingName)
            {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
        {
            fresh.push_back(std::move(app));
        }
    }

    std::sort(fresh.begin(), fresh.end(), [](const App& a, const App& b)
    {
        return MenuNameLess(a.name, b.name);
    });

    Adopt(std::move(fresh));
}

IWICBitmapSource* AppCatalog::Icon(App& app)
{
    if (app.iconLoaded)
    {
        return app.icon.Get();
    }
    app.iconLoaded = true;

    if (!wic_)
    {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                         CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    }
    if (!app.item)
    {
        const auto path = L"shell:AppsFolder\\" + app.parsingName;
        SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&app.item));
    }
    ComPtr<IShellItemImageFactory> factory;
    if (!wic_ || !app.item
        || FAILED(app.item->QueryInterface(IID_PPV_ARGS(&factory))))
    {
        return nullptr;
    }

    // 128px source: big enough to downscale cleanly to every size the
    // panel draws in the grid and search results.
    HBITMAP bitmap = nullptr;
    if (FAILED(factory->GetImage(SIZE{128, 128},
                                 SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK,
                                 &bitmap))
        || !bitmap)
    {
        return nullptr;
    }

    DecodeIcon(app, bitmap);
    DeleteObject(bitmap);
    return app.icon.Get();
}

IWICBitmapSource* AppCatalog::DecodeIcon(App& app, HBITMAP bitmap)
{
    if (!wic_)
    {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                         CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    }
    if (!wic_ || !bitmap) return nullptr;
    app.iconLoaded = true;
    ComPtr<IWICBitmap> wicBitmap;
    if (SUCCEEDED(wic_->CreateBitmapFromHBITMAP(
            bitmap, nullptr, WICBitmapUsePremultipliedAlpha, &wicBitmap)))
    {
        wicBitmap->QueryInterface(IID_PPV_ARGS(&app.icon));
    }

    // Analyse the artwork once: where it is, whether it is already a
    // full-bleed tile (then it only gets rounded corners) or a free-form
    // glyph (then it sits on a rounded plate), and whether it is so light
    // that a white plate would swallow it.
    UINT width = 0, height = 0;
    if (app.icon && SUCCEEDED(app.icon->GetSize(&width, &height))
        && width > 0 && height > 0)
    {
        std::vector<BYTE> pixels(static_cast<size_t>(width) * height * 4);
        ComPtr<IWICFormatConverter> converter;
        if (SUCCEEDED(wic_->CreateFormatConverter(&converter))
            && SUCCEEDED(converter->Initialize(
                app.icon.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0,
                WICBitmapPaletteTypeCustom))
            && SUCCEEDED(converter->CopyPixels(
                nullptr, width * 4, static_cast<UINT>(pixels.size()),
                pixels.data())))
        {
            int left = static_cast<int>(width), top = static_cast<int>(height);
            int right = -1, bottom = -1;
            for (UINT y = 0; y < height; ++y)
            {
                for (UINT x = 0; x < width; ++x)
                {
                    if (pixels[(static_cast<size_t>(y) * width + x) * 4 + 3] > 24)
                    {
                        left = (std::min)(left, static_cast<int>(x));
                        top = (std::min)(top, static_cast<int>(y));
                        right = (std::max)(right, static_cast<int>(x));
                        bottom = (std::max)(bottom, static_cast<int>(y));
                    }
                }
            }

            if (right >= left && bottom >= top)
            {
                const int boxW = right - left + 1;
                const int boxH = bottom - top + 1;
                int opaque = 0;
                double luminance = 0.0;
                int counted = 0;
                for (int y = top; y <= bottom; ++y)
                {
                    for (int x = left; x <= right; ++x)
                    {
                        const BYTE* px = &pixels[(static_cast<size_t>(y) * width + x) * 4];
                        if (px[3] > 200)
                        {
                            ++opaque;
                        }
                        if (px[3] > 128)
                        {
                            const double a = px[3] / 255.0;
                            luminance += (0.0722 * px[0] + 0.7152 * px[1]
                                          + 0.2126 * px[2]) / 255.0 / a;
                            ++counted;
                        }
                    }
                }
                const double coverage = static_cast<double>(opaque)
                    / (static_cast<double>(boxW) * boxH);
                const double aspect = static_cast<double>(boxW) / boxH;
                app.tile = coverage > 0.90 && aspect > 0.9 && aspect < 1.1;
                app.lightGlyph = !app.tile && counted > 0
                    && luminance / counted > 0.82;

                app.crop = WICRect{left, top, boxW, boxH};

                // Store apps (ChatGPT, Claude, ...) come as a small logo on a
                // solid tile colour. Clipping that tile leaves the logo tiny:
                // instead keep the tile colour as the plate and zoom in on
                // the logo itself.
                const bool packaged =
                    AppLauncher::IsPackagedApplicationPath(app.targetPath)
                    || (app.targetPath.empty()
                        && app.parsingName.find(L'!') != std::wstring::npos);
                if (packaged && app.tile && boxW >= 7 && boxH >= 7)
                {
                    const int side = (std::min)(boxW, boxH);
                    auto at = [&](int x, int y)
                    {
                        return &pixels[(static_cast<size_t>(y) * width + x) * 4];
                    };
                    // Sample the middle of each edge, a few pixels inside, so
                    // rounded corners and antialiasing do not interfere.
                    double sum[3] = {};
                    std::vector<const BYTE*> samples;
                    const int inset = 3;
                    for (int k = boxW / 5; k < boxW * 4 / 5; ++k)
                    {
                        samples.push_back(at(left + k, top + inset));
                        samples.push_back(at(left + k, bottom - inset));
                    }
                    for (int k = boxH / 5; k < boxH * 4 / 5; ++k)
                    {
                        samples.push_back(at(left + inset, top + k));
                        samples.push_back(at(right - inset, top + k));
                    }
                    for (const BYTE* px : samples)
                    {
                        for (int c = 0; c < 3; ++c)
                        {
                            sum[c] += px[c];
                        }
                    }
                    const double count = samples.empty() ? 1.0 : samples.size();
                    const double mean[3] = {sum[0] / count, sum[1] / count,
                                            sum[2] / count};
                    size_t uniform = 0;
                    for (const BYTE* px : samples)
                    {
                        if (std::abs(px[0] - mean[0]) < 12
                            && std::abs(px[1] - mean[1]) < 12
                            && std::abs(px[2] - mean[2]) < 12)
                        {
                            ++uniform;
                        }
                    }

                    if (!samples.empty() && uniform >= samples.size() * 95 / 100)
                    {
                        int logoL = right, logoT = bottom, logoR = left, logoB = top;
                        for (int y = top; y <= bottom; ++y)
                        {
                            for (int x = left; x <= right; ++x)
                            {
                                const BYTE* px = at(x, y);
                                if (px[3] < 200)
                                {
                                    continue;
                                }
                                const double difference = std::abs(px[0] - mean[0])
                                    + std::abs(px[1] - mean[1])
                                    + std::abs(px[2] - mean[2]);
                                if (difference > 48.0)
                                {
                                    logoL = (std::min)(logoL, x);
                                    logoT = (std::min)(logoT, y);
                                    logoR = (std::max)(logoR, x);
                                    logoB = (std::max)(logoB, y);
                                }
                            }
                        }
                        const int logoSide = (std::max)(logoR - logoL + 1,
                                                        logoB - logoT + 1);
                        if (logoR >= logoL && logoB >= logoT
                            && logoSide < side * 8 / 10)
                        {
                            const int padded = (std::min)(
                                side, logoSide + (std::max)(2, logoSide / 12));
                            int x = (logoL + logoR + 1) / 2 - padded / 2;
                            int y = (logoT + logoB + 1) / 2 - padded / 2;
                            x = std::clamp(x, left, right + 1 - padded);
                            y = std::clamp(y, top, bottom + 1 - padded);
                            app.crop = WICRect{x, y, padded, padded};
                            app.tile = false;
                            app.coloredPlate = true;
                            app.plateColor = D2D1::ColorF(
                                static_cast<float>(mean[2] / 255.0),
                                static_cast<float>(mean[1] / 255.0),
                                static_cast<float>(mean[0] / 255.0));
                        }
                    }
                }
            }
        }
    }
    if (app.crop.Width <= 0)
    {
        app.crop = WICRect{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    }
    return app.icon.Get();
}

bool AppCatalog::Launch(const App& app, bool elevated)
{
    AllowSetForegroundWindow(ASFW_ANY);

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.nShow = SW_SHOWNORMAL;
    std::wstring file;
    if (elevated && !app.targetPath.empty())
    {
        info.lpVerb = L"runas";
        file = app.targetPath;
    }
    else
    {
        file = L"shell:AppsFolder\\" + app.parsingName;
    }
    info.lpFile = file.c_str();
    return ShellExecuteExW(&info) != FALSE;
}

// ---------------------------------------------------------------------------
// Launcher
// ---------------------------------------------------------------------------

Launcher::~Launcher()
{
    Shutdown();
}

void Launcher::Initialize(HWND owner, Host* host, const SearchOptions& options)
{
    owner_ = owner;
    host_ = host;
    options_ = options;
    search_.Start(options_.excluded);
    SHSTOCKICONINFO stock{};
    stock.cbSize = sizeof(stock);
    if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICON | SHGSI_LARGEICON, &stock)))
    {
        ComPtr<IWICBitmap> bitmap;
        if (auto wic = catalog_.Wic(); wic &&
            SUCCEEDED(wic->CreateBitmapFromHICON(stock.hIcon, &bitmap)))
            bitmap->QueryInterface(IID_PPV_ARGS(&folderIcon_.icon));
        DestroyIcon(stock.hIcon);
    }
    WarmApplications();
    PrepareWindow();
}

void Launcher::ConfigureSearch(const SearchOptions& options)
{
    if (visible_ && mode_ == Mode::Search) Hide();
    if (options_.excluded != options.excluded)
    {
        search_.Stop();
        search_.Start(options.excluded);
    }
    options_ = options;
}

void Launcher::Shutdown()
{
    backdrop_.Reset();
    search_.Stop();
    if (hwnd_)
    {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    visible_ = false;
    animState_ = AnimState::Hidden;
    animScale_ = 1.0f;
    animOffsetY_ = 0.0f;
    alpha_ = 0;
    brush_.Reset();
    target_.Reset();
    bitmaps_.clear();
    if (surfaceDc_)
    {
        SelectObject(surfaceDc_, surfaceOld_);
        DeleteDC(surfaceDc_);
        surfaceDc_ = nullptr;
    }
    if (surfaceBitmap_)
    {
        DeleteObject(surfaceBitmap_);
        surfaceBitmap_ = nullptr;
    }
}

const wchar_t* Launcher::T(const wchar_t* chinese) const
{
    return host_ ? host_->LauncherText(chinese) : chinese;
}

bool Launcher::GridMode() const
{
    return mode_ == Mode::Start && query_.empty();
}

void Launcher::PrepareWindow()
{
    if (!owner_)
    {
        return;
    }

    static bool registered = false;
    if (!registered)
    {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = &Launcher::WindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.lpszClassName = kLauncherClass;
        RegisterClassExW(&windowClass);
        registered = true;
    }

    if (!fieldFormat_)
    {
        fieldFormat_ = ui::CreateTextFormat(14.0f, DWRITE_FONT_WEIGHT_NORMAL);
        bigFieldFormat_ = ui::CreateTextFormat(22.0f, DWRITE_FONT_WEIGHT_NORMAL);
        searchHintFormat_ = ui::CreateTextFormat(14.0f, DWRITE_FONT_WEIGHT_NORMAL);
        searchDetailFormat_ = ui::CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_NORMAL);
        searchHeadingFormat_ = ui::CreateTextFormat(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        fileBadgeFormat_ = ui::CreateTextFormat(7.0f, DWRITE_FONT_WEIGHT_BOLD);
        if (fileBadgeFormat_) fileBadgeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        itemFormat_ = ui::CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_NORMAL);
        // Grid labels wrap onto a second line before trimming, like the
        // Windows Start menu, instead of cutting every long name short.
        gridFormat_ = ui::CreateTextFormat(12.0f, DWRITE_FONT_WEIGHT_NORMAL,
                                           true);
        if (gridFormat_ && ui::DirectWrite())
        {
            DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                                     0, 0};
            ComPtr<IDWriteInlineObject> ellipsis;
            ui::DirectWrite()->CreateEllipsisTrimmingSign(gridFormat_.Get(),
                                                          &ellipsis);
            gridFormat_->SetTrimming(&trimming, ellipsis.Get());
        }
        sectionFormat_ = ui::CreateTextFormat(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        smallFormat_ = ui::CreateTextFormat(12.5f, DWRITE_FONT_WEIGHT_NORMAL);
        glyphFormat_ = ui::CreateTextFormat(14.0f, DWRITE_FONT_WEIGHT_NORMAL,
                                            false, ui::IconFont());
        bigGlyphFormat_ = ui::CreateTextFormat(19.0f, DWRITE_FONT_WEIGHT_NORMAL,
                                               false, ui::IconFont());
        pinGlyphFormat_ = ui::CreateTextFormat(10.0f, DWRITE_FONT_WEIGHT_NORMAL,
                                               false, ui::IconFont());
        groupFormat_ = ui::CreateTextFormat(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        countFormat_ = ui::CreateTextFormat(12.5f, DWRITE_FONT_WEIGHT_NORMAL);
        if (countFormat_) countFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (gridFormat_)
        {
            gridFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        for (IDWriteTextFormat* format : {glyphFormat_.Get(),
                                          bigGlyphFormat_.Get(),
                                          pinGlyphFormat_.Get()})
        {
            if (format)
            {
                format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }
    }

    if (!hwnd_)
    {
        hwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kLauncherClass,
            L"LightDock Launcher", WS_POPUP, 0, 0, 1, 1, owner_, nullptr,
            GetModuleHandleW(nullptr), this);
        if (!hwnd_)
        {
            return;
        }
    }

}

void Launcher::RefreshTheme()
{
    if (mode_ == Mode::Search)
    {
        // Always translucent white frosted capsule with dark text; independent
        // of dock colour and screen background luminance.
        dark_ = false;
        palette_ = &ui::GetPalette(false);
    }
    else
    {
        dark_ = ui::SystemUsesDarkTheme();
        palette_ = &ui::GetPalette(dark_);
    }
}

void Launcher::FinishHide()
{
    animState_ = AnimState::Hidden;
    animScale_ = 1.0f;
    animOffsetY_ = 0.0f;
    alpha_ = 0;
    if (hwnd_)
    {
        KillTimer(hwnd_, kFrameTimer);
        backdrop_.Update(hwnd_, false, false, {}, 0);
        ShowWindow(hwnd_, SW_HIDE);
    }
    webRows_.clear();
    labels_.clear();
    files_.clear();
    query_.clear();

    // Release the off-screen DIB surface, D2D render target and cached GPU
    // bitmaps while hidden so idle memory stays low. EnsureSurface() recreates
    // them lazily on the next Show().
    bitmaps_.clear();
    brush_.Reset();
    target_.Reset();
    if (surfaceDc_)
    {
        SelectObject(surfaceDc_, surfaceOld_);
        DeleteDC(surfaceDc_);
        surfaceDc_ = nullptr;
        surfaceOld_ = nullptr;
    }
    if (surfaceBitmap_)
    {
        DeleteObject(surfaceBitmap_);
        surfaceBitmap_ = nullptr;
    }
    surfaceSize_ = {};
    SetProcessWorkingSetSize(GetCurrentProcess(),
                             static_cast<SIZE_T>(-1),
                             static_cast<SIZE_T>(-1));
}

void Launcher::SyncBackdrop()
{
    if (!hwnd_ || mode_ != Mode::Search)
    {
        return;
    }
    const bool showGlass =
        (animState_ == AnimState::Open && visible_)
        || (animState_ == AnimState::Showing && alpha_ >= 36)
        || (animState_ == AnimState::Hiding && alpha_ >= 110);
    if (!showGlass)
    {
        backdrop_.Update(hwnd_, true, false, {}, 0);
        return;
    }
    const float cx = (body_.left + body_.right) * 0.5f;
    const float cy = (body_.top + body_.bottom) * 0.5f;
    const float halfW = (body_.right - body_.left) * 0.5f * animScale_;
    const float halfH = (body_.bottom - body_.top) * 0.5f * animScale_;
    const float radiusPx = SearchCornerRadius(body_) * animScale_ * scale_;
    // Inset slightly inside the anti-aliased D2D pill outline so the binary
    // GDI HRGN behind the acrylic layer never causes jagged corner edges.
    const float insetPx = 1.5f;
    const D2D1_RECT_F glassRect = D2D1::RectF(
        (cx - halfW) * scale_ + insetPx,
        (cy - halfH + animOffsetY_) * scale_ + insetPx,
        (cx + halfW) * scale_ - insetPx,
        (cy + halfH + animOffsetY_) * scale_ - insetPx);
    backdrop_.Update(hwnd_, true, true, glassRect, (std::max)(0.0f, radiusPx - insetPx));
}

void Launcher::Show(Mode mode, const RECT& icon, DockEdge edge)
{
    PrepareWindow();
    if (!hwnd_) return;
    if (animState_ == AnimState::Hiding)
    {
        FinishHide();
    }
    mode_ = mode;
    edge_ = edge;
    icon_ = icon;
    RefreshTheme();

    if (applications_.valid() && applications_.wait_for(std::chrono::seconds(0))
        == std::future_status::ready)
    {
        if (catalog_.Stale()) catalog_.Adopt(applications_.get());
        else applications_.get();
    }
    if (mode_ == Mode::Search) bodyH_ = 0.0f;
    WarmApplications();
    if (applications_.valid())
    {
        SetTimer(hwnd_, kAppTimer, 20, nullptr);
    }
    pins_ = host_ ? host_->LauncherPins() : std::vector<std::wstring>{};
    hidden_ = host_ ? host_->LauncherHidden() : std::vector<std::wstring>{};
    dragging_ = false;
    dragApp_ = -1;
    dragSlot_ = -1;
    query_.clear();
    UpdateResults();

    alpha_ = 0;
    shownAt_ = GetTickCount64();
    animTick_ = shownAt_;
    animState_ = AnimState::Showing;
    if (mode_ == Mode::Search)
    {
        scaleSpring_.value = 0.86f;
        scaleSpring_.target = 1.0f;
        scaleSpring_.velocity = 1.8f;
        animScale_ = scaleSpring_.value;
        animOffsetY_ = (1.0f - animScale_) * 56.0f;
    }
    else
    {
        scaleSpring_.value = 0.91f;
        scaleSpring_.target = 1.0f;
        scaleSpring_.velocity = 1.1f;
        animScale_ = scaleSpring_.value;
        animOffsetY_ = (1.0f - animScale_) * 38.0f;
    }
    visible_ = true;
    caretOn_ = true;
    Place();
    if (mode_ == Mode::Search)
    {
        if (IsWindowVisible(hwnd_))
        {
            backdrop_.Update(hwnd_, false, false, {}, 0);
            ShowWindow(hwnd_, SW_HIDE);
        }
        RefreshTheme();
    }
    Render();

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    SetTimer(hwnd_, kFrameTimer, mode_ == Mode::Search ? 10 : 15, nullptr);
    SetTimer(hwnd_, kCaretTimer, 530, nullptr);

    if (host_)
    {
        host_->OnLauncherVisibilityChanged(true);
    }
}

void Launcher::Hide()
{
    if (!visible_ || !hwnd_)
    {
        return;
    }
    visible_ = false;
    CancelComposition();
    hiddenAt_ = GetTickCount64();
    KillTimer(hwnd_, kCaretTimer);
    KillTimer(hwnd_, kAppTimer);
    KillTimer(hwnd_, kIconTimer);
    KillTimer(hwnd_, kWebTimer);
    ++webGeneration_;
    search_.Request(nullptr, {});
    hover_ = Hit{};
    pressed_ = Hit{};
    if (host_)
    {
        host_->OnLauncherVisibilityChanged(false);
    }
    if (mode_ == Mode::Search && alpha_ > 0)
    {
        animState_ = AnimState::Hiding;
        hidingAt_ = hiddenAt_;
        animTick_ = hiddenAt_;
        hideStartAlpha_ = alpha_;
        hideStartScale_ = animScale_;
        SetTimer(hwnd_, kFrameTimer, 10, nullptr);
        return;
    }
    FinishHide();
}

// --- results -------------------------------------------------------------------

// Search opens from a warm list of plain metadata. Shell interfaces stay
// in their original apartment. The Start grid acquires artwork on demand.
void Launcher::WarmApplications()
{
    if (applications_.valid() || !catalog_.Stale()) return;
    std::packaged_task<std::vector<AppCatalog::App>()> job([] {
        std::vector<AppCatalog::App> apps;
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        {
            {
                AppCatalog catalog;
                catalog.Refresh(true);
                apps = std::move(catalog.Apps());
                for (auto& app : apps) app.item.Reset();
            }
            CoUninitialize();
        }
        return apps;
    });
    applications_ = job.get_future();
    std::thread(std::move(job)).detach();
}

void AppCatalog::Adopt(std::vector<App> apps)
{
    if (apps.empty()) return;
    for (auto& app : apps)
    {
        auto previous = std::find_if(apps_.begin(), apps_.end(), [&](const App& old) {
            return old.parsingName == app.parsingName && old.iconLoaded;
        });
        if (previous != apps_.end())
        {
            app.icon = previous->icon;
            app.iconLoaded = true;
            app.tile = previous->tile;
            app.lightGlyph = previous->lightGlyph;
            app.coloredPlate = previous->coloredPlate;
            app.plateColor = previous->plateColor;
            app.crop = previous->crop;
        }
    }
    apps_ = std::move(apps);
    refreshedAt_ = GetTickCount64();
}

// Delay Shell icon extraction until typing pauses. Pass only the resulting
// owned GDI bitmaps back to the UI, never a worker's Shell interfaces.
void Launcher::LoadSearchIcons()
{
    if (artwork_.valid() && artwork_.wait_for(std::chrono::seconds(0))
        != std::future_status::ready) return;
    KillTimer(hwnd_, kIconTimer);
    if (mode_ != Mode::Search || !visible_) return;
    auto& apps = catalog_.Apps();
    if (artwork_.valid())
    {
        for (auto& [name, bitmap] : artwork_.get())
        {
            auto it = std::find_if(apps.begin(), apps.end(), [&](const auto& app) {
                return app.parsingName == name;
            });
            if (it == apps.end() || it->iconLoaded) continue;
            it->iconLoaded = true;
            catalog_.DecodeIcon(*it, bitmap.get());
        }
        Render();
    }

    std::vector<std::wstring> names;
    for (int i : results_)
    {
        if (!apps[i].iconLoaded) names.push_back(apps[i].parsingName);
    }
    if (names.empty()) return;
    std::packaged_task<std::vector<Artwork>()> job([names = std::move(names)] {
        std::vector<Artwork> result;
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        {
            for (const auto& name : names)
            {
                const auto parsing = L"shell:AppsFolder\\" + name;
                ComPtr<IShellItemImageFactory> factory;
                HBITMAP bitmap = nullptr;
                if (SUCCEEDED(SHCreateItemFromParsingName(
                        parsing.c_str(), nullptr, IID_PPV_ARGS(&factory))))
                {
                    factory->GetImage(SIZE{128, 128}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK,
                                      &bitmap);
                }
                result.emplace_back(name, Artwork::second_type(bitmap, DeleteObject));
            }
            CoUninitialize();
        }
        return result;
    });
    artwork_ = job.get_future();
    std::thread(std::move(job)).detach();
    SetTimer(hwnd_, kIconTimer, 30, nullptr);
}

void Launcher::PollWeb()
{
    if (mode_ != Mode::Search || !visible_ || webRows_.empty() || !options_.suggestions)
    {
        KillTimer(hwnd_, kWebTimer);
        return;
    }
    if (ime_.active || menuOpen_ || pressed_.target != Target::None || GetTickCount64() < webDue_) return;
    if (suggestions_.valid())
    {
        if (suggestions_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            SetTimer(hwnd_, kWebTimer, 45, nullptr);
            return;
        }
        auto labels = suggestions_.get();
        if (fetching_ == webGeneration_)
        {
            KillTimer(hwnd_, kWebTimer);
            if (labels.empty()) return;
            const int file = FileAt(selected_);
            webRows_.insert(webRows_.end(), labels.begin(), labels.end());
            if (file >= 0) selected_ = FileRow(file);
            Place();
            if (scroll_ > 0) Scroll(kSearchAppH * labels.size());
            else if (file >= 0) EnsureSelectionVisible();
            Render();
            return;
        }
    }
    // Keep at most one network operation in flight. The job owns only
    // copies of its arguments, so closing the panel never waits for I/O.
    fetching_ = webGeneration_;
    std::packaged_task<std::vector<std::wstring>()> job(
        [engine = options_.engine, text = query_] { return web::Suggest(engine, text); });
    suggestions_ = job.get_future();
    std::thread(std::move(job)).detach();
    SetTimer(hwnd_, kWebTimer, 45, nullptr);
}

void Launcher::ApplyFiles()
{
    if (!visible_ || mode_ != Mode::Search || menuOpen_ || pressed_.target != Target::None)
        return;
    std::vector<FileSearch::Hit> next;
    bool partial = false;
    if (!search_.Take(next, partial)) return;
    // Keep the best match first. Each following section starts at the
    // highest-ranked remaining hit, with relevance order inside the group.
    for (auto first = next.begin(); first != next.end();)
    {
        const auto kind = KindOf(*first);
        first = std::stable_partition(first + 1, next.end(),
            [kind](const auto& hit) { return KindOf(hit) == kind; });
    }
    if (!searching_ && indexing_ == partial && next.size() == files_.size()
        && std::equal(next.begin(), next.end(), files_.begin(), [](auto& a, auto& b) {
            return a.directory == b.directory && a.path == b.path;
        })) return;

    const int file = FileAt(selected_);
    const int suggestion = WebAt(selected_) ? selected_ - WebStart() : -1;
    int matched = -1;
    if (file >= 0)
    {
        const auto it = std::find_if(next.begin(), next.end(),
            [&](auto& hit) { return files_[file].path == hit.path; });
        if (it != next.end()) matched = static_cast<int>(it - next.begin());
    }
    searching_ = false;
    indexing_ = partial;
    files_ = std::move(next);
    if (file >= 0) selected_ = matched < 0 ? 0 : FileRow(matched);
    else if (suggestion > 0) selected_ = WebStart() + suggestion;
    PrepareFileLabels();
    Place();
    Scroll(0.0f);
    Render();
}

void Launcher::UpdateResults()
{
    results_.clear();
    files_.clear();
    labels_.clear();
    KillTimer(hwnd_, kWebTimer);
    ++webGeneration_;
    webRows_.clear();
    searching_ = false;
    indexing_ = false;
    search_.Request(nullptr, {});
    // Search results preselect the best match; the grid starts unselected
    // until the keyboard or pointer picks an app.
    selected_ = GridMode() ? -1 : 0;
    scroll_ = 0.0f;

    std::vector<AppCatalog::App>& apps = catalog_.Apps();
    if (query_.empty())
    {
        if (mode_ == Mode::Start)
        {
            BuildGrid();
        }
        return;
    }

    std::wstring q = Lower(query_);
    while (!q.empty() && q.back() == L' ')
    {
        q.pop_back();
    }
    if (q.empty())
    {
        return;
    }

    if (mode_ == Mode::Search)
    {
        if (options_.web && web::CanSuggest(query_))
        {
            webRows_.push_back(query_);
            if (options_.suggestions)
            {
                webDue_ = GetTickCount64() + 260;
                SetTimer(hwnd_, kWebTimer, 260, nullptr);
            }
        }
        searching_ = std::any_of(options_.types.begin(), options_.types.end(), [](bool b) { return b; });
        if (searching_) search_.Request(hwnd_, q, options_.types);
        if (!options_.apps) return;
    }

    auto isSeparator = [](wchar_t c)
    {
        return c == L' ' || c == L'-' || c == L'_' || c == L'.' || c == L'('
            || c == L'（';
    };

    // Accept skipped letters only within a single word, starting at its
    // first letter. Keep these matches below direct names and initials.
    const bool allowGaps = q.size() >= 2 && std::all_of(q.begin(), q.end(),
        [](wchar_t c) { return c >= L'a' && c <= L'z'; });
    auto matchesWord = [&](std::wstring_view name)
    {
        size_t matched = 0;
        bool start = true;
        for (wchar_t c : name)
        {
            if (isSeparator(c))
            {
                matched = 0;
                start = true;
                continue;
            }
            if ((start || matched > 0) && c == q[matched])
            {
                ++matched;
                if (matched == q.size()) return true;
            }
            start = false;
        }
        return false;
    };

    std::vector<std::pair<int, int>> scored;   // score, index
    for (size_t i = 0; i < apps.size(); ++i)
    {
        const AppCatalog::App& app = apps[i];
        const std::wstring& name = app.lowerName;
        int score = -1;

        const size_t at = name.find(q);
        if (name == q)
        {
            score = 0;
        }
        else if (at == 0)
        {
            score = 1;
        }
        else if (at != std::wstring::npos && isSeparator(name[at - 1]))
        {
            score = 2;
        }
        else
        {
            // Initials: "vsc" -> "Visual Studio Code".
            std::wstring initials;
            bool start = true;
            for (wchar_t c : name)
            {
                if (isSeparator(c))
                {
                    start = true;
                    continue;
                }
                if (start)
                {
                    initials.push_back(c);
                    start = false;
                }
            }
            if (q.size() >= 2 && initials.rfind(q, 0) == 0)
            {
                score = 3;
            }
            else if (at != std::wstring::npos)
            {
                score = 4;
            }
            else if (!app.lowerTarget.empty()
                     && app.lowerTarget.find(q) != std::wstring::npos)
            {
                score = 5;
            }
            else if (allowGaps && matchesWord(name))
            {
                score = 6;
            }
            else if (const int pyRank = pinyin::MatchRank(name, q); pyRank >= 0)
            {
                static constexpr int kPyScore[] = {2, 2, 3, 4, 6};
                score = kPyScore[pyRank];
            }
        }

        if (score >= 0)
        {
            scored.emplace_back(score, static_cast<int>(i));
        }
    }

    std::stable_sort(scored.begin(), scored.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& entry : scored)
    {
        results_.push_back(entry.second);
        if (mode_ == Mode::Search && results_.size() == 5) break;
    }
    if (mode_ == Mode::Search && !results_.empty())
        SetTimer(hwnd_, kIconTimer, 80, nullptr);
}

// --- layout --------------------------------------------------------------------

void Launcher::ComputeLayout()
{
    if (mode_ == Mode::Start)
    {
        bodyW_ = kStartWidth;
        bodyH_ = kStartHeight;
        return;
    }

    bodyW_ = kSearchWidth;
    searchRows_.clear();
    float y = 0.0f;
    for (size_t i = 0; i < results_.size(); ++i)
    {
        searchRows_.push_back({y, y + kSearchAppH, nullptr});
        y += kSearchAppH;
    }
    const size_t featured = FeaturedFile() ? 1 : 0;
    if (featured)
    {
        searchRows_.push_back({y, y + kRowH, nullptr});
        y += kRowH;
    }
    for (size_t i = 0; i < webRows_.size(); ++i)
    {
        if (!i) y += kSearchHeadingH;
        searchRows_.push_back({y, y + kSearchAppH, i == 0 ? L"网页搜索" : nullptr});
        y += kSearchAppH;
    }
    for (size_t i = featured; i < files_.size(); ++i)
    {
        const auto kind = KindOf(files_[i]);
        const bool first = i == featured || KindOf(files_[i - 1]) != kind;
        if (first) y += kSearchHeadingH;
        searchRows_.push_back({y, y + kRowH, first ? GroupTitle(kind) : nullptr});
        y += kRowH;
    }
    if (query_.empty()) bodyH_ = kSearchBarH;
    else if (!searching_ || bodyH_ <= kSearchBarH)
        bodyH_ = kSearchBarH + 2 * kSearchInset + ContentHeight();
}

void Launcher::Place()
{
    HMONITOR monitor = MonitorFromRect(&icon_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(monitor, &info);
    const bool search = mode_ == Mode::Search;
    const RECT bounds = search ? info.rcWork : info.rcMonitor;

    const float newScale = static_cast<float>(ui::MonitorDpi(monitor)) / 96.0f;
    if (std::abs(newScale - scale_) > 0.001f)
    {
        scale_ = newScale;
        target_.Reset();
        brush_.Reset();
        bitmaps_.clear();
    }
    const float s = scale_;

    ComputeLayout();

    const float edgeRoom = 8.0f * s;
    float left = 0.0f, top = 0.0f;
    if (search)
    {
        // Anchor the input itself so changing result counts never move the caret.
        top = (bounds.top + bounds.bottom - kSearchBarH * s) * 0.5f;
        const float bottom = edge_ == DockEdge::Bottom
            ? static_cast<float>((std::min)(bounds.bottom, icon_.top)) : bounds.bottom;
        const float room = (std::min)(kSearchMaxH, (bottom - top - edgeRoom) / s);
        if (bodyH_ > room && !searchRows_.empty())
        {
            // End on a complete row, leaving no orphan group heading.
            bodyH_ = kSearchBarH + searchRows_.front().bottom + 2 * kSearchInset;
            for (const auto& row : searchRows_)
            {
                const float height = kSearchBarH + row.bottom + 2 * kSearchInset;
                if (height > room) break;
                bodyH_ = height;
            }
        }
    }
    else
    {
        float available = bounds.bottom - bounds.top - 2.0f * edgeRoom;
        if (edge_ == DockEdge::Top || edge_ == DockEdge::Bottom)
            available -= icon_.bottom - icon_.top + (kTipGap + kTailLength) * s;
        bodyH_ = (std::min)(bodyH_, (std::max)(160.0f, available / s));
    }
    const float availableW = static_cast<float>(bounds.right - bounds.left)
        - 2.0f * edgeRoom;
    bodyW_ = (std::min)(bodyW_, (std::max)(240.0f, availableW / s));

    const float bw = bodyW_ * s;
    const float bh = bodyH_ * s;
    const float cx = (icon_.left + icon_.right) * 0.5f;
    const float cy = (icon_.top + icon_.bottom) * 0.5f;
    const float gap = kTipGap * s;
    const float tail = kTailLength * s;

    D2D1_POINT_2F tip{};
    if (search)
    {
        left = (bounds.left + bounds.right - bw) * 0.5f;
    }
    else switch (edge_)
    {
    case DockEdge::Top:
        tip = D2D1::Point2F(cx, icon_.bottom + gap);
        top = tip.y + tail;
        left = cx - bw * 0.5f;
        break;
    case DockEdge::Left:
        tip = D2D1::Point2F(icon_.right + gap, cy);
        left = tip.x + tail;
        top = cy - bh * 0.5f;
        break;
    case DockEdge::Right:
        tip = D2D1::Point2F(icon_.left - gap, cy);
        left = tip.x - tail - bw;
        top = cy - bh * 0.5f;
        break;
    case DockEdge::Bottom:
    default:
        tip = D2D1::Point2F(cx, icon_.top - gap);
        top = tip.y - tail - bh;
        left = cx - bw * 0.5f;
        break;
    }

    left = ClampF(left, bounds.left + edgeRoom,
                  (std::max)(bounds.left + edgeRoom, bounds.right - edgeRoom - bw));
    top = ClampF(top, bounds.top + edgeRoom,
                 (std::max)(bounds.top + edgeRoom, bounds.bottom - edgeRoom - bh));

    const int margin = static_cast<int>(std::ceil(kMargin * s));
    windowPos_.x = static_cast<LONG>(std::lround(left)) - margin;
    windowPos_.y = static_cast<LONG>(std::lround(top)) - margin;
    windowSize_.cx = static_cast<LONG>(std::ceil(bw)) + 2 * margin;
    windowSize_.cy = static_cast<LONG>(std::ceil(bh)) + 2 * margin;

    const float m = margin / s;
    body_ = D2D1::RectF(m, m, m + bodyW_, m + bodyH_);
    if (GridMode())
    {
        BuildGrid();    // the width may have been clamped above
    }
    LayoutFooter();
    tip_ = D2D1::Point2F((tip.x - windowPos_.x) / s, (tip.y - windowPos_.y) / s);
}

D2D1_RECT_F Launcher::ContentRect() const
{
    if (mode_ == Mode::Start)
    {
        return D2D1::RectF(0.0f, kPad + kStartFieldH + 10.0f, bodyW_,
                           bodyH_ - kFooterH);
    }
    return D2D1::RectF(0.0f, kSearchBarH + kSearchInset, bodyW_, bodyH_ - kSearchInset);
}

D2D1_RECT_F Launcher::ItemRect(int index) const
{
    if (GridMode())
    {
        return index >= 0 && index < static_cast<int>(cells_.size())
            ? cells_[static_cast<size_t>(index)].rect : D2D1::RectF(0, 0, 0, 0);
    }
    if (mode_ == Mode::Search)
    {
        const auto& row = searchRows_[index];
        return D2D1::RectF(10.0f, row.top, bodyW_ - 10.0f, row.bottom);
    }
    const float y = 8.0f + index * kRowH;
    return D2D1::RectF(10.0f, y, bodyW_ - 10.0f, y + kRowH);
}

float Launcher::ContentHeight() const
{
    if (GridMode())
    {
        return gridHeight_;
    }
    if (mode_ == Mode::Search)
        return searchRows_.empty() ? kRowH : searchRows_.back().bottom;
    return 8.0f + VisibleCount() * kRowH + 8.0f;
}

int Launcher::VisibleCount() const
{
    return static_cast<int>(GridMode() ? cells_.size() : FileOffset() + files_.size());
}

int Launcher::FileAt(int index) const
{
    if (mode_ != Mode::Search || index < 0 || index >= VisibleCount() || WebAt(index)) return -1;
    if (index == 0 && FeaturedFile()) return 0;
    return index < FileOffset() ? -1 : index - FileOffset();
}

int Launcher::AppAt(int index) const
{
    if (index < 0 || index >= VisibleCount())
    {
        return -1;
    }
    if (GridMode()) return cells_[index].app;
    return index < static_cast<int>(results_.size()) ? results_[index] : -1;
}

// --- pinned row + program folders ------------------------------------------------

std::vector<int> Launcher::PinnedApps() const
{
    const std::vector<AppCatalog::App>& apps =
        const_cast<AppCatalog&>(catalog_).Apps();
    std::vector<int> result;
    for (const std::wstring& pin : pins_)
    {
        for (size_t i = 0; i < apps.size(); ++i)
        {
            if (apps[i].parsingName == pin)
            {
                result.push_back(static_cast<int>(i));
                break;
            }
        }
    }
    return result;
}

bool Launcher::IsPinned(int app) const
{
    const std::vector<AppCatalog::App>& apps =
        const_cast<AppCatalog&>(catalog_).Apps();
    if (app < 0 || app >= static_cast<int>(apps.size()))
    {
        return false;
    }
    const std::wstring& name = apps[static_cast<size_t>(app)].parsingName;
    return std::find(pins_.begin(), pins_.end(), name) != pins_.end();
}

void Launcher::TogglePin(int app)
{
    std::vector<AppCatalog::App>& apps = catalog_.Apps();
    if (app < 0 || app >= static_cast<int>(apps.size()))
    {
        return;
    }
    const std::wstring& name = apps[static_cast<size_t>(app)].parsingName;
    const auto found = std::find(pins_.begin(), pins_.end(), name);
    if (found != pins_.end())
    {
        pins_.erase(found);
    }
    else
    {
        pins_.push_back(name);
        // Pinning an app brings it back from "Hidden".
        const auto hidden = std::find(hidden_.begin(), hidden_.end(), name);
        if (hidden != hidden_.end())
        {
            hidden_.erase(hidden);
            if (host_)
            {
                host_->SetLauncherHidden(hidden_);
            }
        }
    }
    if (host_)
    {
        host_->SetLauncherPins(pins_);
    }
    if (GridMode())
    {
        const int keep = selected_;
        BuildGrid();
        selected_ = (std::min)(keep, VisibleCount() - 1);
        Scroll(0.0f);
    }
    Render();
}

bool Launcher::IsHidden(int app) const
{
    const std::vector<AppCatalog::App>& apps =
        const_cast<AppCatalog&>(catalog_).Apps();
    if (app < 0 || app >= static_cast<int>(apps.size()))
    {
        return false;
    }
    const std::wstring& name = apps[static_cast<size_t>(app)].parsingName;
    return std::find(hidden_.begin(), hidden_.end(), name) != hidden_.end();
}

void Launcher::ToggleHidden(int app)
{
    std::vector<AppCatalog::App>& apps = catalog_.Apps();
    if (app < 0 || app >= static_cast<int>(apps.size()))
    {
        return;
    }
    const std::wstring name = apps[static_cast<size_t>(app)].parsingName;
    const auto found = std::find(hidden_.begin(), hidden_.end(), name);
    if (found != hidden_.end())
    {
        hidden_.erase(found);
    }
    else
    {
        hidden_.push_back(name);
        // A hidden app does not stay in the pinned row either.
        const auto pin = std::find(pins_.begin(), pins_.end(), name);
        if (pin != pins_.end())
        {
            pins_.erase(pin);
            if (host_)
            {
                host_->SetLauncherPins(pins_);
            }
        }
    }
    if (host_)
    {
        host_->SetLauncherHidden(hidden_);
    }
    if (GridMode())
    {
        BuildGrid();
        selected_ = -1;
        Scroll(0.0f);
    }
    Render();
}

void Launcher::ToggleGroup(int section, bool fromSticky)
{
    if (section < 0 || section >= static_cast<int>(sections_.size())
        || sections_[static_cast<size_t>(section)].groupKey.empty())
    {
        return;
    }
    const Section target = sections_[static_cast<size_t>(section)];
    if (target.expanded) expanded_.erase(target.groupKey);
    else expanded_.insert(target.groupKey);
    BuildGrid();
    selected_ = -1;
    if (fromSticky)
    {
        // Collapsing from the pinned-to-top header: bring that header back
        // into view instead of leaving the list scrolled past it.
        scroll_ = target.top;
    }
    else if (!target.expanded)
    {
        // At the bottom of a long folder list, show the first row immediately.
        const auto view = ContentRect();
        const float firstRowEnd = target.header.bottom + 4.0f + kCellH;
        const float reveal = firstRowEnd - (view.bottom - view.top);
        scroll_ = (std::max)(scroll_, (std::min)(target.top, reveal));
    }
    Scroll(0.0f);
    Render();
}

int Launcher::StickySection() const
{
    int current = -1;
    for (size_t i = 0; i < sections_.size(); ++i)
    {
        if (sections_[i].top <= scroll_ + 0.5f)
        {
            current = static_cast<int>(i);
        }
    }
    if (current < 0)
    {
        return -1;
    }
    const Section& section = sections_[static_cast<size_t>(current)];
    const bool pastHeader = section.groupKey.empty()
        ? scroll_ > section.top + 0.5f
        : scroll_ > section.top + 0.5f && section.expanded;
    return pastHeader ? current : -1;
}

void Launcher::DrawGroupHeader(const Section& section, const D2D1_RECT_F& rect,
                               bool hot)
{
    const ui::Palette& p = *palette_;
    if (hot)
    {
        brush_->SetColor(p.hover);
        target_->FillRoundedRectangle(D2D1::RoundedRect(rect, 9.0f, 9.0f),
                                      brush_.Get());
    }

    // Disclosure chevron: right when collapsed, down when expanded.
    const float cx = rect.left + 16.0f;
    const float cy = (rect.top + rect.bottom) * 0.5f;
    brush_->SetColor(p.secondaryText);
    ComPtr<ID2D1StrokeStyle> round;
    ui::Direct2D()->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
        nullptr, 0, &round);
    if (section.expanded)
    {
        target_->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.0f),
                          D2D1::Point2F(cx, cy + 2.0f), brush_.Get(), 1.6f,
                          round.Get());
        target_->DrawLine(D2D1::Point2F(cx, cy + 2.0f),
                          D2D1::Point2F(cx + 4.0f, cy - 2.0f), brush_.Get(),
                          1.6f, round.Get());
    }
    else
    {
        target_->DrawLine(D2D1::Point2F(cx - 2.0f, cy - 4.0f),
                          D2D1::Point2F(cx + 2.0f, cy), brush_.Get(), 1.6f,
                          round.Get());
        target_->DrawLine(D2D1::Point2F(cx + 2.0f, cy),
                          D2D1::Point2F(cx - 2.0f, cy + 4.0f), brush_.Get(),
                          1.6f, round.Get());
    }

    // Leave the full row available for long folder names and align counts.
    const float right = rect.right - 14.0f;
    brush_->SetColor(p.menuText);
    target_->DrawText(section.title.c_str(), static_cast<UINT32>(section.title.size()),
                      groupFormat_.Get(),
                      D2D1::RectF(rect.left + 30.0f, rect.top, right - 50.0f, rect.bottom),
                      brush_.Get());
    const std::wstring count = std::to_wstring(section.count);
    brush_->SetColor(p.secondaryText);
    target_->DrawText(count.c_str(), static_cast<UINT32>(count.size()),
                      countFormat_.Get(),
                      D2D1::RectF(right - 44.0f, rect.top, right, rect.bottom),
                      brush_.Get());
}

void Launcher::BuildGrid()
{
    cells_.clear();
    sections_.clear();

    const float cellW = (bodyW_ - 2.0f * kPad) / kGridColumns;
    std::vector<AppCatalog::App>& apps = catalog_.Apps();
    float y = 0.0f;

    auto addCells = [&](const std::vector<int>& list, bool pinned)
    {
        for (size_t k = 0; k < list.size(); ++k)
        {
            const int row = static_cast<int>(k) / kGridColumns;
            const int column = static_cast<int>(k) % kGridColumns;
            const float x = kPad + column * cellW;
            const float top = y + row * kCellH;
            cells_.push_back(Cell{list[k],
                                  D2D1::RectF(x, top, x + cellW, top + kCellH),
                                  pinned});
        }
        const int rows = (static_cast<int>(list.size()) + kGridColumns - 1)
            / kGridColumns;
        y += rows * kCellH;
    };

    // --- pinned row ------------------------------------------------------------
    std::vector<int> pinned = PinnedApps();
    if (dragging_ && dragApp_ >= 0)
    {
        pinned.erase(std::remove(pinned.begin(), pinned.end(), dragApp_),
                     pinned.end());
        if (dragSlot_ >= 0)
        {
            const size_t slot = (std::min)(static_cast<size_t>(dragSlot_),
                                           pinned.size());
            pinned.insert(pinned.begin() + static_cast<std::ptrdiff_t>(slot),
                          dragApp_);
        }
        else if (dragFromPinned_)
        {
            pinned = PinnedApps();
        }
    }

    const float pinnedTop = y;
    {
        Section pinnedSection;
        pinnedSection.title = T(L"置顶");
        pinnedSection.top = y;
        sections_.push_back(std::move(pinnedSection));
    }
    y += kGridTitleH;
    if (pinned.empty())
    {
        pinHint_ = D2D1::RectF(kPad, y, bodyW_ - kPad, y + 52.0f);
        y += 52.0f;
    }
    else
    {
        pinHint_ = D2D1::RectF(0, 0, 0, 0);
        addCells(pinned, true);
    }
    pinnedArea_ = D2D1::RectF(0.0f, pinnedTop, bodyW_, y);
    y += 10.0f;

    // Group the sorted catalog once. Hidden apps stay out of their folders.
    std::map<std::wstring, std::vector<int>, decltype(&MenuNameLess)> folders(&MenuNameLess);
    std::vector<int> ungrouped;
    std::vector<int> hidden;
    for (size_t i = 0; i < apps.size(); ++i)
    {
        const int index = static_cast<int>(i);
        if (IsHidden(index)) hidden.push_back(index);
        else if (apps[i].folder.empty()) ungrouped.push_back(index);
        else folders[apps[i].folder].push_back(index);
    }

    auto addGroup = [&](const std::wstring& key, const std::wstring& title,
                        const std::vector<int>& members)
    {
        if (members.empty()) return;

        Section section;
        section.title = title;
        section.top = y;
        section.groupKey = key;
        section.expanded = expanded_.contains(key);
        section.count = static_cast<int>(members.size());
        section.header = D2D1::RectF(kPad, y, bodyW_ - kPad, y + kGroupHeaderH);
        sections_.push_back(std::move(section));

        y += kGroupHeaderH + 4.0f;
        if (sections_.back().expanded)
        {
            addCells(members, false);
            y += 8.0f;
        }
    };
    for (const auto& [name, members] : folders)
    {
        addGroup(L"folder:" + name, name, members);
    }
    addGroup(L"ungrouped", T(L"未分组"), ungrouped);
    addGroup(L"hidden", T(L"已隐藏"), hidden);

    gridHeight_ = y + 8.0f;
}

D2D1_RECT_F Launcher::PinButtonRect(int index) const
{
    const D2D1_RECT_F cell = ItemRect(index);
    const float cx = (cell.left + cell.right) * 0.5f;
    return D2D1::RectF(cx + 14.0f, cell.top + 4.0f, cx + 34.0f,
                       cell.top + 24.0f);
}

void Launcher::UpdateDrag(float contentX, float contentY)
{
    dragPoint_ = D2D1::Point2F(contentX, contentY);

    int slot = -1;
    const D2D1_RECT_F zone = D2D1::RectF(
        pinnedArea_.left, pinnedArea_.top - 10.0f, pinnedArea_.right,
        pinnedArea_.bottom + kCellH * 0.5f);
    if (Contains(zone, contentX, contentY))
    {
        const float cellW = (bodyW_ - 2.0f * kPad) / kGridColumns;
        const int column = std::clamp(
            static_cast<int>((contentX - kPad) / cellW), 0, kGridColumns - 1);
        const int row = (std::max)(0, static_cast<int>(
            (contentY - pinnedArea_.top - kGridTitleH) / kCellH));
        std::vector<int> others = PinnedApps();
        others.erase(std::remove(others.begin(), others.end(), dragApp_),
                     others.end());
        slot = (std::min)(row * kGridColumns + column,
                          static_cast<int>(others.size()));
    }

    // Auto-scroll while dragging near the edges of the list.
    const D2D1_RECT_F content = ContentRect();
    const float viewY = contentY - scroll_;
    if (viewY < 24.0f)
    {
        Scroll(-14.0f);
    }
    else if (viewY > (content.bottom - content.top) - 24.0f)
    {
        Scroll(14.0f);
    }

    if (slot != dragSlot_)
    {
        dragSlot_ = slot;
        BuildGrid();
    }
    Render();
}

void Launcher::FinishDrag()
{
    if (!dragging_)
    {
        return;
    }
    if (dragSlot_ >= 0)
    {
        std::vector<int> order = PinnedApps();
        order.erase(std::remove(order.begin(), order.end(), dragApp_),
                    order.end());
        const size_t slot = (std::min)(static_cast<size_t>(dragSlot_),
                                       order.size());
        order.insert(order.begin() + static_cast<std::ptrdiff_t>(slot),
                     dragApp_);

        std::vector<std::wstring> pins;
        for (int app : order)
        {
            pins.push_back(catalog_.Apps()[static_cast<size_t>(app)].parsingName);
        }
        pins_ = pins;
        if (host_)
        {
            host_->SetLauncherPins(pins_);
        }
        const std::wstring& dropped =
            catalog_.Apps()[static_cast<size_t>(dragApp_)].parsingName;
        const auto hidden = std::find(hidden_.begin(), hidden_.end(), dropped);
        if (hidden != hidden_.end())
        {
            hidden_.erase(hidden);
            if (host_)
            {
                host_->SetLauncherHidden(hidden_);
            }
        }
    }

    dragging_ = false;
    dragApp_ = -1;
    dragSlot_ = -1;
    BuildGrid();
    selected_ = -1;
    Scroll(0.0f);
    Render();
}

void Launcher::Scroll(float delta)
{
    const D2D1_RECT_F content = ContentRect();
    const float maximum = (std::max)(
        0.0f, ContentHeight() - (content.bottom - content.top));
    scroll_ = ClampF(scroll_ + delta, 0.0f, maximum);
    // Whole device pixels, so icons stay pixel-aligned while scrolling.
    scroll_ = std::round(scroll_ * scale_) / scale_;
}

void Launcher::EnsureSelectionVisible()
{
    if (selected_ < 0 || selected_ >= VisibleCount())
    {
        return;
    }
    const D2D1_RECT_F content = ContentRect();
    const float viewH = content.bottom - content.top;
    const D2D1_RECT_F item = ItemRect(selected_);
    if (mode_ == Mode::Search)
    {
        const float top = item.top - (searchRows_[selected_].heading ? kSearchHeadingH : 0.0f);
        if (top < scroll_) scroll_ = top;
        else if (item.bottom > scroll_ + viewH) scroll_ = item.bottom - viewH;
    }
    else if (item.top - 4.0f < scroll_)
    {
        scroll_ = (std::max)(0.0f, item.top - (GridMode() ? kGridTitleH : 8.0f));
    }
    else if (item.bottom + 4.0f > scroll_ + viewH)
    {
        scroll_ = item.bottom + 8.0f - viewH;
    }
    Scroll(0.0f);
}

// --- rendering ---------------------------------------------------------------------

bool Launcher::EnsureSurface()
{
    if (!surfaceDc_ || surfaceSize_.cx != windowSize_.cx
        || surfaceSize_.cy != windowSize_.cy)
    {
        if (surfaceDc_)
        {
            SelectObject(surfaceDc_, surfaceOld_);
            DeleteDC(surfaceDc_);
            surfaceDc_ = nullptr;
        }
        if (surfaceBitmap_)
        {
            DeleteObject(surfaceBitmap_);
            surfaceBitmap_ = nullptr;
        }

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = windowSize_.cx;
        info.bmiHeader.biHeight = -windowSize_.cy;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        surfaceDc_ = CreateCompatibleDC(nullptr);
        surfaceBitmap_ = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS,
                                          &bits, nullptr, 0);
        if (!surfaceDc_ || !surfaceBitmap_)
        {
            return false;
        }
        surfaceOld_ = SelectObject(surfaceDc_, surfaceBitmap_);
        surfaceSize_ = windowSize_;
    }

    if (!target_)
    {
        const D2D1_RENDER_TARGET_PROPERTIES properties =
            D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                  D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f * scale_, 96.0f * scale_);
        if (!ui::Direct2D()
            || FAILED(ui::Direct2D()->CreateDCRenderTarget(&properties,
                                                           &target_))
            || FAILED(target_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0),
                                                     &brush_)))
        {
            target_.Reset();
            return false;
        }
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        bitmaps_.clear();
    }
    return true;
}

void Launcher::Render()
{
    if (!hwnd_ || (!visible_ && animState_ != AnimState::Hiding) || !EnsureSurface())
    {
        return;
    }

    RECT bind{0, 0, windowSize_.cx, windowSize_.cy};
    if (FAILED(target_->BindDC(surfaceDc_, &bind)))
    {
        return;
    }

    const ui::Palette& p = *palette_;
    const bool search = mode_ == Mode::Search;
    iconsPending_ = false;
    iconBudget_ = 10;

    D2D1::Matrix3x2F animMatrix = D2D1::Matrix3x2F::Identity();
    if (std::abs(animScale_ - 1.0f) > 0.0005f
        || std::abs(animOffsetY_) > 0.05f)
    {
        const float cx = (body_.left + body_.right) * 0.5f;
        const float cy = (body_.top + body_.bottom) * 0.5f;
        animMatrix =
            D2D1::Matrix3x2F::Scale(animScale_, animScale_, D2D1::Point2F(cx, cy))
            * D2D1::Matrix3x2F::Translation(0.0f, animOffsetY_);
    }

    target_->BeginDraw();
    target_->SetTransform(D2D1::Matrix3x2F::Identity());
    target_->Clear(D2D1::ColorF(0, 0, 0, 0));

    target_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    target_->SetTransform(animMatrix);
    if (search)
    {
        const float searchRadius = SearchCornerRadius(body_);
        const auto panel = D2D1::RoundedRect(body_, searchRadius, searchRadius);

        // Clip the drop shadow strictly outside the rounded capsule so it never
        // darkens the translucent frosted-white interior. Cache the geometry
        // because CombineWithGeometry on every glow frame causes stutter.
        struct ShadowClipKey
        {
            float left, top, right, bottom, radius, winW, winH;
            bool operator==(const ShadowClipKey& o) const
            {
                return left == o.left && top == o.top && right == o.right
                    && bottom == o.bottom && radius == o.radius
                    && winW == o.winW && winH == o.winH;
            }
        };
        static ShadowClipKey cachedClipKey{};
        static ComPtr<ID2D1PathGeometry> cachedShadowClip;
        const ShadowClipKey curKey{
            body_.left, body_.top, body_.right, body_.bottom,
            searchRadius, windowSize_.cx / scale_, windowSize_.cy / scale_};
        if (!cachedShadowClip || !(cachedClipKey == curKey))
        {
            cachedShadowClip.Reset();
            ComPtr<ID2D1RectangleGeometry> outerGeom;
            ComPtr<ID2D1RoundedRectangleGeometry> innerGeom;
            ComPtr<ID2D1PathGeometry> nextClip;
            ComPtr<ID2D1GeometrySink> sink;
            if (ID2D1Factory* factory = ui::Direct2D(); factory
                && SUCCEEDED(factory->CreateRectangleGeometry(
                    D2D1::RectF(0.0f, 0.0f, curKey.winW, curKey.winH), &outerGeom))
                && SUCCEEDED(factory->CreateRoundedRectangleGeometry(panel, &innerGeom))
                && SUCCEEDED(factory->CreatePathGeometry(&nextClip))
                && SUCCEEDED(nextClip->Open(&sink))
                && SUCCEEDED(outerGeom->CombineWithGeometry(
                    innerGeom.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get()))
                && SUCCEEDED(sink->Close()))
            {
                cachedShadowClip = nextClip;
                cachedClipKey = curKey;
            }
        }
        if (cachedShadowClip)
        {
            target_->PushLayer(
                D2D1::LayerParameters(D2D1::InfiniteRect(), cachedShadowClip.Get()),
                nullptr);
            ui::FillSoftShadow(target_.Get(), brush_.Get(), body_, searchRadius,
                               16.0f, 7.0f, 0.16f);
            target_->PopLayer();
        }
        else
        {
            ui::FillSoftShadow(target_.Get(), brush_.Get(), body_, searchRadius,
                               16.0f, 7.0f, 0.16f);
        }

        // Translucent bright-white frosted glass capsule (-10% opacity).
        const bool glassReady = !backdrop_.Unavailable();
        const float topAlpha = glassReady ? 0.68f : 0.84f;
        const float botAlpha = glassReady ? 0.56f : 0.80f;
        const D2D1_GRADIENT_STOP fillStops[] =
        {
            {0.00f, D2D1::ColorF(1.00f, 1.00f, 1.00f, topAlpha)},
            {0.55f, D2D1::ColorF(0.97f, 0.98f, 1.00f, (topAlpha + botAlpha) * 0.5f)},
            {1.00f, D2D1::ColorF(0.93f, 0.95f, 0.98f, botAlpha)},
        };
        ComPtr<ID2D1GradientStopCollection> fillColl;
        ComPtr<ID2D1LinearGradientBrush> fillGrad;
        if (SUCCEEDED(target_->CreateGradientStopCollection(
                fillStops, ARRAYSIZE(fillStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &fillColl))
            && SUCCEEDED(target_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, body_.top),
                    D2D1::Point2F(0.0f, body_.bottom)),
                fillColl.Get(), &fillGrad)))
        {
            target_->FillRoundedRectangle(panel, fillGrad.Get());
        }
        else
        {
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, topAlpha));
            target_->FillRoundedRectangle(panel, brush_.Get());
        }

        // Soft inner luminous glass rim (broad frosted sheen along the curve).
        const float innerRimW = 2.6f / scale_;
        const float innerInset = innerRimW * 0.5f + 0.5f / scale_;
        const auto innerRimPanel = D2D1::RoundedRect(
            Inset(body_, innerInset, innerInset),
            (std::max)(searchRadius - innerInset, 0.0f),
            (std::max)(searchRadius - innerInset, 0.0f));
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f));
        target_->DrawRoundedRectangle(innerRimPanel, brush_.Get(), innerRimW);

        // Crisp anti-aliased white outer rim highlight.
        const float outerRimW = 1.5f / scale_;
        const float outerInset = outerRimW * 0.5f;
        const auto outerRimPanel = D2D1::RoundedRect(
            Inset(body_, outerInset, outerInset),
            (std::max)(searchRadius - outerInset, 0.0f),
            (std::max)(searchRadius - outerInset, 0.0f));
        const D2D1_GRADIENT_STOP rimStops[] =
        {
            {0.00f, D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.98f)},
            {0.45f, D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.82f)},
            {1.00f, D2D1::ColorF(0.92f, 0.94f, 0.98f, 0.88f)},
        };
        ComPtr<ID2D1GradientStopCollection> rimColl;
        ComPtr<ID2D1LinearGradientBrush> rimGrad;
        if (SUCCEEDED(target_->CreateGradientStopCollection(
                rimStops, ARRAYSIZE(rimStops),
                D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &rimColl))
            && SUCCEEDED(target_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, body_.top),
                    D2D1::Point2F(0.0f, body_.bottom)),
                rimColl.Get(), &rimGrad)))
        {
            target_->DrawRoundedRectangle(outerRimPanel, rimGrad.Get(), outerRimW);
        }
        else
        {
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.00f, 0.92f));
            target_->DrawRoundedRectangle(outerRimPanel, brush_.Get(), outerRimW);
        }
    }
    else
    {
        ui::FillSoftShadow(target_.Get(), brush_.Get(), body_, kRadius, 18.0f,
                           6.0f, p.dark ? 0.60f : 0.26f);
        if (auto bubble = BubbleGeometry(body_, kRadius, edge_, tip_, kTailHalf))
        {
            brush_->SetColor(p.menuBg);
            target_->FillGeometry(bubble.Get(), brush_.Get());
            brush_->SetColor(p.menuBorder);
            target_->DrawGeometry(bubble.Get(), brush_.Get(), 1.0f / scale_);
        }
    }

    target_->SetTransform(D2D1::Matrix3x2F::Translation(body_.left, body_.top) * animMatrix);
    DrawField();

    const D2D1_RECT_F content = ContentRect();
    if (content.bottom > content.top
        && (mode_ == Mode::Start || !query_.empty()))
    {
        if (search || scroll_ > 0.5f)
        {
            const float line = search ? kSearchBarH : content.top;
            const float padX = search ? 20.0f : 0.0f;
            brush_->SetColor(search
                ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f)
                : p.menuSeparator);
            target_->FillRectangle(D2D1::RectF(padX, line - 1.0f / scale_, bodyW_ - padX, line),
                                   brush_.Get());
        }

        target_->PushAxisAlignedClip(content, D2D1_ANTIALIAS_MODE_ALIASED);
        target_->SetTransform(D2D1::Matrix3x2F::Translation(
            body_.left, body_.top + content.top - scroll_) * animMatrix);
        if (GridMode())
        {
            DrawGrid();
        }
        else
        {
            DrawList();
        }
        target_->SetTransform(
            D2D1::Matrix3x2F::Translation(body_.left, body_.top) * animMatrix);
        target_->PopAxisAlignedClip();
    }

    if (mode_ == Mode::Start)
    {
        DrawFooter();
    }

    const HRESULT hr = target_->EndDraw();
    if (hr == static_cast<HRESULT>(D2DERR_RECREATE_TARGET))
    {
        target_.Reset();
        brush_.Reset();
        bitmaps_.clear();
        return;
    }

    Present();
    SyncBackdrop();
}

void Launcher::Present()
{
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha_, AC_SRC_ALPHA};
    POINT source{0, 0};
    HDC screen = GetDC(nullptr);
    UpdateLayeredWindow(hwnd_, screen, &windowPos_, &windowSize_, surfaceDc_,
                        &source, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screen);
}

void Launcher::DrawField()
{
    const ui::Palette& p = *palette_;
    const bool big = mode_ == Mode::Search;

    D2D1_RECT_F field;
    D2D1_RECT_F glyph;
    float textLeft;
    if (big)
    {
        field = D2D1::RectF(20.0f, 10.0f, bodyW_ - 22.0f, 10.0f + kSearchFieldH);
        glyph = D2D1::RectF(field.left, field.top, field.left + 32.0f, field.bottom);
        textLeft = field.left + 40.0f;
    }
    else
    {
        field = D2D1::RectF(kPad, kPad, bodyW_ - kPad, kPad + kStartFieldH);
        brush_->SetColor(p.hover);
        target_->FillRoundedRectangle(D2D1::RoundedRect(field, 9.0f, 9.0f),
                                      brush_.Get());
        glyph = D2D1::RectF(field.left + 6.0f, field.top, field.left + 32.0f,
                            field.bottom);
        textLeft = field.left + 34.0f;
    }

    if (big)
    {
        const float gSize = 31.0f;
        const float gCy = (field.top + field.bottom) * 0.5f;
        DrawDockStyleSearchGlyph(
            target_.Get(), brush_.Get(),
            D2D1::RectF(field.left, gCy - gSize * 0.5f,
                        field.left + gSize, gCy + gSize * 0.5f),
            scale_);
    }
    else
    {
        const wchar_t magnifier[2] = {0xE721, 0};
        brush_->SetColor(p.secondaryText);
        target_->DrawText(magnifier, 1, glyphFormat_.Get(), glyph, brush_.Get());
    }

    IDWriteTextFormat* format = big ? bigFieldFormat_.Get() : fieldFormat_.Get();
    const bool preview = big && !ime_.active && selected_ >= 0 && selected_ < VisibleCount();
    const D2D1_RECT_F textArea = D2D1::RectF(textLeft, field.top,
        field.right - (preview ? 44.0f : 10.0f), field.bottom);
    if (query_.empty() && ime_.text.empty())
    {
        const wchar_t* placeholder = big ? T(L"搜索应用、文件和文件夹") : T(L"搜索应用");
        brush_->SetColor(big ? WithAlpha(p.menuText, 0.62f) : p.tertiaryText);
        target_->DrawText(placeholder, static_cast<UINT32>(wcslen(placeholder)),
                          format, textArea, brush_.Get());
    }

    const auto committed = static_cast<UINT32>(query_.size());
    const auto pending = static_cast<UINT32>(ime_.text.size());
    const auto display = query_ + ime_.text;
    float textWidth = 0.0f, preeditStart = 0.0f, cursor = 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (!display.empty() && ui::DirectWrite()
        && SUCCEEDED(ui::DirectWrite()->CreateTextLayout(
            display.c_str(), static_cast<UINT32>(display.size()), format,
            10000.0f, textArea.bottom - textArea.top, &layout)))
    {
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        textWidth = metrics.widthIncludingTrailingWhitespace;
        cursor = preeditStart = textWidth;
        if (pending)
        {
            layout->SetUnderline(TRUE, DWRITE_TEXT_RANGE{committed, pending});
            DWRITE_HIT_TEST_METRICS hit{};
            float y = 0;
            layout->HitTestTextPosition(committed, FALSE, &preeditStart, &y, &hit);
            if (ime_.cursor < pending)
                layout->HitTestTextPosition(committed + ime_.cursor, FALSE, &cursor, &y, &hit);
        }
    }

    const float available = textArea.right - textArea.left - 4.0f;
    const float shift = (std::min)(cursor, (std::max)(0.0f, textWidth - available));
    if (layout)
    {
        target_->PushAxisAlignedClip(textArea, D2D1_ANTIALIAS_MODE_ALIASED);
        brush_->SetColor(p.menuText);
        target_->DrawTextLayout(D2D1::Point2F(textArea.left - shift,
                                              textArea.top),
                                layout.Get(), brush_.Get());
        target_->PopAxisAlignedClip();
    }

    if (preview)
    {
        const float center = kSearchBarH * 0.5f;
        DrawSearchIcon(selected_, D2D1::RectF(field.right - 33, center - 16,
                                              field.right - 1, center + 16));
        std::wstring_view name;
        const int app = AppAt(selected_);
        if (app >= 0) name = catalog_.Apps()[app].name;
        else if (WebAt(selected_)) name = webRows_[selected_ - WebStart()];
        else
        {
            name = files_[FileAt(selected_)].path;
            name.remove_prefix(name.find_last_of(L'\\') + 1);
        }
        // The completion is only a hint. It never enters the edit buffer or IME.
        const float start = textArea.left + textWidth + 10.0f;
        if (textArea.right - start > 90.0f && !EqualsIgnoreCase(name, query_))
        {
            const std::wstring hint = L"—  " + std::wstring(name);
            brush_->SetColor(WithAlpha(p.menuText, 0.66f));
            target_->DrawText(hint.data(), static_cast<UINT32>(hint.size()),
                searchHintFormat_.Get(), D2D1::RectF(start, field.top + 3, textArea.right,
                                                     field.bottom), brush_.Get());
        }
    }

    // Caret.
    const float caretX = textArea.left + cursor - shift + 1.0f;
    const float caretH = big ? 24.0f : 17.0f;
    const float cy = (field.top + field.bottom) * 0.5f;
    if (caretOn_)
    {
        brush_->SetColor(p.accent);
        target_->FillRectangle(D2D1::RectF(caretX, cy - caretH * 0.5f,
                                           caretX + (big ? 2.0f : 1.5f),
                                           cy + caretH * 0.5f),
                               brush_.Get());
    }

    // A layered window has no native EDIT. Keep its IME coordinates in
    // sync with the same DirectWrite layout used to paint the field.
    const auto px = [&](float dip) { return static_cast<LONG>(std::lround(dip * scale_)); };
    ime_.line = {px(body_.left + textArea.left), px(body_.top + cy - caretH * 0.5f),
                 px(body_.left + textArea.right), px(body_.top + cy + caretH * 0.5f + 4)};
    ime_.origin = body_.left + textArea.left - shift;
    ime_.start = {(std::max)(ime_.line.left, px(ime_.origin + preeditStart)), ime_.line.top};
    ime_.caret = {px(body_.left + caretX), ime_.line.top};
    if (ime_.active) ime_.layout = layout;
    if (GetFocus() == hwnd_) SetCaretPos(ime_.caret.x, ime_.caret.y);
}

D2D1_RECT_F Launcher::SnapToPixels(const D2D1_RECT_F& rect) const
{
    if (mode_ == Mode::Search && std::abs(animScale_ - 1.0f) > 0.001f)
    {
        return rect;
    }
    // Icons are pre-scaled to an exact pixel size; drawing them on whole
    // device pixels keeps them 1:1 instead of resampled (the jaggies).
    D2D1_MATRIX_3X2_F transform{};
    target_->GetTransform(&transform);
    const float s = scale_;
    const float x = std::round((rect.left + transform._31) * s) / s - transform._31;
    const float y = std::round((rect.top + transform._32) * s) / s - transform._32;
    const float size = std::round((rect.right - rect.left) * s) / s;
    return D2D1::RectF(x, y, x + size, y + size);
}

ID2D1Bitmap* Launcher::ScaledIcon(AppCatalog::App& app, int pixels)
{
    IWICBitmapSource* source = app.icon.Get();
    if (!source || pixels <= 0)
    {
        return nullptr;
    }
    for (const ScaledBitmap& entry : bitmaps_)
    {
        if (entry.source == source && entry.pixels == pixels)
        {
            return entry.bitmap.Get();
        }
    }
    if (bitmaps_.size() > 900)
    {
        bitmaps_.clear();
    }

    IWICImagingFactory* wic = catalog_.Wic();
    ComPtr<IWICBitmapClipper> clipper;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    ComPtr<ID2D1Bitmap> bitmap;
    IWICBitmapSource* input = source;
    if (wic && app.crop.Width > 0
        && SUCCEEDED(wic->CreateBitmapClipper(&clipper))
        && SUCCEEDED(clipper->Initialize(source, &app.crop)))
    {
        input = clipper.Get();
    }
    UINT width = 0, height = 0;
    if (wic && SUCCEEDED(input->GetSize(&width, &height)) && width > 0 && height > 0)
    {
        const double scale = static_cast<double>(pixels) / (std::max)(width, height);
        const UINT scaledWidth = static_cast<UINT>((std::max)(1l, std::lround(width * scale)));
        const UINT scaledHeight = static_cast<UINT>((std::max)(1l, std::lround(height * scale)));
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler))
            && SUCCEEDED(scaler->Initialize(input, scaledWidth, scaledHeight,
                                            WICBitmapInterpolationModeFant))
            && SUCCEEDED(wic->CreateFormatConverter(&converter))
            && SUCCEEDED(converter->Initialize(
                scaler.Get(), GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        {
            IWICBitmapSource* uploadSrc = converter.Get();
            ComPtr<IWICBitmap> maskedBmp;
            if (SUCCEEDED(wic->CreateBitmapFromSource(
                    converter.Get(), WICBitmapCacheOnLoad, &maskedBmp)) && maskedBmp)
            {
                const float halfPlate = static_cast<float>(pixels) * 0.5f;
                const float r = static_cast<float>(pixels) * 0.225f;
                const float inner = halfPlate - r;
                const float cx = static_cast<float>(scaledWidth) * 0.5f;
                const float cy = static_cast<float>(scaledHeight) * 0.5f;
                const float qxMax = cx - inner;
                const float qyMax = cy - inner;
                const float oxMax = (std::max)(qxMax, 0.0f);
                const float oyMax = (std::max)(qyMax, 0.0f);
                const float cornerDist = std::sqrt(oxMax * oxMax + oyMax * oyMax)
                    + (std::min)((std::max)(qxMax, qyMax), 0.0f) - r;

                if (cornerDist > -0.5f)
                {
                    WICRect lockRc{0, 0, static_cast<INT>(scaledWidth), static_cast<INT>(scaledHeight)};
                    ComPtr<IWICBitmapLock> lock;
                    UINT stride = 0, bufSize = 0;
                    BYTE* data = nullptr;
                    if (SUCCEEDED(maskedBmp->Lock(&lockRc, WICBitmapLockWrite, &lock))
                        && SUCCEEDED(lock->GetStride(&stride))
                        && SUCCEEDED(lock->GetDataPointer(&bufSize, &data)) && data)
                    {
                        for (UINT y = 0; y < scaledHeight; ++y)
                        {
                            BYTE* row = data + static_cast<size_t>(y) * stride;
                            const float qy = std::fabs((static_cast<float>(y) + 0.5f) - cy) - inner;
                            const float oy = (std::max)(qy, 0.0f);
                            for (UINT x = 0; x < scaledWidth; ++x)
                            {
                                const float qx = std::fabs((static_cast<float>(x) + 0.5f) - cx) - inner;
                                if (qx <= 0.0f && qy <= 0.0f && (std::max)(qx, qy) - r <= -0.5f)
                                {
                                    continue;
                                }
                                const float ox = (std::max)(qx, 0.0f);
                                const float dist = std::sqrt(ox * ox + oy * oy)
                                    + (std::min)((std::max)(qx, qy), 0.0f) - r;
                                const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
                                if (cov >= 1.0f) continue;
                                BYTE* px = row + static_cast<size_t>(x) * 4;
                                if (cov <= 0.0f)
                                {
                                    px[0] = px[1] = px[2] = px[3] = 0;
                                }
                                else
                                {
                                    for (int c = 0; c < 4; ++c)
                                    {
                                        px[c] = static_cast<BYTE>(static_cast<float>(px[c]) * cov + 0.5f);
                                    }
                                }
                            }
                        }
                    }
                }
                uploadSrc = maskedBmp.Get();
            }

            const D2D1_BITMAP_PROPERTIES properties = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                  D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f * scale_, 96.0f * scale_);
            target_->CreateBitmapFromWicBitmap(uploadSrc, &properties, &bitmap);
        }
    }

    ScaledBitmap entry;
    entry.source = source;
    entry.pixels = pixels;
    entry.bitmap = bitmap;
    bitmaps_.push_back(entry);
    return bitmaps_.back().bitmap.Get();
}

void Launcher::DrawIcon(AppCatalog::App& app, const D2D1_RECT_F& requested)
{
    if (!app.iconLoaded)
    {
        if (iconBudget_ > 0)
        {
            --iconBudget_;
            catalog_.Icon(app);
        }
        else
        {
            iconsPending_ = true;
        }
    }

    const D2D1_RECT_F rect = SnapToPixels(requested);
    const float size = rect.right - rect.left;
    const float radius = size * 0.225f;            // macOS-like squircle
    const D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(rect, radius, radius);
    const float hairline = 1.0f / scale_;

    // Soft contact shadow under every tile/plate.
    brush_->SetColor(D2D1::ColorF(0, 0, 0, palette_->dark ? 0.35f : 0.14f));
    target_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(rect.left, rect.top + hairline,
                                      rect.right, rect.bottom + hairline),
                          radius, radius),
        brush_.Get());

    const int pixels = static_cast<int>(std::lround(size * scale_));
    ID2D1Bitmap* bitmap = ScaledIcon(app, pixels);
    const bool colored = app.icon && app.coloredPlate;
    const bool darkPlate = app.icon && !colored && app.lightGlyph;
    if (!bitmap || !app.tile)
    {
        brush_->SetColor(colored ? app.plateColor
                         : darkPlate ? D2D1::ColorF(0.17f, 0.17f, 0.19f)
                                     : D2D1::ColorF(0.985f, 0.985f, 0.99f));
        target_->FillRoundedRectangle(shape, brush_.Get());
    }

    if (bitmap)
    {
        const D2D1_SIZE_U artwork = bitmap->GetPixelSize();
        const int offsetX = (pixels - static_cast<int>(artwork.width)) / 2;
        const int offsetY = (pixels - static_cast<int>(artwork.height)) / 2;
        const float x = rect.left + offsetX * hairline;
        const float y = rect.top + offsetY * hairline;
        const D2D1_RECT_F artworkRect = D2D1::RectF(
            x, y, x + artwork.width * hairline, y + artwork.height * hairline);
        target_->DrawBitmap(bitmap, artworkRect, 1.0f,
                            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    brush_->SetColor(darkPlate || colored ? D2D1::ColorF(1, 1, 1, 0.10f)
                                          : D2D1::ColorF(0, 0, 0, 0.10f));
    target_->DrawRoundedRectangle(shape, brush_.Get(), hairline);
}

void Launcher::DrawGrid()
{
    const ui::Palette& p = *palette_;
    const D2D1_RECT_F content = ContentRect();
    const float viewH = content.bottom - content.top;
    std::vector<AppCatalog::App>& apps = catalog_.Apps();

    auto drawTitle = [&](const std::wstring& title, float top)
    {
        brush_->SetColor(p.secondaryText);
        target_->DrawText(title.c_str(), static_cast<UINT32>(title.size()),
                          sectionFormat_.Get(),
                          D2D1::RectF(kPad + 6.0f, top, bodyW_ - kPad,
                                      top + kGridTitleH - 4.0f),
                          brush_.Get());
    };

    for (size_t i = 0; i < sections_.size(); ++i)
    {
        const Section& section = sections_[i];
        if (section.top + kGroupHeaderH < scroll_ || section.top > scroll_ + viewH)
        {
            continue;
        }
        if (section.groupKey.empty())
        {
            drawTitle(section.title, section.top);
        }
        else
        {
            DrawGroupHeader(section, section.header,
                            hover_.target == Target::GroupHeader
                                && hover_.index == static_cast<int>(i));
        }
    }

    // Empty pinned row: explain how to fill it, as a dashed drop target.
    if (pinHint_.right > pinHint_.left)
    {
        const D2D1_RECT_F hint = Inset(pinHint_, 2.0f, 4.0f);
        const bool target = dragging_ && dragSlot_ >= 0;
        if (target)
        {
            brush_->SetColor(WithAlpha(p.accent, 0.12f));
            target_->FillRoundedRectangle(D2D1::RoundedRect(hint, 10.0f, 10.0f),
                                          brush_.Get());
        }
        ComPtr<ID2D1StrokeStyle> dashed;
        const float dashes[] = {4.0f, 3.0f};
        ui::Direct2D()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                        D2D1_CAP_STYLE_ROUND,
                                        D2D1_LINE_JOIN_ROUND, 10.0f,
                                        D2D1_DASH_STYLE_CUSTOM, 0.0f),
            dashes, 2, &dashed);
        brush_->SetColor(target ? p.accent : p.menuSeparator);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(hint, 10.0f, 10.0f),
                                      brush_.Get(), 1.0f, dashed.Get());
        const wchar_t* text = T(L"把应用拖到这里，或点击图标右上角的图钉来置顶");
        brush_->SetColor(p.secondaryText);
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(ui::DirectWrite()->CreateTextLayout(
                text, static_cast<UINT32>(wcslen(text)), smallFormat_.Get(),
                hint.right - hint.left, hint.bottom - hint.top, &layout)))
        {
            layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            target_->DrawTextLayout(D2D1::Point2F(hint.left, hint.top),
                                    layout.Get(), brush_.Get());
        }
    }

    for (int i = 0; i < VisibleCount(); ++i)
    {
        const Cell& cell = cells_[static_cast<size_t>(i)];
        if (cell.rect.bottom < scroll_ || cell.rect.top > scroll_ + viewH)
        {
            continue;
        }
        // The dragged app leaves a gap where it will land.
        if (dragging_ && cell.pinned && cell.app == dragApp_)
        {
            continue;
        }
        AppCatalog::App& app = apps[static_cast<size_t>(cell.app)];

        if (i == selected_ && !dragging_)
        {
            brush_->SetColor(p.dark ? D2D1::ColorF(1, 1, 1, 0.10f)
                                    : D2D1::ColorF(0, 0, 0, 0.07f));
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(Inset(cell.rect, 4.0f, 3.0f), 10.0f, 10.0f),
                brush_.Get());
        }

        const float cx = (cell.rect.left + cell.rect.right) * 0.5f;
        DrawIcon(app, D2D1::RectF(cx - 24.0f, cell.rect.top + 10.0f,
                                  cx + 24.0f, cell.rect.top + 58.0f));
        brush_->SetColor(p.menuText);
        target_->DrawText(app.name.c_str(), static_cast<UINT32>(app.name.size()),
                          gridFormat_.Get(),
                          D2D1::RectF(cell.rect.left + 6.0f, cell.rect.top + 64.0f,
                                      cell.rect.right - 6.0f,
                                      cell.rect.top + 97.0f),
                          brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        // Pin toggle on the hovered cell (always shown in the pinned row
        // while hovered, so unpinning is one click too).
        if (!dragging_ && hover_.index == i
            && (hover_.target == Target::Item
                || hover_.target == Target::PinToggle))
        {
            const D2D1_RECT_F button = PinButtonRect(i);
            const bool pinnedApp = IsPinned(cell.app);
            const bool hot = hover_.target == Target::PinToggle;
            const D2D1_ELLIPSE circle = D2D1::Ellipse(
                D2D1::Point2F((button.left + button.right) * 0.5f,
                              (button.top + button.bottom) * 0.5f),
                10.0f, 10.0f);
            brush_->SetColor(D2D1::ColorF(0, 0, 0, 0.25f));
            target_->FillEllipse(D2D1::Ellipse(
                D2D1::Point2F(circle.point.x, circle.point.y + 0.8f), 10.5f,
                10.5f), brush_.Get());
            brush_->SetColor(pinnedApp || hot ? p.accent
                             : (p.dark ? D2D1::ColorF(0.36f, 0.36f, 0.38f)
                                       : D2D1::ColorF(1, 1, 1)));
            target_->FillEllipse(circle, brush_.Get());
            const wchar_t glyph[2] = {
                static_cast<wchar_t>(pinnedApp ? 0xE77A : 0xE718), 0};
            brush_->SetColor(pinnedApp || hot ? p.onAccent : p.menuText);
            target_->DrawText(glyph, 1, pinGlyphFormat_.Get(), button,
                              brush_.Get());
        }
    }

    // Sticky header for the expanded group currently at the top; clicking
    // it collapses the group.
    const int sticky = StickySection();
    if (sticky >= 0)
    {
        const Section& section = sections_[static_cast<size_t>(sticky)];
        const float height = section.groupKey.empty() ? kGridTitleH : kGroupHeaderH + 4.0f;
        brush_->SetColor(p.menuBg);
        target_->FillRectangle(D2D1::RectF(0.0f, scroll_, bodyW_,
                                           scroll_ + height),
                               brush_.Get());
        brush_->SetColor(p.menuSeparator);
        target_->FillRectangle(D2D1::RectF(0.0f, scroll_ + height - 1.0f / scale_,
                                           bodyW_, scroll_ + height),
                               brush_.Get());
        if (section.groupKey.empty())
        {
            drawTitle(section.title, scroll_);
        }
        else
        {
            DrawGroupHeader(section,
                            D2D1::RectF(kPad, scroll_, bodyW_ - kPad,
                                        scroll_ + kGroupHeaderH),
                            hover_.target == Target::GroupHeader
                                && hover_.index == sticky);
        }
    }

    // The dragged icon follows the pointer.
    if (dragging_ && dragApp_ >= 0)
    {
        AppCatalog::App& app = apps[static_cast<size_t>(dragApp_)];
        const D2D1_RECT_F rect = D2D1::RectF(
            dragPoint_.x - 28.0f, dragPoint_.y - 28.0f, dragPoint_.x + 28.0f,
            dragPoint_.y + 28.0f);
        ui::FillSoftShadow(target_.Get(), brush_.Get(), Inset(rect, 6.0f, 6.0f),
                           12.0f, 8.0f, 4.0f, 0.25f);
        DrawIcon(app, rect);
    }
}

void Launcher::DrawSearchIcon(int index, const D2D1_RECT_F& rect)
{
    if (const int app = AppAt(index); app >= 0)
    {
        auto& entry = catalog_.Apps()[app];
        if (entry.icon) DrawIcon(entry, rect);
        else
        {
            brush_->SetColor(WithAlpha(palette_->menuText, 0.72f));
            target_->DrawText(L"\uECAA", 1, bigGlyphFormat_.Get(), rect, brush_.Get());
        }
        return;
    }

    // Small vector icons keep the list independent of file I/O, thumbnail
    // providers and network paths. Draw the preview from the same artwork.
    if (WebAt(index))
    {
        brush_->SetColor(index == selected_ && rect.right - rect.left < 25.0f
                         ? palette_->onAccent : palette_->accent);
        target_->DrawText(L"\uE774", 1, bigGlyphFormat_.Get(), rect, brush_.Get());
        return;
    }
    const auto& file = files_[FileAt(index)];
    const auto kind = KindOf(file);
    const float unit = (rect.right - rect.left) / 24.0f;
    auto box = [&](float x, float y, float w, float h) {
        return D2D1::RectF(rect.left + x * unit, rect.top + y * unit,
                           rect.left + (x + w) * unit, rect.top + (y + h) * unit);
    };
    auto fill = [&](const D2D1_RECT_F& area, float radius, D2D1_COLOR_F color) {
        brush_->SetColor(color);
        target_->FillRoundedRectangle(D2D1::RoundedRect(area, radius * unit, radius * unit),
                                      brush_.Get());
    };
    if (kind == FileKind::Folder)
    {
        if (auto* icon = ScaledIcon(folderIcon_, static_cast<int>(std::round(24 * unit * scale_))))
            target_->DrawBitmap(icon, SnapToPixels(rect));
        else
        {
            fill(box(0, 3, 11, 6), 2, D2D1::ColorF(0xf5b835));
            fill(box(0, 5, 24, 16), 2, D2D1::ColorF(0xe7a629));
            fill(box(1, 7, 22, 10), 1, D2D1::ColorF(0xfff9e4));
            fill(box(0, 8, 24, 13), 2, D2D1::ColorF(0xffd15a));
        }
        return;
    }

    auto color = D2D1::ColorF(0x54699b);
    switch (kind)
    {
    case FileKind::Pdf: color = D2D1::ColorF(0xd93b46); break;
    case FileKind::Document: color = D2D1::ColorF(0x2166d2); break;
    case FileKind::Image: color = D2D1::ColorF(0x14846c); break;
    case FileKind::Media: color = D2D1::ColorF(0x9245bd); break;
    case FileKind::Archive: color = D2D1::ColorF(0xb96515); break;
    default: break;
    }
    fill(box(3, 0, 18, 24), 2.2f, D2D1::ColorF(0xbec7d4));
    fill(box(3.6f, 0.6f, 16.8f, 22.8f), 1.8f, D2D1::ColorF(0xfbfcff));
    fill(box(6, 4, 11, 1.3f), 0.5f, D2D1::ColorF(0xa0acbf));
    fill(box(6, 7, 8, 1.3f), 0.5f, D2D1::ColorF(0xa0acbf));
    const auto badge = box(1, 11, 22, 10);
    fill(badge, 2, color);
    auto ext = Extension(file);
    if (ext.empty() || ext.size() > 4) ext = L"•••";
    wchar_t label[5]{};
    std::copy(ext.begin(), ext.end(), label);
    CharUpperBuffW(label, static_cast<DWORD>(ext.size()));
    brush_->SetColor(D2D1::ColorF(0xffffff));
    target_->DrawText(label, static_cast<UINT32>(ext.size()), fileBadgeFormat_.Get(),
                      badge, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void Launcher::PrepareFileLabels()
{
    labels_.clear();
    labels_.reserve(files_.size());
    for (const auto& hit : files_)
    {
        const std::wstring_view path(hit.path);
        const auto slash = path.find_last_of(L'\\');
        const auto name = path.substr(slash + 1);
        const auto parent = path.substr(0, slash == 2 ? 3 : slash);
        // Find the shortest parent suffix that identifies this name among
        // its siblings. Compare whole components, including the drive.
        size_t start = parent.find_last_of(L'\\') + 1;
        if (parent.size() == 3) start = 0;
        bool duplicate = false;
        for (const auto& other : files_)
        {
            if (&hit == &other) continue;
            const std::wstring_view candidate(other.path);
            const auto last = candidate.find_last_of(L'\\');
            if (!EqualsIgnoreCase(name, candidate.substr(last + 1))) continue;
            duplicate = true;
            auto otherParent = candidate.substr(0, last == 2 ? 3 : last);
            while (start > 0)
            {
                const auto tail = parent.substr(start);
                if (tail.size() > otherParent.size()) break;
                const auto offset = otherParent.size() - tail.size();
                if ((offset && otherParent[offset - 1] != L'\\')
                    || !EqualsIgnoreCase(tail, otherParent.substr(offset))) break;
                start = start < 2 ? 0 : parent.rfind(L'\\', start - 2) + 1;
            }
        }
        FileLabel label{std::wstring(name), std::wstring(parent)};
        if (duplicate)
        {
            const auto suffix = parent.substr(start);
            label.title += L"   ·   ";
            if (suffix.size() > 42 && suffix.find(L'\\') != suffix.npos)
                label.title += std::wstring(suffix.substr(0, suffix.find(L'\\'))) + L"\\…\\"
                    + std::wstring(suffix.substr(suffix.find_last_of(L'\\') + 1));
            else label.title += suffix;
        }
        // Retain the drive and leaf directories. The DirectWrite trimmer
        // handles the last few pixels on exceptionally narrow displays.
        const auto budget = static_cast<size_t>((std::max)(18.0f, (bodyW_ - 95.0f) / 7.5f));
        if (parent.size() > budget)
        {
            auto cut = parent.find(L'\\', parent.size() - budget + 6);
            if (cut == parent.npos || parent.size() - cut < 14)
                cut = parent.size() - budget + 6;
            if (IS_LOW_SURROGATE(parent[cut])) ++cut;
            label.parent = std::wstring(parent.substr(0, 3)) + L"…" + std::wstring(parent.substr(cut));
        }
        labels_.push_back(std::move(label));
    }
}

void Launcher::DrawFile(int index, const D2D1_RECT_F& row, bool selected)
{
    const auto& p = *palette_;
    const auto& name = labels_[index].title;
    const auto& parent = labels_[index].parent;
    const float left = row.left + 44.0f;
    const float right = row.right - 12.0f;
    brush_->SetColor(selected ? p.onAccent : p.menuText);
    target_->DrawText(name.data(), static_cast<UINT32>(name.size()), itemFormat_.Get(),
        D2D1::RectF(left, row.top + 3, right, row.top + 23), brush_.Get());
    brush_->SetColor(WithAlpha(selected ? p.onAccent : p.menuText, selected ? 0.88f : 0.68f));
    target_->DrawText(parent.data(), static_cast<UINT32>(parent.size()), searchDetailFormat_.Get(),
        D2D1::RectF(left, row.top + 22, right, row.bottom - 3), brush_.Get());
}

void Launcher::DrawSearchList(float viewH)
{
    const auto& p = *palette_;
    const float hairline = 1.0f / scale_;
    for (int i = 0; i < VisibleCount(); ++i)
    {
        const auto row = ItemRect(i);
        const auto heading = searchRows_[i].heading;
        if (row.bottom < scroll_ || row.top - (heading ? kSearchHeadingH : 0) > scroll_ + viewH)
            continue;
        if (heading)
        {
            const float y = row.top - kSearchHeadingH;
            if (i != 0)
            {
                brush_->SetColor(WithAlpha(p.menuText, dark_ ? 0.14f : 0.10f));
                target_->FillRectangle(D2D1::RectF(18, y + 3, bodyW_ - 18, y + 3 + hairline),
                                       brush_.Get());
            }
            std::wstring label = T(heading);
            if (WebAt(i)) label += std::wstring(L"  ·  ") + T(web::Name(options_.engine));
            brush_->SetColor(WithAlpha(p.menuText, 0.72f));
            target_->DrawText(label.c_str(), static_cast<UINT32>(label.size()), searchHeadingFormat_.Get(),
                              D2D1::RectF(19, y + 3, bodyW_ - 19, row.top), brush_.Get());
        }
        if (row.top >= scroll_ + viewH) continue;
        const bool selected = i == selected_;
        const bool compact = FileAt(i) < 0;
        if (selected)
        {
            brush_->SetColor(dark_ ? D2D1::ColorF(0x1478de, 0.96f)
                                    : D2D1::ColorF(0x0867cf, 0.95f));
            target_->FillRoundedRectangle(D2D1::RoundedRect(Inset(row, 0, 1), 6, 6), brush_.Get());
        }
        else if (!compact && !heading && i - 1 != selected_)
        {
            brush_->SetColor(WithAlpha(p.menuText, 0.09f));
            target_->FillRectangle(D2D1::RectF(row.left + 44, row.top, row.right - 10,
                                              row.top + hairline), brush_.Get());
        }
        const float half = compact ? 9.5f : 12.0f;
        const float x = row.left + (compact ? 19.0f : 22.0f);
        const float y = (row.top + row.bottom) * 0.5f;
        DrawSearchIcon(i, D2D1::RectF(x - half, y - half, x + half, y + half));
        if (compact)
        {
            const auto& name = WebAt(i) ? webRows_[i - WebStart()] : catalog_.Apps()[results_[i]].name;
            if (WebAt(i))
            {
                brush_->SetColor(WithAlpha(selected ? p.onAccent : p.menuText, 0.68f));
                target_->DrawText(L"↗", 1, itemFormat_.Get(),
                    D2D1::RectF(row.right - 26, row.top, row.right - 5, row.bottom), brush_.Get());
            }
            brush_->SetColor(selected ? p.onAccent : p.menuText);
            target_->DrawText(name.data(), static_cast<UINT32>(name.size()), itemFormat_.Get(),
                D2D1::RectF(row.left + 37, row.top, row.right - 35, row.bottom), brush_.Get());
        }
        else DrawFile(FileAt(i), row, selected);
    }
}

void Launcher::DrawList()
{
    const ui::Palette& p = *palette_;
    const D2D1_RECT_F content = ContentRect();
    const float viewH = content.bottom - content.top;

    if (VisibleCount() == 0)
    {
        const wchar_t* text = mode_ == Mode::Start ? T(L"没有找到应用")
            : searching_ || applications_.valid() ? T(L"正在搜索…")
            : indexing_ ? T(L"正在建立文件索引，结果会自动更新") : T(L"没有找到匹配项");
        brush_->SetColor(mode_ == Mode::Search
            ? WithAlpha(p.menuText, 0.72f)
            : p.secondaryText);
        const float y = mode_ == Mode::Search ? 0.0f : 8.0f;
        target_->DrawText(text, static_cast<UINT32>(wcslen(text)),
                          itemFormat_.Get(),
                          D2D1::RectF(24.0f, y, bodyW_ - 24.0f, y + kRowH),
                          brush_.Get());
        return;
    }

    if (mode_ == Mode::Search)
    {
        DrawSearchList(viewH);
        return;
    }
    std::vector<AppCatalog::App>& apps = catalog_.Apps();
    for (int i = 0; i < VisibleCount(); ++i)
    {
        const D2D1_RECT_F row = ItemRect(i);
        if (row.bottom < scroll_ || row.top > scroll_ + viewH)
        {
            continue;
        }
        const bool selected = i == selected_;
        if (selected)
        {
            brush_->SetColor(p.accent);
            target_->FillRoundedRectangle(
                D2D1::RoundedRect(Inset(row, 0.0f, 2.0f), 8.0f, 8.0f),
                brush_.Get());
        }

        auto& app = apps[results_[i]];
        const float cy = (row.top + row.bottom) * 0.5f;
        DrawIcon(app, D2D1::RectF(row.left + 10, cy - 14, row.left + 38, cy + 14));
        brush_->SetColor(selected ? p.onAccent : p.menuText);
        target_->DrawText(app.name.c_str(), static_cast<UINT32>(app.name.size()),
                          itemFormat_.Get(),
                          D2D1::RectF(row.left + 50.0f, row.top,
                                      row.right - 90.0f, row.bottom),
                          brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        if (selected)
        {
            const wchar_t* hint = T(L"打开");
            brush_->SetColor(selected ? WithAlpha(p.onAccent, 0.9f) : p.secondaryText);
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(ui::DirectWrite()->CreateTextLayout(
                    hint, static_cast<UINT32>(wcslen(hint)), smallFormat_.Get(),
                    80.0f, row.bottom - row.top, &layout)))
            {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                target_->DrawTextLayout(
                    D2D1::Point2F(row.right - 92.0f, row.top), layout.Get(),
                    brush_.Get());
            }
        }
    }
}

void Launcher::LayoutFooter()
{
    const float top = bodyH_ - kFooterH;
    const float cy = top + kFooterH * 0.5f;
    auto measure = [&](const wchar_t* text)
    {
        ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS metrics{};
        if (ui::DirectWrite()
            && SUCCEEDED(ui::DirectWrite()->CreateTextLayout(
                text, static_cast<UINT32>(wcslen(text)), smallFormat_.Get(),
                400.0f, 40.0f, &layout)))
        {
            layout->GetMetrics(&metrics);
        }
        return std::ceil(metrics.widthIncludingTrailingWhitespace);
    };

    // [⏻ 电源 ⌄] on the far right, [⚙ 设置] next to it: labelled buttons, and
    // the chevron says "this opens a menu", not "this shuts down".
    const float powerW = 12.0f + 16.0f + 6.0f + measure(T(L"电源")) + 6.0f + 10.0f + 12.0f;
    const float settingsW = 12.0f + 16.0f + 6.0f + measure(T(L"设置")) + 12.0f;
    powerButton_ = D2D1::RectF(bodyW_ - kPad - powerW, cy - 15.0f,
                               bodyW_ - kPad, cy + 15.0f);
    settingsButton_ = D2D1::RectF(powerButton_.left - 8.0f - settingsW,
                                  cy - 15.0f, powerButton_.left - 8.0f,
                                  cy + 15.0f);
    systemButton_ = D2D1::RectF(kPad, cy - 15.0f,
                                kPad + 20.0f + measure(T(L"打开系统开始菜单")),
                                cy + 15.0f);
}

void Launcher::DrawFooter()
{
    const ui::Palette& p = *palette_;
    const float top = bodyH_ - kFooterH;
    brush_->SetColor(p.menuSeparator);
    target_->FillRectangle(D2D1::RectF(0.0f, top, bodyW_, top + 1.0f / scale_),
                           brush_.Get());
    LayoutFooter();

    // "Open the Windows Start menu" for whatever the system menu still
    // offers (recommendations, account, etc.).
    const wchar_t* system = T(L"打开系统开始菜单");
    if (hover_.target == Target::SystemStart)
    {
        brush_->SetColor(p.hover);
        target_->FillRoundedRectangle(
            D2D1::RoundedRect(systemButton_, 7.0f, 7.0f), brush_.Get());
    }
    brush_->SetColor(p.accent);
    target_->DrawText(system, static_cast<UINT32>(wcslen(system)),
                      smallFormat_.Get(),
                      D2D1::RectF(systemButton_.left + 10.0f, systemButton_.top,
                                  systemButton_.right, systemButton_.bottom),
                      brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

    auto pill = [&](const D2D1_RECT_F& rect, Target target, wchar_t glyph,
                    const wchar_t* label, bool menu)
    {
        const bool hot = hover_.target == target;
        brush_->SetColor(hot ? (p.dark ? D2D1::ColorF(1, 1, 1, 0.16f)
                                       : D2D1::ColorF(0, 0, 0, 0.10f))
                             : p.hover);
        target_->FillRoundedRectangle(D2D1::RoundedRect(rect, 8.0f, 8.0f),
                                      brush_.Get());
        brush_->SetColor(p.menuSeparator);
        target_->DrawRoundedRectangle(D2D1::RoundedRect(rect, 8.0f, 8.0f),
                                      brush_.Get(), 1.0f / scale_);

        const wchar_t text[2] = {glyph, 0};
        brush_->SetColor(p.menuText);
        target_->DrawText(text, 1, glyphFormat_.Get(),
                          D2D1::RectF(rect.left + 10.0f, rect.top,
                                      rect.left + 30.0f, rect.bottom),
                          brush_.Get());
        target_->DrawText(label, static_cast<UINT32>(wcslen(label)),
                          smallFormat_.Get(),
                          D2D1::RectF(rect.left + 34.0f, rect.top,
                                      rect.right - (menu ? 20.0f : 8.0f),
                                      rect.bottom),
                          brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        if (menu)
        {
            const float cx = rect.right - 15.0f;
            const float cy = (rect.top + rect.bottom) * 0.5f;
            brush_->SetColor(p.secondaryText);
            ComPtr<ID2D1StrokeStyle> round;
            ui::Direct2D()->CreateStrokeStyle(
                D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                nullptr, 0, &round);
            target_->DrawLine(D2D1::Point2F(cx - 3.5f, cy - 1.5f),
                              D2D1::Point2F(cx, cy + 2.0f), brush_.Get(), 1.4f,
                              round.Get());
            target_->DrawLine(D2D1::Point2F(cx, cy + 2.0f),
                              D2D1::Point2F(cx + 3.5f, cy - 1.5f), brush_.Get(),
                              1.4f, round.Get());
        }
    };
    pill(settingsButton_, Target::Settings, 0xE713, T(L"设置"), false);
    pill(powerButton_, Target::Power, 0xE7E8, T(L"电源"), true);
}

// --- input -------------------------------------------------------------------------

Launcher::Hit Launcher::HitTest(float x, float y) const
{
    const float bx = x - body_.left;
    const float by = y - body_.top;
    if (bx < 0.0f || by < 0.0f || bx >= bodyW_ || by >= bodyH_)
    {
        return {};
    }

    if (mode_ == Mode::Start)
    {
        const float top = bodyH_ - kFooterH;
        if (by >= top)
        {
            if (Contains(systemButton_, bx, by))
            {
                return Hit{Target::SystemStart, -1};
            }
            if (Contains(powerButton_, bx, by))
            {
                return Hit{Target::Power, -1};
            }
            if (Contains(settingsButton_, bx, by))
            {
                return Hit{Target::Settings, -1};
            }
            return {};
        }
    }

    const D2D1_RECT_F content = ContentRect();
    if (Contains(content, bx, by))
    {
        const float cy = by - content.top + scroll_;
        if (GridMode())
        {
            const int sticky = StickySection();
            if (sticky >= 0 && !sections_[static_cast<size_t>(sticky)].groupKey.empty()
                && cy < scroll_ + kGroupHeaderH)
            {
                return Hit{Target::GroupHeader, sticky};
            }
            for (size_t i = 0; i < sections_.size(); ++i)
            {
                if (!sections_[i].groupKey.empty()
                    && Contains(sections_[i].header, bx, cy))
                {
                    return Hit{Target::GroupHeader, static_cast<int>(i)};
                }
            }
        }
        for (int i = 0; i < VisibleCount(); ++i)
        {
            if (Contains(ItemRect(i), bx, cy))
            {
                if (GridMode()
                    && Contains(Inset(PinButtonRect(i), -2.0f, -2.0f), bx, cy))
                {
                    return Hit{Target::PinToggle, i};
                }
                return Hit{Target::Item, i};
            }
        }
        return {};
    }
    return Hit{Target::Field, -1};
}

void Launcher::MoveSelection(int dx, int dy)
{
    const int count = VisibleCount();
    if (count == 0)
    {
        return;
    }
    if (selected_ < 0)
    {
        selected_ = 0;
        EnsureSelectionVisible();
        Render();
        return;
    }

    int next = selected_;
    if (!GridMode())
    {
        next += dy;
    }
    else if (dx != 0)
    {
        next += dx;
    }
    else
    {
        // Rows of different groups are not aligned to one big grid: move to
        // the cell in the next/previous row closest horizontally.
        for (int step = 0; step < std::abs(dy); ++step)
        {
            const D2D1_RECT_F from = cells_[static_cast<size_t>(next)].rect;
            const float fromX = (from.left + from.right) * 0.5f;
            int best = -1;
            float bestRow = 0.0f;
            float bestDistance = 0.0f;
            for (int i = 0; i < count; ++i)
            {
                const D2D1_RECT_F r = cells_[static_cast<size_t>(i)].rect;
                const bool candidate = dy > 0 ? r.top > from.top + 1.0f
                                              : r.top < from.top - 1.0f;
                if (!candidate)
                {
                    continue;
                }
                const float distance = std::abs((r.left + r.right) * 0.5f - fromX);
                const bool closerRow = best < 0
                    || (dy > 0 ? r.top < bestRow - 1.0f : r.top > bestRow + 1.0f);
                const bool sameRow = best >= 0 && std::abs(r.top - bestRow) < 1.0f;
                if (closerRow || (sameRow && distance < bestDistance))
                {
                    best = i;
                    bestRow = r.top;
                    bestDistance = distance;
                }
            }
            if (best < 0)
            {
                break;
            }
            next = best;
        }
    }
    selected_ = std::clamp(next, 0, count - 1);
    EnsureSelectionVisible();
    Render();
}

void Launcher::LaunchSelected(bool elevated)
{
    if (selected_ < 0 || selected_ >= VisibleCount())
    {
        return;
    }
    if (WebAt(selected_))
    {
        const auto url = web::Url(options_.engine, webRows_[selected_ - WebStart()]);
        Hide();
        ShellOpen(url.c_str());
        return;
    }
    const int index = AppAt(selected_);
    if (index < 0 && mode_ == Mode::Search)
    {
        const auto path = files_[FileAt(selected_)].path;
        search_.RecordOpen(path);
        Hide();
        ShellOpen(path.c_str());
        return;
    }
    if (index < 0)
    {
        return;
    }
    const AppCatalog::App app = catalog_.Apps()[static_cast<size_t>(index)];
    Hide();
    AppCatalog::Launch(app, elevated);
}

void Launcher::ShowItemMenu(int index, POINT screen)
{
    if (index < 0 || index >= VisibleCount())
    {
        return;
    }
    selected_ = index;
    Render();

    if (WebAt(index))
    {
        menuOpen_ = true;
        const auto command = ui::TrackMenu(hwnd_, {ui::MenuItem::Command(1, T(L"网页搜索"))}, screen);
        menuOpen_ = false;
        if (command == 1) LaunchSelected();
        else ApplyFiles();
        return;
    }
    const int appIndex = AppAt(index);
    if (appIndex < 0 && mode_ == Mode::Search)
    {
        const auto path = files_[FileAt(index)].path;
        std::vector<ui::MenuItem> menu;
        menu.push_back(ui::MenuItem::Command(1, T(L"打开")));
        menu.push_back(ui::MenuItem::Command(2, T(L"打开所在文件夹")));
        menu.push_back(ui::MenuItem::Command(3, T(L"复制完整路径")));
        menuOpen_ = true;
        const UINT action = ui::TrackMenu(hwnd_, menu, screen);
        menuOpen_ = false;
        if (action == 1 || action == 2)
        {
            search_.RecordOpen(path);
            Hide();
            if (action == 2) AppLauncher::RevealInExplorer(path);
            else ShellOpen(path.c_str());
        }
        else
        {
            if (action == 3 && OpenClipboard(hwnd_))
            {
                const auto bytes = (path.size() + 1) * sizeof(wchar_t);
                HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
                if (data)
                {
                    if (auto dst = GlobalLock(data))
                    {
                        std::memcpy(dst, path.c_str(), bytes);
                        GlobalUnlock(data);
                        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data)) data = nullptr;
                    }
                    if (data) GlobalFree(data);
                }
                CloseClipboard();
            }
            ApplyFiles();
        }
        return;
    }
    if (appIndex < 0)
    {
        return;
    }
    const AppCatalog::App app = catalog_.Apps()[static_cast<size_t>(appIndex)];
    const bool desktop = !app.targetPath.empty();

    std::vector<ui::MenuItem> items;
    items.push_back(ui::MenuItem::Command(1, T(L"打开")));
    if (desktop)
    {
        items.push_back(ui::MenuItem::Command(2, T(L"以管理员身份运行")));
    }
    items.push_back(ui::MenuItem::Separator());
    items.push_back(ui::MenuItem::Command(
        5, IsPinned(appIndex) ? T(L"取消置顶") : T(L"置顶")));
    items.push_back(ui::MenuItem::Command(
        6, IsHidden(appIndex) ? T(L"取消隐藏") : T(L"隐藏")));
    if (desktop)
    {
        items.push_back(ui::MenuItem::Command(3, T(L"固定到 Dock")));
        items.push_back(ui::MenuItem::Command(4, T(L"打开所在文件夹")));
    }

    menuOpen_ = true;
    const UINT command = ui::TrackMenu(hwnd_, items, screen);
    menuOpen_ = false;
    ApplyFiles();

    switch (command)
    {
    case 1:
        LaunchSelected();
        break;
    case 2:
        LaunchSelected(true);
        break;
    case 3:
        Hide();
        if (host_)
        {
            host_->OnLauncherPin(app.targetPath);
        }
        break;
    case 4:
        Hide();
        AppLauncher::RevealInExplorer(app.targetPath);
        break;
    case 5:
        TogglePin(appIndex);
        break;
    case 6:
        ToggleHidden(appIndex);
        break;
    default:
        break;
    }
}

void Launcher::ShowPowerMenu()
{
    std::vector<ui::MenuItem> items;
    items.push_back(ui::MenuItem::Command(1, T(L"锁定")));
    items.push_back(ui::MenuItem::Command(2, T(L"注销")));
    items.push_back(ui::MenuItem::Separator());
    items.push_back(ui::MenuItem::Command(3, T(L"重启")));
    items.push_back(ui::MenuItem::Command(4, T(L"关机")));

    POINT anchor{
        windowPos_.x + static_cast<LONG>(std::lround(
            (body_.left + powerButton_.right) * scale_)),
        windowPos_.y + static_cast<LONG>(std::lround(
            (body_.top + powerButton_.top - 4.0f) * scale_))};
    ui::MenuOptions options;
    options.alignRight = true;
    options.alignBottom = true;

    menuOpen_ = true;
    const UINT command = ui::TrackMenu(hwnd_, items, anchor, options);
    menuOpen_ = false;
    if (command == 0)
    {
        return;
    }

    Hide();
    switch (command)
    {
    case 1:
        LockWorkStation();
        break;
    case 2:
        ExitWindowsEx(EWX_LOGOFF, SHTDN_REASON_FLAG_PLANNED);
        break;
    case 3:
        ShellOpen(L"shutdown.exe", L"/r /t 0", SW_HIDE);
        break;
    case 4:
        ShellOpen(L"shutdown.exe", L"/s /hybrid /t 0", SW_HIDE);
        break;
    default:
        break;
    }
}

void Launcher::PositionCandidates(DWORD mask)
{
    if (!visible_ || GetFocus() != hwnd_) return;
    HIMC context = ImmGetContext(hwnd_);
    if (!context) return;
    for (DWORD i = 0; i < 4; ++i)
    {
        if (!(mask & (1u << i))) continue;
        CANDIDATEFORM form{};
        form.dwIndex = i;
        form.dwStyle = CFS_EXCLUDE;
        form.ptCurrentPos = ime_.start;
        form.rcArea = ime_.line;
        ImmSetCandidateWindow(context, &form);
    }
    ImmReleaseContext(hwnd_, context);
}

void Launcher::CancelComposition()
{
    if (!ime_.active) return;
    ime_ = {};
    if (HIMC context = ImmGetContext(hwnd_))
    {
        ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(hwnd_, context);
    }
}

void Launcher::UpdateComposition(LPARAM flags)
{
    if (!visible_) return;
    HIMC context = ImmGetContext(hwnd_);
    if (!context) return;
    const auto read = [context](DWORD kind) {
        const LONG bytes = ImmGetCompositionStringW(context, kind, nullptr, 0);
        if (bytes <= 0 || bytes % sizeof(wchar_t)) return std::wstring{};
        std::wstring text(bytes / sizeof(wchar_t), L'\0');
        const LONG copied = ImmGetCompositionStringW(context, kind, text.data(), bytes);
        text.resize(copied > 0 ? copied / sizeof(wchar_t) : 0);
        return text;
    };

    // An IME may commit one clause and start the next in the same message.
    std::wstring result;
    if (flags & GCS_RESULTSTR)
    {
        result = read(GCS_RESULTSTR);
        ime_.text.clear();
    }
    if (flags & GCS_COMPSTR) ime_.text = read(GCS_COMPSTR);
    if (!flags) ime_.text.clear();
    const LONG cursor = ImmGetCompositionStringW(context, GCS_CURSORPOS, nullptr, 0);
    ImmReleaseContext(hwnd_, context);

    ime_.cursor = cursor < 0 ? static_cast<UINT32>(ime_.text.size())
        : (std::min)(static_cast<UINT32>(cursor), static_cast<UINT32>(ime_.text.size()));
    ime_.active = !ime_.text.empty();
    caretOn_ = true;
    if (!result.empty()) InsertText(result);
    else Render();
    if (ime_.active) PositionCandidates();
}

void Launcher::InsertText(const std::wstring& text)
{
    for (wchar_t c : text)
    {
        if (c >= 32 && c != 127)
        {
            query_.push_back(c);
        }
    }
    UpdateResults();
    Place();
    caretOn_ = true;
    SetTimer(hwnd_, kCaretTimer, 530, nullptr);
    Render();
}

void Launcher::Backspace()
{
    if (query_.empty())
    {
        return;
    }
    query_.pop_back();
    if (!query_.empty() && IS_HIGH_SURROGATE(query_.back()))
    {
        query_.pop_back();
    }
    UpdateResults();
    Place();
    caretOn_ = true;
    SetTimer(hwnd_, kCaretTimer, 530, nullptr);
    Render();
}

// --- window procedure ------------------------------------------------------------

LRESULT CALLBACK Launcher::WindowProc(HWND hwnd, UINT message, WPARAM wParam,
                                      LPARAM lParam)
{
    Launcher* self = nullptr;
    if (message == WM_NCCREATE)
    {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<Launcher*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self)
        {
            self->hwnd_ = hwnd;
        }
    }
    else
    {
        self = reinterpret_cast<Launcher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self || self->hwnd_ != hwnd)
    {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    return self->HandleMessage(message, wParam, lParam);
}

LRESULT Launcher::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    auto dipX = [this](LPARAM l) { return GET_X_LPARAM(l) / scale_; };
    auto dipY = [this](LPARAM l) { return GET_Y_LPARAM(l) / scale_; };

    switch (message)
    {
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && !menuOpen_)
        {
            Hide();
        }
        break;

    case WM_IME_SETCONTEXT:
        // The IME still handles candidates. Suppress only its floating
        // composition window, since DrawField paints the preedit inline.
        return DefWindowProcW(hwnd_, message, wParam,
                              lParam & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW));

    case WM_IME_STARTCOMPOSITION:
        if (visible_)
        {
            ime_.active = true;
            caretOn_ = true;
            PositionCandidates();
        }
        return 0;

    case WM_IME_COMPOSITION:
        UpdateComposition(lParam);
        return 0; // DefWindowProc would emit the committed string again.

    case WM_IME_ENDCOMPOSITION:
        ime_.active = false;
        ime_.text.clear();
        ime_.cursor = 0;
        ime_.layout.Reset();
        caretOn_ = true;
        Render();
        return 0;

    case WM_IME_NOTIFY:
        if (wParam == IMN_OPENCANDIDATE) PositionCandidates(static_cast<DWORD>(lParam));
        break;

    case WM_IME_REQUEST:
        if (wParam == IMR_QUERYCHARPOSITION && lParam && visible_)
        {
            auto* position = reinterpret_cast<IMECHARPOSITION*>(lParam);
            if (position->dwSize < sizeof(*position) || position->dwCharPos > ime_.text.size())
                return FALSE;
            POINT pt = ime_.start;
            if (position->dwCharPos && ime_.layout)
            {
                DWRITE_HIT_TEST_METRICS hit{};
                float x = 0, y = 0;
                const auto offset = static_cast<UINT32>(query_.size()) + position->dwCharPos;
                if (SUCCEEDED(ime_.layout->HitTestTextPosition(offset, FALSE, &x, &y, &hit)))
                    pt.x = std::clamp(std::lround((ime_.origin + x) * scale_),
                                      ime_.line.left, ime_.line.right);
            }
            ClientToScreen(hwnd_, &pt);
            position->pt = pt;
            position->cLineHeight = ime_.line.bottom - ime_.line.top;
            position->rcDocument = ime_.line;
            MapWindowPoints(hwnd_, nullptr, reinterpret_cast<POINT*>(&position->rcDocument), 2);
            return TRUE;
        }
        break;

    case WM_SETFOCUS:
        CreateCaret(hwnd_, nullptr, 2,
                    static_cast<int>(std::lround(22.0f * scale_)));
        Render();
        return 0;

    case WM_KILLFOCUS:
        CancelComposition();
        DestroyCaret();
        return 0;

    case FileSearch::kReady:
        ApplyFiles();
        return 0;

    case WM_TIMER:
        if (wParam == kWebTimer) PollWeb();
        else if (wParam == kIconTimer)
        {
            LoadSearchIcons();
        }
        else if (wParam == kAppTimer && applications_.valid() && !menuOpen_
            && pressed_.target == Target::None
            && applications_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            KillTimer(hwnd_, kAppTimer);
            catalog_.Adopt(applications_.get());
            UpdateResults();
            Place();
            Render();
        }
        else if (wParam == kCaretTimer)
        {
            caretOn_ = !caretOn_;
            Render();
        }
        else if (wParam == kFrameTimer)
        {
            if (animState_ == AnimState::Hiding)
            {
                const ULONGLONG now = GetTickCount64();
                const float t = (std::min)(
                    1.0f, static_cast<float>(now - hidingAt_) / 110.0f);
                const float ease = 1.0f - (1.0f - t) * (1.0f - t);
                alpha_ = static_cast<BYTE>(std::lround(
                    hideStartAlpha_ * (1.0f - ease)));
                animScale_ = hideStartScale_ * (1.0f - 0.04f * ease);
                animOffsetY_ = 4.0f * ease;
                if (t >= 1.0f || alpha_ == 0)
                {
                    FinishHide();
                }
                else
                {
                    Render();
                }
            }
            else if (mode_ == Mode::Search)
            {
                constexpr SpringParams kSearchPopSpring{4.8f, 0.58f, 0.0008f, 0.008f};
                const ULONGLONG now = GetTickCount64();
                const double dt = std::clamp(
                    static_cast<double>(now - animTick_) / 1000.0, 0.001, 0.05);
                animTick_ = now;

                if (animState_ != AnimState::Open)
                {
                    scaleSpring_.Update(dt, kSearchPopSpring);
                    animScale_ = scaleSpring_.value;
                    animOffsetY_ = (1.0f - animScale_) * 56.0f;

                    const float t = (std::min)(
                        1.0f, static_cast<float>(now - shownAt_) / 110.0f);
                    const float inv = 1.0f - t;
                    const BYTE alpha = static_cast<BYTE>(std::lround(
                        (1.0f - inv * inv * inv) * 255.0f));
                    const bool settled = alpha == 255
                        && scaleSpring_.Settled(kSearchPopSpring);
                    alpha_ = alpha;
                    if (settled)
                    {
                        animScale_ = 1.0f;
                        animOffsetY_ = 0.0f;
                        animState_ = AnimState::Open;
                        if (!iconsPending_)
                        {
                            KillTimer(hwnd_, kFrameTimer);
                        }
                    }
                    Render();
                }
                else if (iconsPending_)
                {
                    Render();
                }
                else
                {
                    KillTimer(hwnd_, kFrameTimer);
                }
            }
            else
            {
                constexpr SpringParams kStartPopSpring{4.6f, 0.66f, 0.0008f, 0.008f};
                const ULONGLONG now = GetTickCount64();
                const double dt = std::clamp(
                    static_cast<double>(now - animTick_) / 1000.0, 0.001, 0.05);
                animTick_ = now;

                scaleSpring_.Update(dt, kStartPopSpring);
                animScale_ = scaleSpring_.value;
                animOffsetY_ = (1.0f - animScale_) * 38.0f;

                const float t = (std::min)(
                    1.0f, static_cast<float>(now - shownAt_) / 130.0f);
                const float inv = 1.0f - t;
                const BYTE alpha = static_cast<BYTE>(std::lround(
                    (1.0f - inv * inv * inv) * 255.0f));
                const bool settled = alpha == 255
                    && scaleSpring_.Settled(kStartPopSpring);
                const bool fading = alpha != alpha_ || !settled;
                alpha_ = alpha;
                if (settled)
                {
                    animScale_ = 1.0f;
                    animOffsetY_ = 0.0f;
                    animState_ = AnimState::Open;
                    if (!iconsPending_)
                    {
                        KillTimer(hwnd_, kFrameTimer);
                    }
                }
                if (fading || iconsPending_)
                {
                    Render();
                }
            }
        }
        return 0;

    case WM_MOUSEMOVE:
    {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&track);
        const float x = dipX(lParam);
        const float y = dipY(lParam);
        const D2D1_RECT_F content = ContentRect();
        const float contentX = x - body_.left;
        const float contentY = y - body_.top - content.top + scroll_;

        if (dragging_)
        {
            UpdateDrag(contentX, contentY);
            return 0;
        }

        // Press and move on a grid cell starts a drag into the pinned row.
        if ((wParam & MK_LBUTTON) && pressed_.target == Target::Item
            && GridMode())
        {
            const float dx = contentX - pressPoint_.x;
            const float dy = contentY - pressPoint_.y;
            if (dx * dx + dy * dy > 36.0f)
            {
                const Cell& cell = cells_[static_cast<size_t>(pressed_.index)];
                dragging_ = true;
                dragApp_ = cell.app;
                dragFromPinned_ = cell.pinned;
                dragSlot_ = -1;
                hover_ = Hit{};
                SetCapture(hwnd_);
                UpdateDrag(contentX, contentY);
                return 0;
            }
        }

        const Hit hit = HitTest(x, y);
        bool changed = !(hit == hover_);
        hover_ = hit;
        if ((hit.target == Target::Item || hit.target == Target::PinToggle)
            && hit.index != selected_)
        {
            selected_ = hit.index;
            changed = true;
        }
        if (changed)
        {
            Render();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (hover_.target != Target::None)
        {
            hover_ = Hit{};
            Render();
        }
        return 0;

    case WM_SETCURSOR:
    {
        POINT point{};
        GetCursorPos(&point);
        ScreenToClient(hwnd_, &point);
        const Hit hit = HitTest(point.x / scale_, point.y / scale_);
        SetCursor(LoadCursorW(nullptr, hit.target == Target::Field
                                           ? IDC_IBEAM : IDC_ARROW));
        return TRUE;
    }

    case WM_LBUTTONDOWN:
    {
        pressed_ = HitTest(dipX(lParam), dipY(lParam));
        const D2D1_RECT_F content = ContentRect();
        pressPoint_ = D2D1::Point2F(
            dipX(lParam) - body_.left,
            dipY(lParam) - body_.top - content.top + scroll_);
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (dragging_ && reinterpret_cast<HWND>(lParam) != hwnd_)
        {
            dragSlot_ = -1;
            FinishDrag();
        }
        return 0;

    case WM_LBUTTONUP:
    {
        if (dragging_)
        {
            pressed_ = Hit{};
            FinishDrag();
            if (GetCapture() == hwnd_)
            {
                ReleaseCapture();
            }
            return 0;
        }

        const Hit hit = HitTest(dipX(lParam), dipY(lParam));
        const Hit pressed = pressed_;
        pressed_ = Hit{};
        if (!(hit == pressed))
        {
            ApplyFiles();
            return 0;
        }
        switch (hit.target)
        {
        case Target::PinToggle:
            TogglePin(AppAt(hit.index));
            break;
        case Target::GroupHeader:
        {
            const int sticky = StickySection();
            ToggleGroup(hit.index, hit.index == sticky
                && sections_[static_cast<size_t>(sticky)].expanded);
            break;
        }
        case Target::Item:
            selected_ = hit.index;
            LaunchSelected();
            break;
        case Target::SystemStart:
            Hide();
            if (host_)
            {
                host_->OnLauncherSystemStart();
            }
            break;
        case Target::Settings:
            Hide();
            ShellOpen(L"ms-settings:");
            break;
        case Target::Power:
            ShowPowerMenu();
            break;
        default:
            break;
        }
        return 0;
    }

    case WM_RBUTTONUP:
    {
        const Hit hit = HitTest(dipX(lParam), dipY(lParam));
        if (hit.target == Target::Item || hit.target == Target::PinToggle)
        {
            POINT screen{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd_, &screen);
            ShowItemMenu(hit.index, screen);
        }
        return 0;
    }

    case WM_MOUSEWHEEL:
        Scroll(-static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam))
               / WHEEL_DELTA * 60.0f);
        Render();
        return 0;

    case WM_KEYDOWN:
    {
        if (ime_.active)
        {
            if (wParam == VK_ESCAPE) { CancelComposition(); Render(); return 0; }
            break;
        }
        const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        switch (wParam)
        {
        case VK_ESCAPE:
            if (!query_.empty())
            {
                query_.clear();
                UpdateResults();
                Place();
                Render();
            }
            else
            {
                Hide();
            }
            return 0;
        case VK_RETURN:
            if (control && FileAt(selected_) >= 0)
            {
                const auto path = files_[FileAt(selected_)].path;
                search_.RecordOpen(path);
                Hide();
                AppLauncher::RevealInExplorer(path);
                return 0;
            }
            LaunchSelected(control && shift);
            return 0;
        case VK_UP:
            MoveSelection(0, -1);
            return 0;
        case VK_DOWN:
            MoveSelection(0, 1);
            return 0;
        case VK_LEFT:
            if (GridMode())
            {
                MoveSelection(-1, 0);
            }
            return 0;
        case VK_RIGHT:
            if (GridMode())
            {
                MoveSelection(1, 0);
            }
            return 0;
        case VK_PRIOR:
            MoveSelection(0, GridMode() ? -4 : -kSearchRows);
            return 0;
        case VK_NEXT:
            MoveSelection(0, GridMode() ? 4 : kSearchRows);
            return 0;
        case 'V':
            if (control && OpenClipboard(hwnd_))
            {
                HANDLE data = GetClipboardData(CF_UNICODETEXT);
                const auto* text = data
                    ? static_cast<const wchar_t*>(GlobalLock(data)) : nullptr;
                std::wstring pasted;
                if (text)
                {
                    pasted = text;
                    GlobalUnlock(data);
                }
                CloseClipboard();
                for (wchar_t& c : pasted)
                {
                    if (c == L'\r' || c == L'\n' || c == L'\t')
                    {
                        c = L' ';
                    }
                }
                InsertText(pasted);
            }
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_CHAR:
    {
        if (!visible_ || ime_.active) return 0;
        const wchar_t c = static_cast<wchar_t>(wParam);
        if (c == 8)
        {
            Backspace();
        }
        else if (c == 127)
        {
            // Ctrl+Backspace clears the query.
            query_.clear();
            UpdateResults();
            Place();
            Render();
        }
        else if (c >= 32)
        {
            InsertText(std::wstring(1, c));
        }
        return 0;
    }

    case kRefreshMessage:
        if (visible_ && mode_ == Mode::Start)
        {
            const float scroll = scroll_;
            catalog_.Refresh(true);
            bitmaps_.clear();
            UpdateResults();
            scroll_ = scroll;
            Scroll(0.0f);
            Place();
            Render();
        }
        return 0;

    case WM_WINDOWPOSCHANGED:
        if (mode_ == Mode::Search)
        {
            const auto* pos = reinterpret_cast<const WINDOWPOS*>(lParam);
            if (pos && (pos->flags & SWP_HIDEWINDOW))
            {
                backdrop_.Update(hwnd_, false, false, {}, 0);
            }
            else if (pos && ((pos->flags & SWP_SHOWWINDOW)
                             || !(pos->flags & SWP_NOMOVE)
                             || !(pos->flags & SWP_NOZORDER)))
            {
                backdrop_.Sync(hwnd_, false);
            }
        }
        break;

    case WM_DWMCOMPOSITIONCHANGED:
    case WM_THEMECHANGED:
    case WM_SETTINGCHANGE:
        if (message == WM_SETTINGCHANGE && wParam == SPI_SETWORKAREA) break;
        backdrop_.Update(hwnd_, false, false, {}, 0);
        RefreshTheme();
        Render();
        break;

    case WM_NCDESTROY:
    {
        backdrop_.Reset();
        HWND hwnd = hwnd_;
        hwnd_ = nullptr;
        visible_ = false;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

} // namespace ld
