#include "AppInternal.h"

namespace ld
{

void App::RefreshCollectionPreview(DockItem& item, bool forceFolderRescan)
{
    if (item.kind != DockItemKind::Collection)
    {
        return;
    }

    const std::wstring cacheDir = GetIconCacheDir();
    if (item.collectionIsFolder)
    {
        const ULONGLONG stamp = FolderWriteStamp(item.targetPath);
        if (!forceFolderRescan && stamp != 0 && stamp == item.collectionFolderStamp
            && !item.collectionEntries.empty())
        {
            return;
        }
        item.collectionFolderStamp = stamp;
        item.collectionEntries = EnumerateFolderCollectionEntries(item.targetPath);

        for (size_t i = 0; i < 4; ++i)
        {
            item.collectionPreviewSources[i].Reset();
            if (i < item.collectionEntries.size())
            {
                AppInfo info = icons_.Inspect(item.collectionEntries[i].path, 128);
                item.collectionPreviewSources[i] = std::move(info.icon);
            }
        }
    }
    else
    {
        for (size_t i = 0; i < 4; ++i)
        {
            item.collectionPreviewSources[i].Reset();
            if (i >= item.collectionEntries.size())
            {
                continue;
            }
            CollectionEntry& entry = item.collectionEntries[i];
            ComPtr<IWICBitmap> bmp;
            if (!entry.iconFile.empty())
            {
                bmp = icons_.LoadFromCache(cacheDir + L"\\" + entry.iconFile);
            }
            if (!bmp)
            {
                const std::wstring& inspectPath = !entry.path.empty()
                    ? entry.path : entry.resolvedPath;
                if (!inspectPath.empty())
                {
                    bmp = icons_.Inspect(inspectPath, 128).icon;
                    if (bmp)
                    {
                        if (entry.iconFile.empty())
                        {
                            entry.iconFile = MakeCollectionIconFile(inspectPath);
                        }
                        icons_.SaveToCache(bmp.Get(),
                                           cacheDir + L"\\" + entry.iconFile);
                    }
                }
            }
            item.collectionPreviewSources[i] = std::move(bmp);
        }
    }

    item.ResetCollectionBitmaps();
    needsRender_ = true;
}

std::wstring App::NextCollectionName() const
{
    std::wstring base = UiText(L"新建合集");
    std::wstring defaultName = base;
    int suffix = 2;
    auto existsName = [&](const std::wstring& test)
    {
        return std::any_of(items_.begin(), items_.end(),
            [&](const std::unique_ptr<DockItem>& existing)
            {
                return existing->kind == DockItemKind::Collection
                    && EqualsIgnoreCase(existing->name, test);
            });
    };
    while (existsName(defaultName))
    {
        defaultName = base + L" " + std::to_wstring(suffix++);
    }
    return defaultName;
}

bool App::ShowCreateCollectionDialog()
{
    if (!window_.Handle())
    {
        return false;
    }

    const std::wstring defaultName = NextCollectionName();

    struct DraftEntry
    {
        CollectionEntry entry;
        ComPtr<IWICBitmap> icon;
        bool iconDirty = false;
    };

    std::wstring name = defaultName;
    std::wstring folderPath;
    int mode = 0; // 0 = custom, 1 = folder
    bool userEditedName = false;
    bool closed = false;
    bool created = false;
    std::vector<DraftEntry> customEntries;
    std::vector<DraftEntry> folderPreviewEntries;

    ComPtr<IWICBitmap> headerGlyph = CreateSystemDockGlyph(
        icons_.Factory(), SystemDockGlyph::Collection);

    auto cleanSubtitlePath = [](const std::wstring& filePath) -> std::wstring
    {
        std::wstring parent = GetParentDirectory(filePath);
        while (parent.size() > 3
               && (parent.back() == L'\\' || parent.back() == L'/'))
        {
            parent.pop_back();
        }
        return parent;
    };

    auto loadFolderPreview = [&](const std::wstring& dir)
    {
        folderPreviewEntries.clear();
        if (!IsDirectoryPath(dir))
        {
            return;
        }
        std::vector<CollectionEntry> scanned =
            EnumerateFolderCollectionEntries(dir);
        const size_t limit = (std::min)(
            scanned.size(), static_cast<size_t>(30));
        folderPreviewEntries.reserve(limit);
        for (size_t i = 0; i < limit; ++i)
        {
            DraftEntry d;
            d.entry = std::move(scanned[i]);
            d.icon = icons_.Inspect(d.entry.path, 48).icon;
            folderPreviewEntries.push_back(std::move(d));
        }
    };

    auto addDraftPaths = [&](const std::vector<std::wstring>& paths)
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
                customEntries.begin(), customEntries.end(),
                [&](const DraftEntry& existing)
                {
                    return EqualsIgnoreCase(existing.entry.path, normalized);
                });
            if (duplicate)
            {
                continue;
            }

            DraftEntry draft;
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
            customEntries.push_back(std::move(draft));
        }
    };

    ui::Form form;
    form.AddPage(UiText(L"合集"));
    form.AddSection();
    form.AddHeader(
        [&]() -> IWICBitmapSource* { return headerGlyph.Get(); },
        [&]() { return name.empty() ? std::wstring(UiText(L"新建合集")) : name; },
        [&]() -> std::wstring
        {
            if (mode == 1)
            {
                return folderPath.empty()
                    ? std::wstring(UiText(L"文件夹合集（未选择目录）"))
                    : folderPath;
            }
            return std::wstring(UiText(L"自定义合集 · "))
                + std::to_wstring(customEntries.size())
                + UiText(L" 项");
        },
        48.0f);

    form.AddSection(UiText(L"合集设置"));
    ui::Form::Control& nameField = form.AddEdit(UiText(L"名称"), &name);
    ui::Form::Control& typeChoice = form.AddChoice(
        UiText(L"合集类型"), &mode,
        {
            UiText(L"自定义合集（多来源手动添加）"),
            UiText(L"监控文件夹（自动同步目录变化）"),
        });

    ui::Form::Control* pathControl = nullptr;
    pathControl = &form.AddEdit(
        UiText(L"监控文件夹"), &folderPath, UiText(L"浏览…"),
        [&]()
        {
            const std::wstring picked = PickFolder(UiText(L"选择文件夹"));
            if (picked.empty())
            {
                return;
            }
            const std::wstring norm = NormalizeFolderPath(picked);
            form.SetText(*pathControl, norm);
            if (!userEditedName || name.empty())
            {
                const std::wstring leaf = GetFileName(norm);
                if (!leaf.empty())
                {
                    form.SetText(nameField, leaf);
                }
            }
            loadFolderPreview(norm);
            form.Refresh();
        });
    pathControl->enabled = [&]() { return mode == 1; };

    form.AddSection(
        UiText(L"添加条目"),
        UiText(L"自定义合集支持修改每项的名称与图标；如需自动同步整个目录，请在上方选择“监控文件夹”"));
    form.AddAction(
        UiText(L"添加文件"), UiText(L"添加文件…"),
        [&]()
        {
            const std::vector<std::wstring> files = PickCollectionFiles();
            if (!files.empty())
            {
                addDraftPaths(files);
                form.Refresh();
            }
        }).enabled = [&]() { return mode == 0; };

    form.AddSection(UiText(L"合集内容"));
    ui::Form::Control& listCtrl = form.AddItemList(
        UiText(L"暂无条目：可拖入文件到这里"),
        [&]()
        {
            std::vector<ui::Form::ListItem> out;
            const std::vector<DraftEntry>& src =
                (mode == 1) ? folderPreviewEntries : customEntries;
            out.reserve(src.size());
            for (const DraftEntry& d : src)
            {
                ui::Form::ListItem li;
                li.title = d.entry.name;
                li.subtitle = cleanSubtitlePath(d.entry.path);
                li.icon = AsBitmapSource(d.icon.Get());
                out.push_back(std::move(li));
            }
            return out;
        },
        [&](size_t idx)
        {
            if (mode == 0 && idx < customEntries.size())
            {
                customEntries.erase(
                    customEntries.begin() + static_cast<ptrdiff_t>(idx));
            }
        });
    listCtrl.dynamicEmptyText = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"暂无目录：可选择或拖入文件夹到这里"))
            : std::wstring(UiText(L"暂无条目：可拖入文件到这里"));
    };
    listCtrl.dynamicEmptySubtext = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"此模式自动监控整个文件夹内容并实时同步，不是批量导入"))
            : std::wstring(UiText(L"支持程序、快捷方式、网址或文件，或点击上方「添加文件…」"));
    };
    listCtrl.dynamicDropFooter = [&]() -> std::wstring
    {
        return mode == 1
            ? std::wstring(UiText(L"拖入其他文件夹可切换监控目录"))
            : std::wstring(UiText(L"可继续拖入文件到这里添加"));
    };
    listCtrl.listEditable = [&]() { return mode == 0; };
    listCtrl.editButtonText = UiText(L"编辑");
    listCtrl.onListReorder = [&](size_t from, size_t to)
    {
        if (mode == 0)
        {
            RotateItem(customEntries, from, to);
        }
    };
    listCtrl.onListEdit = [&](size_t idx)
    {
        if (mode == 0 && idx < customEntries.size())
        {
            ShowEditCollectionEntryDialog(
                form.Handle(),
                customEntries[idx].entry,
                customEntries[idx].icon,
                customEntries[idx].iconDirty);
        }
    };

    form.onDropFiles = [&](const std::vector<std::wstring>& dropped)
    {
        if (mode == 1)
        {
            std::wstring chosenDir;
            std::wstring chosenLeaf;
            for (const std::wstring& raw : dropped)
            {
                if (IsDirectoryPath(raw))
                {
                    chosenDir = NormalizeFolderPath(raw);
                    break;
                }
                if (GetFileExtension(raw) == L".lnk")
                {
                    std::wstring resolved;
                    std::wstring args;
                    if (ResolveShortcut(raw, resolved, args)
                        && IsDirectoryPath(resolved))
                    {
                        chosenDir = NormalizeFolderPath(resolved);
                        chosenLeaf = GetFileStem(raw);
                        break;
                    }
                }
            }
            if (!chosenDir.empty())
            {
                form.SetText(*pathControl, chosenDir);
                if (!userEditedName || name.empty())
                {
                    const std::wstring label = !chosenLeaf.empty()
                        ? chosenLeaf : GetFileName(chosenDir);
                    if (!label.empty())
                    {
                        form.SetText(nameField, label);
                    }
                }
                loadFolderPreview(chosenDir);
            }
        }
        else
        {
            addDraftPaths(dropped);
        }
    };

    constexpr int kBtnCreate = 1;
    constexpr int kBtnCancel = 2;
    constexpr int kBtnClear = 3;

    form.AddButton(kBtnClear, UiText(L"清空列表"), ui::ButtonRole::Normal, true);
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnCreate, UiText(L"创建合集"), ui::ButtonRole::Primary);

    form.onChange = [&](ui::Form::Control& c)
    {
        if (&c == &nameField)
        {
            userEditedName = true;
        }
        else if (&c == &typeChoice)
        {
            if (mode == 1 && !folderPath.empty())
            {
                loadFolderPreview(NormalizeFolderPath(folderPath));
            }
            form.Refresh();
        }
        else if (&c == pathControl && mode == 1)
        {
            loadFolderPreview(NormalizeFolderPath(folderPath));
            form.Refresh();
        }
    };
    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnClear)
        {
            if (mode == 0)
            {
                customEntries.clear();
                form.Refresh();
            }
            return;
        }
        if (id == kBtnCreate)
        {
            if (mode == 1)
            {
                const std::wstring norm = NormalizeFolderPath(folderPath);
                if (!IsDirectoryPath(norm))
                {
                    ShowAlert(UiText(L"请选择有效文件夹"),
                              UiText(L"文件夹合集需要指定一个存在的本地目录。"),
                              L"好", nullptr);
                    return;
                }
                std::wstring finalName = name;
                if (finalName.empty())
                {
                    finalName = GetFileName(norm);
                }
                AddFolderCollection(norm, finalName);
                created = true;
                closed = true;
                return;
            }

            std::wstring finalName = name;
            if (finalName.empty())
            {
                finalName = defaultName;
            }

            const std::wstring seed = L"custom_collection_"
                + std::to_wstring(GetTickCount64()) + L"_" + finalName;
            const std::wstring cacheDir = GetIconCacheDir();

            auto item = std::make_unique<DockItem>();
            item->kind = DockItemKind::Collection;
            item->id = MakeStableId(seed);
            item->name = finalName;
            item->collectionIsFolder = false;
            item->plate = DefaultCollectionPlate();
            item->iconSource = CreateSystemDockGlyph(
                icons_.Factory(), SystemDockGlyph::Collection);
            item->scale = 1.0f;
            item->scaleSpring.Reset(1.0f);
            item->bounceSpring.Reset(0.0f);
            item->bounceSpring.AddImpulse(-8.0f * dockScale_);

            for (DraftEntry& draft : customEntries)
            {
                if (draft.icon)
                {
                    if (draft.iconDirty || draft.entry.iconFile.empty())
                    {
                        const std::wstring stamp = draft.iconDirty
                            ? (L"_" + std::to_wstring(GetTickCount64()))
                            : std::wstring();
                        draft.entry.iconFile =
                            MakeCollectionIconFile(draft.entry.path + stamp);
                    }
                    icons_.SaveToCache(
                        draft.icon.Get(),
                        cacheDir + L"\\" + draft.entry.iconFile);
                }
                item->collectionEntries.push_back(std::move(draft.entry));
            }
            RefreshCollectionPreview(*item, false);

            auto transientBegin = std::find_if(
                items_.begin(), items_.end(),
                [](const std::unique_ptr<DockItem>& existing)
                {
                    return existing->kind == DockItemKind::RunningTransient;
                });
            items_.insert(transientBegin, std::move(item));
            RebuildItemPointers();

            SaveConfiguration();
            UpdateSurfaceAndGeometry();
            RepositionWindow();
            WakeAnimation();

            created = true;
            closed = true;
        }
    };

    ui::Form::Options options;
    options.owner = window_.Handle();
    options.instance = instance_;
    options.title = UiText(L"添加合集");
    options.width = 560.0f;
    options.height = 580.0f;
    options.navigation = ui::Navigation::None;
    options.icon = AppIconHandle();
    options.center = CurrentWorkArea();

    if (!form.Create(options))
    {
        return false;
    }

    RunModal(form.Handle(), closed);
    form.Destroy();
    return created;
}

bool App::ShowEditCollectionEntryDialog(HWND parentOwner,
                                        CollectionEntry& entry,
                                        ComPtr<IWICBitmap>& icon,
                                        bool& iconDirty)
{
    HWND owner = (parentOwner && IsWindow(parentOwner))
        ? parentOwner : window_.Handle();
    if (!owner)
    {
        return false;
    }

    std::wstring name = entry.name;
    ComPtr<IWICBitmap> draftIcon = icon;
    bool localIconDirty = false;
    std::wstring iconLabel = draftIcon
        ? std::wstring(UiText(L"当前图标"))
        : std::wstring(UiText(L"默认图标"));
    bool saved = false;
    bool closed = false;

    ui::Form form;
    form.AddPage(UiText(L"编辑条目"));
    form.AddSection();
    form.AddHeader(
        [&]() -> IWICBitmapSource* { return draftIcon.Get(); },
        [&]() { return name.empty() ? entry.name : name; },
        [&]() { return entry.path; },
        44.0f);

    form.AddSection(UiText(L"条目设置"));
    form.AddEdit(UiText(L"名称"), &name);

    ui::Form::Control* iconControl = nullptr;
    iconControl = &form.AddEdit(
        UiText(L"图标"), &iconLabel, UiText(L"浏览…"),
        [&]()
        {
        const COMDLG_FILTERSPEC filters[] =
        {
            {L"图片或程序 (*.png; *.ico; *.jpg; *.jpeg; *.bmp; *.webp; *.gif; *.exe; *.lnk)",
             L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.exe;*.lnk"},
            {L"图片或 ICO (*.png; *.ico; *.jpg; *.bmp)",
             L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.webp;*.gif"},
            {L"所有文件 (*.*)", L"*.*"},
        };
        const std::wstring path = PickFile(
            UiText(L"选择图标"), filters, ARRAYSIZE(filters));
        if (path.empty())
        {
            return;
        }

        ComPtr<IWICBitmap> chosen;
        const std::wstring ext = GetFileExtension(path);
        if (EqualsIgnoreCase(ext, L".png")
            || EqualsIgnoreCase(ext, L".ico")
            || EqualsIgnoreCase(ext, L".jpg")
            || EqualsIgnoreCase(ext, L".jpeg")
            || EqualsIgnoreCase(ext, L".bmp")
            || EqualsIgnoreCase(ext, L".webp")
            || EqualsIgnoreCase(ext, L".gif"))
        {
            chosen = icons_.LoadImageFile(path, 256);
        }
        if (!chosen)
        {
            chosen = icons_.Inspect(path, 256).icon;
        }

        if (chosen)
        {
            SaveBitmapToIconLibrary(chosen.Get(), GetFileStem(path), path);
            draftIcon = std::move(chosen);
            localIconDirty = true;
            form.SetText(*iconControl, GetFileName(path));
            form.Refresh();
        }
    });
    iconControl->readOnly = true;
    iconControl->secondaryButtonText = UiText(L"从图标库选择");
    iconControl->onSecondaryButton = [&]()
    {
        ComPtr<IWICBitmap> chosen;
        std::wstring label;
        if (ShowIconLibraryPicker(form.Handle(), chosen, label) && chosen)
        {
            draftIcon = std::move(chosen);
            localIconDirty = true;
            form.SetText(*iconControl,
                         std::wstring(UiText(L"图标库：")) + label);
            form.Refresh();
        }
    };

    auto applyEntryClipboardIcon = [&]()
    {
        std::wstring label;
        ComPtr<IWICBitmap> chosen = icons_.LoadImageFromClipboard(
            form.Handle(), 256, nullptr, &label);
        if (chosen)
        {
            SaveBitmapToIconLibrary(
                chosen.Get(),
                label.empty() ? std::wstring() : GetFileStem(label));
            draftIcon = std::move(chosen);
            localIconDirty = true;
            form.SetText(*iconControl,
                         label.empty() ? std::wstring(UiText(L"剪贴板图片")) : label);
            form.Refresh();
        }
    };

    form.AddSection();
    form.AddDropZone(
        UiText(L"拖放图片或 ICO 到此处更换图标"),
        UiText(L"也支持按 Ctrl+V 或点击此处粘贴剪贴板图片"),
        applyEntryClipboardIcon);
    form.onDropFiles = [&](const std::vector<std::wstring>& dropped)
    {
        for (const std::wstring& path : dropped)
        {
            if (path.empty() || !FileExists(path)) continue;
            ComPtr<IWICBitmap> chosen = icons_.LoadImageFile(path, 256);
            if (!chosen) chosen = icons_.Inspect(path, 256).icon;
            if (chosen)
            {
                SaveBitmapToIconLibrary(chosen.Get(), GetFileStem(path), path);
                draftIcon = std::move(chosen);
                localIconDirty = true;
                form.SetText(*iconControl, GetFileName(path));
                form.Refresh();
                break;
            }
        }
    };
    form.onPaste = applyEntryClipboardIcon;

    constexpr int kBtnOk = 1;
    constexpr int kBtnCancel = 2;
    constexpr int kBtnResetIcon = 3;

    form.AddButton(kBtnResetIcon, UiText(L"恢复默认图标"),
                   ui::ButtonRole::Normal, true);
    form.AddButton(kBtnCancel, UiText(L"取消"));
    form.AddButton(kBtnOk, UiText(L"确定"), ui::ButtonRole::Primary);

    form.onClose = [&]() { closed = true; };
    form.onButton = [&](int id)
    {
        if (id == kBtnCancel)
        {
            closed = true;
            return;
        }
        if (id == kBtnResetIcon)
        {
            draftIcon = icons_.Inspect(entry.path, 128).icon;
            localIconDirty = true;
            form.SetText(*iconControl, UiText(L"默认图标"));
            form.Refresh();
            return;
        }
        if (id == kBtnOk)
        {
            if (!name.empty())
            {
                entry.name = name;
            }
            if (localIconDirty)
            {
                icon = std::move(draftIcon);
                iconDirty = true;
            }
            saved = true;
            closed = true;
        }
    };

    ui::Form::Options options;
    options.owner = owner;
    options.instance = instance_;
    options.title = UiText(L"编辑合集条目");
    options.width = 520.0f;
    options.height = 415.0f;
    options.navigation = ui::Navigation::None;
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
    return saved;
}

void App::AddFolderCollection(const std::wstring& folderPath,
                              const std::wstring& customName,
                              int insertIndex)
{
    const std::wstring normalized = NormalizeFolderPath(folderPath);
    if (!IsDirectoryPath(normalized))
    {
        return;
    }

    for (const auto& existing : items_)
    {
        if (existing->kind == DockItemKind::Collection
            && existing->collectionIsFolder
            && EqualsIgnoreCase(existing->targetPath, normalized))
        {
            existing->bounceSpring.AddImpulse(-8.0f * dockScale_);
            WakeAnimation();
            return;
        }
    }

    std::wstring label = customName;
    if (label.empty())
    {
        label = GetFileName(normalized);
        if (label.empty())
        {
            label = GetShellDisplayName(normalized);
        }
        if (label.empty())
        {
            label = normalized;
        }
    }

    auto item = std::make_unique<DockItem>();
    item->kind = DockItemKind::Collection;
    item->id = MakeStableId(L"folder_collection:" + normalized);
    item->name = label;
    item->targetPath = normalized;
    item->resolvedPath = normalized;
    item->collectionIsFolder = true;
    item->plate = DefaultCollectionPlate();
    item->iconSource = CreateSystemDockGlyph(
        icons_.Factory(), SystemDockGlyph::Collection);
    item->scale = 1.0f;
    item->scaleSpring.Reset(1.0f);
    item->bounceSpring.Reset(0.0f);
    item->bounceSpring.AddImpulse(-8.0f * dockScale_);
    RefreshCollectionPreview(*item, true);

    auto transientBegin = std::find_if(
        items_.begin(), items_.end(),
        [](const std::unique_ptr<DockItem>& existing)
        {
            return existing->kind == DockItemKind::RunningTransient;
        });
    const int maxInsert = static_cast<int>(
        std::distance(items_.begin(), transientBegin));
    auto insertPos = (insertIndex >= 0)
        ? items_.begin() + std::clamp(insertIndex, 0, maxInsert)
        : transientBegin;
    items_.insert(insertPos, std::move(item));
    RebuildItemPointers();
    SyncDirectoryWatches();

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::AddPathsToCollection(size_t collectionIndex,
                               const std::vector<std::wstring>& paths)
{
    if (collectionIndex >= items_.size()
        || items_[collectionIndex]->kind != DockItemKind::Collection
        || items_[collectionIndex]->collectionIsFolder
        || paths.empty())
    {
        return;
    }

    DockItem& collection = *items_[collectionIndex];
    const std::wstring cacheDir = GetIconCacheDir();
    bool addedAny = false;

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
            collection.collectionEntries.begin(),
            collection.collectionEntries.end(),
            [&](const CollectionEntry& existing)
            {
                return EqualsIgnoreCase(existing.path, normalized);
            });
        if (duplicate)
        {
            continue;
        }

        CollectionEntry entry;
        entry.path = normalized;

        if (isDir)
        {
            entry.resolvedPath = normalized;
            entry.name = GetFileName(normalized);
            if (entry.name.empty())
            {
                entry.name = GetShellDisplayName(normalized);
            }
            if (entry.name.empty())
            {
                entry.name = normalized;
            }
            AppInfo info = icons_.Inspect(normalized, 128);
            if (info.icon)
            {
                entry.iconFile = MakeCollectionIconFile(normalized);
                icons_.SaveToCache(info.icon.Get(),
                                   cacheDir + L"\\" + entry.iconFile);
            }
        }
        else
        {
            AppInfo info = icons_.Inspect(normalized, 128);
            entry.resolvedPath = info.resolvedPath.empty()
                ? normalized : info.resolvedPath;
            entry.arguments = GetFileExtension(normalized) == L".lnk"
                ? std::wstring() : info.arguments;
            entry.name = info.name;
            if (entry.name.empty())
            {
                entry.name = FriendlyCollectionItemName(
                    GetFileName(normalized), false);
            }
            if (info.icon)
            {
                entry.iconFile = MakeCollectionIconFile(normalized);
                icons_.SaveToCache(info.icon.Get(),
                                   cacheDir + L"\\" + entry.iconFile);
            }
        }

        collection.collectionEntries.push_back(std::move(entry));
        addedAny = true;
    }

    if (addedAny)
    {
        RefreshCollectionPreview(collection, false);
        collection.bounceSpring.AddImpulse(-8.0f * dockScale_);
        SaveConfiguration();
        needsRender_ = true;
        WakeAnimation();
    }
}

CollectionEntry App::MakePinnedEntry(const DockItem& pinned)
{
    const std::wstring entryPath = !pinned.targetPath.empty()
        ? pinned.targetPath : pinned.resolvedPath;
    CollectionEntry entry;
    entry.name = pinned.name;
    entry.path = entryPath;
    entry.resolvedPath = pinned.resolvedPath.empty()
        ? entryPath : pinned.resolvedPath;
    entry.arguments = pinned.arguments;
    entry.appUserModelId = pinned.appUserModelId;
    if (!pinned.iconFile.empty()
        && FileExists(GetIconCacheDir() + L"\\" + pinned.iconFile))
    {
        entry.iconFile = pinned.iconFile;
    }
    else if (pinned.iconSource)
    {
        entry.iconFile = MakeCollectionIconFile(entryPath);
        icons_.SaveToCache(pinned.iconSource.Get(),
                           GetIconCacheDir() + L"\\" + entry.iconFile);
    }
    return entry;
}

void App::MovePinnedItemIntoCollection(size_t pinnedIndex,
                                       size_t collectionIndex)
{
    if (pinnedIndex >= items_.size()
        || collectionIndex >= items_.size()
        || pinnedIndex == collectionIndex
        || items_[pinnedIndex]->kind != DockItemKind::Pinned
        || (items_[collectionIndex]->kind != DockItemKind::Collection
            && items_[collectionIndex]->kind != DockItemKind::Pinned)
        || items_[collectionIndex]->collectionIsFolder)
    {
        return;
    }

    DockItem& pinned = *items_[pinnedIndex];
    const bool create = items_[collectionIndex]->kind == DockItemKind::Pinned;
    if (create)
    {
        auto group = std::make_unique<DockItem>();
        group->kind = DockItemKind::Collection;
        group->name = NextCollectionName();
        group->id = MakeStableId(L"custom_collection_"
            + std::to_wstring(GetTickCount64()) + L"_" + group->name);
        group->plate = DefaultCollectionPlate();
        group->iconSource = CreateSystemDockGlyph(
            icons_.Factory(), SystemDockGlyph::Collection);
        group->scaleSpring.Reset(1.0f);
        // Carry the highlight through the drop so the new tile grows into place.
        group->dropFeedback = items_[collectionIndex]->dropFeedback;
        group->showDropRing = true;
        group->collectionEntries.push_back(MakePinnedEntry(*items_[collectionIndex]));
        items_[collectionIndex] = std::move(group);
    }
    DockItem& collection = *items_[collectionIndex];
    const std::wstring targetId = collection.id;

    const std::wstring entryPath = !pinned.targetPath.empty()
        ? pinned.targetPath : pinned.resolvedPath;
    const bool duplicate = !create && std::any_of(
        collection.collectionEntries.begin(),
        collection.collectionEntries.end(),
        [&](const CollectionEntry& existing)
        {
            return EqualsIgnoreCase(existing.path, entryPath)
                || (!pinned.resolvedPath.empty()
                    && EqualsIgnoreCase(existing.resolvedPath,
                                        pinned.resolvedPath));
        });

    if (!duplicate)
    {
        collection.collectionEntries.push_back(MakePinnedEntry(pinned));
    }
    else if (!pinned.iconFile.empty())
    {
        DeleteFileIfExists(GetIconCacheDir() + L"\\" + pinned.iconFile);
        pinned.iconFile.clear();
    }

    items_.erase(items_.begin() + static_cast<ptrdiff_t>(pinnedIndex));
    RebuildItemPointers();

    for (auto& candidate : items_)
    {
        if (candidate->id == targetId)
        {
            RefreshCollectionPreview(*candidate, false);
            candidate->bounceSpring.AddImpulse(-8.0f * dockScale_);
            break;
        }
    }

    SaveConfiguration();
    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}

void App::RemoveEntryFromCollection(size_t collectionIndex, size_t entryIndex)
{
    if (collectionIndex >= items_.size()
        || items_[collectionIndex]->kind != DockItemKind::Collection
        || items_[collectionIndex]->collectionIsFolder)
    {
        return;
    }

    DockItem& collection = *items_[collectionIndex];
    if (entryIndex >= collection.collectionEntries.size())
    {
        return;
    }

    const std::wstring iconFile = collection.collectionEntries[entryIndex].iconFile;
    collection.collectionEntries.erase(
        collection.collectionEntries.begin() + static_cast<ptrdiff_t>(entryIndex));

    if (!iconFile.empty())
    {
        const bool stillReferenced = std::any_of(
            collection.collectionEntries.begin(),
            collection.collectionEntries.end(),
            [&](const CollectionEntry& other)
            {
                return EqualsIgnoreCase(other.iconFile, iconFile);
            });
        if (!stillReferenced)
        {
            DeleteFileIfExists(GetIconCacheDir() + L"\\" + iconFile);
        }
    }

    RefreshCollectionPreview(collection, false);
    SaveConfiguration();
    needsRender_ = true;
    WakeAnimation();
}

void App::LaunchCollectionEntry(const CollectionEntry& entry)
{
    if (entry.path.empty())
    {
        return;
    }

    const std::wstring path = entry.path;
    const std::wstring resolved = entry.resolvedPath.empty()
        ? entry.path : entry.resolvedPath;
    const std::wstring args = entry.arguments;
    const std::wstring aumid = entry.appUserModelId;
    const std::wstring entryName = entry.name;
    QueueShellQuery<int>([path, resolved, args, aumid, entryName]()
    {
        if (IsDirectoryPath(path))
        {
            AppLauncher::Open(path);
            return 0;
        }

        if (!aumid.empty()
            || AppLauncher::IsPackagedApplicationPath(resolved)
            || AppLauncher::IsApplicationFrameHostPath(resolved))
        {
            std::wstring appId = aumid;
            if (appId.empty() && AppLauncher::IsPackagedApplicationPath(resolved))
            {
                appId = AppLauncher::ResolvePackagedAppId(resolved);
            }
            if (appId.empty() && AppLauncher::IsApplicationFrameHostPath(resolved))
            {
                appId = AppLauncher::ResolvePackagedAppIdByName(entryName);
            }
            if (!appId.empty()
                && AppLauncher::LaunchPackagedApp(appId, args))
            {
                return 0;
            }
        }

        if (!args.empty())
        {
            AppLauncher::Launch(path, args);
        }
        else
        {
            AppLauncher::Open(path);
        }
        return 0;
    });
}

void App::AddMenuColorControls(ui::Form& form, bool& custom, COLORREF& color)
{
    form.AddSwitch(UiText(L"自定义菜单背景色"), &custom);
    form.AddColor(UiText(L"菜单背景色"), &color, [this, &custom, &color]()
    {
        return custom ? HexOf(color) : std::wstring(UiText(L"跟随图标底板"));
    }).enabled = [&custom]() { return custom; };
}

void App::OpenCollectionMenu(size_t index)
{
    if (index >= items_.size()
        || (items_[index]->kind != DockItemKind::Collection && !items_[index]->IsDownloads()))
    {
        return;
    }

    DockItem& item = *items_[index];
    const std::wstring itemId = item.id;

    if (GetTickCount64() - lastCollectionMenuClosedAt_ < 180
        && lastCollectionMenuId_ == itemId)
    {
        return;
    }

    if (item.collectionIsFolder)
    {
        RefreshCollectionPreview(item, true);
    }

    std::vector<CollectionEntry> entries = item.collectionEntries;
    const bool isFolder = item.collectionIsFolder;
    const std::wstring folderPath = item.targetPath;
    const auto sources = item.IsDownloads() ? config_.settings.downloadFolders
                                             : std::vector<std::wstring>{};
    constexpr UINT openSourceBase = 1000;

    ui::MenuOptions options;

    options.minWidth = static_cast<int>(std::lround(210.0f * dpiScale_));
    const DockEdge edge = config_.settings.dockEdge;
    const bool vertical = edge == DockEdge::Left || edge == DockEdge::Right;
    const float scale = kNameBubbleVisualBaseline * config_.settings.tooltipScale;
    const float unit = dockScale_ * ClampF(scale, 0.5f, 2.0f);
    options.bubbleEdge = edge;
    options.bubbleBottomPadding = 10.0f;
    options.bubbleTail = (vertical ? 9.0f : 8.0f) * unit;
    options.bubbleRadius = config_.settings.tooltipCornerRadius * dockScale_ * scale;
    options.bubbleStroke = dockScale_;
    const float gap = vertical ? 14.0f * unit : kBubbleGap * dockScale_;
    options.bubbleTip = [this, itemId, edge, gap]()
    {
        const int current = FindItemIndex(items_, itemId.c_str());
        if (current < 0) return POINT{};
        const auto& tile = *items_[current];
        const float y = edge == DockEdge::Bottom
            ? tile.baselineBottom - tile.size - gap : tile.baselineBottom + gap;
        const auto tip = dockTransform_.ToPhysical(tile.centerX, y);
        const RECT bounds = window_.GetBounds();
        return POINT{bounds.left + std::lround(tip.x), bounds.top + std::lround(tip.y)};
    };

    using ui::MenuItem;
    std::vector<MenuItem> menu;
    if (!item.IsDownloads()) menu.push_back(MenuItem::Header(item.name));


    const std::wstring cacheDir = GetIconCacheDir();
    const POINT tip = options.bubbleTip();
    const HMONITOR monitor = MonitorFromPoint(tip, MONITOR_DEFAULTTONEAREST);
    const float dpi = ui::MonitorDpi(monitor) / 96.0f;
    options.dockIconSize = metrics_.iconSize / dpi;
    options.maxTextWidth = 190.0f;
    const unsigned int sourceSize = (std::max)(96u,
        static_cast<unsigned int>(std::ceil(metrics_.iconSize * 1.5f)));
    auto iconForEntry = [&](const CollectionEntry& entry) -> ComPtr<IWICBitmap>
    {
        if (item.IsDownloads())
        {
            if (auto preview = icons_.LoadMediaThumbnail(entry.path, sourceSize))
                return preview;
        }
        if (!isFolder && !entry.iconFile.empty())
        {
            if (ComPtr<IWICBitmap> cached =
                    icons_.LoadFromCache(cacheDir + L"\\" + entry.iconFile))
            {
                return cached;
            }
        }
        return icons_.Inspect(entry.path, sourceSize).icon;
    };
    auto fileRow = [&](size_t index)
    {
        auto row = MenuItem::Command(kMenuCollectionItemBase + static_cast<UINT>(index),
                                     entries[index].name);
        auto bmp = iconForEntry(entries[index]);
        row.icon = AsBitmapSource(bmp.Get());
        return row;
    };

    MONITORINFO info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(monitor, &info);
    const RECT screen = info.rcMonitor;

    float available = static_cast<float>(screen.bottom - screen.top);
    if (!vertical)
    {
        available = (edge == DockEdge::Bottom ? tip.y - screen.top : screen.bottom - tip.y)
            - options.bubbleTail - (std::max)(0.0f, metrics_.iconSize * metrics_.magnification - item.size);
    }
    const float rowHeight = options.RowHeight();
    if (item.IsDownloads())
    {
        // Rank across all sources first, then group the winning rows for display.
        constexpr int maxFiles = 12;
        const float reserved = 12.f + options.bubbleBottomPadding + 35.f * sources.size();
        const int capacity = std::clamp(static_cast<int>((available / dpi - reserved)
            / options.RowHeight()), 0, maxFiles);
        struct Candidate { size_t source; CollectionEntry file; };
        std::vector<Candidate> candidates;
        for (size_t i = 0; i < sources.size(); ++i)
            for (auto& file : EnumerateFolderCollectionEntries(sources[i], true, maxFiles))
                candidates.push_back({i, std::move(file)});
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return CompareFileTime(&a.file.created, &b.file.created) > 0;
        });
        auto ticks = [](FILETIME t) {
            return (static_cast<ULONGLONG>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
        };
        constexpr ULONGLONG window = 14ULL * 86400 * 10000000;
        const auto newest = candidates.empty() ? 0ULL : ticks(candidates.front().file.created);
        std::vector<std::vector<CollectionEntry>> groups(sources.size());
        std::vector<size_t> order;
        int remaining = capacity;
        for (auto& candidate : candidates)
        {
            if (!remaining || newest - ticks(candidate.file.created) > window) break;
            auto& group = groups[candidate.source];
            if (group.empty()) order.push_back(candidate.source);
            group.push_back(std::move(candidate.file));
            --remaining;
        }
        for (size_t i = 0; i < groups.size(); ++i)
            if (groups[i].empty()) order.push_back(i);

        for (size_t i : order)
        {
            if (!menu.empty()) menu.push_back(MenuItem::Separator());
            auto name = GetFileName(sources[i]);
            if (name.empty()) name = sources[i];
            auto open = MenuItem::Command(openSourceBase + static_cast<UINT>(i), name);
            open.folderAction = UiText(L"查看更多");
            menu.push_back(std::move(open));
            for (auto& entry : groups[i])
            {
                entries.push_back(std::move(entry));
                menu.push_back(fileRow(entries.size() - 1));
            }
        }
    }
    else if (entries.empty())

    {
        menu.push_back(MenuItem::Command(
            kMenuCollectionItemBase,
            UiText(isFolder ? L"文件夹为空" : L"合集为空（可拖入文件或图标）"),
            false));
    }
    else
    {
        // Reserve the pointer and optional folder action before splitting
        // long lists. Keep the original command IDs across overflow pages.


        const float reserved = 12.f + options.bubbleBottomPadding
            + 22.f // header
            + (isFolder ? rowHeight + 9.f : 0.f); // folder command and separator
        const int slots = static_cast<int>((available / dpi - reserved) / rowHeight);
        const bool needsMore = static_cast<int>(entries.size()) > slots;
        const size_t page = static_cast<size_t>(std::clamp(slots - (needsMore ? 1 : 0), 1, 24));
        const size_t limit = (std::min)(entries.size(), size_t{100});
        std::vector<MenuItem> more;
        for (size_t first = ((limit - 1) / page) * page; ; first -= page)
        {
            std::vector<MenuItem> rows;
            for (size_t i = first; i < (std::min)(limit, first + page); ++i)
            {
                rows.push_back(fileRow(i));
            }
            if (!more.empty())
            {
                rows.push_back(MenuItem::Submenu(UiText(L"更多项目"), std::move(more)));
            }
            if (first == 0)
            {
                for (auto& row : rows) menu.push_back(std::move(row));
                break;
            }
            more = std::move(rows);
        }
    }

    if (isFolder)
    {
        menu.push_back(MenuItem::Separator());
        std::wstring openLabel = UiText(L"在资源管理器中打开");
        if (entries.size() > 100)
        {
            openLabel = config_.settings.englishLanguage
                ? L"Open in Explorer ("
                    + std::to_wstring(entries.size() - 100) + L" more)..."
                : L"在资源管理器中打开（还有 "
                    + std::to_wstring(entries.size() - 100) + L" 项）…";
        }
        menu.push_back(MenuItem::Command(kMenuCollectionOpenFolder, openLabel));
    }


    // Resolve the plate on every open, keeping inherited gradients live.
    const auto& plate = item.plate;
    auto top = PlateColor(plate.top, kDefaultPlateTop);
    auto bottom = plate.customBottom ? PlateColor(plate.bottom, top) : top;
    if (!item.collectionColors.menu.empty())
    {
        top = bottom = PlateColor(item.collectionColors.menu, top);
    }
    top.a = bottom.a = item.collectionColors.menuOpacity;
    options.bubbleTop = top;
    options.bubbleBottom = bottom;

    bool dragOutPending = false;
    size_t dragOutEntryIndex = 0;
    POINT dragOutScreenPt{};

    if (!item.IsDownloads() && !entries.empty())
    {
        options.reorderIdMin = kMenuCollectionItemBase;
        options.reorderIdMax = kMenuCollectionItemBase
            + static_cast<UINT>(entries.size() - 1);
        if (!isFolder && entries.size() > 1)
        {
            options.onReorder = [this, itemId, &entries](UINT fromId, UINT toId)
            {
                const size_t fromIdx = static_cast<size_t>(fromId - kMenuCollectionItemBase);
                const size_t toIdx = static_cast<size_t>(toId - kMenuCollectionItemBase);
                RotateItem(entries, fromIdx, toIdx);
                const int current = FindItemIndex(items_, itemId.c_str());
                if (current >= 0)
                {
                    DockItem& collection = *items_[current];
                    RotateItem(collection.collectionEntries, fromIdx, toIdx);
                    RefreshCollectionPreview(collection, true);
                    Render();
                    SaveConfiguration();
                }
            };
        }
        options.onDragOut = [&dragOutPending, &dragOutEntryIndex, &dragOutScreenPt](
                                UINT draggedId, POINT screenPos)
        {
            if (draggedId >= kMenuCollectionItemBase)
            {
                dragOutPending = true;
                dragOutEntryIndex = static_cast<size_t>(draggedId - kMenuCollectionItemBase);
                dragOutScreenPt = screenPos;
            }
        };
    }

    if (!entries.empty())
    {
        const bool isDownloads = item.IsDownloads();
        options.contextIdMin = kMenuCollectionItemBase;
        options.contextIdMax = kMenuCollectionItemBase
            + static_cast<UINT>(entries.size() - 1);
        options.onRightClick = [this, &entries, isDownloads](UINT itemId, POINT screenPos) -> bool
        {
            const size_t entryIndex =
                static_cast<size_t>(itemId - kMenuCollectionItemBase);
            if (entryIndex >= entries.size())
            {
                return false;
            }
            const CollectionEntry& entry = entries[entryIndex];
            if (entry.path.empty())
            {
                return false;
            }

            constexpr UINT kCtxProperties = 9001;
            std::vector<MenuItem> ctx;
            ctx.push_back(MenuItem::Command(kMenuOpen, UiText(L"打开新窗口")));
            ctx.push_back(MenuItem::Command(kMenuOpenFolder,
                                            UiText(L"打开所在文件夹")));
            if (isDownloads)
            {
                ctx.push_back(MenuItem::Separator());
                ctx.push_back(MenuItem::Command(kCtxProperties, UiText(L"属性")));
            }

            const UINT ctxCmd = RunMenu(ctx, screenPos);
            if (ctxCmd == kMenuOpen)
            {
                LaunchCollectionEntry(entry);
                return true;
            }
            if (ctxCmd == kMenuOpenFolder)
            {
                const std::wstring& path = entry.resolvedPath.empty()
                    ? entry.path : entry.resolvedPath;
                AppLauncher::RevealInExplorer(path);
                return true;
            }
            if (ctxCmd == kCtxProperties)
            {
                const std::wstring& path = entry.resolvedPath.empty()
                    ? entry.path : entry.resolvedPath;
                SHObjectProperties(ActiveDialogOwner(window_.Handle()),
                                   SHOP_FILEPATH, path.c_str(), nullptr);
                return true;
            }
            return false;
        };
    }

    collectionMenuOpen_ = true;
    Render();
    const UINT cmd = RunMenu(menu, options.bubbleTip(), options);
    collectionMenuOpen_ = false;
    CheckPointer();
    WakeAnimation();
    lastCollectionMenuClosedAt_ = GetTickCount64();
    lastCollectionMenuId_ = itemId;

    if (dragOutPending)
    {
        BeginCollectionEntryDragOut(itemId, dragOutEntryIndex, dragOutScreenPt);
        return;
    }

    if (cmd == 0)
    {
        return;
    }

    if (cmd >= openSourceBase && cmd < kMenuCollectionItemBase
        && cmd - openSourceBase < sources.size())
    {
        AppLauncher::Open(sources[cmd - openSourceBase]);
    }
    else if (cmd == kMenuCollectionOpenFolder)
    {
        AppLauncher::Open(folderPath);
    }
    else if (cmd >= kMenuCollectionItemBase)
    {
        const size_t entryIndex = static_cast<size_t>(cmd - kMenuCollectionItemBase);
        if (entryIndex < entries.size())
        {
            LaunchCollectionEntry(entries[entryIndex]);
        }
    }
}

void App::BeginCollectionEntryDragOut(const std::wstring& collectionId,
                                      size_t entryIndex,
                                      POINT screenPos)
{
    CancelCollectionDragOut();

    const int colIdx = FindItemIndex(items_, collectionId.c_str());
    if (colIdx < 0 || colIdx >= static_cast<int>(items_.size()))
    {
        return;
    }

    DockItem& collection = *items_[static_cast<size_t>(colIdx)];
    if (collection.kind != DockItemKind::Collection
        || entryIndex >= collection.collectionEntries.size())
    {
        return;
    }

    const CollectionEntry entry = collection.collectionEntries[entryIndex];
    if (entry.path.empty())
    {
        return;
    }

    const bool fromFolder = collection.collectionIsFolder;

    ComPtr<IWICBitmap> icon;
    if (!fromFolder && !entry.iconFile.empty())
    {
        icon = icons_.LoadFromCache(GetIconCacheDir() + L"\\" + entry.iconFile);
    }
    AppInfo info = icons_.Inspect(entry.path, 256);
    if (!icon)
    {
        icon = info.icon;
    }

    auto preview = std::make_unique<DockItem>();
    preview->kind = DockItemKind::Pinned;
    preview->id = kCollectionDragOutId;
    preview->name = !entry.name.empty() ? entry.name : info.name;
    if (preview->name.empty())
    {
        preview->name = GetFileStem(entry.path);
    }
    preview->targetPath = entry.path;
    preview->resolvedPath = !entry.resolvedPath.empty()
        ? entry.resolvedPath
        : (!info.resolvedPath.empty() ? info.resolvedPath : entry.path);
    preview->arguments = !entry.arguments.empty() ? entry.arguments : info.arguments;
    preview->processName = info.processName;
    preview->appUserModelId = entry.appUserModelId;
    preview->iconFile = fromFolder ? std::wstring() : entry.iconFile;
    preview->iconSource = icon;
    if (preview->iconSource)
    {
        const bool circular = icons_.IsCircularIcon(preview->iconSource.Get());
        preview->plate.enabled = !circular;
    }
    preview->scale = 1.0f;
    preview->scaleSpring.Reset(1.0f);
    preview->bounceSpring.Reset(0.0f);

    const size_t insertPos = static_cast<size_t>(colIdx) + 1;
    items_.insert(items_.begin() + static_cast<ptrdiff_t>(insertPos),
                  std::move(preview));
    RebuildItemPointers();

    const RECT bounds = window_.GetBounds();
    const float physX = static_cast<float>(screenPos.x - bounds.left);
    const float physY = static_cast<float>(screenPos.y - bounds.top);
    const D2D1_POINT_2F logical = dockTransform_.ToLogical(physX, physY);

    collectionDragOutActive_ = true;
    dragOutCollectionId_ = collectionId;
    dragOutEntryIndex_ = entryIndex;
    dragOutEntry_ = entry;
    dragOutFromFolder_ = fromFolder;

    draggingIndex_ = FindItemIndex(items_, kCollectionDragOutId);
    pressedIndex_ = -1;
    dragLift_ = 1.0f;
    dragPlaceholderAmount_ = 0.0f;
    dragTargetIndex_ = draggingIndex_;
    dragVisualTargetIndex_ = draggingIndex_;
    dragCollectionTargetIndex_ = -1;
    dragGrabX_ = 0.0f;
    dragGrabY_ = 0.0f;
    mousePhysicalX_ = physX;
    mousePhysicalY_ = physY;
    mouseX_ = logical.x;
    mouseY_ = logical.y;
    mouseActive_ = true;

    UpdateSurfaceAndGeometry();
    RepositionWindow();

    if (window_.Handle())
    {
        SetCapture(window_.Handle());
    }
    WakeAnimation();

    // If the user already released the button during the handoff, finish now.
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0)
    {
        POINT cur{};
        GetCursorPos(&cur);
        const RECT curBounds = window_.GetBounds();
        const float relX = static_cast<float>(cur.x - curBounds.left);
        const float relY = static_cast<float>(cur.y - curBounds.top);
        OnMouseButton(0, false, relX, relY);
    }
}

void App::CancelCollectionDragOut()
{
    if (!collectionDragOutActive_)
    {
        return;
    }

    collectionDragOutActive_ = false;
    dragOutCollectionId_.clear();
    dragOutEntryIndex_ = 0;
    dragOutEntry_ = {};
    dragOutFromFolder_ = false;

    const int previewIndex = FindItemIndex(items_, kCollectionDragOutId);
    if (previewIndex >= 0)
    {
        items_.erase(items_.begin() + previewIndex);
        RebuildItemPointers();
    }

    draggingIndex_ = -1;
    pressedIndex_ = -1;
    dragLift_ = 0.0f;
    dragPlaceholderAmount_ = 0.0f;
    dragTargetIndex_ = -1;
    dragVisualTargetIndex_ = -1;
    dragCollectionTargetIndex_ = -1;

    UpdateSurfaceAndGeometry();
    RepositionWindow();
    WakeAnimation();
}


} // namespace ld
