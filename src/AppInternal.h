#pragma once

#include "App.h"
#include "Utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <propsys.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ld
{

inline constexpr wchar_t kExternalDragPreviewId[] = L"__external_drag_preview__";
inline constexpr wchar_t kCollectionDragOutId[] = L"__collection_drag_out__";
inline constexpr D2D1_COLOR_F kDefaultPlateTop{1.0f, 1.0f, 1.0f, 1.0f};
inline constexpr float kNameBubbleVisualBaseline = 1.25f;
inline constexpr float kBubbleGap = 12.0f;

enum class SystemDockGlyph
{
    Start,
    Search,
    Clock,
    Collection,
    SystemTray,
    Settings,
    TrashEmpty,
    TrashFull,
    Ime,
};

template<class List>
void RotateItem(List& list, size_t from, size_t to)
{
    if (from >= list.size() || to >= list.size() || from == to)
    {
        return;
    }
    if (from < to)
    {
        std::rotate(list.begin() + static_cast<ptrdiff_t>(from),
                    list.begin() + static_cast<ptrdiff_t>(from + 1),
                    list.begin() + static_cast<ptrdiff_t>(to + 1));
    }
    else
    {
        std::rotate(list.begin() + static_cast<ptrdiff_t>(to),
                    list.begin() + static_cast<ptrdiff_t>(from),
                    list.begin() + static_cast<ptrdiff_t>(from + 1));
    }
}

template<class Result>
struct ShellQueryWorkItem
{
    std::packaged_task<Result()> task;
    HWND notifyHwnd = nullptr;
};

template<class Result>
DWORD WINAPI ShellQueryWorker(LPVOID context)
{
    // Tasks capture values only and can safely outlive App.
    std::unique_ptr<ShellQueryWorkItem<Result>> item(
        static_cast<ShellQueryWorkItem<Result>*>(context));
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    item->task();
    if (SUCCEEDED(com))
    {
        CoUninitialize();
    }
    if (item->notifyHwnd && IsWindow(item->notifyHwnd))
    {
        PostMessageW(item->notifyHwnd, DockWindow::kAsyncWorkReady, 0, 0);
    }
    return 0;
}

template<class Result, class Query>
std::future<Result> QueueShellQuery(Query query, HWND notifyHwnd = nullptr)
{
    auto item = std::make_unique<ShellQueryWorkItem<Result>>();
    item->task = std::packaged_task<Result()>(std::move(query));
    item->notifyHwnd = notifyHwnd;
    auto result = item->task.get_future();
    auto* work = item.release();
    if (!QueueUserWorkItem(ShellQueryWorker<Result>, work, WT_EXECUTEDEFAULT))
    {
        delete work;
        return {};
    }
    return result;
}

int FindItemIndex(const std::vector<std::unique_ptr<DockItem>>& items,
                  const wchar_t* id);
std::wstring WindowProcessPath(HWND hwnd);
std::wstring WindowProcessName(HWND hwnd);
bool StartsWithIgnoreCase(std::wstring_view text, std::wstring_view prefix);
bool IsSpecificAppFolder(const std::wstring& folderWithTrailingSlash);
std::wstring ApplicationUserModelIdFromWindow(HWND hwnd);
std::wstring LocalizedApplicationNameFromAumid(const std::wstring& appUserModelId);
std::wstring LocalizedApplicationNameFromWindow(HWND hwnd, bool lookupIdentity = true);
bool IsWindowsShellUiWindow(HWND hwnd);
bool IsWindows11OrLater();
std::wstring WindowTitleWithoutApplicationName(
    const std::wstring& title,
    const std::wstring& appName,
    const std::wstring& processName);
int VisibleTaskbarInset(const RECT& monitor, DockEdge edge);
void WaitForInputOrFrame(HANDLE timer, std::chrono::steady_clock::time_point deadline);
std::wstring FormatByteSize(int64_t bytes);
DWORD WINAPI EmptyTrashWorker(LPVOID);

D2D1_COLOR_F PlateColor(const std::wstring& text, const D2D1_COLOR_F& fallback);
D2D1_COLOR_F DerivedPlateBottom(const D2D1_COLOR_F& top);
PlateStyle DefaultCollectionPlate();
ClockTimeTheme EvaluateClockTheme(const std::array<ClockTimeTheme, 6>& themes,
                                  int hour, int minute);
D2D1_COLOR_F ColorFOf(COLORREF color, float alpha = 1.0f);
ComPtr<IWICBitmap> CreateSystemDockGlyph(
    IWICImagingFactory* wic,
    SystemDockGlyph glyph,
    COLORREF tint = RGB(0x6A, 0x6A, 0x6A));

ComPtr<IWICBitmap> CreateImeDockGlyph(
    IWICImagingFactory* wic,
    const std::wstring& label,
    bool activeAccent);

void SendWinKeyCombo(WORD vk);
std::wstring SystemToolPath(const wchar_t* name);
std::wstring WindowsExplorerPath();
std::vector<std::wstring> QueryOpenExplorerFolders();
std::vector<std::wstring> EnumerateRecentFolders(
    const std::vector<std::wstring>& trackedRecent, size_t limit = 5);
void OpenSystemTerminal(HWND owner, bool elevated);
bool IsWindowCloakedSimple(HWND hwnd);
bool IsTrayShellWindowClass(HWND hwnd);
bool IsSystemTrayPopupOpen();

bool IsDirectoryPath(const std::wstring& path);
std::wstring NormalizeFolderPath(std::wstring path);
const std::wstring& DownloadsPath();
bool IsDownloadsPath(const std::wstring& path);
ULONGLONG FolderWriteStamp(const std::wstring& folderPath);
std::wstring FriendlyCollectionItemName(const std::wstring& fileName, bool isDir);
std::vector<CollectionEntry> EnumerateFolderCollectionEntries(
    const std::wstring& folderPath, bool downloads = false, size_t limit = 3);
std::wstring MakeCollectionIconFile(const std::wstring& seed);
ComPtr<IWICBitmapSource> AsBitmapSource(IWICBitmap* bitmap);

void SendShellShortcut(bool search);
bool GetVisibleWindowBounds(HWND hwnd, RECT& bounds);
bool RectCovers(const RECT& outer, const RECT& inner, LONG tolerance);
bool IsFullscreenWindow(HWND hwnd, const MONITORINFO& monitorInfo,
                        bool autoHide);
std::vector<HWND> FindBottomTaskbarsOnMonitor(HMONITOR targetMonitor);
HWND ActiveDialogOwner(HWND fallback);
bool SyncLaunchAtStartup(bool enabled);

} // namespace ld
