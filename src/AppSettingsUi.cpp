#include "AppInternal.h"
#include "GenieEffect.h"

namespace ld
{

void App::EnsureEmojiLibraryLoaded()
{
    if (!emojiLibrary_.empty())
    {
        return;
    }

    struct EmojiSeed
    {
        const wchar_t* glyph;
        const wchar_t* label;
    };
    static constexpr EmojiSeed seeds[] =
    {
        {L"\U0001F4C1", L"文件夹"},
        {L"\U0001F4C2", L"打开文件夹"},
        {L"\U0001F4DD", L"笔记"},
        {L"\U0001F4CB", L"剪贴板"},
        {L"\U0001F4CA", L"统计"},
        {L"\U0001F4C8", L"趋势"},
        {L"\U0001F4C5", L"日历"},
        {L"\u23F0",     L"闹钟"},
        {L"\u2699\uFE0F", L"设置"},
        {L"\U0001F6E0\uFE0F", L"工具"},
        {L"\U0001F4BB", L"笔记本"},
        {L"\U0001F5A5\uFE0F", L"桌面电脑"},
        {L"\u2328\uFE0F", L"键盘"},
        {L"\U0001F310", L"网络"},
        {L"\U0001F50D", L"搜索"},
        {L"\U0001F512", L"安全锁"},
        {L"\U0001F511", L"密钥"},
        {L"\U0001F4E6", L"包裹"},
        {L"\U0001F9F0", L"工具箱"},
        {L"\U0001F4A1", L"灵感"},
        {L"\U0001F3AF", L"目标"},
        {L"\U0001F4CC", L"置顶"},
        {L"\U0001F680", L"启动"},
        {L"\u26A1",     L"闪电"},
        {L"\u2B50",     L"星标"},
        {L"\U0001F525", L"热门"},
        {L"\u2764\uFE0F", L"收藏"},
        {L"\U0001F4AC", L"聊天"},
        {L"\U0001F4E7", L"邮件"},
        {L"\U0001F4DE", L"电话"},
        {L"\U0001F514", L"通知"},
        {L"\U0001F3B5", L"音乐"},
        {L"\U0001F3A7", L"耳机"},
        {L"\U0001F3AC", L"视频"},
        {L"\U0001F4F7", L"相机"},
        {L"\U0001F3A8", L"调色盘"},
        {L"\U0001F58C\uFE0F", L"画笔"},
        {L"\U0001F3AE", L"游戏"},
        {L"\U0001F579\uFE0F", L"街机"},
        {L"\U0001F4FA", L"电视"},
        {L"\U0001F4D6", L"阅读"},
        {L"\U0001F4DA", L"书库"},
        {L"\U0001F3E0", L"主页"},
        {L"\U0001F6D2", L"购物"},
        {L"\u2708\uFE0F", L"出行"},
        {L"\U0001F697", L"汽车"},
        {L"\U0001F381", L"礼物"},
        {L"\U0001F3C6", L"成就"},
        {L"\U0001F48E", L"钻石"},
        {L"\U0001F9E0", L"思考"},
        {L"\U0001F916", L"机器人"},
        {L"\U0001F431", L"猫咪"},
        {L"\U0001F436", L"小狗"},
        {L"\U0001F340", L"四叶草"},
        {L"\u2600\uFE0F", L"晴天"},
        {L"\U0001F319", L"夜晚"},
        {L"\U0001F308", L"彩虹"},
        {L"\u2615",     L"咖啡"},
        {L"\U0001F34E", L"苹果"},
        {L"\U0001F9ED", L"指南针"},
        {L"\U0001F5C2\uFE0F", L"归档"},
        {L"\U0001F9E9", L"插件"},
        {L"\U0001F6E1\uFE0F", L"防护"},
        {L"\U0001F9F2", L"磁铁"},
    };

    for (const EmojiSeed& seed : seeds)
    {
        ComPtr<IWICBitmap> bmp = icons_.RenderEmojiIcon(seed.glyph, 128);
        if (bmp)
        {
            LibraryIconEntry entry;
            entry.label = seed.label;
            entry.emoji = seed.glyph;
            entry.icon = std::move(bmp);
            emojiLibrary_.push_back(std::move(entry));
        }
    }
}

void App::ReloadCustomIconLibrary()
{
    customIconLibrary_.clear();
    const std::wstring dir = GetIconLibraryDir();
    EnsureDirectoryExists(dir);

    struct FoundFile
    {
        std::wstring name;
        std::wstring fullPath;
        FILETIME writeTime{};
    };
    std::vector<FoundFile> found;

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE)
    {
        return;
    }

    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            continue;
        }
        const std::wstring ext = GetFileExtension(fd.cFileName);
        if (!EqualsIgnoreCase(ext, L".png")
            && !EqualsIgnoreCase(ext, L".ico")
            && !EqualsIgnoreCase(ext, L".jpg")
            && !EqualsIgnoreCase(ext, L".jpeg")
            && !EqualsIgnoreCase(ext, L".bmp")
            && !EqualsIgnoreCase(ext, L".webp")
            && !EqualsIgnoreCase(ext, L".gif"))
        {
            continue;
        }
        FoundFile item;
        item.name = fd.cFileName;
        item.fullPath = dir + L"\\" + fd.cFileName;
        item.writeTime = fd.ftLastWriteTime;
        found.push_back(std::move(item));
    }
    while (FindNextFileW(find, &fd));

    FindClose(find);

    std::sort(found.begin(), found.end(),
              [](const FoundFile& a, const FoundFile& b)
              {
                  const LONG cmp = CompareFileTime(&a.writeTime, &b.writeTime);
                  if (cmp != 0)
                  {
                      return cmp > 0;
                  }
                  return a.name < b.name;
              });

    for (const FoundFile& f : found)
    {
        ComPtr<IWICBitmap> bmp = icons_.LoadImageFile(f.fullPath, 256);
        if (bmp)
        {
            LibraryIconEntry entry;
            entry.label = GetFileStem(f.name);
            entry.filePath = f.fullPath;
            entry.icon = std::move(bmp);
            customIconLibrary_.push_back(std::move(entry));
        }
    }
}

int App::ImportFilesToIconLibrary(const std::vector<std::wstring>& paths)
{
    const std::wstring dir = GetIconLibraryDir();
    EnsureDirectoryExists(dir);

    int imported = 0;
    for (const std::wstring& path : paths)
    {
        if (path.empty() || !FileExists(path))
        {
            continue;
        }

        ComPtr<IWICBitmap> bmp = icons_.LoadImageFile(path, 256);
        if (!bmp)
        {
            bmp = icons_.Inspect(path, 256).icon;
        }
        if (!bmp)
        {
            continue;
        }

        std::wstring stem = GetFileStem(path);
        for (wchar_t& ch : stem)
        {
            if (wcschr(L"\\/:*?\"<>|", ch) != nullptr)
            {
                ch = L'_';
            }
        }
        if (stem.empty())
        {
            stem = L"icon";
        }

        std::wstring destPath = dir + L"\\" + stem + L".png";
        for (int suffix = 2; FileExists(destPath) && suffix < 1000; ++suffix)
        {
            destPath = dir + L"\\" + stem + L"_"
                + std::to_wstring(suffix) + L".png";
        }

        if (icons_.SaveToPng(bmp.Get(), destPath))
        {
            ++imported;
        }
    }

    if (imported > 0)
    {
        ReloadCustomIconLibrary();
    }
    return imported;
}

bool App::SaveBitmapToIconLibrary(IWICBitmap* bitmap,
                                  const std::wstring& preferredStem,
                                  const std::wstring& sourcePath)
{
    if (!bitmap)
    {
        return false;
    }

    const std::wstring dir = GetIconLibraryDir();
    EnsureDirectoryExists(dir);

    if (!sourcePath.empty())
    {
        const std::wstring parent = GetParentDirectory(sourcePath);
        std::wstring normParent = parent;
        while (normParent.size() > 3
               && (normParent.back() == L'\\' || normParent.back() == L'/'))
        {
            normParent.pop_back();
        }
        std::wstring normDir = dir;
        while (normDir.size() > 3
               && (normDir.back() == L'\\' || normDir.back() == L'/'))
        {
            normDir.pop_back();
        }
        if (EqualsIgnoreCase(normParent, normDir))
        {
            return true;
        }
    }

    std::wstring stem = preferredStem;
    for (wchar_t& ch : stem)
    {
        if (wcschr(L"\\/:*?\"<>|", ch) != nullptr)
        {
            ch = L'_';
        }
    }
    if (stem.empty())
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t stamp[64]{};
        swprintf_s(stamp, L"pasted_%04u%02u%02u_%02u%02u%02u",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        stem = stamp;
    }

    std::wstring destPath = dir + L"\\" + stem + L".png";
    for (int suffix = 2; FileExists(destPath) && suffix < 1000; ++suffix)
    {
        destPath = dir + L"\\" + stem + L"_"
            + std::to_wstring(suffix) + L".png";
    }

    if (!icons_.SaveToPng(bitmap, destPath))
    {
        return false;
    }

    ReloadCustomIconLibrary();
    if (settings_.form)
    {
        settings_.form->Refresh();
    }
    return true;
}

int App::ImportClipboardToIconLibrary(HWND owner)
{
    std::vector<std::wstring> filePaths;
    ComPtr<IWICBitmap> bmp = icons_.LoadImageFromClipboard(owner, 256, &filePaths);
    if (!filePaths.empty())
    {
        return ImportFilesToIconLibrary(filePaths);
    }
    return SaveBitmapToIconLibrary(bmp.Get(), std::wstring()) ? 1 : 0;
}

void App::RemoveCustomLibraryIcon(size_t index)
{
    if (index >= customIconLibrary_.size())
    {
        return;
    }
    DeleteFileIfExists(customIconLibrary_[index].filePath);
    ReloadCustomIconLibrary();
}

std::vector<std::wstring> App::PickIconLibraryFiles()
{
    const COMDLG_FILTERSPEC filters[] =
    {
        {L"图标与图片 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif)",
         L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
        {L"ICO 图标 (*.ico)", L"*.ico"},
        {L"PNG 图片 (*.png)", L"*.png"},
        {L"所有文件 (*.*)", L"*.*"},
    };
    return PickFiles(UiText(L"添加图标到图标库"), filters,
                     ARRAYSIZE(filters), true, GetIconCacheDir());
}

bool App::ShowIconLibraryPicker(HWND parentOwner,
                                ComPtr<IWICBitmap>& outIcon,
                                std::wstring& outLabel)
{
    HWND owner = (parentOwner && IsWindow(parentOwner))
        ? parentOwner : window_.Handle();
    if (!owner)
    {
        return false;
    }

    EnsureEmojiLibraryLoaded();
    ReloadCustomIconLibrary();

    int selectedEmoji = -1;
    int selectedCustom = -1;
    int activeSource = 0; // 1 = emoji, 2 = custom
    bool confirmed = false;
    bool closed = false;

    ui::Form form;

    auto commitSelection = [&]() -> bool
    {
        if (activeSource == 1 && selectedEmoji >= 0
            && selectedEmoji < static_cast<int>(emojiLibrary_.size()))
        {
            outIcon = emojiLibrary_[static_cast<size_t>(selectedEmoji)].icon;
            outLabel = config_.settings.englishLanguage
                ? std::wstring(L"Emoji")
                : emojiLibrary_[static_cast<size_t>(selectedEmoji)].label;
            return static_cast<bool>(outIcon);
        }
        if (activeSource == 2 && selectedCustom >= 0
            && selectedCustom < static_cast<int>(customIconLibrary_.size()))
        {
            outIcon = customIconLibrary_[static_cast<size_t>(selectedCustom)].icon;
            outLabel = customIconLibrary_[static_cast<size_t>(selectedCustom)].label;
            return static_cast<bool>(outIcon);
        }
        return false;
    };

    // --- Page 0: Emoji ---------------------------------------------------
    auto toGridIcons = [](const std::vector<LibraryIconEntry>& entries,
                          bool removable)
    {
        std::vector<ui::Form::GridIcon> items;
        items.reserve(entries.size());
        for (const LibraryIconEntry& e : entries)
        {
            ui::Form::GridIcon item;
            item.label = e.label;
            if (e.icon)
            {
                e.icon->AddRef();
                item.icon.Reset(e.icon.Get());
            }
            item.removable = removable;
            items.push_back(std::move(item));
        }
        return items;
    };

    form.AddPage(UiText(L"Emoji 图标"));
    form.AddSection(UiText(L"点击选择 Emoji（双击立即应用）"));
    auto& emojiGrid = form.AddIconGrid(
        UiText(L"暂无 Emoji 图标"),
        [this, toGridIcons]()
        {
            return toGridIcons(emojiLibrary_, false);
        },
        [&](size_t)
        {
            selectedCustom = -1;
            activeSource = 1;
        });
    emojiGrid.selectedGridIndex = &selectedEmoji;
    emojiGrid.onGridActivate = [&](size_t idx)
    {
        selectedEmoji = static_cast<int>(idx);
        selectedCustom = -1;
        activeSource = 1;
        if (commitSelection())
        {
            confirmed = true;
            closed = true;
        }
    };

    // --- Page 1: Custom icons --------------------------------------------
    form.AddPage(UiText(L"自定义图标"));
    form.AddSection(UiText(L"搜集的图片与 ICO"));
    auto& pickerAddAction = form.AddAction(
        UiText(L"添加图片 / ICO"), UiText(L"添加文件…"),
        [&]()
        {
            const auto picked = PickIconLibraryFiles();
            if (!picked.empty() && ImportFilesToIconLibrary(picked) > 0)
            {
                selectedCustom = customIconLibrary_.empty() ? -1 : 0;
                selectedEmoji = -1;
                activeSource = selectedCustom >= 0 ? 2 : 0;
                form.Refresh();
            }
        });
    pickerAddAction.secondaryButtonText = UiText(L"从剪贴板粘贴");
    pickerAddAction.onSecondaryButton = [&]()
    {
        if (ImportClipboardToIconLibrary(form.Handle()) > 0)
        {
            selectedCustom = customIconLibrary_.empty() ? -1 : 0;
            selectedEmoji = -1;
            activeSource = selectedCustom >= 0 ? 2 : 0;
            form.Refresh();
        }
    };
    auto& customGrid = form.AddIconGrid(
        UiText(L"暂无自定义图标"),
        [this, toGridIcons]()
        {
            return toGridIcons(customIconLibrary_, true);
        },
        [&](size_t)
        {
            selectedEmoji = -1;
            activeSource = 2;
        },
        [&](size_t idx)
        {
            RemoveCustomLibraryIcon(idx);
            if (selectedCustom >= static_cast<int>(customIconLibrary_.size()))
            {
                selectedCustom = -1;
                if (activeSource == 2)
                {
                    activeSource = 0;
                }
            }
        });
    customGrid.acceptDropHighlight = true;
    customGrid.selectedGridIndex = &selectedCustom;
    customGrid.dynamicEmptySubtext = [this]()
    {
        return std::wstring(UiText(
            L"点击上方「添加文件…」、直接拖入图片/ICO，或按 Ctrl+V 粘贴"));
    };
    customGrid.onGridActivate = [&](size_t idx)
    {
        selectedCustom = static_cast<int>(idx);
        selectedEmoji = -1;
        activeSource = 2;
        if (commitSelection())
        {
            confirmed = true;
            closed = true;
        }
    };

    form.canDropFiles = [&]() { return form.CurrentPage() == 1; };
    form.onDropFiles = [&](const std::vector<std::wstring>& dropped)
    {
        if (ImportFilesToIconLibrary(dropped) > 0)
        {
            selectedCustom = customIconLibrary_.empty() ? -1 : 0;
            selectedEmoji = -1;
            activeSource = selectedCustom >= 0 ? 2 : 0;
            form.Refresh();
        }
    };
    form.canPaste = [&]() { return form.CurrentPage() == 1; };
    form.onPaste = [&]()
    {
        if (ImportClipboardToIconLibrary(form.Handle()) > 0)
        {
            selectedCustom = customIconLibrary_.empty() ? -1 : 0;
            selectedEmoji = -1;
            activeSource = selectedCustom >= 0 ? 2 : 0;
            form.Refresh();
        }
    };

    constexpr int kBtnUse = 1;
    constexpr int kBtnCancel = 2;
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnUse, UiText(L"使用所选图标"), ui::ButtonRole::Primary);

    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnUse)
        {
            if (commitSelection())
            {
                confirmed = true;
                closed = true;
            }
        }
    };

    ui::Form::Options options;
    options.owner = owner;
    options.instance = instance_;
    options.title = UiText(L"从图标库选择");
    options.width = 560.0f;
    options.height = 500.0f;
    options.navigation = ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        return false;
    }

    const bool hadParentEnabled =
        (parentOwner && IsWindow(parentOwner))
            ? (EnableWindow(parentOwner, FALSE) == FALSE)
            : false;
    RunModal(form.Handle(), closed);
    if (parentOwner && IsWindow(parentOwner))
    {
        EnableWindow(parentOwner, hadParentEnabled ? TRUE : FALSE);
        SetForegroundWindow(parentOwner);
    }
    form.Destroy();
    if (!settingsWindowOpen_)
    {
        emojiLibrary_.clear();
        emojiLibrary_.shrink_to_fit();
        customIconLibrary_.clear();
        customIconLibrary_.shrink_to_fit();
        SetProcessWorkingSetSize(GetCurrentProcess(),
                                 static_cast<SIZE_T>(-1),
                                 static_cast<SIZE_T>(-1));
    }
    return confirmed;
}

// ---------------------------------------------------------------------------
// Dialogs (built on ui::Form, see MacUi.h)
// ---------------------------------------------------------------------------

namespace
{

/// The automatically derived gradient partner of a picked plate colour.
COLORREF DerivedColor(COLORREF top)
{
    return RGB(GetRValue(top) * 92 / 100,
               GetGValue(top) * 92 / 100,
               GetBValue(top) * 92 / 100);
}

int Percent(float value)
{
    return static_cast<int>(std::lround(value * 100.0f));
}

std::wstring FormatPercent(int value)
{
    return std::to_wstring(value) + L"%";
}

std::wstring FormatPixels(int value)
{
    return std::to_wstring(value) + L" px";
}

std::wstring FormatMillis(int value)
{
    return std::to_wstring(value) + L" ms";
}

enum : int
{
    kButtonSave = 1,
    kButtonCancel = 2,
    kButtonRestore = 3,
};

} // namespace

HICON App::AppIconHandle()
{
    if (!appIcon_)
    {
        appIcon_ = static_cast<HICON>(LoadImageW(
            instance_, L"IDI_LIGHTDOCK", IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    }
    return appIcon_;
}

IWICBitmapSource* App::AppIconBitmap()
{
    if (!appIconBitmap_ && icons_.Factory())
    {
        HICON icon = static_cast<HICON>(LoadImageW(
            instance_, L"IDI_LIGHTDOCK", IMAGE_ICON, 256, 256, 0));
        if (icon)
        {
            icons_.Factory()->CreateBitmapFromHICON(icon, &appIconBitmap_);
            DestroyIcon(icon);
        }
    }
    return appIconBitmap_.Get();
}

void App::RunModal(HWND window, const bool& closed)
{
    // Keep the dock non-interactive, but continue its frame clock while the
    // dialog owns the nested message loop. This lets the dock glide closed
    // instead of freezing in its hovered state.
    const bool previousModal = modal_;
    modal_ = true;
    mouseActive_ = false;
    WakeAnimation();

    MSG message{};
    auto lastModalFrame = std::chrono::steady_clock::now();
    while (!closed && running_ && IsWindow(window))
    {
        const DWORD modalWaitMs =
            (animating_ || needsRender_ || displayResyncPending_)
                ? static_cast<DWORD>(frameIntervalMs_)
                : INFINITE;
        MsgWaitForMultipleObjectsEx(
            0, nullptr, modalWaitMs,
            QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
            {
                running_ = false;
                break;
            }

            // ui::Form handles its own keyboard navigation.
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (!running_)
        {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const double dt = std::min(
            std::chrono::duration<double>(now - lastModalFrame).count(),
            0.05);
        lastModalFrame = now;

        // Continue recovering from RDP/display transitions even while a
        // settings or item-editor modal loop is open.
        if (displayResyncPending_)
        {
            lastDisplayCheck_ = now;
            CheckDisplayChange();
        }

        if (animating_ || needsRender_)
        {
            needsRender_ = false;
            Tick(dt);
        }
    }

    modal_ = previousModal;
    needsRender_ = true;
}

void App::ApplySettings()
{
    SyncLaunchAtStartup(config_.settings.launchAtStartup);
    SyncDirectoryWatches();
    SyncImeRawInputRegistration();
    SaveConfiguration();
    RebuildMetrics();
    WakeAnimation();
}

bool App::ShowAlert(const std::wstring& title, const std::wstring& message,
                    const wchar_t* confirm, const wchar_t* cancel)
{
    ui::Form form;
    bool closed = false;
    bool confirmed = false;

    form.AddSection();
    form.AddHeader([this]() { return AppIconBitmap(); },
                   [title]() { return title; }, {}, 44.0f);
    form.AddParagraph(message);
    if (cancel)
    {
        form.AddButton(kButtonCancel, UiText(cancel));
    }
    form.AddButton(kButtonSave, UiText(confirm), ui::ButtonRole::Primary);

    form.onButton = [&](int id)
    {
        confirmed = id == kButtonSave;
        closed = true;
    };
    form.onClose = [&]() { closed = true; };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = L"LightDock";
    options.width = 420.0f;
    options.height = 0.0f;
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        const int answer = MessageBoxW(
            window_.Handle(), message.c_str(), title.c_str(),
            cancel ? (MB_OKCANCEL | MB_ICONQUESTION) : MB_OK);
        return answer == IDOK;
    }

    RunModal(form.Handle(), closed);
    form.Destroy();
    if (!settingsWindowOpen_)
    {
        emojiLibrary_.clear();
        emojiLibrary_.shrink_to_fit();
        customIconLibrary_.clear();
        customIconLibrary_.shrink_to_fit();
        SetProcessWorkingSetSize(GetCurrentProcess(),
                                 static_cast<SIZE_T>(-1),
                                 static_cast<SIZE_T>(-1));
    }
    return confirmed;
}

// --- Dock settings ------------------------------------------------------------

void App::LoadSettingsModel(const DockSettings& s)
{
    SettingsEditor& m = settings_;
    m.hoverZoom = (s.panelMode != PanelMode::Static);
    m.edge = s.dockEdge == DockEdge::Top ? 1
        : s.dockEdge == DockEdge::Left ? 2
        : s.dockEdge == DockEdge::Right ? 3 : 0;
    m.overallScale = Percent(s.overallScale);
    m.monitorIndex = monitors_.empty()
        ? 0 : std::clamp(monitorIndex_, 0, static_cast<int>(monitors_.size()) - 1);
    m.languageIndex = s.englishLanguage ? 1 : 0;

    m.magnify = static_cast<int>(std::lround(s.magnification * 10.0f));
    m.autoHide = s.autoHide;
    m.dockMode = s.floatingMode ? 2 : (s.autoHide ? 1 : 0);
    m.dockPositionPercent = static_cast<int>(
        std::lround(std::clamp(s.dockPosition, 0.0f, 1.0f) * 100.0f));
    m.dockEdgeOffset = std::clamp(s.dockEdgeOffset, 0, 160);
    m.autoHideDelay = s.autoHideDelayMs;
    m.autoHideSpeed = s.autoHideAnimationMs;
    m.hideIndicatorColor = ColorRefOf(s.hideIndicatorColor, RGB(255, 255, 255));
    m.hideIndicatorOpacity = Percent(s.hideIndicatorOpacity);
    m.notifyAttention = s.notifyAttention;
    m.showUnreadBadges = s.showUnreadBadges;
    m.multiWindowDots = s.multiWindowDots;
    m.liquidGlassRim = s.liquidGlassRim;
    m.showOverFullscreen = s.showOverFullscreen;
    m.fullscreenExclusions = s.fullscreenExclusions;
    m.genieMinimize = s.genieMinimize;
    m.searchHotkey = s.searchHotkey;
    m.blockBottomTaskbar = s.blockBottomTaskbar;
    m.trayCornerHotzone = s.trayCornerHotzone;
    m.launchAtStartup = s.launchAtStartup;
    m.startButtonAction = s.startButtonSystemMenu ? 1 : 0;

    m.frostedGlass = s.frostedGlass;
    m.backgroundOpacity = Percent(s.backgroundOpacity);
    m.dockCorner = static_cast<int>(std::lround(s.cornerRadius));
    m.gradient = !s.backgroundBottom.empty();
    m.topColor = ColorRefOf(s.backgroundTop, RGB(255, 255, 255));
    m.bottomColor = ColorRefOf(s.backgroundBottom, RGB(255, 255, 255));

    m.plateCorner = static_cast<int>(std::lround(s.backdrop.cornerRadius));
    m.plateScale = Percent(s.backdrop.iconScale);
    m.plateOpacity = Percent(s.backdrop.opacity);
    m.plateTopColor = ColorRefOf(s.backdrop.top, RGB(0xBA, 0xBA, 0xBA));
    m.plateCustomBottom = s.backdrop.customBottom;
    m.plateGradientStyle = std::clamp(s.backdrop.gradientStyle, 0, 5);
    m.plateBottomColor = ColorRefOf(s.backdrop.bottom, RGB(0x67, 0x6E, 0x76));

    m.strokeWidth = static_cast<int>(std::lround(s.backdrop.strokeWidth * 10.0f));
    m.strokeColor = ColorRefOf(s.backdrop.strokeColor, RGB(255, 255, 255));
    m.strokeOpacity = Percent(s.backdrop.strokeOpacity);

    m.tooltipOpacity = Percent(s.tooltipOpacity);
    m.tooltipFade = static_cast<int>(std::lround(s.tooltipFadeSeconds * 1000.0f));
    m.tooltipScale = Percent(s.tooltipScale);
    m.tooltipCorner = static_cast<int>(std::lround(s.tooltipCornerRadius));
}

void App::PreviewSettings()
{
    const SettingsEditor& m = settings_;
    DockSettings& s = config_.settings;

    const DockEdge previousEdge = s.dockEdge;
    s.panelMode = m.hoverZoom ? PanelMode::Elastic : PanelMode::Static;
    s.dockEdge = m.edge == 1 ? DockEdge::Top
        : m.edge == 2 ? DockEdge::Left
        : m.edge == 3 ? DockEdge::Right : DockEdge::Bottom;
    const bool edgeChanged = s.dockEdge != previousEdge;

    // Keep the legacy base icon size fixed. Overall size is the only
    // dock-wide sizing control exposed to users.
    s.iconSize = 50;

    s.overallScale = static_cast<float>(m.overallScale) / 100.0f;
    if (m.monitorIndex >= 0
        && static_cast<size_t>(m.monitorIndex) < monitors_.size()
        && m.monitorIndex != monitorIndex_)
    {
        window_.RemoveAppBarReservation();
        monitorIndex_ = m.monitorIndex;
        s.monitor = monitors_[static_cast<size_t>(m.monitorIndex)].device;
        DetectRefreshRate();
        window_.SetDpi(DockWindow::QueryMonitorDpi(
            monitors_[static_cast<size_t>(m.monitorIndex)].handle,
            window_.Handle()));
    }
    else if (edgeChanged)
    {
        window_.RemoveAppBarReservation();
    }
    const bool newEnglish = (m.languageIndex == 1);
    if (s.englishLanguage != newEnglish)
    {
        s.englishLanguage = newEnglish;
        for (auto& item : items_)
        {
            if (item->kind == DockItemKind::StartButton)
                item->name = UiText(L"开始");
            else if (item->kind == DockItemKind::SearchButton)
                item->name = UiText(L"搜索");
            else if (item->kind == DockItemKind::SystemSettings)
                item->name = UiText(L"系统设置");
            else if (item->kind == DockItemKind::SystemTray)
                item->name = UiText(L"控制中心");
            else if (item->kind == DockItemKind::FileExplorer)
                item->name = UiText(L"文件浏览器");
            else if (item->kind == DockItemKind::ImeSwitcher)
                item->name = UiText(L"输入法");
        }
        clockDay_ = -1;
        RefreshClock();
        RefreshTrash(true);
    }

    const bool oldFloating = s.floatingMode;
    const float oldDockPosition = s.dockPosition;
    const int oldDockEdgeOffset = s.dockEdgeOffset;
    s.autoHide = (m.dockMode == 1);
    s.floatingMode = (m.dockMode == 2);
    s.dockPosition = std::clamp(static_cast<float>(m.dockPositionPercent) / 100.0f,
                                0.0f, 1.0f);
    s.dockEdgeOffset = std::clamp(m.dockEdgeOffset, 0, 160);
    if (oldFloating != s.floatingMode
        || std::fabs(oldDockPosition - s.dockPosition) > 0.0001f
        || oldDockEdgeOffset != s.dockEdgeOffset)
    {
        RepositionWindow();
    }
    s.autoHideDelayMs = m.autoHideDelay;
    s.autoHideAnimationMs = m.autoHideSpeed;
    s.hideIndicatorColor = HexOf(m.hideIndicatorColor);
    s.hideIndicatorOpacity = static_cast<float>(m.hideIndicatorOpacity) / 100.0f;
    s.notifyAttention = m.notifyAttention;
    const bool unreadChanged = (s.showUnreadBadges != m.showUnreadBadges);
    s.showUnreadBadges = m.showUnreadBadges;
    if (unreadChanged)
    {
        SyncDirectoryWatches();
        UpdateUnreadBadges();
        if (s.showUnreadBadges)
        {
            lastToastPoll_ = std::chrono::steady_clock::now();
            PollToasts();
        }
    }
    s.multiWindowDots = false;
    s.liquidGlassRim = m.liquidGlassRim;
    s.showOverFullscreen = m.showOverFullscreen;
    s.fullscreenExclusions = m.fullscreenExclusions;
    s.genieMinimize = m.genieMinimize;
    s.searchHotkey = m.searchHotkey;
    ApplySearchHotkeySetting();
    if (s.genieMinimize)
    {
        GenieEffect::SetSystemMinimizeAnimation(false);
        GenieEffect::SetMinimizeInterceptHook(
            true, window_.Handle(), DockWindow::kGenieMinimizeRequest);
    }
    else
    {
        GenieEffect::SetMinimizeInterceptHook(false, nullptr, 0);
        GenieEffect::ClearCache();
        GenieEffect::RestoreSystemMinimizeAnimation();
    }
    s.blockBottomTaskbar = m.blockBottomTaskbar;
    s.trayCornerHotzone = m.trayCornerHotzone;
    s.launchAtStartup = m.launchAtStartup;
    s.startButtonSystemMenu = (m.startButtonAction == 1);
    if (!s.notifyAttention)
    {
        for (auto& item : items_)
        {
            item->hasAttention = false;
            item->attentionBounceActive = false;
            item->attentionBounceElapsed = 0.0;
        }
    }
    s.magnification = static_cast<float>(m.magnify) / 10.0f;
    s.cornerRadius = static_cast<float>(m.dockCorner);
    s.tooltipScale = static_cast<float>(m.tooltipScale) / 100.0f;
    s.tooltipCornerRadius = static_cast<float>(m.tooltipCorner);

    IconBackdrop& backdrop = s.backdrop;
    backdrop.cornerRadius = static_cast<float>(m.plateCorner);
    backdrop.iconScale = static_cast<float>(m.plateScale) / 100.0f;
    backdrop.opacity = static_cast<float>(m.plateOpacity) / 100.0f;
    backdrop.top = HexOf(m.plateTopColor);
    backdrop.customBottom = m.plateCustomBottom;
    backdrop.gradientStyle = std::clamp(m.plateGradientStyle, 0, 5);
    backdrop.bottom = HexOf(m.plateBottomColor);
    backdrop.strokeWidth = static_cast<float>(m.strokeWidth) / 10.0f;
    backdrop.strokeColor = HexOf(m.strokeColor);
    backdrop.strokeOpacity = static_cast<float>(m.strokeOpacity) / 100.0f;

    // The first colour is the solid panel colour even when the gradient
    // switch is off. Only the second stop is cleared in solid mode.
    s.backgroundTop = HexOf(m.topColor);
    s.backgroundBottom = m.gradient ? HexOf(m.bottomColor) : std::wstring();
    s.frostedGlass = m.frostedGlass;
    s.backgroundOpacity = static_cast<float>(m.backgroundOpacity) / 100.0f;
    s.tooltipOpacity = static_cast<float>(m.tooltipOpacity) / 100.0f;
    s.tooltipFadeSeconds = static_cast<float>(m.tooltipFade) / 1000.0f;

    UpdateBottomTaskbarBlocking();
    RebuildMetrics();
    CheckFullscreen();

    // The settings window runs its own modal loop; paint synchronously so
    // every change shows up on the dock immediately.
    Render();
    WakeAnimation();
}

void App::ShowSearchSettings()
{
    SearchOptions draft = config_.search;
    bool saved = false, closed = false;
    ui::Form form;
    form.AddPage(UiText(L"搜索结果"));
    form.AddSection(UiText(L"网页搜索"),
        UiText(L"开启联网建议后，输入停顿时会将关键词发送给所选引擎。关闭后仅在打开网页搜索时发送。"));
    form.AddChoice(UiText(L"搜索引擎"), &draft.engine, {L"Google", L"Bing", UiText(L"百度")});
    form.AddSwitch(UiText(L"网页搜索"), &draft.web);
    form.AddSwitch(UiText(L"联网建议"), &draft.suggestions);
    form.AddSection(UiText(L"本机结果"));
    form.AddSwitch(UiText(L"应用"), &draft.apps);
    for (size_t i = 0; i < kFileKinds; ++i)
        form.AddSwitch(UiText(GroupTitle(static_cast<FileKind>(i))), &draft.types[i]);

    const int privacy = form.AddPage(UiText(L"搜索隐私"));
    const auto add = [&](const std::wstring& path) {
        const auto dir = SearchDirectory(path);
        if (dir.empty() || !IsDirectoryPath(dir)) return;
        if (std::none_of(draft.excluded.begin(), draft.excluded.end(),
            [&](const auto& item) { return EqualsIgnoreCase(dir, item); }))
            draft.excluded.insert(draft.excluded.begin(), dir);
    };
    form.AddSection(UiText(L"排除位置"),
        UiText(L"拖入文件夹或磁盘即可排除整个目录。保存后在后台更新索引，移除条目可恢复搜索。"));
    form.AddAction(UiText(L"文件夹或磁盘"), UiText(L"添加…"), [&] {
        const auto picked = PickFolder(UiText(L"选择文件夹或磁盘"));
        if (!picked.empty()) { add(picked); form.Refresh(); }
    });
    form.canDropFiles = [&] { return form.CurrentPage() == privacy; };
    form.onDropFiles = [&](const std::vector<std::wstring>& paths) {
        if (form.CurrentPage() != privacy) return;
        for (const auto& path : paths) add(path);
        form.Refresh();
    };
    form.AddSection({}, UiText(L"隐藏项目、系统属性项目及其他用户目录始终跳过。排除位置仅影响本机文件搜索。"));
    form.AddItemList(UiText(L"拖入文件夹或磁盘"), [&] {
        std::vector<ui::Form::ListItem> rows;
        for (const auto& path : draft.excluded)
        {
            ui::Form::ListItem row;
            row.title = path.size() == 3 ? path : GetFileName(path);
            row.subtitle = path.size() == 3 ? UiText(L"整个磁盘") : path;
            rows.push_back(std::move(row));
        }
        return rows;
    }, [&](size_t i) {
        if (i < draft.excluded.size()) draft.excluded.erase(draft.excluded.begin() + i);
    });
    form.AddButton(kButtonRestore, UiText(L"恢复默认值"), ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);
    form.onClose = [&] { closed = true; };
    form.onButton = [&](int id) {
        if (id == kButtonRestore)
        {
            if (form.CurrentPage() == privacy) draft.excluded = SystemExclusions();
            else
            {
                auto keep = std::move(draft.excluded);
                draft = SearchOptions{};
                draft.excluded = std::move(keep);
            }
            form.Refresh();
            return;
        }
        saved = id == kButtonSave;
        closed = true;
    };
    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"聚焦搜索");
    options.width = 560;
    options.height = 680;
    options.navigation = ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();
    if (!form.Create(options)) return;
    RunModal(form.Handle(), closed);
    form.Destroy();
    if (saved)
    {
        config_.search = std::move(draft);
        SaveConfiguration();
        launcher_.ConfigureSearch(config_.search);
    }
}

void App::ShowDownloadsSettings()
{
    int draftDisplay = config_.settings.downloadDisplay;
    bool draftStackPaper = config_.settings.downloadStackPaper;
    std::vector<std::wstring> draftFolders = config_.settings.downloadFolders;
    if (draftFolders.empty() && !DownloadsPath().empty())
    {
        draftFolders.push_back(DownloadsPath());
    }

    bool saved = false;
    bool closed = false;
    ui::Form form;
    form.AddPage(UiText(L"下载图标"));
    form.AddSection(UiText(L"图标样式"));
    form.AddChoice(UiText(L"显示方式"), &draftDisplay,
                   {UiText(L"系统图标"), UiText(L"最新文件"), UiText(L"文件堆栈")});
    form.AddSwitch(UiText(L"堆叠纸张底衬"), &draftStackPaper,
                   UiText(L"文件堆栈模式下在图标后显示折角纸张底衬"))
        .visible = [&]() { return draftDisplay == 2; };

    const auto addFolder = [&](const std::wstring& rawPath)
    {
        const std::wstring path = NormalizeFolderPath(rawPath);
        if (path.empty() || !IsDirectoryPath(path))
        {
            return;
        }
        if (std::none_of(draftFolders.begin(), draftFolders.end(),
                         [&](const std::wstring& existing)
                         {
                             return EqualsIgnoreCase(existing, path);
                         }))
        {
            draftFolders.push_back(path);
        }
    };

    form.AddSection(UiText(L"监控文件夹"),
                    UiText(L"拖入文件夹或点击“添加…”即可加入下载来源；至少保留一个文件夹。"));
    form.AddAction(UiText(L"下载文件夹"), UiText(L"添加…"), [&]()
    {
        const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
        if (!picked.empty())
        {
            addFolder(picked);
            form.Refresh();
        }
    });
    form.canDropFiles = []() { return true; };
    form.onDropFiles = [&](const std::vector<std::wstring>& paths)
    {
        for (const std::wstring& path : paths)
        {
            addFolder(path);
        }
        form.Refresh();
    };
    form.AddItemList(UiText(L"拖入文件夹或点击“添加…”"), [&]()
    {
        std::vector<ui::Form::ListItem> rows;
        for (const std::wstring& path : draftFolders)
        {
            ui::Form::ListItem row;
            const std::wstring name = GetFileName(path);
            row.title = name.empty() ? path : name;
            row.subtitle = path;
            rows.push_back(std::move(row));
        }
        return rows;
    }, [&](size_t i)
    {
        if (draftFolders.size() > 1 && i < draftFolders.size())
        {
            draftFolders.erase(draftFolders.begin() + i);
            form.Refresh();
        }
    });

    form.AddButton(kButtonRestore, UiText(L"恢复默认值"), ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);
    form.onChange = [&](ui::Form::Control& control)
    {
        if (control.kind == ui::Form::Kind::Choice)
        {
            form.Refresh();
        }
    };
    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kButtonRestore)
        {
            draftDisplay = 2;
            draftStackPaper = true;
            draftFolders.clear();
            if (!DownloadsPath().empty())
            {
                draftFolders.push_back(DownloadsPath());
            }
            form.Refresh();
            return;
        }
        saved = id == kButtonSave;
        closed = true;
    };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"下载图标设置");
    options.width = 520.0f;
    options.height = 520.0f;
    options.navigation = ui::Navigation::None;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();
    if (!form.Create(options))
    {
        return;
    }
    RunModal(form.Handle(), closed);
    form.Destroy();
    if (saved)
    {
        config_.settings.downloadDisplay = draftDisplay;
        config_.settings.downloadStackPaper = draftStackPaper;
        if (!draftFolders.empty())
        {
            config_.settings.downloadFolders = std::move(draftFolders);
        }
        previewFolders_.clear();
        SyncDirectoryWatches();
        RefreshDownloadStack();
        SaveConfiguration();
        Render();
    }
}

bool App::ShowSettings(int initialPage)
{
    RefreshMonitors();
    EnsureEmojiLibraryLoaded();
    ReloadCustomIconLibrary();

    settings_ = SettingsEditor{};
    settings_.original = config_.settings;
    LoadSettingsModel(config_.settings);

    settings_.form = std::make_unique<ui::Form>();
    ui::Form& form = *settings_.form;
    SettingsEditor& m = settings_;

    // --- 1. General ----------------------------------------------------------
    form.AddPage(UiText(L"通用"), 0xE713, D2D1::ColorF(0x8E8E93));
    form.AddSection(L"Dock");
    form.AddChoice(UiText(L"停靠位置"), &m.edge,
                   {UiText(L"底部"), UiText(L"顶部"),
                    UiText(L"左侧（竖排）"), UiText(L"右侧（竖排）")});
    form.AddSlider(UiText(L"整体大小"), &m.overallScale, 50, 150, FormatPercent);
    form.AddSwitch(UiText(L"悬停放大"), &m.hoverZoom);
    form.AddSlider(UiText(L"放大倍率"), &m.magnify, 10, 25, [](int value)
    {
        wchar_t text[16];
        swprintf(text, 16, L"%.1f×", static_cast<double>(value) / 10.0);
        return std::wstring(text);
    }).visible = [this]() { return settings_.hoverZoom; };

    form.AddSection(UiText(L"行为与系统"));
    form.AddChoice(UiText(L"停靠模式"), &m.dockMode,
                   {UiText(L"固定停靠"), UiText(L"自动隐藏"), UiText(L"悬浮滑动")});
    {
        auto& posCtrl = form.AddSlider(
            UiText(L"沿边缘位置"), &m.dockPositionPercent, 0, 100, FormatPercent, 1);
        posCtrl.indent = 1;
        posCtrl.visible = [this]() { return settings_.dockMode == 2; };
        auto& offCtrl = form.AddSlider(
            UiText(L"离边缘距离"), &m.dockEdgeOffset, 0, 160,
            [](int value) { return std::to_wstring(value) + L" px"; }, 2);
        offCtrl.indent = 1;
        offCtrl.visible = [this]() { return settings_.dockMode == 2; };
    }
    {
        auto& ahDisc = form.AddDisclosure(
            UiText(L"自动隐藏细节"), &m.autoHideDetailsExpanded);
        ahDisc.visible = [this]() { return settings_.dockMode == 1; };
        auto ahExpanded = [this]()
        {
            return settings_.dockMode == 1 && settings_.autoHideDetailsExpanded;
        };
        auto& delayCtrl = form.AddSlider(UiText(L"收回延迟"), &m.autoHideDelay,
                                         0, 5000, FormatMillis, 50);
        delayCtrl.indent = 1;
        delayCtrl.visible = ahExpanded;
        auto& speedCtrl = form.AddSlider(UiText(L"动画时长"), &m.autoHideSpeed,
                                         0, 1000, FormatMillis, 10);
        speedCtrl.indent = 1;
        speedCtrl.visible = ahExpanded;
        auto& indColorCtrl = form.AddColor(
            UiText(L"提示条颜色"), &m.hideIndicatorColor,
            [this]() { return HexOf(settings_.hideIndicatorColor); });
        indColorCtrl.indent = 1;
        indColorCtrl.visible = ahExpanded;
        auto& indOpacityCtrl = form.AddSlider(
            UiText(L"提示条不透明度"), &m.hideIndicatorOpacity,
            0, 100, FormatPercent);
        indOpacityCtrl.indent = 1;
        indOpacityCtrl.visible = ahExpanded;
    }
    form.AddSwitch(UiText(L"消息提醒"), &m.notifyAttention,
                   UiText(L"有新消息时图标弹跳并显示未读红点"));
    form.AddSwitch(UiText(L"未读数字角标"), &m.showUnreadBadges,
                   UiText(L"显示即时通讯软件及系统通知未读数（忽略浏览器网页未读）"));
    form.AddSwitch(UiText(L"液态玻璃边缘高光"), &m.liquidGlassRim,
                   UiText(L"为 Dock 面板叠加方向性高光与内发光折射边缘"));
    form.AddSwitch(UiText(L"全屏应用上方呼出 Dock"), &m.showOverFullscreen,
                   UiText(L"全屏播放或游戏时，鼠标在屏幕边缘短暂停留可临时呼出 Dock"));
    form.AddEdit(UiText(L"全屏排除应用"), &m.fullscreenExclusions,
                 UiText(L"逗号分隔进程名（如 DingTalk.exe）；开启自动隐藏时这些应用全屏仍保持底部横条前置"));
    form.AddSwitch(UiText(L"窗口最小化神奇效果"), &m.genieMinimize,
                   UiText(L"最小化窗口时播放吸入对应 Dock 图标的 Genie 动画"));
    auto& hotkeyCtrl = form.AddAction(
        UiText(L"搜索快捷键"), UiText(L"修改…"),
        [this]()
        {
            // Capture a global shortcut combo using a tiny keyboard hook.
            std::wstring captured = settings_.searchHotkey;
            bool done = false;
            bool saved = false;

            struct CaptureState
            {
                std::wstring* out = nullptr;
                bool* done = nullptr;
                bool* saved = nullptr;
                ui::Form* form = nullptr;
                HWND hwnd = nullptr;
                bool winDown = false;
                bool ctrlDown = false;
                bool altDown = false;
                bool shiftDown = false;
            };
            static CaptureState sCap;
            sCap = {&captured, &done, &saved, nullptr, nullptr,
                    (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
                        || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0,
                    (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0,
                    (GetAsyncKeyState(VK_MENU) & 0x8000) != 0,
                    (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0};

            static auto capProc = +[](int code, WPARAM wParam, LPARAM lParam) -> LRESULT
            {
                if (code == HC_ACTION && lParam && sCap.out && sCap.done
                    && !*sCap.done)
                {
                    const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
                    if ((kb->flags & LLKHF_INJECTED) != 0)
                    {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
                    const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
                    const DWORD vk = kb->vkCode;

                    if (vk == VK_LWIN || vk == VK_RWIN)
                    {
                        if (isDown) sCap.winDown = true;
                        else if (isUp) sCap.winDown = false;
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)
                    {
                        if (isDown) sCap.ctrlDown = true;
                        else if (isUp) sCap.ctrlDown = false;
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU)
                    {
                        if (isDown) sCap.altDown = true;
                        else if (isUp) sCap.altDown = false;
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }
                    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)
                    {
                        if (isDown) sCap.shiftDown = true;
                        else if (isUp) sCap.shiftDown = false;
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }

                    if (!isDown)
                    {
                        return CallNextHookEx(nullptr, code, wParam, lParam);
                    }

                    if (vk == VK_ESCAPE)
                    {
                        *sCap.done = true;
                        if (sCap.hwnd)
                        {
                            PostMessageW(sCap.hwnd, WM_NULL, 0, 0);
                        }
                        return 1;
                    }

                    const bool winDown = sCap.winDown
                        || (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
                        || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                    const bool ctrlDown = sCap.ctrlDown
                        || (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    const bool altDown = sCap.altDown
                        || (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                    const bool shiftDown = sCap.shiftDown
                        || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (!winDown && !ctrlDown && !altDown && !shiftDown)
                    {
                        return 1;
                    }

                    std::wstring keyName;
                    if (vk == VK_SPACE) keyName = L"Space";
                    else if (vk == VK_TAB) keyName = L"Tab";
                    else if (vk == VK_RETURN) keyName = L"Enter";
                    else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))
                        keyName = std::wstring(1, static_cast<wchar_t>(vk));
                    else if (vk >= VK_F1 && vk <= VK_F12)
                        keyName = L"F" + std::to_wstring(vk - VK_F1 + 1);
                    if (!keyName.empty())
                    {
                        std::wstring combo;
                        if (winDown) combo += L"Win+";
                        if (ctrlDown) combo += L"Ctrl+";
                        if (altDown) combo += L"Alt+";
                        if (shiftDown) combo += L"Shift+";
                        combo += keyName;
                        *sCap.out = combo;
                        *sCap.saved = true;
                        *sCap.done = true;
                        if (winDown)
                        {
                            keybd_event(0xE8, 0, 0, 0);
                            keybd_event(0xE8, 0, KEYEVENTF_KEYUP, 0);
                        }
                        if (sCap.hwnd)
                        {
                            PostMessageW(sCap.hwnd, WM_NULL, 0, 0);
                        }
                        return 1;
                    }
                }
                return CallNextHookEx(nullptr, code, wParam, lParam);
            };

            ui::Form capForm;
            capForm.AddPage(UiText(L"设置搜索快捷键"));
            capForm.AddSection();
            capForm.AddParagraph(UiText(L"请按下新的组合键（如 Win+F、Alt+Space、Ctrl+K）"));
            capForm.AddButton(2, UiText(L"默认"), ui::ButtonRole::Normal, true);
            capForm.AddButton(1, UiText(L"取消"));
            capForm.onClose = [&]() { done = true; };
            capForm.onButton = [&](int id)
            {
                if (id == 2)
                {
                    captured = L"Win+F";
                    saved = true;
                }
                done = true;
            };

            ui::Form::Options opts;
            opts.owner = settings_.form ? settings_.form->Handle() : window_.Handle();
            opts.instance = instance_;
            opts.title = UiText(L"设置搜索快捷键");
            opts.width = 400.0f;
            opts.height = 175.0f;
            opts.icon = AppIconHandle();
            opts.center = CurrentWorkArea();

            // Temporarily pause the active hotkey hook during capture.
            config_.settings.searchHotkey.clear();
            ApplySearchHotkeySetting();

            if (capForm.Create(opts))
            {
                sCap.form = &capForm;
                sCap.hwnd = capForm.Handle();
                HHOOK hook = SetWindowsHookExW(
                    WH_KEYBOARD_LL, capProc, GetModuleHandleW(nullptr), 0);
                RunModal(capForm.Handle(), done);
                if (hook) UnhookWindowsHookEx(hook);
                capForm.Destroy();
            }

            if (saved)
            {
                settings_.searchHotkey = captured;
            }
            config_.settings.searchHotkey = settings_.searchHotkey;
            ApplySearchHotkeySetting();
            if (settings_.form)
            {
                settings_.form->Refresh();
            }
        });
    hotkeyCtrl.secondaryButtonText = UiText(L"清除");
    hotkeyCtrl.onSecondaryButton = [this]()
    {
        settings_.searchHotkey.clear();
        config_.settings.searchHotkey.clear();
        ApplySearchHotkeySetting();
        if (settings_.form)
        {
            settings_.form->Refresh();
        }
    };
    hotkeyCtrl.dynamicLabel = [this]() -> std::wstring
    {
        const std::wstring base = UiText(L"搜索快捷键");
        const std::wstring val = settings_.searchHotkey.empty()
            ? std::wstring(UiText(L"未设置"))
            : settings_.searchHotkey;
        return base + L"  (" + val + L")";
    };
    form.AddSwitch(UiText(L"隐藏系统任务栏"), &m.blockBottomTaskbar,
                   UiText(L"隐藏当前屏幕底部的 Windows 任务栏，退出后自动恢复"));
    form.AddSwitch(UiText(L"右下角呼出托盘"), &m.trayCornerHotzone,
                   UiText(L"鼠标移至屏幕右下角自动临时显示托盘"))
        .visible = [this]() { return settings_.blockBottomTaskbar; };
    form.AddChoice(UiText(L"Win 图标点击"), &m.startButtonAction,
                   {UiText(L"Dock 开始菜单"), UiText(L"系统开始菜单")});
    form.AddSwitch(UiText(L"开机启动"), &m.launchAtStartup,
                   UiText(L"登录 Windows 时自动启动 LightDock"));

    form.AddSection(UiText(L"显示与语言"));
    if (!monitors_.empty())
    {
        std::vector<std::wstring> monitorLabels;
        monitorLabels.reserve(monitors_.size());
        for (size_t i = 0; i < monitors_.size(); ++i)
        {
            std::wstring label = std::wstring(UiText(L"显示器 "))
                + std::to_wstring(i + 1);
            if (monitors_[i].primary)
            {
                label += UiText(L"（主显示器）");
            }
            monitorLabels.push_back(std::move(label));
        }
        form.AddChoice(UiText(L"所在显示器"), &m.monitorIndex,
                       std::move(monitorLabels));
    }
    form.AddChoice(UiText(L"界面语言"), &m.languageIndex,
                   {L"简体中文", L"English"});

    // --- 2. Appearance (Dock background + Default icon background + Details) -
    form.AddPage(UiText(L"外观"), 0xE790, D2D1::ColorF(0x0A84FF));
    form.AddSection(UiText(L"停靠栏背景"));
    form.AddSwitch(UiText(L"毛玻璃"), &m.frostedGlass);
    form.AddColor(UiText(L"背景颜色"), &m.topColor,
                  [this]() { return HexOf(settings_.topColor); });
    form.AddSwitch(UiText(L"启用渐变"), &m.gradient);
    form.AddColor(UiText(L"渐变底部颜色"), &m.bottomColor,
                  [this]() { return HexOf(settings_.bottomColor); })
        .visible = [this]() { return settings_.gradient; };
    form.AddSlider(UiText(L"不透明度"), &m.backgroundOpacity, 10, 100,
                   FormatPercent);
    form.AddSlider(UiText(L"圆角"), &m.dockCorner, 0, 48, FormatPixels);

    form.AddSection(
        UiText(L"图标背景"),
        UiText(L"未单独自定义的图标默认使用此样式；可在图标右键“图标配置…”中覆盖。"));
    form.AddSlider(UiText(L"圆角"), &m.plateCorner, 0, 28, FormatPixels);
    form.AddSlider(UiText(L"图标缩放"), &m.plateScale, 50, 150, FormatPercent);
    form.AddChoice(UiText(L"渐变样式"), &m.plateGradientStyle,
                   {UiText(L"垂直渐变"), UiText(L"水平渐变"), UiText(L"对角渐变"),
                    UiText(L"底部光晕"), UiText(L"中心光晕"), UiText(L"纯色")});
    form.AddColor(UiText(L"顶部颜色"), &m.plateTopColor,
                  [this]() { return HexOf(settings_.plateTopColor); });
    form.AddSwitch(UiText(L"自定义第二颜色"), &m.plateCustomBottom)
        .visible = [this]() { return settings_.plateGradientStyle != 5; };
    form.AddColor(UiText(L"底部颜色"), &m.plateBottomColor,
                  [this]() { return HexOf(settings_.plateBottomColor); })
        .visible = [this]()
        {
            return settings_.plateGradientStyle != 5 && settings_.plateCustomBottom;
        };
    form.AddSlider(UiText(L"不透明度"), &m.plateOpacity, 0, 100, FormatPercent);

    form.AddSection(UiText(L"细节调整"));
    {
        form.AddDisclosure(UiText(L"图标轮廓"), &m.borderDetailsExpanded);
        auto borderExp = [this]() { return settings_.borderDetailsExpanded; };
        auto& swCtrl = form.AddSlider(UiText(L"轮廓粗细"), &m.strokeWidth, 0, 40,
            [](int value)
            {
                wchar_t text[16];
                swprintf(text, 16, L"%.1f px", static_cast<double>(value) / 10.0);
                return std::wstring(text);
            });
        swCtrl.indent = 1;
        swCtrl.visible = borderExp;
        auto& scCtrl = form.AddColor(
            UiText(L"轮廓颜色"), &m.strokeColor,
            [this]() { return HexOf(settings_.strokeColor); });
        scCtrl.indent = 1;
        scCtrl.visible = borderExp;
        auto& soCtrl = form.AddSlider(UiText(L"轮廓不透明度"), &m.strokeOpacity,
                                      0, 100, FormatPercent);
        soCtrl.indent = 1;
        soCtrl.visible = borderExp;
    }
    {
        form.AddDisclosure(UiText(L"悬停标签"), &m.tooltipDetailsExpanded);
        auto tipExp = [this]() { return settings_.tooltipDetailsExpanded; };
        auto& tsCtrl = form.AddSlider(UiText(L"标签大小"), &m.tooltipScale,
                                      50, 188, FormatPercent);
        tsCtrl.indent = 1;
        tsCtrl.visible = tipExp;
        auto& toCtrl = form.AddSlider(UiText(L"不透明度"), &m.tooltipOpacity,
                                      10, 100, FormatPercent);
        toCtrl.indent = 1;
        toCtrl.visible = tipExp;
        auto& tcCtrl = form.AddSlider(UiText(L"圆角"), &m.tooltipCorner,
                                      0, 40, FormatPixels);
        tcCtrl.indent = 1;
        tcCtrl.visible = tipExp;
        auto& tfCtrl = form.AddSlider(UiText(L"淡入淡出时长"), &m.tooltipFade,
                                      50, 1000, FormatMillis, 10);
        tfCtrl.indent = 1;
        tfCtrl.visible = tipExp;
    }

    // --- 3. Icon Library -----------------------------------------------------
    form.AddPage(UiText(L"图标库"), 0xE8B9, D2D1::ColorF(0xFF9500));
    form.AddSection(
        UiText(L"自定义图标"),
        UiText(L"支持 PNG、ICO、JPG、BMP、WebP，可直接拖入或按 Ctrl+V 粘贴添加；悬停图标右上角可删除。"));
    auto& libAddAction = form.AddAction(
        UiText(L"添加图片 / ICO"), UiText(L"添加文件…"),
        [this]()
        {
            const auto picked = PickIconLibraryFiles();
            if (!picked.empty() && ImportFilesToIconLibrary(picked) > 0
                && settings_.form)
            {
                settings_.form->Refresh();
            }
        });
    libAddAction.secondaryButtonText = UiText(L"打开图标库");
    libAddAction.onSecondaryButton = []()
    {
        const std::wstring dir = GetIconLibraryDir();
        EnsureDirectoryExists(dir);
        ShellExecuteW(nullptr, L"open", dir.c_str(),
                      nullptr, nullptr, SW_SHOWNORMAL);
    };
    auto toLibGrid = [](const std::vector<LibraryIconEntry>& entries,
                        bool removable)
    {
        std::vector<ui::Form::GridIcon> items;
        items.reserve(entries.size());
        for (const LibraryIconEntry& e : entries)
        {
            ui::Form::GridIcon item;
            item.label = e.label;
            if (e.icon)
            {
                e.icon->AddRef();
                item.icon.Reset(e.icon.Get());
            }
            item.removable = removable;
            items.push_back(std::move(item));
        }
        return items;
    };

    auto& customLibGrid = form.AddIconGrid(
        UiText(L"暂无自定义图标"),
        [this, toLibGrid]()
        {
            return toLibGrid(customIconLibrary_, true);
        },
        {},
        [this](size_t idx)
        {
            RemoveCustomLibraryIcon(idx);
        });
    customLibGrid.acceptDropHighlight = true;
    customLibGrid.dynamicEmptySubtext = [this]()
    {
        return std::wstring(UiText(
            L"点击上方「添加文件…」、直接拖入图片/ICO，或按 Ctrl+V 粘贴"));
    };

    form.AddSection(
        UiText(L"内置 Emoji 图标"),
        UiText(L"在任意应用、内置图标或合集条目的图标设置中，均可从图标库直接选用。"));
    form.AddIconGrid(
        UiText(L"暂无 Emoji 图标"),
        [this, toLibGrid]()
        {
            return toLibGrid(emojiLibrary_, false);
        });

    form.canDropFiles = [this]()
    {
        return settings_.form
            && settings_.form->CurrentPage() == kSettingsIconLibraryPage;
    };
    form.onDropFiles = [this](const std::vector<std::wstring>& dropped)
    {
        if (ImportFilesToIconLibrary(dropped) > 0 && settings_.form)
        {
            settings_.form->Refresh();
        }
    };
    form.canPaste = [this]()
    {
        return settings_.form
            && settings_.form->CurrentPage() == kSettingsIconLibraryPage;
    };
    form.onPaste = [this]()
    {
        if (settings_.form
            && ImportClipboardToIconLibrary(settings_.form->Handle()) > 0)
        {
            settings_.form->Refresh();
        }
    };

    // --- 4. About ------------------------------------------------------------
    form.AddPage(UiText(L"关于"), 0xE946, D2D1::ColorF(0x8E8E93));
    form.AddSection();
    form.AddHeader([this]() { return AppIconBitmap(); },
                   []() { return std::wstring(L"LightDock"); },
                   [this]() { return std::wstring(
                       UiText(L"轻量、可自定义的 Windows 桌面停靠栏")); },
                   64.0f);
    form.AddSection();
    form.AddInfo(UiText(L"作者"),
                 []() { return std::wstring(L"TerryXu & ChatGPT"); });
    form.AddInfo(UiText(L"联系邮箱"),
                 []() { return std::wstring(L"851858419@.com"); });
    form.AddSection();
    form.AddParagraph(UiText(
        L"LightDock 让常用应用触手可及。停靠栏可以放在屏幕的上、下、左、右侧，"
        L"支持自动隐藏、展开动画和图标悬停放大；图标大小、间距、背景渐变、"
        L"圆角和透明度都可以按你的喜好调整。"));

    // --- Footer --------------------------------------------------------------
    form.AddButton(kButtonRestore, UiText(L"恢复默认值"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);

    auto restore = [this]()
    {
        const DockEdge currentEdge = config_.settings.dockEdge;
        const int currentMonitor = monitorIndex_;
        config_.settings = settings_.original;
        RefreshMonitors();
        if (monitorIndex_ != currentMonitor
            || config_.settings.dockEdge != currentEdge)
        {
            window_.RemoveAppBarReservation();
            if (monitorIndex_ >= 0
                && monitorIndex_ < static_cast<int>(monitors_.size()))
            {
                DetectRefreshRate();
                window_.SetDpi(DockWindow::QueryMonitorDpi(
                    monitors_[static_cast<size_t>(monitorIndex_)].handle,
                    window_.Handle()));
            }
        }
        UpdateBottomTaskbarBlocking();
        RebuildMetrics();
        Render();
        WakeAnimation();
    };

    form.onChange = [this](ui::Form::Control& control)
    {
        PreviewSettings();
        if (control.kind == ui::Form::Kind::Switch
            || control.kind == ui::Form::Kind::Choice)
        {
            settings_.form->Refresh();
        }
    };
    form.onClose = [this, restore]()
    {
        if (!settings_.saved)
        {
            restore();
        }
        settings_.closed = true;
    };
    form.onButton = [this, restore](int id)
    {
        switch (id)
        {
        case kButtonSave:
            PreviewSettings();
            settings_.saved = true;
            settings_.closed = true;
            break;

        case kButtonCancel:
            restore();
            settings_.closed = true;
            break;

        case kButtonRestore:
        {
            // Defaults for everything except language and display.
            DockSettings defaults;
            defaults.englishLanguage = config_.settings.englishLanguage;
            defaults.monitor = config_.settings.monitor;
            LoadSettingsModel(defaults);
            settings_.topColor = RGB(255, 255, 255);
            settings_.bottomColor = RGB(235, 235, 235);
            settings_.form->Refresh();
            PreviewSettings();
            break;
        }

        default:
            break;
        }
    };

    form.SelectPage(initialPage);

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"Dock 设置");
    options.width = 720.0f;
    options.height = 500.0f;
    options.navigation = ui::Navigation::Sidebar;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        settings_.form.reset();
        return false;
    }

    settingsWindowOpen_ = true;
    autoHideHidePending_ = false;
    if (!fullscreenActive_)
    {
        SetFullscreenVisibilityTarget(1.0f);
    }
    WakeAnimation();

    RunModal(form.Handle(), settings_.closed);

    if (!settings_.saved)
    {
        restore();
    }

    settingsWindowOpen_ = false;
    autoHideHidePending_ = false;
    emojiLibrary_.clear();
    emojiLibrary_.shrink_to_fit();
    customIconLibrary_.clear();
    customIconLibrary_.shrink_to_fit();
    SetProcessWorkingSetSize(GetCurrentProcess(),
                             static_cast<SIZE_T>(-1),
                             static_cast<SIZE_T>(-1));
    WakeAnimation();

    settings_.form->Destroy();
    settings_.form.reset();
    return settings_.saved;
}

// --- Icon editor ----------------------------------------------------------------

void App::PreviewPlate()
{
    if (!editor_.item)
    {
        return;
    }

    ItemEditor& m = editor_;
    if (!m.customBottom)
    {
        m.bottomColor = DerivedColor(m.topColor);
    }

    if (m.item->kind == DockItemKind::ClockWidget)
    {
        const bool prevEffectiveWide =
            !config_.settings.clockAnalog && config_.settings.clockWide;
        config_.settings.clockAnalog = (m.clockStyle == 1);
        config_.settings.clockWide = m.clockWide;
        const bool nextEffectiveWide =
            !config_.settings.clockAnalog && config_.settings.clockWide;
        if (prevEffectiveWide != nextEffectiveWide)
        {
            UpdateSurfaceAndGeometry();
        }
        config_.settings.clockDigitWeight = std::clamp(m.clockDigitWeight, 0, 2);
        config_.settings.clockAutoColor = (m.clockColorMode == 0);
        for (size_t s = 0; s < 6; ++s)
        {
            m.clockThemes[s].startMinute = std::clamp(m.clockThemeQuarterHours[s], 0, 95) * 15;
        }
        config_.settings.clockThemes = m.clockThemes;
        m.digitalClockColors.dividerOpacity = static_cast<float>(m.dividerOpacity) / 100.0f;
        config_.settings.digitalClockColors = m.digitalClockColors;
        m.analogClockColors.opacity = static_cast<float>(m.analogOpacity) / 100.0f;
        m.analogClockColors.borderOpacity = static_cast<float>(m.analogBorderOpacity) / 100.0f;
        config_.settings.analogClockColors = m.analogClockColors;
    }
    if (m.item->kind == DockItemKind::SearchButton)
    {
        config_.settings.searchGlyphColor = m.searchGlyphColor;
        ComPtr<IWICBitmap> tinted = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Search, m.searchGlyphColor);
        m.item->iconSource = tinted;
        m.item->icon.Reset();
        m.item->iconFile.clear();
        m.pendingIcon = tinted;
        m.pendingIconPath.clear();
    }
    else if (m.item->kind == DockItemKind::SystemTray)
    {
        config_.settings.controlCenterGlyphColor = m.controlCenterGlyphColor;
        ComPtr<IWICBitmap> tinted = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::SystemTray, m.controlCenterGlyphColor);
        m.item->iconSource = tinted;
        m.item->icon.Reset();
        m.item->iconFile.clear();
        m.pendingIcon = tinted;
        m.pendingIconPath.clear();
    }

    PlateStyle& plate = m.item->plate;
    const bool isClockItem = m.item->kind == DockItemKind::ClockWidget;
    const bool isCollectionItem = m.item->kind == DockItemKind::Collection;
    plate.enabled = m.plateEnabled;
    plate.custom = (isClockItem || isCollectionItem) ? true : m.plateCustom;
    plate.iconScale = static_cast<float>(m.iconScale) / 100.0f;
    plate.opacity = (isClockItem || isCollectionItem || m.plateCustom)
        ? static_cast<float>(m.opacity) / 100.0f : -1.0f;
    plate.customBottom = m.customBottom;
    plate.gradientStyle = m.gradientStyle;
    plate.top = HexOf(m.topColor);
    plate.bottom = HexOf(m.bottomColor);
    plate.strokeColor = isCollectionItem
        ? (m.customStroke ? HexOf(m.strokeColor) : std::wstring())
        : ((isClockItem || m.plateCustom) ? HexOf(m.strokeColor) : std::wstring());
    plate.strokeOpacity = (isClockItem || isCollectionItem)
        ? (m.customStrokeOpacity ? static_cast<float>(m.strokeOpacity) / 100.0f : -1.0f)
        : (m.plateCustom ? static_cast<float>(m.strokeOpacity) / 100.0f : -1.0f);
    if (m.item->kind == DockItemKind::Collection)
    {
        if (!plate.customBottom)
            plate.bottom.clear();
        auto& colors = m.item->collectionColors;
        colors.placeholder = HexOf(m.placeholderColor);
        colors.placeholderOpacity = m.placeholderOpacity / 100.0f;
        colors.menu = m.customMenuColor ? HexOf(m.menuColor) : std::wstring{};
        colors.menuOpacity = m.menuOpacity / 100.0f;
    }

    Render();
}

bool App::EditItem(size_t index, int initialPage)
{
    if (index >= items_.size() || !window_.Handle())
    {
        return false;
    }

    editor_ = ItemEditor{};
    ItemEditor& m = editor_;
    m.item = items_[index].get();
    DockItem& item = *m.item;

    const bool isBuiltIn = IsBuiltInDockKind(item.kind);
    const bool isCollection = item.kind == DockItemKind::Collection;
    const bool isClock = item.kind == DockItemKind::ClockWidget;
    const bool allowCustomIconFile = item.kind == DockItemKind::StartButton
        || item.kind == DockItemKind::SearchButton
        || item.kind == DockItemKind::SystemTray
        || item.kind == DockItemKind::SystemSettings
        || item.kind == DockItemKind::FileExplorer;

    // Snapshot for the live preview rollback on cancel.
    m.originalPlate = item.plate;
    m.originalIconSource = item.iconSource;
    m.originalClockAnalog = config_.settings.clockAnalog;
    m.originalClockWide = config_.settings.clockWide;
    m.originalClockDigitWeight = std::clamp(config_.settings.clockDigitWeight, 0, 2);
    m.originalClockAutoColor = config_.settings.clockAutoColor;
    m.originalClockThemes = config_.settings.clockThemes;
    m.originalDigitalClockColors = config_.settings.digitalClockColors;
    m.originalAnalogClockColors = config_.settings.analogClockColors;
    m.originalSearchGlyphColor = config_.settings.searchGlyphColor;
    m.originalControlCenterGlyphColor = config_.settings.controlCenterGlyphColor;
    m.originalTrashEmptyIcon = trashEmptyIcon_;
    m.originalTrashFullIcon = trashFullIcon_;
    m.trashEmptyIconLabel = config_.settings.trashEmptyIconFile.empty()
        ? std::wstring(UiText(L"使用默认图标")) : config_.settings.trashEmptyIconFile;
    m.trashFullIconLabel = config_.settings.trashFullIconFile.empty()
        ? std::wstring(UiText(L"使用默认图标")) : config_.settings.trashFullIconFile;

    m.name = item.name;
    m.path = item.targetPath;
    m.arguments = item.arguments;
    m.iconLabel = isBuiltIn
        ? (item.iconFile.empty() ? std::wstring(UiText(L"使用默认图标"))
                                 : item.iconFile)
        : item.iconFile;
    m.clockStyle = m.originalClockAnalog ? 1 : 0;
    m.clockWide = m.originalClockWide;
    m.clockDigitWeight = m.originalClockDigitWeight;
    m.clockColorMode = m.originalClockAutoColor ? 0 : 1;
    m.clockThemes = m.originalClockThemes;
    for (size_t s = 0; s < 6; ++s)
    {
        m.clockThemeQuarterHours[s] = std::clamp(
            (m.clockThemes[s].startMinute + 7) / 15, 0, 95);
    }
    m.clockThemeExpanded = {};
    m.digitalClockColors = m.originalDigitalClockColors;
    m.dividerOpacity = Percent(m.originalDigitalClockColors.dividerOpacity);
    m.analogClockColors = m.originalAnalogClockColors;
    m.analogOpacity = Percent(m.originalAnalogClockColors.opacity);
    m.analogBorderOpacity = Percent(m.originalAnalogClockColors.borderOpacity);
    m.searchGlyphColor = m.originalSearchGlyphColor;
    m.controlCenterGlyphColor = m.originalControlCenterGlyphColor;

    const PlateStyle& own = item.plate;
    const IconBackdrop& global = config_.settings.backdrop;
    m.plateEnabled = isClock ? true : own.enabled;
    m.plateCustom = (isClock || isCollection) ? true : own.custom;
    m.borderExpanded = false;
    m.iconScale = Percent((m.plateCustom && own.iconScale > 0.0f)
        ? own.iconScale
        : ((isClock || isCollection) ? 1.0f : global.iconScale));
    m.customOpacity = isClock ? true : (own.opacity >= 0.0f);
    m.opacity = Percent((m.plateCustom && own.opacity >= 0.0f) ? own.opacity : global.opacity);
    m.topColor = m.plateCustom
        ? ColorRefOf(own.top, ColorRefOf(global.top, RGB(0xBA, 0xBA, 0xBA)))
        : ColorRefOf(global.top, RGB(0xBA, 0xBA, 0xBA));
    m.customBottom = m.plateCustom ? own.customBottom : global.customBottom;
    m.gradientStyle = m.plateCustom ? own.gradientStyle : global.gradientStyle;
    m.bottomColor = m.customBottom
        ? ColorRefOf(m.plateCustom ? own.bottom : global.bottom, DerivedColor(m.topColor))
        : DerivedColor(m.topColor);
    m.customStroke = !own.strokeColor.empty();
    m.strokeColor = ColorRefOf(
        (m.plateCustom && !own.strokeColor.empty()) ? own.strokeColor : global.strokeColor,
        RGB(255, 255, 255));
    m.customStrokeOpacity = isClock ? true : (own.strokeOpacity >= 0.0f);
    m.strokeOpacity = Percent((m.plateCustom && own.strokeOpacity >= 0.0f)
                                  ? own.strokeOpacity
                                  : global.strokeOpacity);
    if (isCollection)
    {
        m.originalColors = item.collectionColors;
        m.customOpacity = m.customStroke = m.customStrokeOpacity = true;
        if (!own.enabled)
            m.opacity = m.strokeOpacity = 0;
        m.plateEnabled = true;
        m.placeholderColor = ColorRefOf(item.collectionColors.placeholder, RGB(255, 255, 255));
        m.placeholderOpacity = Percent(item.collectionColors.placeholderOpacity);
        m.customMenuColor = !item.collectionColors.menu.empty();
        m.menuColor = ColorRefOf(item.collectionColors.menu, m.topColor);
        m.menuOpacity = Percent(item.collectionColors.menuOpacity);
    }

    m.form = std::make_unique<ui::Form>();
    ui::Form& form = *m.form;

    ui::Form::Control* nameControl = nullptr;
    ui::Form::Control* pathControl = nullptr;
    ui::Form::Control* iconControl = nullptr;
    ui::Form::Control* trashEmptyIconControl = nullptr;
    ui::Form::Control* trashFullIconControl = nullptr;

    auto addIconPicker = [&](ui::Form& targetForm)
    {
        iconControl = &targetForm.AddEdit(UiText(L"图标文件"), &m.iconLabel,
            UiText(L"浏览…"),
            [this, &iconControl]()
            {
                const COMDLG_FILTERSPEC filters[] =
                {
                    {L"图片或程序 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif; *.exe; *.lnk)",
                     L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.exe;*.lnk"},
                    {L"图片或 ICO (*.png; *.ico; *.jpg; *.bmp)",
                     L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
                    {L"所有文件 (*.*)", L"*.*"},
                };
                const std::wstring path = PickFile(UiText(L"选择图标"), filters,
                                                   ARRAYSIZE(filters));
                if (path.empty())
                {
                    return;
                }

                ComPtr<IWICBitmap> icon;
                const std::wstring ext = GetFileExtension(path);
                if (EqualsIgnoreCase(ext, L".png")
                    || EqualsIgnoreCase(ext, L".ico")
                    || EqualsIgnoreCase(ext, L".jpg")
                    || EqualsIgnoreCase(ext, L".jpeg")
                    || EqualsIgnoreCase(ext, L".bmp")
                    || EqualsIgnoreCase(ext, L".webp")
                    || EqualsIgnoreCase(ext, L".gif"))
                {
                    icon = icons_.LoadImageFile(path, 256);
                }
                if (!icon)
                {
                    icon = icons_.Inspect(path, 256).icon;
                }

                if (icon)
                {
                    SaveBitmapToIconLibrary(icon.Get(), GetFileStem(path), path);
                    editor_.pendingIcon = icon;
                    editor_.pendingIconPath = path;
                    editor_.resetDefaultIcon = false;
                    editor_.form->SetText(*iconControl, GetFileName(path));
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    Render();
                }
            });
        iconControl->readOnly = true;
        iconControl->secondaryButtonText = UiText(L"从图标库选择");
        iconControl->onSecondaryButton = [this, &iconControl]()
        {
            ComPtr<IWICBitmap> chosen;
            std::wstring label;
            if (ShowIconLibraryPicker(editor_.form->Handle(), chosen, label)
                && chosen)
            {
                editor_.pendingIcon = chosen;
                editor_.pendingIconPath.clear();
                editor_.resetDefaultIcon = false;
                editor_.form->SetText(
                    *iconControl,
                    std::wstring(UiText(L"图标库：")) + label);
                editor_.item->iconSource = editor_.pendingIcon;
                editor_.item->icon.Reset();
                Render();
            }
        };
    };

    auto applyIconFromFilePath = [this, &iconControl](const std::wstring& path) -> bool
    {
        if (path.empty() || !FileExists(path))
        {
            return false;
        }
        ComPtr<IWICBitmap> icon;
        const std::wstring ext = GetFileExtension(path);
        if (EqualsIgnoreCase(ext, L".png")
            || EqualsIgnoreCase(ext, L".ico")
            || EqualsIgnoreCase(ext, L".jpg")
            || EqualsIgnoreCase(ext, L".jpeg")
            || EqualsIgnoreCase(ext, L".bmp")
            || EqualsIgnoreCase(ext, L".webp")
            || EqualsIgnoreCase(ext, L".gif"))
        {
            icon = icons_.LoadImageFile(path, 256);
        }
        if (!icon)
        {
            icon = icons_.Inspect(path, 256).icon;
        }
        if (!icon || !editor_.item || !editor_.form)
        {
            return false;
        }
        SaveBitmapToIconLibrary(icon.Get(), GetFileStem(path), path);
        editor_.pendingIcon = icon;
        editor_.pendingIconPath = path;
        editor_.resetDefaultIcon = false;
        if (iconControl)
        {
            editor_.form->SetText(*iconControl, GetFileName(path));
        }
        editor_.item->iconSource = editor_.pendingIcon;
        editor_.item->icon.Reset();
        Render();
        return true;
    };

    auto applyIconFromClipboard = [this, &iconControl]()
    {
        if (!editor_.form || !editor_.item)
        {
            return;
        }
        std::wstring label;
        ComPtr<IWICBitmap> icon = icons_.LoadImageFromClipboard(
            editor_.form->Handle(), 256, nullptr, &label);
        if (!icon)
        {
            return;
        }
        SaveBitmapToIconLibrary(
            icon.Get(),
            label.empty() ? std::wstring() : GetFileStem(label));
        editor_.pendingIcon = icon;
        editor_.pendingIconPath.clear();
        editor_.resetDefaultIcon = false;
        if (iconControl)
        {
            editor_.form->SetText(
                *iconControl,
                label.empty() ? std::wstring(UiText(L"剪贴板图片")) : label);
        }
        editor_.item->iconSource = editor_.pendingIcon;
        editor_.item->icon.Reset();
        Render();
    };

    struct DraftColEntry
    {
        CollectionEntry entry;
        ComPtr<IWICBitmap> icon;
        bool iconDirty = false;
    };
    int colMode = item.collectionIsFolder ? 1 : 0;
    ui::Form::Control* colTypeChoice = nullptr;
    std::vector<DraftColEntry> draftColEntries;
    std::vector<DraftColEntry> folderPreviewColEntries;

    auto cleanColSubtitle = [](const std::wstring& filePath) -> std::wstring
    {
        std::wstring parent = GetParentDirectory(filePath);
        while (parent.size() > 3
               && (parent.back() == L'\\' || parent.back() == L'/'))
        {
            parent.pop_back();
        }
        return parent;
    };

    auto loadColFolderPreview = [&](const std::wstring& dir)
    {
        folderPreviewColEntries.clear();
        if (!IsDirectoryPath(dir))
        {
            return;
        }
        std::vector<CollectionEntry> scanned =
            EnumerateFolderCollectionEntries(dir);
        const size_t limit = (std::min)(
            scanned.size(), static_cast<size_t>(30));
        folderPreviewColEntries.reserve(limit);
        for (size_t i = 0; i < limit; ++i)
        {
            DraftColEntry d;
            d.entry = std::move(scanned[i]);
            d.icon = icons_.Inspect(d.entry.path, 48).icon;
            folderPreviewColEntries.push_back(std::move(d));
        }
    };

    auto addDraftColPaths = [&](const std::vector<std::wstring>& paths)
    {
        for (const std::wstring& rawPath : paths)
        {
            if (rawPath.empty())
            {
                continue;
            }
            const bool isDir = IsDirectoryPath(rawPath);
            const std::wstring normalized = isDir
                ? NormalizeFolderPath(rawPath) : rawPath;

            const bool duplicate = std::any_of(
                draftColEntries.begin(), draftColEntries.end(),
                [&](const DraftColEntry& existing)
                {
                    return EqualsIgnoreCase(existing.entry.path, normalized);
                });
            if (duplicate)
            {
                continue;
            }

            DraftColEntry draft;
            draft.entry.path = normalized;
            if (isDir)
            {
                draft.entry.resolvedPath = normalized;
                draft.entry.name = GetFileName(normalized);
                if (draft.entry.name.empty())
                {
                    draft.entry.name = GetShellDisplayName(normalized);
                }
                if (draft.entry.name.empty())
                {
                    draft.entry.name = normalized;
                }
                draft.icon = icons_.Inspect(normalized, 128).icon;
            }
            else
            {
                AppInfo info = icons_.Inspect(normalized, 128);
                draft.entry.resolvedPath = info.resolvedPath.empty()
                    ? normalized : info.resolvedPath;
                draft.entry.arguments = GetFileExtension(normalized) == L".lnk"
                    ? std::wstring() : info.arguments;
                draft.entry.name = info.name;
                if (draft.entry.name.empty())
                {
                    draft.entry.name = FriendlyCollectionItemName(
                        GetFileName(normalized), false);
                }
                draft.icon = std::move(info.icon);
            }
            draftColEntries.push_back(std::move(draft));
        }
    };

    if (isCollection)
    {
        if (item.collectionIsFolder)
        {
            loadColFolderPreview(item.targetPath);
        }
        else
        {
            const std::wstring cacheDir = GetIconCacheDir();
            draftColEntries.reserve(item.collectionEntries.size());
            for (const CollectionEntry& sub : item.collectionEntries)
            {
                DraftColEntry d;
                d.entry = sub;
                if (!sub.iconFile.empty())
                {
                    d.icon = icons_.LoadFromCache(cacheDir + L"\\" + sub.iconFile);
                }
                if (!d.icon && !sub.path.empty())
                {
                    d.icon = icons_.Inspect(sub.path, 128).icon;
                }
                draftColEntries.push_back(std::move(d));
            }
        }
    }

    if (isCollection)
    {
        // --- Collection page -------------------------------------------------
        form.AddPage(UiText(L"合集"));
        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [this]() { return editor_.name; },
            [this, &colMode, &draftColEntries]()
            {
                return colMode == 1
                    ? (editor_.path.empty()
                        ? std::wstring(UiText(L"文件夹合集（未选择目录）"))
                        : editor_.path)
                    : (std::wstring(UiText(L"自定义合集 · "))
                       + std::to_wstring(draftColEntries.size())
                       + UiText(L" 项"));
            },
            52.0f);

        form.AddSection(UiText(L"合集设置"));
        ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &m.name);
        nameControl = &nameField;

        colTypeChoice = &form.AddChoice(
            UiText(L"合集类型"), &colMode,
            {
                UiText(L"自定义合集（多来源手动添加）"),
                UiText(L"监控文件夹（自动同步目录变化）"),
            });

        pathControl = &form.AddEdit(
            UiText(L"监控文件夹"), &m.path, UiText(L"浏览…"),
            [this, &pathControl, &nameControl, &loadColFolderPreview]()
            {
                const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
                if (picked.empty())
                {
                    return;
                }
                const std::wstring norm = NormalizeFolderPath(picked);
                editor_.form->SetText(*pathControl, norm);
                if (editor_.name.empty())
                {
                    const std::wstring leaf = GetFileName(norm);
                    if (!leaf.empty())
                    {
                        editor_.form->SetText(*nameControl, leaf);
                    }
                }
                loadColFolderPreview(norm);
                editor_.form->Refresh();
            });
        pathControl->enabled = [&colMode]() { return colMode == 1; };

        form.AddSection(
            UiText(L"添加条目"),
            UiText(L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”"));
        form.AddAction(
            UiText(L"添加文件"), UiText(L"添加文件…"),
            [this, &addDraftColPaths]()
            {
                const std::vector<std::wstring> files = PickCollectionFiles();
                if (!files.empty())
                {
                    addDraftColPaths(files);
                    editor_.form->Refresh();
                }
            }).enabled = [&colMode]() { return colMode == 0; };

        form.AddSection(UiText(L"合集内容"));
        ui::Form::Control& listCtrl = form.AddItemList(
            UiText(L"暂无条目：可拖入文件到这里"),
            [&]()
            {
                std::vector<ui::Form::ListItem> out;
                const std::vector<DraftColEntry>& src =
                    (colMode == 1) ? folderPreviewColEntries : draftColEntries;
                out.reserve(src.size());
                for (const DraftColEntry& d : src)
                {
                    ui::Form::ListItem li;
                    li.title = d.entry.name;
                    li.subtitle = cleanColSubtitle(d.entry.path);
                    li.icon = AsBitmapSource(d.icon.Get());
                    out.push_back(std::move(li));
                }
                return out;
            },
            [&](size_t idx)
            {
                if (colMode == 0 && idx < draftColEntries.size())
                {
                    draftColEntries.erase(
                        draftColEntries.begin()
                        + static_cast<ptrdiff_t>(idx));
                }
            });
        listCtrl.dynamicEmptyText = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"暂无目录：可选择或拖入文件夹到这里"))
                : std::wstring(UiText(L"暂无条目：可拖入文件到这里"));
        };
        listCtrl.dynamicEmptySubtext = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"此模式自动监控整个文件夹内容并实时同步，不是批量导入"))
                : std::wstring(UiText(L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」"));
        };
        listCtrl.dynamicDropFooter = [this, &colMode]() -> std::wstring
        {
            return colMode == 1
                ? std::wstring(UiText(L"拖入其他文件夹可切换监控目录"))
                : std::wstring(UiText(L"可继续拖入文件到这里添加"));
        };
        listCtrl.listEditable = [&colMode]() { return colMode == 0; };
        listCtrl.editButtonText = UiText(L"编辑");
        listCtrl.onListReorder = [&colMode, &draftColEntries](size_t from, size_t to)
        {
            if (colMode == 0)
            {
                RotateItem(draftColEntries, from, to);
            }
        };
        listCtrl.onListEdit = [this, &colMode, &draftColEntries](size_t idx)
        {
            if (colMode == 0 && idx < draftColEntries.size())
            {
                ShowEditCollectionEntryDialog(
                    editor_.form->Handle(),
                    draftColEntries[idx].entry,
                    draftColEntries[idx].icon,
                    draftColEntries[idx].iconDirty);
            }
        };

        form.onDropFiles = [&, pathControl](const std::vector<std::wstring>& dropped)
        {
            if (colMode == 1)
            {
                for (const std::wstring& raw : dropped)
                {
                    std::wstring dir;
                    if (IsDirectoryPath(raw))
                    {
                        dir = NormalizeFolderPath(raw);
                    }
                    else if (GetFileExtension(raw) == L".lnk")
                    {
                        std::wstring resolved;
                        std::wstring args;
                        if (ResolveShortcut(raw, resolved, args)
                            && IsDirectoryPath(resolved))
                        {
                            dir = NormalizeFolderPath(resolved);
                        }
                    }
                    if (!dir.empty())
                    {
                        if (pathControl)
                        {
                            editor_.form->SetText(*pathControl, dir);
                        }
                        loadColFolderPreview(dir);
                        break;
                    }
                }
            }
            else
            {
                addDraftColPaths(dropped);
            }
        };
    }
    else if (!isBuiltIn)
    {
        // --- Shortcut page ---------------------------------------------------
        form.AddPage(UiText(L"快捷方式"));
        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [this]() { return editor_.name; },
            [this]() { return editor_.path; },
            52.0f);

        form.AddSection(UiText(L"应用"));
        ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &m.name);
        nameControl = &nameField;

        pathControl = &form.AddEdit(UiText(L"程序"), &m.path, UiText(L"浏览…"),
            [this, &pathControl, &nameControl, &iconControl]()
            {
                const COMDLG_FILTERSPEC filters[] =
                {
                    {L"应用程序 (*.exe; *.lnk)", L"*.exe;*.lnk"},
                    {L"所有文件 (*.*)", L"*.*"},
                };
                const std::wstring path = PickFile(UiText(L"选择程序"), filters,
                                                   ARRAYSIZE(filters));
                if (path.empty())
                {
                    return;
                }

                editor_.form->SetText(*pathControl, path);

                // Refresh name and icon from the new target, like a shortcut.
                AppInfo info = icons_.Inspect(path, 256);
                if (!info.name.empty())
                {
                    editor_.form->SetText(*nameControl, info.name);
                }
                if (info.icon)
                {
                    editor_.pendingIcon = info.icon;
                    editor_.pendingIconPath.clear();
                    editor_.form->SetText(*iconControl, UiText(L"来自所选程序"));
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    Render();
                }
            });

        form.AddEdit(UiText(L"附加命令"), &m.arguments);
        addIconPicker(form);

        form.AddSection();
        form.AddDropZone(
            UiText(L"拖放图片或 ICO 到此处更换图标"),
            UiText(L"也支持按 Ctrl+V 或点击此处粘贴剪贴板图片"),
            applyIconFromClipboard);

        form.canDropFiles = [this]()
        {
            return editor_.form && editor_.form->CurrentPage() == 0;
        };
        form.onDropFiles = [applyIconFromFilePath](const std::vector<std::wstring>& dropped)
        {
            for (const std::wstring& path : dropped)
            {
                if (applyIconFromFilePath(path))
                {
                    break;
                }
            }
        };
        form.canPaste = [this]()
        {
            return editor_.form && editor_.form->CurrentPage() == 0;
        };
        form.onPaste = applyIconFromClipboard;
    }

    // --- Appearance page -----------------------------------------------------
    auto analogStyle = [this]() { return editor_.clockStyle == 1; };
    auto digitalStyle = [this]() { return editor_.clockStyle != 1; };
    auto plateOn = [this]()
    {
        return editor_.plateEnabled;
    };
    ui::Form::Control* clockStyleChoice = nullptr;

    form.AddPage(UiText(L"图标外观"));
    if (isClock)
    {
        form.AddSection(UiText(L"时钟显示"));
        clockStyleChoice = &form.AddChoice(
            UiText(L"显示样式"), &m.clockStyle,
            {UiText(L"数字显示"), UiText(L"表盘显示")});
        auto& clockWideSwitch = form.AddSwitch(
            UiText(L"双格显示"), &m.clockWide);
        clockWideSwitch.visible = digitalStyle;
        auto& clockWeightChoice = form.AddChoice(
            UiText(L"数字粗细"), &m.clockDigitWeight,
            {UiText(L"细"), UiText(L"标准"), UiText(L"粗")});
        clockWeightChoice.visible = digitalStyle;
        auto& showSecSwitch = form.AddSwitch(
            UiText(L"显示秒针"), &m.analogClockColors.showSecondHand);
        showSecSwitch.visible = analogStyle;
        form.AddSlider(UiText(L"图标比例"), &m.iconScale, 50, 150, FormatPercent);

        form.AddSection(UiText(L"数字时钟配色"));
        auto addClockColor = [&](const wchar_t* label, COLORREF& color)
        {
            auto& ctrl = form.AddColor(UiText(label), &color, [&color]() { return HexOf(color); });
            ctrl.visible = digitalStyle;
        };
        addClockColor(L"分隔线", m.digitalClockColors.divider);
        form.AddSlider(UiText(L"分隔线透明度"), &m.dividerOpacity, 0, 100, FormatPercent)
            .visible = digitalStyle;
        addClockColor(L"小时数字", m.digitalClockColors.hours);
        addClockColor(L"分钟数字", m.digitalClockColors.minutes);

        form.AddPage(UiText(L"时钟背景"));
    }
    else if (isBuiltIn)
    {
        const std::wstring headerTitle = item.kind == DockItemKind::TrashWidget
            ? std::wstring(UiText(L"回收站")) : item.name;
        const std::wstring headerSubtitle = UiText(L"内置 Dock 应用");

        form.AddSection();
        form.AddHeader(
            [this]() -> IWICBitmapSource*
            {
                return editor_.item ? editor_.item->iconSource.Get() : nullptr;
            },
            [headerTitle]() { return headerTitle; },
            [headerSubtitle]() { return headerSubtitle; },
            48.0f);

        if (item.kind == DockItemKind::TrashWidget)
        {
            form.AddSection(UiText(L"图标"));
            auto addTrashStatePicker = [&](const wchar_t* label,
                                           std::wstring& textField,
                                           ui::Form::Control*& ctrlOut,
                                           bool isFullState)
            {
                auto applyChosen = [this, &ctrlOut, isFullState](
                    ComPtr<IWICBitmap> icon, const std::wstring& displayLabel)
                {
                    if (!icon) return;
                    if (isFullState)
                    {
                        editor_.pendingTrashFullIcon = icon;
                        editor_.resetTrashFullIcon = false;
                        trashFullIcon_ = icon;
                    }
                    else
                    {
                        editor_.pendingTrashEmptyIcon = icon;
                        editor_.resetTrashEmptyIcon = false;
                        trashEmptyIcon_ = icon;
                    }
                    if (editor_.item)
                    {
                        editor_.item->iconSource = (trashItemCount_ > 0 && trashFullIcon_)
                            ? trashFullIcon_ : trashEmptyIcon_;
                        editor_.item->icon.Reset();
                    }
                    if (ctrlOut)
                    {
                        editor_.form->SetText(*ctrlOut, displayLabel);
                    }
                    Render();
                };

                ctrlOut = &form.AddEdit(UiText(label), &textField, UiText(L"浏览…"),
                    [this, applyChosen]()
                    {
                        const COMDLG_FILTERSPEC filters[] =
                        {
                            {L"图片或 ICO (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif)",
                             L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
                            {L"所有文件 (*.*)", L"*.*"},
                        };
                        const std::wstring path = PickFile(UiText(L"选择图标"), filters,
                                                           ARRAYSIZE(filters));
                        if (path.empty()) return;
                        ComPtr<IWICBitmap> icon = icons_.LoadImageFile(path, 256);
                        if (!icon) icon = icons_.Inspect(path, 256).icon;
                        if (icon)
                        {
                            SaveBitmapToIconLibrary(icon.Get(), GetFileStem(path), path);
                        }
                        applyChosen(std::move(icon), path);
                    });
                ctrlOut->secondaryButtonText = UiText(L"从图标库选择");
                ctrlOut->onSecondaryButton = [this, applyChosen]()
                {
                    ComPtr<IWICBitmap> picked;
                    std::wstring pickedLabel;
                    if (ShowIconLibraryPicker(editor_.form->Handle(), picked, pickedLabel) && picked)
                    {
                        applyChosen(std::move(picked),
                                    std::wstring(UiText(L"图标库：")) + pickedLabel);
                    }
                };
            };
            addTrashStatePicker(L"空回收站图标", m.trashEmptyIconLabel,
                                trashEmptyIconControl, false);
            addTrashStatePicker(L"满回收站图标", m.trashFullIconLabel,
                                trashFullIconControl, true);
        }
        else if (allowCustomIconFile)
        {
            form.AddSection(UiText(L"图标"));
            if (item.kind == DockItemKind::SearchButton)
            {
                form.AddColor(
                    UiText(L"图形颜色"), &m.searchGlyphColor,
                    [this]() { return HexOf(editor_.searchGlyphColor); });
            }
            else if (item.kind == DockItemKind::SystemTray)
            {
                form.AddColor(
                    UiText(L"图形颜色"), &m.controlCenterGlyphColor,
                    [this]() { return HexOf(editor_.controlCenterGlyphColor); });
            }
            else
            {
                addIconPicker(form);
                form.AddSection();
                form.AddDropZone(
                    UiText(L"拖放图片或 ICO 到此处更换图标"),
                    UiText(L"也支持按 Ctrl+V 或点击此处粘贴剪贴板图片"),
                    applyIconFromClipboard);

                form.canDropFiles = [this]()
                {
                    return editor_.form && editor_.form->CurrentPage() == 0;
                };
                form.onDropFiles = [applyIconFromFilePath](const std::vector<std::wstring>& dropped)
                {
                    for (const std::wstring& path : dropped)
                    {
                        if (applyIconFromFilePath(path))
                        {
                            break;
                        }
                    }
                };
                form.canPaste = [this]()
                {
                    return editor_.form && editor_.form->CurrentPage() == 0;
                };
                form.onPaste = applyIconFromClipboard;
            }
        }
    }

    if (isCollection)
    {
        auto addColorSection = [&](const wchar_t* title, COLORREF* color, int* opacity)
        {
            form.AddSection(UiText(title));
            form.AddColor(UiText(L"颜色"), color, [color]() { return HexOf(*color); });
            form.AddSlider(UiText(L"不透明度"), opacity, 0, 100, FormatPercent);
        };
        addColorSection(L"边框", &m.strokeColor, &m.strokeOpacity);
        addColorSection(L"底板", &m.topColor, &m.opacity);
        addColorSection(L"缩略图底板", &m.placeholderColor, &m.placeholderOpacity);

        form.AddSection(UiText(L"菜单"));
        AddMenuColorControls(form, m.customMenuColor, m.menuColor);
        form.AddSlider(UiText(L"不透明度"), &m.menuOpacity, 0, 100, FormatPercent);
    }
    else if (isClock)
    {
        form.AddSection(UiText(L"透明度"));
        form.AddSlider(UiText(L"背景透明度"), &m.opacity, 0, 100, FormatPercent)
            .visible = digitalStyle;
        form.AddSlider(UiText(L"边框透明度"), &m.strokeOpacity, 0, 100, FormatPercent)
            .visible = digitalStyle;
        form.AddSlider(UiText(L"背景透明度"), &m.analogOpacity, 0, 100, FormatPercent)
            .visible = analogStyle;
        form.AddSlider(UiText(L"边框透明度"), &m.analogBorderOpacity, 0, 100, FormatPercent)
            .visible = analogStyle;

        // Dedicated analog clock palette (independent from auto-color).
        form.AddSection(UiText(L"表盘配色"));
        auto& acGrad = form.AddChoice(
            UiText(L"渐变样式"), &m.analogClockColors.gradientStyle,
            {UiText(L"垂直渐变"), UiText(L"水平渐变"), UiText(L"对角渐变"),
             UiText(L"底部光晕"), UiText(L"中心光晕"), UiText(L"纯色")});
        acGrad.visible = analogStyle;

        auto& acTop = form.AddColor(
            UiText(L"顶部颜色"), &m.analogClockColors.top,
            [this]() { return HexOf(editor_.analogClockColors.top); });
        acTop.visible = analogStyle;

        auto& acCustomBot = form.AddSwitch(
            UiText(L"自定义第二颜色"), &m.analogClockColors.customBottom);
        acCustomBot.visible = [this]()
        {
            return editor_.clockStyle == 1 && editor_.analogClockColors.gradientStyle != 5;
        };

        auto& acBot = form.AddColor(
            UiText(L"底部颜色"), &m.analogClockColors.bottom,
            [this]() { return HexOf(editor_.analogClockColors.bottom); });
        acBot.visible = [this]()
        {
            return editor_.clockStyle == 1
                && editor_.analogClockColors.gradientStyle != 5
                && editor_.analogClockColors.customBottom;
        };

        auto& acInk = form.AddColor(
            UiText(L"刻度与指针颜色"), &m.analogClockColors.ink,
            [this]() { return HexOf(editor_.analogClockColors.ink); });
        acInk.visible = analogStyle;

        auto& acSec = form.AddColor(
            UiText(L"秒针颜色"), &m.analogClockColors.secondHand,
            [this]() { return HexOf(editor_.analogClockColors.secondHand); });
        acSec.visible = [this]()
        {
            return editor_.clockStyle == 1 && editor_.analogClockColors.showSecondHand;
        };

        auto& acBorder = form.AddColor(
            UiText(L"边框颜色"), &m.analogClockColors.border,
            [this]() { return HexOf(editor_.analogClockColors.border); });
        acBorder.visible = analogStyle;

        // Digital / wide-digital background & border colors.
        form.AddSection(UiText(L"颜色"));
        auto& gradCtrl = form.AddChoice(
            UiText(L"渐变样式"), &m.gradientStyle,
            {UiText(L"垂直渐变"), UiText(L"水平渐变"), UiText(L"对角渐变"),
             UiText(L"底部光晕"), UiText(L"中心光晕"), UiText(L"纯色")});
        gradCtrl.visible = digitalStyle;

        auto& fixTopCtrl = form.AddColor(
            UiText(L"顶部颜色"), &m.topColor,
            [this]() { return HexOf(editor_.topColor); });
        fixTopCtrl.visible = digitalStyle;

        auto& fixCustomBotCtrl = form.AddSwitch(
            UiText(L"自定义第二颜色"), &m.customBottom);
        fixCustomBotCtrl.visible = [this]()
        {
            return editor_.clockStyle != 1 && editor_.gradientStyle != 5;
        };

        auto& fixBotCtrl = form.AddColor(
            UiText(L"底部颜色"), &m.bottomColor,
            [this]() { return HexOf(editor_.bottomColor); });
        fixBotCtrl.visible = [this]()
        {
            return editor_.clockStyle != 1
                && editor_.gradientStyle != 5
                && editor_.customBottom;
        };

        auto& fixStrokeColor = form.AddColor(
            UiText(L"边框颜色"), &m.strokeColor,
            [this]() { return HexOf(editor_.strokeColor); });
        fixStrokeColor.visible = digitalStyle;
    }
    else
    {
        auto customPlateOn = [this, plateOn]()
        {
            return plateOn() && editor_.plateCustom;
        };

        form.AddSection(UiText(L"图标背景"));
        form.AddSwitch(UiText(L"显示图标背景"), &m.plateEnabled);
        form.AddSwitch(
            UiText(L"单独自定义样式"), &m.plateCustom,
            UiText(L"关闭时使用“Dock 设置 → 外观”中的默认图标背景"))
            .visible = plateOn;

        form.AddSlider(UiText(L"图标缩放"), &m.iconScale, 50, 150, FormatPercent)
            .visible = customPlateOn;
        form.AddChoice(UiText(L"渐变样式"), &m.gradientStyle,
                       {UiText(L"垂直渐变"), UiText(L"水平渐变"), UiText(L"对角渐变"),
                        UiText(L"底部光晕"), UiText(L"中心光晕"), UiText(L"纯色")})
            .visible = customPlateOn;
        form.AddColor(UiText(L"顶部颜色"), &m.topColor,
                      [this]() { return HexOf(editor_.topColor); })
            .visible = customPlateOn;
        form.AddSwitch(UiText(L"自定义第二颜色"), &m.customBottom)
            .visible = [this, customPlateOn]()
            {
                return customPlateOn() && editor_.gradientStyle != 5;
            };
        form.AddColor(UiText(L"底部颜色"), &m.bottomColor,
                      [this]() { return HexOf(editor_.bottomColor); })
            .visible = [this, customPlateOn]()
            {
                return customPlateOn() && editor_.gradientStyle != 5 && editor_.customBottom;
            };
        form.AddSlider(UiText(L"不透明度"), &m.opacity, 0, 100, FormatPercent)
            .visible = customPlateOn;

        auto& borderDisc = form.AddDisclosure(UiText(L"图标轮廓"), &m.borderExpanded);
        borderDisc.visible = customPlateOn;
        auto borderVis = [this, customPlateOn]()
        {
            return customPlateOn() && editor_.borderExpanded;
        };
        auto& borderCol = form.AddColor(
            UiText(L"轮廓颜色"), &m.strokeColor,
            [this]() { return HexOf(editor_.strokeColor); });
        borderCol.indent = 1;
        borderCol.visible = borderVis;
        auto& borderOp = form.AddSlider(
            UiText(L"轮廓不透明度"), &m.strokeOpacity, 0, 100, FormatPercent);
        borderOp.indent = 1;
        borderOp.visible = borderVis;
    }

    form.AddButton(kButtonRestore, UiText(L"恢复默认值"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kButtonCancel, UiText(L"取消"));
    form.AddButton(kButtonSave, UiText(L"保存"), ui::ButtonRole::Primary);

    /// Puts back the plate and icon the entry had before the dialog opened.
    auto restorePlate = [this]()
    {
        if (editor_.item)
        {
            if (editor_.item->kind == DockItemKind::ClockWidget)
            {
                config_.settings.clockAnalog = editor_.originalClockAnalog;
                if (config_.settings.clockWide != editor_.originalClockWide)
                {
                    config_.settings.clockWide = editor_.originalClockWide;
                    UpdateSurfaceAndGeometry();
                }
                config_.settings.clockDigitWeight = editor_.originalClockDigitWeight;
                config_.settings.clockAutoColor = editor_.originalClockAutoColor;
                config_.settings.clockThemes = editor_.originalClockThemes;
                config_.settings.digitalClockColors = editor_.originalDigitalClockColors;
                config_.settings.analogClockColors = editor_.originalAnalogClockColors;
            }
            if (editor_.item->kind == DockItemKind::SearchButton)
            {
                config_.settings.searchGlyphColor = editor_.originalSearchGlyphColor;
            }
            if (editor_.item->kind == DockItemKind::SystemTray)
            {
                config_.settings.controlCenterGlyphColor = editor_.originalControlCenterGlyphColor;
            }
            if (editor_.item->kind == DockItemKind::TrashWidget)
            {
                trashEmptyIcon_ = editor_.originalTrashEmptyIcon;
                trashFullIcon_ = editor_.originalTrashFullIcon;
            }
            editor_.item->plate = editor_.originalPlate;
            if (editor_.item->kind == DockItemKind::Collection)
                editor_.item->collectionColors = editor_.originalColors;
            editor_.item->iconSource = editor_.originalIconSource;
            editor_.item->icon.Reset();
            Render();
        }
    };

    form.onChange = [this, isCollection, isClock, colTypeChoice,
                     clockStyleChoice, pathControl,
                     &colMode, &loadColFolderPreview](ui::Form::Control& control)
    {
        if (isClock && &control == clockStyleChoice)
        {
            PreviewPlate();
            editor_.form->Refresh();
            return;
        }
        if (isCollection && &control == colTypeChoice)
        {
            if (colMode == 1 && !editor_.path.empty())
            {
                loadColFolderPreview(NormalizeFolderPath(editor_.path));
            }
            editor_.form->Refresh();
            return;
        }
        if (control.kind != ui::Form::Kind::Edit)
        {
            if (isCollection)
            {
                if (editor_.topColor != ColorRefOf(editor_.originalPlate.top, editor_.topColor))
                    editor_.customBottom = false;
                if (!editor_.customMenuColor)
                    editor_.menuColor = editor_.topColor;
            }
            PreviewPlate();
            if (control.kind == ui::Form::Kind::Switch
                || control.kind == ui::Form::Kind::Choice)
            {
                editor_.form->Refresh();
            }
        }
        else if (isCollection && &control == pathControl && colMode == 1)
        {
            loadColFolderPreview(NormalizeFolderPath(editor_.path));
            editor_.form->Refresh();
        }
    };
    form.onClose = [this, restorePlate]()
    {
        if (!editor_.saved)
        {
            restorePlate();
        }
        editor_.closed = true;
    };
    form.onButton = [this, restorePlate, isBuiltIn, isCollection, isClock,
                     allowCustomIconFile, &iconControl,
                     &trashEmptyIconControl, &trashFullIconControl,
                     &colMode, &draftColEntries](int id)
    {
        switch (id)
        {
        case kButtonCancel:
            restorePlate();
            editor_.closed = true;
            break;

        case kButtonRestore:
        {
            const IconBackdrop& backdrop = config_.settings.backdrop;
            if (isClock)
            {
                editor_.clockStyle = DockSettings{}.clockAnalog ? 1 : 0;
                editor_.clockWide = DockSettings{}.clockWide;
                editor_.clockDigitWeight = DockSettings{}.clockDigitWeight;
                editor_.clockColorMode = 0;
                editor_.clockThemes = DefaultClockThemes();
                for (size_t s = 0; s < 6; ++s)
                {
                    editor_.clockThemeQuarterHours[s] = std::clamp(
                        (editor_.clockThemes[s].startMinute + 7) / 15, 0, 95);
                }
                editor_.clockThemeExpanded = {};
                editor_.digitalClockColors = DigitalClockColors{};
                editor_.dividerOpacity = Percent(editor_.digitalClockColors.dividerOpacity);
                editor_.analogClockColors = AnalogClockColors{};
                editor_.analogOpacity = Percent(editor_.analogClockColors.opacity);
                editor_.analogBorderOpacity = Percent(editor_.analogClockColors.borderOpacity);
                editor_.plateEnabled = true;
                editor_.iconScale = 104;
                editor_.customOpacity = true;
                editor_.opacity = 100;
                editor_.customBottom = true;
                editor_.gradientStyle = 1;
                editor_.topColor = RGB(0x9D, 0x9D, 0x9D);
                editor_.bottomColor = RGB(0x30, 0x30, 0x30);
                editor_.customStroke = true;
                editor_.strokeColor = RGB(0xFF, 0xFF, 0xFF);
                editor_.customStrokeOpacity = true;
                editor_.strokeOpacity = 36;
            }
            else if (isCollection)
            {
                const auto plate = DefaultCollectionPlate();
                const CollectionColors colors;
                editor_.plateEnabled = true;
                editor_.iconScale = 100;
                editor_.opacity = Percent(plate.opacity);
                editor_.customBottom = false;
                editor_.topColor = ColorRefOf(plate.top, 0);
                editor_.strokeColor = RGB(255, 255, 255);
                editor_.strokeOpacity = Percent(plate.strokeOpacity);
                editor_.placeholderColor = ColorRefOf(colors.placeholder, 0);
                editor_.placeholderOpacity = Percent(colors.placeholderOpacity);
                editor_.customMenuColor = false;
                editor_.menuColor = editor_.topColor;
                editor_.menuOpacity = Percent(colors.menuOpacity);
            }
            else if (isBuiltIn)
            {
                editor_.plateEnabled = (editor_.item
                    && editor_.item->kind != DockItemKind::DownloadsWidget
                    && editor_.item->kind != DockItemKind::TrashWidget);
                editor_.plateCustom = false;
                editor_.borderExpanded = false;
                editor_.iconScale = Percent(backdrop.iconScale);
                editor_.customOpacity = false;
                editor_.opacity = Percent(backdrop.opacity);
                editor_.customBottom = backdrop.customBottom;
                editor_.gradientStyle = backdrop.gradientStyle;
                editor_.customStroke = false;
                editor_.customStrokeOpacity = false;
                editor_.strokeOpacity = Percent(backdrop.strokeOpacity);
                editor_.topColor = ColorRefOf(backdrop.top, RGB(0xBA, 0xBA, 0xBA));
                editor_.bottomColor = ColorRefOf(backdrop.bottom, RGB(0x67, 0x6E, 0x76));
                editor_.strokeColor = ColorRefOf(backdrop.strokeColor, RGB(255, 255, 255));

                if (editor_.item && editor_.item->kind == DockItemKind::TrashWidget)
                {
                    editor_.resetTrashEmptyIcon = true;
                    editor_.resetTrashFullIcon = true;
                    editor_.pendingTrashEmptyIcon.Reset();
                    editor_.pendingTrashFullIcon.Reset();
                    trashEmptyIcon_ = CreateSystemDockGlyph(
                        icons_.Factory(), SystemDockGlyph::TrashEmpty);
                    trashFullIcon_ = CreateSystemDockGlyph(
                        icons_.Factory(), SystemDockGlyph::TrashFull);
                    editor_.item->iconSource = (trashItemCount_ > 0 && trashFullIcon_)
                        ? trashFullIcon_ : trashEmptyIcon_;
                    editor_.item->icon.Reset();
                    if (trashEmptyIconControl)
                    {
                        editor_.form->SetText(*trashEmptyIconControl,
                                              UiText(L"使用默认图标"));
                    }
                    if (trashFullIconControl)
                    {
                        editor_.form->SetText(*trashFullIconControl,
                                              UiText(L"使用默认图标"));
                    }
                }
                else if (allowCustomIconFile && editor_.item)
                {
                    editor_.resetDefaultIcon = true;
                    if (editor_.item->kind == DockItemKind::SearchButton)
                    {
                        editor_.searchGlyphColor = DockSettings{}.searchGlyphColor;
                    }
                    else if (editor_.item->kind == DockItemKind::SystemTray)
                    {
                        editor_.controlCenterGlyphColor = DockSettings{}.controlCenterGlyphColor;
                    }
                    if (editor_.item->kind == DockItemKind::FileExplorer)
                    {
                        editor_.pendingIcon = icons_.Inspect(
                            WindowsExplorerPath(), 256).icon;
                    }
                    else
                    {
                        editor_.pendingIcon = CreateSystemDockGlyph(
                            icons_.Factory(),
                            editor_.item->kind == DockItemKind::StartButton
                                ? SystemDockGlyph::Start
                                : (editor_.item->kind == DockItemKind::SystemTray
                                       ? SystemDockGlyph::SystemTray
                                       : (editor_.item->kind == DockItemKind::SystemSettings
                                              ? SystemDockGlyph::Settings
                                              : SystemDockGlyph::Search)),
                            editor_.item->kind == DockItemKind::SystemTray
                                ? editor_.controlCenterGlyphColor
                                : editor_.searchGlyphColor);
                    }
                    editor_.pendingIconPath.clear();
                    editor_.item->iconSource = editor_.pendingIcon;
                    editor_.item->icon.Reset();
                    if (iconControl)
                    {
                        editor_.form->SetText(*iconControl,
                                              UiText(L"使用默认图标"));
                    }
                }
            }
            else
            {
                editor_.plateEnabled = true;
                editor_.plateCustom = false;
                editor_.borderExpanded = false;
                editor_.iconScale = Percent(backdrop.iconScale);
                editor_.customOpacity = false;
                editor_.opacity = Percent(backdrop.opacity);
                editor_.customBottom = backdrop.customBottom;
                editor_.gradientStyle = backdrop.gradientStyle;
                editor_.customStroke = false;
                editor_.customStrokeOpacity = false;
                editor_.strokeOpacity = Percent(backdrop.strokeOpacity);
                editor_.topColor = ColorRefOf(backdrop.top, RGB(0xBA, 0xBA, 0xBA));
                editor_.bottomColor = ColorRefOf(backdrop.bottom, RGB(0x67, 0x6E, 0x76));
                editor_.strokeColor = ColorRefOf(backdrop.strokeColor, RGB(255, 255, 255));
            }
            editor_.form->Refresh();
            PreviewPlate();
            break;
        }

        case kButtonSave:
        {
            if (!editor_.item)
            {
                editor_.closed = true;
                break;
            }

            DockItem& target = *editor_.item;

            if (isCollection)
            {
                std::wstring colName = editor_.name;
                const std::wstring cacheDir = GetIconCacheDir();
                std::vector<std::wstring> oldIconFiles;
                if (!target.collectionIsFolder)
                {
                    for (const CollectionEntry& prev : target.collectionEntries)
                    {
                        if (!prev.iconFile.empty())
                        {
                            oldIconFiles.push_back(prev.iconFile);
                        }
                    }
                }

                if (colMode == 1)
                {
                    const std::wstring norm = NormalizeFolderPath(editor_.path);
                    if (!IsDirectoryPath(norm))
                    {
                        ShowAlert(UiText(L"请选择有效文件夹"),
                                  UiText(L"文件夹合集需要指定一个存在的本地目录。"),
                                  L"好", nullptr);
                        break;
                    }
                    target.collectionIsFolder = true;
                    target.targetPath = norm;
                    target.resolvedPath = norm;
                    target.collectionFolderStamp = 0;
                    for (const std::wstring& oldFile : oldIconFiles)
                    {
                        DeleteFileIfExists(cacheDir + L"\\" + oldFile);
                    }
                    RefreshCollectionPreview(target, true);
                    if (colName.empty())
                    {
                        colName = GetFileName(target.targetPath);
                    }
                }
                else
                {
                    target.collectionIsFolder = false;
                    target.targetPath.clear();
                    target.resolvedPath.clear();
                    target.collectionFolderStamp = 0;

                    target.collectionEntries.clear();
                    target.collectionEntries.reserve(draftColEntries.size());
                    for (DraftColEntry& draft : draftColEntries)
                    {
                        if (draft.icon)
                        {
                            if (draft.iconDirty || draft.entry.iconFile.empty())
                            {
                                const std::wstring stamp = draft.iconDirty
                                    ? (L"_" + std::to_wstring(GetTickCount64()))
                                    : std::wstring();
                                draft.entry.iconFile = MakeCollectionIconFile(
                                    draft.entry.path + stamp);
                            }
                            const std::wstring cachePath =
                                cacheDir + L"\\" + draft.entry.iconFile;
                            if (draft.iconDirty || !FileExists(cachePath))
                            {
                                icons_.SaveToCache(draft.icon.Get(), cachePath);
                            }
                        }
                        target.collectionEntries.push_back(
                            std::move(draft.entry));
                    }

                    for (const std::wstring& oldFile : oldIconFiles)
                    {
                        const bool kept = std::any_of(
                            target.collectionEntries.begin(),
                            target.collectionEntries.end(),
                            [&](const CollectionEntry& cur)
                            {
                                return EqualsIgnoreCase(cur.iconFile, oldFile);
                            });
                        if (!kept)
                        {
                            DeleteFileIfExists(cacheDir + L"\\" + oldFile);
                        }
                    }

                    RefreshCollectionPreview(target, false);
                }

                if (colName.empty())
                {
                    colName = UiText(L"合集");
                }
                target.name = colName;
                RebuildItemPointers();
                SyncDirectoryWatches();
                UpdateSurfaceAndGeometry();
                RepositionWindow();

                PreviewPlate();
                PlateStyle& plate = target.plate;
                const float chosen =
                    static_cast<float>(editor_.iconScale) / 100.0f;
                plate.iconScale =
                    std::abs(chosen - 1.0f) < 0.005f ? 0.0f : chosen;

                editor_.saved = true;
                editor_.closed = true;
                break;
            }

            if (isBuiltIn)
            {
                if (target.kind == DockItemKind::TrashWidget)
                {
                    const std::wstring cacheDir = GetIconCacheDir();
                    if (editor_.resetTrashEmptyIcon)
                    {
                        if (!config_.settings.trashEmptyIconFile.empty())
                        {
                            DeleteFileIfExists(cacheDir + L"\\"
                                               + config_.settings.trashEmptyIconFile);
                            config_.settings.trashEmptyIconFile.clear();
                        }
                    }
                    else if (editor_.pendingTrashEmptyIcon)
                    {
                        config_.settings.trashEmptyIconFile = L"__lightdock_trash_empty.png";
                        icons_.SaveToCache(
                            editor_.pendingTrashEmptyIcon.Get(),
                            cacheDir + L"\\" + config_.settings.trashEmptyIconFile);
                    }

                    if (editor_.resetTrashFullIcon)
                    {
                        if (!config_.settings.trashFullIconFile.empty())
                        {
                            DeleteFileIfExists(cacheDir + L"\\"
                                               + config_.settings.trashFullIconFile);
                            config_.settings.trashFullIconFile.clear();
                        }
                    }
                    else if (editor_.pendingTrashFullIcon)
                    {
                        config_.settings.trashFullIconFile = L"__lightdock_trash_full.png";
                        icons_.SaveToCache(
                            editor_.pendingTrashFullIcon.Get(),
                            cacheDir + L"\\" + config_.settings.trashFullIconFile);
                    }
                    ReloadTrashIcons();
                }
                else if (allowCustomIconFile)
                {
                    if (editor_.resetDefaultIcon)
                    {
                        if (!target.iconFile.empty())
                        {
                            DeleteFileIfExists(GetIconCacheDir() + L"\\"
                                               + target.iconFile);
                            target.iconFile.clear();
                        }
                        if (editor_.pendingIcon)
                        {
                            target.iconSource = editor_.pendingIcon;
                            target.icon.Reset();
                        }
                    }
                    else if (editor_.pendingIcon)
                    {
                        if (target.iconFile.empty())
                        {
                            target.iconFile = target.id + L".png";
                        }
                        target.iconSource = editor_.pendingIcon;
                        target.icon.Reset();
                        icons_.SaveToCache(
                            editor_.pendingIcon.Get(),
                            GetIconCacheDir() + L"\\" + target.iconFile);
                    }
                }

                PreviewPlate();
                PlateStyle& plate = target.plate;
                const float chosen =
                    static_cast<float>(editor_.iconScale) / 100.0f;
                const float baseScale = isClock
                    ? 1.0f : config_.settings.backdrop.iconScale;
                plate.iconScale =
                    std::abs(chosen - baseScale) < 0.005f ? 0.0f : chosen;

                editor_.saved = true;
                editor_.closed = true;
                break;
            }

            std::wstring name = editor_.name;
            const std::wstring path = editor_.path;
            std::wstring arguments = editor_.arguments;

            if (!path.empty() && path != target.targetPath)
            {
                AppInfo info = icons_.Inspect(path, 256);

                target.targetPath = path;
                target.resolvedPath =
                    info.resolvedPath.empty() ? path : info.resolvedPath;
                target.processName = GetFileName(target.resolvedPath);
                // Editing the target must not keep the previous app's identity.
                target.appUserModelId =
                    AppLauncher::ResolvePackagedAppId(target.resolvedPath);

                if (name.empty())
                {
                    name = info.name;
                }

                // A shortcut already carries its own arguments.
                if (GetFileExtension(path) == L".lnk")
                {
                    arguments.clear();
                }

                if (!editor_.pendingIcon && info.icon)
                {
                    editor_.pendingIcon = info.icon;
                }
            }

            if (name.empty())
            {
                name = GetFileStem(target.resolvedPath);
            }

            target.name = name;
            target.arguments = arguments;

            if (editor_.pendingIcon)
            {
                if (target.iconFile.empty())
                {
                    target.iconFile = target.id + L".png";
                }
                target.iconSource = editor_.pendingIcon;
                target.icon.Reset();

                // Persist every chosen icon into LightDock's own cache,
                // including custom PNGs. Otherwise a PNG previews correctly
                // for this session but the old cached icon returns after the
                // next launch.
                icons_.SaveToCache(
                    editor_.pendingIcon.Get(),
                    GetIconCacheDir() + L"\\" + target.iconFile);
            }

            // --- plate look --------------------------------------------------
            PreviewPlate();
            PlateStyle& plate = target.plate;

            // Pin the ratio only when it deviates from the global default;
            // matching values stay unpinned so global changes keep working.
            const float chosen = static_cast<float>(editor_.iconScale) / 100.0f;
            plate.iconScale =
                std::abs(chosen - config_.settings.backdrop.iconScale) < 0.005f
                ? 0.0f : chosen;

            editor_.saved = true;
            editor_.closed = true;
            break;
        }

        default:
            break;
        }
    };

    if (!isBuiltIn && initialPage > 0)
    {
        form.SelectPage(initialPage);
    }

    const std::wstring titleName = isClock
        ? std::wstring(UiText(L"数字时钟"))
        : (item.kind == DockItemKind::TrashWidget
            ? std::wstring(UiText(L"回收站")) : item.name);

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    // The title names the app being configured so the user always knows
    // which entry they are editing.
    options.title = std::wstring(UiText(L"图标配置 — ")) + titleName;
    options.width = 560.0f;
    options.height = 600.0f;
    options.navigation = isBuiltIn && !isClock
        ? ui::Navigation::None : ui::Navigation::Segmented;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        editor_ = ItemEditor{};
        return false;
    }

    // Modal: the dock keeps painting but stops reacting to the mouse.
    RunModal(form.Handle(), editor_.closed);

    if (!editor_.saved)
    {
        restorePlate();
    }

    const bool saved = editor_.saved;
    editor_.form->Destroy();
    editor_.form.reset();
    editor_.item = nullptr;
    return saved;
}


} // namespace ld
