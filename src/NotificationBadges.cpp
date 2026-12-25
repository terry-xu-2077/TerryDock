#include "NotificationBadges.h"

#include "Json.h"
#include "Utils.h"

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <mutex>

namespace ld
{
namespace
{

constexpr int kSqliteOk = 0;
constexpr int kSqliteRow = 100;
constexpr int kSqliteOpenReadOnly = 0x00000001;

using SqliteOpenV2Fn = int (*)(const char* filename, void** ppDb, int flags, const char* zVfs);
using SqliteCloseFn = int (*)(void* db);
using SqliteBusyTimeoutFn = int (*)(void* db, int ms);
using SqlitePrepareV2Fn = int (*)(void* db, const char* zSql, int nByte, void** ppStmt, const char** pzTail);
using SqliteStepFn = int (*)(void* stmt);
using SqliteFinalizeFn = int (*)(void* stmt);
using SqliteColumnTextFn = const unsigned char* (*)(void* stmt, int iCol);
using SqliteColumnInt64Fn = int64_t (*)(void* stmt, int iCol);

struct WinSqliteApi
{
    bool tried = false;
    bool ready = false;
    HMODULE module = nullptr;
    SqliteOpenV2Fn openV2 = nullptr;
    SqliteCloseFn close = nullptr;
    SqliteBusyTimeoutFn busyTimeout = nullptr;
    SqlitePrepareV2Fn prepareV2 = nullptr;
    SqliteStepFn step = nullptr;
    SqliteFinalizeFn finalize = nullptr;
    SqliteColumnTextFn columnText = nullptr;
    SqliteColumnInt64Fn columnInt64 = nullptr;
};

WinSqliteApi& GetWinSqlite()
{
    static WinSqliteApi api;
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    if (api.tried)
    {
        return api;
    }
    api.tried = true;

    api.module = LoadLibraryW(L"winsqlite3.dll");
    if (!api.module)
    {
        return api;
    }

    auto load = [&](const char* name) -> FARPROC
    {
        return GetProcAddress(api.module, name);
    };

    api.openV2 = reinterpret_cast<SqliteOpenV2Fn>(load("sqlite3_open_v2"));
    api.close = reinterpret_cast<SqliteCloseFn>(load("sqlite3_close"));
    api.busyTimeout = reinterpret_cast<SqliteBusyTimeoutFn>(load("sqlite3_busy_timeout"));
    api.prepareV2 = reinterpret_cast<SqlitePrepareV2Fn>(load("sqlite3_prepare_v2"));
    api.step = reinterpret_cast<SqliteStepFn>(load("sqlite3_step"));
    api.finalize = reinterpret_cast<SqliteFinalizeFn>(load("sqlite3_finalize"));
    api.columnText = reinterpret_cast<SqliteColumnTextFn>(load("sqlite3_column_text"));
    api.columnInt64 = reinterpret_cast<SqliteColumnInt64Fn>(load("sqlite3_column_int64"));

    api.ready = api.openV2 && api.close && api.busyTimeout && api.prepareV2
        && api.step && api.finalize && api.columnText && api.columnInt64;
    return api;
}

struct FileSignature
{
    bool exists = false;
    uint64_t size = 0;
    uint64_t writeTime = 0;

    bool operator==(const FileSignature& other) const
    {
        return exists == other.exists && size == other.size && writeTime == other.writeTime;
    }
};

FileSignature GetFileSignature(const std::wstring& path)
{
    FileSignature sig;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
    {
        return sig;
    }
    sig.exists = true;
    sig.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    sig.writeTime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32)
        | data.ftLastWriteTime.dwLowDateTime;
    return sig;
}

std::wstring GetLocalAppDataDir()
{
    DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (needed == 0)
    {
        return {};
    }
    std::wstring buf(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(L"LOCALAPPDATA", buf.data(), needed);
    if (written == 0)
    {
        return {};
    }
    buf.resize(written);
    return buf;
}

std::wstring LowerName(std::wstring_view text)
{
    return ToLower(std::wstring(text));
}

bool ContainsAny(std::wstring_view haystack, std::initializer_list<const wchar_t*> needles)
{
    for (const wchar_t* needle : needles)
    {
        if (haystack.find(needle) != std::wstring_view::npos)
        {
            return true;
        }
    }
    return false;
}

bool EqualsAny(std::wstring_view value, std::initializer_list<const wchar_t*> candidates)
{
    for (const wchar_t* candidate : candidates)
    {
        if (value == candidate)
        {
            return true;
        }
    }
    return false;
}

std::wstring StripExeExtension(std::wstring lowerProc)
{
    if (lowerProc.size() > 4 && lowerProc.compare(lowerProc.size() - 4, 4, L".exe") == 0)
    {
        lowerProc.resize(lowerProc.size() - 4);
    }
    return lowerProc;
}

int ExtractBracketedNumber(const std::wstring& s, size_t openPos, wchar_t closeCh)
{
    size_t pos = openPos + 1;
    int val = 0;
    int digits = 0;
    while (pos < s.size() && s[pos] >= L'0' && s[pos] <= L'9')
    {
        val = (std::min)(999, val * 10 + (s[pos] - L'0'));
        ++digits;
        ++pos;
    }
    if (digits == 0 || digits > 4)
    {
        return 0;
    }
    if (pos < s.size() && s[pos] == L'+')
    {
        ++pos;
    }
    if (pos < s.size() && s[pos] == closeCh)
    {
        return val;
    }
    return 0;
}

} // namespace

bool IsBrowserApp(std::wstring_view processName, std::wstring_view aumid)
{
    const std::wstring proc = LowerName(processName);
    if (!proc.empty() && EqualsAny(proc, {
            L"chrome.exe",
            L"msedge.exe",
            L"firefox.exe",
            L"brave.exe",
            L"opera.exe",
            L"opera_gx.exe",
            L"vivaldi.exe",
            L"arc.exe",
            L"zen.exe",
            L"chromium.exe",
            L"waterfox.exe",
            L"librewolf.exe",
            L"floorp.exe",
            L"tor.exe",
            L"360se.exe",
            L"360chrome.exe",
            L"360chromex.exe",
            L"qqbrowser.exe",
            L"sogouexplorer.exe",
            L"liebao.exe",
            L"maxthon.exe",
            L"ucbrowser.exe",
            L"quark.exe",
            L"2345explorer.exe",
            L"centbrowser.exe",
            L"iexplore.exe",
            L"safari.exe",
            L"duckduckgo.exe",
        }))
    {
        return true;
    }

    const std::wstring id = LowerName(aumid);
    if (!id.empty() && ContainsAny(id, {
            L"google.chrome",
            L"chrome",
            L"msedge",
            L"microsoft.microsoftedge",
            L"308046b0af4a39cb", // Firefox default Windows AUMID
            L"firefox",
            L"brave",
            L"operasoftware",
            L"vivaldi",
            L"chromium",
            L"thebrowser.arc",
            L"qqbrowser",
            L"360se",
            L"360chrome",
            L"sogouexplorer",
        }))
    {
        return true;
    }

    return false;
}

bool IsMessagingApp(std::wstring_view processName, std::wstring_view aumid)
{
    if (IsBrowserApp(processName, aumid))
    {
        return false;
    }

    const std::wstring proc = LowerName(processName);
    if (!proc.empty() && EqualsAny(proc, {
            L"wechat.exe",
            L"weixin.exe",
            L"wecom.exe",
            L"wxwork.exe",
            L"qq.exe",
            L"tim.exe",
            L"ntqq.exe",
            L"dingtalk.exe",
            L"feishu.exe",
            L"lark.exe",
            L"telegram.exe",
            L"unigram.exe",
            L"discord.exe",
            L"discordptb.exe",
            L"discordcanary.exe",
            L"slack.exe",
            L"ms-teams.exe",
            L"teams.exe",
            L"whatsapp.exe",
            L"whatsapp.root.exe",
            L"signal.exe",
            L"skype.exe",
            L"lync.exe",
            L"line.exe",
            L"zoom.exe",
            L"kakaotalk.exe",
            L"viber.exe",
            L"mattermost.exe",
            L"rocketchat.exe",
            L"element.exe",
            L"kook.exe",
            L"oopz.exe",
            L"yy.exe",
            L"aliworkbench.exe",
            L"aliim.exe",
            L"wangwang.exe",
            L"welink.exe",
            L"youdu.exe",
        }))
    {
        return true;
    }

    const std::wstring id = LowerName(aumid);
    if (!id.empty() && ContainsAny(id, {
            L"wechat",
            L"weixin",
            L"wxwork",
            L"wecom",
            L"dingtalk",
            L"feishu",
            L"lark",
            L"tencent.qq",
            L"tencent.tim",
            L"telegram",
            L"unigram",
            L"discord",
            L"slack",
            L"msteams",
            L"microsoft.teams",
            L"whatsapp",
            L"signal",
            L"skype",
            L"kakaotalk",
            L"viber",
            L"element",
            L"mattermost",
            L"kook",
            L"welink",
        }))
    {
        return true;
    }

    return false;
}

int ParseImUnreadCountFromTitle(const std::wstring& title)
{
    if (title.empty())
    {
        return 0;
    }

    // Leading "(3) ..." or "[5] ..."
    size_t first = 0;
    while (first < title.size() && title[first] == L' ')
    {
        ++first;
    }
    if (first < title.size())
    {
        if (title[first] == L'(')
        {
            const int n = ExtractBracketedNumber(title, first, L')');
            if (n > 0) return n;
        }
        else if (title[first] == L'[')
        {
            const int n = ExtractBracketedNumber(title, first, L']');
            if (n > 0) return n;
        }
    }

    // Trailing "... (3)" or "...（5）" (WeChat, DingTalk, QQ, etc.)
    size_t end = title.size();
    while (end > 0 && title[end - 1] == L' ')
    {
        --end;
    }
    if (end >= 3)
    {
        const wchar_t last = title[end - 1];
        const wchar_t openCh = last == L')' ? L'('
            : (last == L'\uFF09' ? L'\uFF08' : L'\0');
        if (openCh != L'\0')
        {
            const size_t openPos = title.rfind(openCh, end - 2);
            if (openPos != std::wstring::npos && end - openPos <= 7)
            {
                const int n = ExtractBracketedNumber(title, openPos, last);
                if (n > 0) return n;
            }
        }
    }

    return 0;
}

bool ToastMatchesApp(std::wstring_view primaryId,
                     std::wstring_view processName,
                     std::wstring_view itemAumid)
{
    if (primaryId.empty())
    {
        return false;
    }
    if (IsBrowserApp(processName, itemAumid))
    {
        return false;
    }

    const std::wstring pid = LowerName(primaryId);
    if (IsBrowserApp(L"", pid))
    {
        return false;
    }

    if (!itemAumid.empty() && EqualsIgnoreCase(primaryId, itemAumid))
    {
        return true;
    }

    const std::wstring proc = LowerName(processName);
    const std::wstring stem = StripExeExtension(proc);
    if (!stem.empty() && stem.size() >= 3 && IsMessagingApp(proc, itemAumid))
    {
        if (pid == proc || pid == stem || pid.find(stem) != std::wstring::npos)
        {
            return true;
        }
    }

    return false;
}

int64_t NowFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<int64_t>(ft.dwHighDateTime) << 32)
        | static_cast<int64_t>(ft.dwLowDateTime);
}

std::vector<ToastRecord> QueryActionCenterToasts()
{
    const std::wstring localAppData = GetLocalAppDataDir();
    if (localAppData.empty())
    {
        return {};
    }

    const std::wstring dbPath =
        localAppData + L"\\Microsoft\\Windows\\Notifications\\wpndatabase.db";
    const std::wstring walPath = dbPath + L"-wal";

    const FileSignature dbSig = GetFileSignature(dbPath);
    if (!dbSig.exists)
    {
        return {};
    }
    const FileSignature walSig = GetFileSignature(walPath);

    static std::mutex cacheMutex;
    static bool hasCache = false;
    static FileSignature cachedDbSig{};
    static FileSignature cachedWalSig{};
    static std::vector<ToastRecord> cachedToasts;

    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (hasCache && cachedDbSig == dbSig && cachedWalSig == walSig)
        {
            return cachedToasts;
        }
    }

    WinSqliteApi& sqlite = GetWinSqlite();
    if (!sqlite.ready)
    {
        return {};
    }

    std::vector<ToastRecord> results;
    const std::string utf8Path = WideToUtf8(dbPath);
    void* db = nullptr;
    if (sqlite.openV2(utf8Path.c_str(), &db, kSqliteOpenReadOnly, nullptr) != kSqliteOk)
    {
        if (db)
        {
            sqlite.close(db);
        }
        return {};
    }

    sqlite.busyTimeout(db, 200);

    static constexpr char kSql[] =
        "SELECT h.PrimaryId, n.ArrivalTime "
        "FROM Notification n "
        "JOIN NotificationHandler h ON h.RecordId = n.HandlerId "
        "WHERE n.Type = 'toast'";

    void* stmt = nullptr;
    if (sqlite.prepareV2(db, kSql, -1, &stmt, nullptr) == kSqliteOk)
    {
        while (sqlite.step(stmt) == kSqliteRow)
        {
            const unsigned char* text = sqlite.columnText(stmt, 0);
            if (!text)
            {
                continue;
            }
            const char* idUtf8 = reinterpret_cast<const char*>(text);
            std::wstring primaryId = Utf8ToWide(idUtf8);
            if (primaryId.empty())
            {
                continue;
            }
            const int64_t arrival = sqlite.columnInt64(stmt, 1);
            results.push_back({std::move(primaryId), arrival});
        }
        sqlite.finalize(stmt);
    }

    sqlite.close(db);

    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        hasCache = true;
        cachedDbSig = dbSig;
        cachedWalSig = walSig;
        cachedToasts = results;
    }

    return results;
}

std::wstring ToastSeenStore::StorePath()
{
    return GetAppDataDir() + L"\\seen.json";
}

void ToastSeenStore::Load()
{
    seen_.clear();
    baseline_ = 0;

    const std::wstring path = StorePath();
    if (FILE* file = _wfopen(path.c_str(), L"rb"))
    {
        std::string content;
        char buffer[4096];
        size_t n = 0;
        while ((n = fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            content.append(buffer, n);
        }
        fclose(file);

        if (content.size() >= 3
            && static_cast<unsigned char>(content[0]) == 0xEF
            && static_cast<unsigned char>(content[1]) == 0xBB
            && static_cast<unsigned char>(content[2]) == 0xBF)
        {
            content.erase(0, 3);
        }

        const json::ParseResult parsed = json::Parse(content);
        if (parsed.ok && parsed.value.IsObject())
        {
            for (const auto& [key, val] : parsed.value.Fields())
            {
                int64_t ts = 0;
                if (val.IsString())
                {
                    try
                    {
                        ts = std::stoll(val.AsString());
                    }
                    catch (...)
                    {
                        ts = 0;
                    }
                }
                else if (val.IsNumber())
                {
                    ts = static_cast<int64_t>(val.AsDouble(0.0));
                }
                if (ts > 0)
                {
                    seen_[ToLower(Utf8ToWide(key))] = ts;
                }
            }
        }
    }

    const auto it = seen_.find(L"*");
    if (it != seen_.end() && it->second > 0)
    {
        baseline_ = it->second;
    }
    else
    {
        baseline_ = NowFileTime();
        seen_[L"*"] = baseline_;
        Save();
    }
    loaded_ = true;
}

void ToastSeenStore::Save() const
{
    EnsureDirectoryExists(GetAppDataDir());
    json::Value root(json::Value::Type::Object);
    for (const auto& [key, ts] : seen_)
    {
        root.Set(WideToUtf8(key), json::Value(std::to_string(ts)));
    }
    const std::string encoded = json::Serialize(root, true);
    const std::wstring path = StorePath();
    if (FILE* file = _wfopen(path.c_str(), L"wb"))
    {
        fwrite(encoded.data(), 1, encoded.size(), file);
        fclose(file);
    }
}

int64_t ToastSeenStore::SeenAt(std::wstring_view key) const
{
    const auto it = seen_.find(ToLower(std::wstring(key)));
    if (it != seen_.end())
    {
        return it->second;
    }
    return baseline_;
}

void ToastSeenStore::MarkSeen(std::wstring_view key)
{
    if (key.empty())
    {
        return;
    }
    seen_[ToLower(std::wstring(key))] = NowFileTime();
    Save();
}

} // namespace ld
