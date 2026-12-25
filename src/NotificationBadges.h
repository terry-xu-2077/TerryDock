#pragma once

#include "Common.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ld
{

struct ToastRecord
{
    std::wstring primaryId;   // NotificationHandler.PrimaryId (usually AUMID)
    int64_t arrivalTime = 0;  // FILETIME (100-ns ticks since 1601-01-01 UTC)
};

/// Returns true for known web browsers (Chrome, Edge, Firefox, etc.).
bool IsBrowserApp(std::wstring_view processName, std::wstring_view aumid);

/// Returns true for known instant messaging / chat applications whose
/// window titles and notifications should drive unread badges.
bool IsMessagingApp(std::wstring_view processName, std::wstring_view aumid);

/// Parses a numeric unread count from a window title:
///   leading  "(3) ...", "[5] ..."
///   trailing "... (3)", "...（5）"
/// Supports an optional trailing '+' such as "(99+)".
int ParseImUnreadCountFromTitle(const std::wstring& title);

/// Returns true if a NotificationHandler.PrimaryId matches a Dock item's
/// AUMID or (for Win32 IM apps without an explicit AUMID) its process name.
bool ToastMatchesApp(std::wstring_view primaryId,
                     std::wstring_view processName,
                     std::wstring_view itemAumid);

/// Current wall-clock time as a Windows FILETIME (100-ns UTC).
int64_t NowFileTime();

/// Reads active toast notifications from Windows Action Center's SQLite DB
/// (%LOCALAPPDATA%\Microsoft\Windows\Notifications\wpndatabase.db) in
/// read-only mode via the OS-bundled winsqlite3.dll.
/// Safe to call from a worker thread. Uses file size + mtime caching so
/// unchanged databases are not re-queried.
std::vector<ToastRecord> QueryActionCenterToasts();

/// Persists per-app "last seen" FILETIME timestamps in
/// %APPDATA%\LightDock\seen.json so already-viewed toasts do not keep a
/// badge visible.
class ToastSeenStore
{
public:
    void Load();
    void Save() const;

    bool IsLoaded() const { return loaded_; }

    /// Returns the last-seen FILETIME for `key` (case-insensitive), falling
    /// back to the first-run baseline timestamp.
    int64_t SeenAt(std::wstring_view key) const;

    /// Marks `key` as seen as of now and persists the store.
    void MarkSeen(std::wstring_view key);

private:
    static std::wstring StorePath();

    bool loaded_ = false;
    int64_t baseline_ = 0;
    std::unordered_map<std::wstring, int64_t> seen_;
};

} // namespace ld
