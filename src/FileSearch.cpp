#include "FileSearch.h"

#include "Pinyin.h"
#include "Utils.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <objbase.h>
#include <set>
#include <shared_mutex>
#include <shobjidl.h>
#include <thread>
#include <unordered_map>

namespace ld
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t kLimit = 30;

// Each directory path is stored once. Its children form two parallel UTF-8
// buffers: type byte + name + NUL. Search the folded buffer in place and
// reconstruct full paths only for the best matches.
struct Listing
{
    std::string names;
    std::string keys;
    std::vector<uint64_t> modified;
    bool visited = false;

    void Prepare()
    {
        names.shrink_to_fit();
        modified.shrink_to_fit();
        // Most asset names are already lowercase or entirely Chinese.
        if (std::none_of(names.begin(), names.end(), [](char c) {
                return c >= 'A' && c <= 'Z';
            })) return;
        keys = names;
        for (char& c : keys)
        {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        keys.shrink_to_fit();
    }
};

struct PathLess
{
    bool operator()(const std::wstring& a, const std::wstring& b) const
    {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

using Index = std::map<std::wstring, Listing, PathLess>;
using Paths = std::set<std::wstring, PathLess>;

bool SkipFolder(std::wstring_view name, bool atRoot, bool systemDrive)
{
    // Avoid dependency trees, caches, other user profiles and system files.
    if (name.empty() || name.front() == L'.' || name.front() == L'$') return true;
    for (auto skip : {L"node_modules", L"__pycache__", L"site-packages", L"venv",
                      L"AppData", L"System Volume Information"})
    {
        if (EqualsIgnoreCase(name, skip)) return true;
    }
    if (atRoot)
    {
        if (EqualsIgnoreCase(name, L"Users")) return true;
        // The active installation is covered by the editable known-folder
        // defaults. Keep other Windows volumes out of the scan as well.
        if (systemDrive) return false;
        for (auto skip : {L"Windows", L"Program Files", L"Program Files (x86)",
                          L"ProgramData", L"Recovery", L"PerfLogs",
                          L"WindowsApps", L"WpSystem"})
        {
            if (EqualsIgnoreCase(name, skip)) return true;
        }
    }
    return false;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &path))) return {};
    std::wstring result(path);
    CoTaskMemFree(path);
    return result;
}

struct Watch
{
    std::wstring root;
    HANDLE dir = INVALID_HANDLE_VALUE;
    OVERLAPPED io{};
    alignas(DWORD) BYTE data[32 * 1024]{};

    ~Watch()
    {
        if (dir != INVALID_HANDLE_VALUE)
        {
            CancelIoEx(dir, &io);
            DWORD ignored;
            GetOverlappedResult(dir, &io, &ignored, TRUE);
            CloseHandle(dir);
        }
        if (io.hEvent) CloseHandle(io.hEvent);
    }

    bool Arm()
    {
        ResetEvent(io.hEvent);
        return ReadDirectoryChangesW(dir, data, sizeof(data), TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            nullptr, &io, nullptr) != FALSE;
    }

    bool Open(const std::wstring& path)
    {
        root = path;
        io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!io.hEvent) return false;
        dir = CreateFileW(root.c_str(), FILE_LIST_DIRECTORY,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        return dir != INVALID_HANDLE_VALUE && Arm();
    }
};

uint64_t FileTimeValue(const FILETIME& ft)
{
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

uint64_t NowFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeValue(ft);
}

std::wstring NormalizeAffinityPath(const std::wstring& raw)
{
    std::wstring path = raw;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    if (path.empty()) return path;
    std::wstring lower(path.size(), L'\0');
    const int written = LCMapStringEx(
        LOCALE_NAME_USER_DEFAULT, LCMAP_LOWERCASE,
        path.c_str(), static_cast<int>(path.size()),
        lower.data(), static_cast<int>(lower.size()),
        nullptr, nullptr, 0);
    return written > 0 ? lower : path;
}

std::wstring ParentOfNormalized(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash < 2) return {};
    if (slash == 2 && path.size() >= 3 && path[1] == L':') return path.substr(0, 3);
    return path.substr(0, slash);
}

double RecencyPoints(uint64_t nowFt, uint64_t ft, double maxPts)
{
    if (ft == 0) return 0.0;
    if (ft >= nowFt) return maxPts;
    const double days = static_cast<double>(nowFt - ft) / 864000000000.0;
    if (days < 1.0)  return maxPts;
    if (days < 3.0)  return maxPts * 0.80;
    if (days < 7.0)  return maxPts * 0.58;
    if (days < 30.0) return maxPts * 0.35;
    if (days < 90.0) return maxPts * 0.16;
    return maxPts * 0.04;
}

struct AffinityEntry
{
    uint64_t lastUsed = 0;
    uint32_t count = 0;
};

struct AffinityData
{
    std::unordered_map<std::wstring, AffinityEntry> items;
    std::unordered_map<std::wstring, uint64_t> parents;
    std::unordered_map<std::wstring, uint64_t> ancestors;
    std::vector<std::wstring> userRoots;

    static void Bump(std::unordered_map<std::wstring, uint64_t>& map,
                     const std::wstring& key, uint64_t ts)
    {
        if (key.empty() || ts == 0) return;
        auto& cur = map[key];
        if (ts > cur) cur = ts;
    }

    void Register(const std::wstring& normalizedPath, uint64_t ts, uint32_t clicks)
    {
        if (normalizedPath.empty() || ts == 0) return;
        auto& e = items[normalizedPath];
        if (ts > e.lastUsed) e.lastUsed = ts;
        if (clicks > e.count) e.count = clicks;

        // Direct folder & parent folder affinity.
        std::wstring parent = ParentOfNormalized(normalizedPath);
        Bump(parents, normalizedPath, ts);
        Bump(parents, parent, ts);

        // Up to 2 ancestor levels above the parent (project/workspace affinity).
        std::wstring anc = parent;
        for (int depth = 0; depth < 2 && !anc.empty(); ++depth)
        {
            anc = ParentOfNormalized(anc);
            if (anc.size() <= 3) break;
            Bump(ancestors, anc, ts);
        }
    }

    double ScoreFor(const std::wstring& fullPathNorm,
                    const std::wstring& parentNoSlashNorm,
                    uint64_t nowFt) const
    {
        double pts = 0.0;
        if (auto it = items.find(fullPathNorm); it != items.end())
        {
            pts += RecencyPoints(nowFt, it->second.lastUsed, 40.0);
            pts += (std::min)(it->second.count, 10u) * 2.5;
        }
        if (auto it = parents.find(parentNoSlashNorm); it != parents.end())
        {
            pts += RecencyPoints(nowFt, it->second, 24.0);
        }
        else
        {
            // Check up to 2 ancestor folders for active-project affinity.
            std::wstring anc = parentNoSlashNorm;
            for (int depth = 0; depth < 2 && !anc.empty(); ++depth)
            {
                anc = ParentOfNormalized(anc);
                if (anc.size() <= 3) break;
                if (auto ait = ancestors.find(anc); ait != ancestors.end())
                {
                    pts += RecencyPoints(nowFt, ait->second, depth == 0 ? 13.0 : 8.0);
                    break;
                }
            }
        }
        for (const auto& root : userRoots)
        {
            if (fullPathNorm.starts_with(root))
            {
                pts += 2.0;
                break;
            }
        }
        return pts;
    }
};

std::wstring ResolveShellLinkTarget(const std::wstring& lnkPath)
{
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IShellLinkW, reinterpret_cast<void**>(&link)))
        || !link)
    {
        return {};
    }
    std::wstring result;
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && pf)
    {
        if (SUCCEEDED(pf->Load(lnkPath.c_str(), STGM_READ)))
        {
            wchar_t target[MAX_PATH * 2]{};
            // Never trigger UI, network search, or link repair dialogs.
            if (SUCCEEDED(link->GetPath(target, ARRAYSIZE(target), nullptr, SLGP_RAWPATH))
                && target[0] != L'\0'
                && !(target[0] == L'\\' && target[1] == L'\\'))
            {
                result = target;
            }
        }
        pf->Release();
    }
    link->Release();
    return result;
}

std::vector<std::pair<std::wstring, uint64_t>> LoadWindowsRecentItems()
{
    std::vector<std::pair<std::wstring, uint64_t>> out;
    wchar_t appData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"APPDATA", appData, ARRAYSIZE(appData)) == 0)
        return out;
    std::wstring dir = std::wstring(appData) + L"\\Microsoft\\Windows\\Recent\\";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"*.lnk").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return out;

    struct LnkMeta { std::wstring path; uint64_t time; };
    std::vector<LnkMeta> links;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        links.push_back({dir + fd.cFileName, FileTimeValue(fd.ftLastWriteTime)});
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    std::sort(links.begin(), links.end(),
              [](const LnkMeta& a, const LnkMeta& b) { return a.time > b.time; });
    if (links.size() > 150) links.resize(150);

    out.reserve(links.size());
    for (const auto& lnk : links)
    {
        std::wstring target = ResolveShellLinkTarget(lnk.path);
        if (target.empty()) continue;
        out.emplace_back(NormalizeAffinityPath(target), lnk.time);
    }
    return out;
}

struct Candidate
{
    double score;
    uint64_t modified;
    int rank;
    size_t length;
    const std::wstring* parent;
    std::string_view name;
    bool directory;
    bool operator<(const Candidate& other) const
    {
        if (score != other.score) return score > other.score;
        if (modified != other.modified) return modified > other.modified;
        if (rank != other.rank) return rank < other.rank;
        return length < other.length;
    }
};

std::vector<FileSearch::Hit> Search(const Index& index,
                                    const AffinityData& affinity,
                                    std::wstring query,
                                    const std::atomic<uint64_t>& generation, uint64_t id,
                                    const FileTypes& types)
{
    std::replace(query.begin(), query.end(), L'/', L'\\');
    while (query.size() > 1 && query.back() == L'\\') query.pop_back();
    const auto slash = query.find_last_of(L'\\');
    const auto scope = query.substr(0, slash + 1);
    std::string pattern = WideToUtf8(query.substr(slash + 1));
    const bool extension = pattern.starts_with("*.") && pattern.size() > 2;
    if (extension) pattern.erase(0, 1);
    std::vector<std::string_view> words;
    for (size_t i = 0; i < pattern.size();)
    {
        if (pattern[i] == ' ') { ++i; continue; }
        size_t end = pattern.find(' ', i);
        if (end == std::string::npos) end = pattern.size();
        words.emplace_back(pattern.data() + i, end - i);
        i = end;
    }
    if (words.empty()) return {};
    const auto needle = *std::max_element(words.begin(), words.end(),
        [](auto a, auto b) { return a.size() < b.size(); });

    const bool tryPinyin = !extension && words.size() == 1
        && needle.size() >= 2 && pinyin::IsAsciiQueryUtf8(needle);

    const uint64_t nowFt = NowFileTime();
    std::vector<Candidate> best;
    best.reserve(kLimit + 1);
    for (const auto& [parent, listing] : index)
    {
        if (generation.load(std::memory_order_relaxed) != id) return {};
        if (!scope.empty() && (parent.size() < scope.size() ||
            _wcsnicmp(parent.c_str() + parent.size() - scope.size(),
                      scope.c_str(), scope.size()) != 0)) continue;

        // Pre-normalize parent once per directory instead of per file.
        std::wstring parentNoSlashNorm;
        bool parentNormReady = false;

        const std::string_view keys(listing.keys.empty() ? listing.names : listing.keys);
        size_t entryIndex = 0;
        size_t countedTo = 0;

        auto considerEntry = [&](size_t start, size_t end, int overrideRank)
        {
            const auto name = keys.substr(start + 1, end - start - 1);
            if (overrideRank < 0 && words.size() > 1 && std::any_of(words.begin(), words.end(),
                    [&](auto word) { return name.find(word) == std::string_view::npos; }))
                return;

            const bool folder = keys[start] == 1;
            // Apply result preferences before the top-30 cutoff.
            if (types != kAllTypes)
            {
                auto kind = FileKind::Folder;
                if (!folder)
                {
                    const auto dot = name.rfind('.');
                    const auto ext = dot == name.npos || name.size() - dot > 5
                        ? std::wstring{} : Utf8ToWide(name.substr(dot + 1));
                    kind = ClassifyFile(ext, false);
                }
                if (!types[static_cast<size_t>(kind)]) return;
            }
            if (extension && (folder || !name.ends_with(pattern))) return;
            entryIndex += static_cast<size_t>(
                std::count(keys.begin() + countedTo, keys.begin() + start, '\0'));
            countedTo = start;
            const uint64_t mtime = entryIndex < listing.modified.size()
                ? listing.modified[entryIndex] : 0;
            int rank = overrideRank;
            if (rank < 0)
            {
                const bool prefix = name.starts_with(pattern);
                rank = name == pattern ? 0
                    : prefix && name.size() > pattern.size() && name[pattern.size()] == '.' ? 1
                    : prefix ? 2 : name.starts_with(words.front()) ? 3 : 4;
            }

            static constexpr double kRankPoints[] = {45.0, 35.0, 22.0, 14.0, 6.0};
            if (!parentNormReady)
            {
                parentNoSlashNorm = NormalizeAffinityPath(parent);
                parentNormReady = true;
            }
            const std::wstring fullNorm =
                NormalizeAffinityPath(parent + Utf8ToWide(name));
            const size_t conciseLen = name.size() + parent.size() / 3;
            const double score = kRankPoints[rank]
                + (folder ? 5.0 : 0.0)
                + RecencyPoints(nowFt, mtime, 18.0)
                + affinity.ScoreFor(fullNorm, parentNoSlashNorm, nowFt)
                - 0.04 * static_cast<double>((std::min)(conciseLen, size_t{200}));

            Candidate candidate{score, mtime, rank * 2 + !folder, conciseLen, &parent,
                std::string_view(listing.names).substr(start + 1, name.size()), folder};
            if (best.size() == kLimit && !(candidate < best.back())) return;
            best.insert(std::upper_bound(best.begin(), best.end(), candidate), candidate);
            if (best.size() > kLimit) best.pop_back();
        };

        if (!tryPinyin)
        {
            for (size_t i = 0;;)
            {
                const auto hit = keys.find(needle, i);
                if (hit == std::string_view::npos) break;
                const auto end = keys.find('\0', hit);
                if (end == std::string_view::npos) break;
                i = end + 1;
                const size_t start = keys.rfind('\0', hit) + 1;
                considerEntry(start, end, -1);
            }
        }
        else
        {
            for (size_t start = 0; start < keys.size();)
            {
                const size_t end = keys.find('\0', start);
                if (end == std::string_view::npos) break;
                const auto name = keys.substr(start + 1, end - start - 1);
                if (name.find(needle) != std::string_view::npos)
                {
                    considerEntry(start, end, -1);
                }
                else
                {
                    const int pyRank = pinyin::MatchRankUtf8(name, needle);
                    if (pyRank >= 0)
                    {
                        static constexpr int kPyToRank[] = {0, 2, 2, 3, 4};
                        considerEntry(start, end, kPyToRank[pyRank]);
                    }
                }
                start = end + 1;
            }
        }
    }
    std::vector<FileSearch::Hit> results;
    for (const auto& match : best)
    {
        results.push_back({*match.parent + Utf8ToWide(match.name), match.directory});
    }
    return results;
}
} // namespace

struct FileSearch::State
{
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread scanner, searcher;
    std::shared_mutex indexMutex;
    Index index;
    std::mutex affinityMutex;
    std::unordered_map<std::wstring, AffinityEntry> ownHistory;
    std::vector<std::pair<std::wstring, uint64_t>> recentSnapshot;
    AffinityData affinity;
    std::wstring affinityFile;
    std::vector<std::wstring> userRoots;
    ULONGLONG lastRecentRefresh = 0;
    bool affinityDirty = true;
    bool ownHistoryDirty = false;
    std::atomic<bool> building{true};
    std::atomic<uint64_t> generation{0};
    std::mutex mutex;
    std::condition_variable wake;
    HWND notify = nullptr;
    std::wstring query;
    FileTypes enabled = kAllTypes;
    Paths excluded;
    bool pending = false;
    bool ready = false;
    bool partial = false;
    std::vector<Hit> hits;

    ~State()
    {
        if (stop) CloseHandle(stop);
    }

    bool Stopped() const { return WaitForSingleObject(stop, 0) != WAIT_TIMEOUT; }

    void RefreshQuery()
    {
        std::lock_guard guard(mutex);
        if (query.empty()) return;
        pending = true;
        wake.notify_one();
    }

    void LoadOwnHistory()
    {
        if (affinityFile.empty()) return;
        std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(affinityFile.c_str(), L"rb"), fclose);
        if (!file) return;
        char line[2048]{};
        while (fgets(line, sizeof(line), file.get()))
        {
            uint64_t ts = 0;
            uint32_t count = 0;
            const char* tab1 = strchr(line, '\t');
            if (!tab1) continue;
            const char* tab2 = strchr(tab1 + 1, '\t');
            if (!tab2) continue;
            ts = _strtoui64(line, nullptr, 10);
            count = static_cast<uint32_t>(strtoul(tab1 + 1, nullptr, 10));
            std::string pathUtf8(tab2 + 1);
            while (!pathUtf8.empty() && (pathUtf8.back() == '\r' || pathUtf8.back() == '\n'))
                pathUtf8.pop_back();
            if (ts == 0 || pathUtf8.empty()) continue;
            std::wstring path = NormalizeAffinityPath(Utf8ToWide(pathUtf8));
            if (path.empty()) continue;
            auto& e = ownHistory[path];
            if (ts > e.lastUsed) e.lastUsed = ts;
            if (count > e.count) e.count = count;
        }
    }

    void SaveOwnHistoryLocked()
    {
        if (affinityFile.empty()) return;
        struct Row { std::wstring path; uint64_t ts; uint32_t count; };
        std::vector<Row> rows;
        rows.reserve(ownHistory.size());
        for (const auto& [path, e] : ownHistory)
            rows.push_back({path, e.lastUsed, e.count});
        std::sort(rows.begin(), rows.end(),
                  [](const Row& a, const Row& b) { return a.ts > b.ts; });
        if (rows.size() > 300) rows.resize(300);

        const std::wstring temp = affinityFile + L".tmp";
        std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(temp.c_str(), L"wb"), fclose);
        if (!file) return;
        for (const auto& r : rows)
        {
            const std::string line = std::to_string(r.ts) + "\t"
                + std::to_string(r.count) + "\t" + WideToUtf8(r.path) + "\n";
            fwrite(line.data(), 1, line.size(), file.get());
        }
        file.reset();
        MoveFileExW(temp.c_str(), affinityFile.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    void RefreshAffinityIfNeeded(bool forceRecent)
    {
        const ULONGLONG nowTick = GetTickCount64();
        const bool refreshRecent = forceRecent
            || lastRecentRefresh == 0
            || (nowTick - lastRecentRefresh) >= 60000;
        std::vector<std::pair<std::wstring, uint64_t>> recent;
        if (refreshRecent)
        {
            recent = LoadWindowsRecentItems();
        }

        std::lock_guard guard(affinityMutex);
        if (refreshRecent)
        {
            recentSnapshot = std::move(recent);
            lastRecentRefresh = nowTick;
            affinityDirty = true;
        }
        if (ownHistoryDirty)
        {
            SaveOwnHistoryLocked();
            ownHistoryDirty = false;
        }
        if (affinityDirty)
        {
            AffinityData rebuilt;
            rebuilt.userRoots = userRoots;
            for (const auto& [path, ts] : recentSnapshot)
                rebuilt.Register(path, ts, 0);
            for (const auto& [path, entry] : ownHistory)
                rebuilt.Register(path, entry.lastUsed, entry.count);
            affinity = std::move(rebuilt);
            affinityDirty = false;
        }
    }

    void RunSearch()
    {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        {
            const auto local = KnownFolder(FOLDERID_LocalAppData);
            std::vector<std::wstring> roots;
            for (const auto& fid : {FOLDERID_Desktop, FOLDERID_Documents, FOLDERID_Downloads})
            {
                auto folder = KnownFolder(fid);
                if (!folder.empty())
                {
                    folder = NormalizeAffinityPath(folder);
                    if (folder.back() != L'\\') folder += L'\\';
                    roots.push_back(std::move(folder));
                }
            }
            std::lock_guard guard(affinityMutex);
            if (!local.empty() && EnsureDirectoryExists(local + L"\\LightDock"))
                affinityFile = local + L"\\LightDock\\search-affinity.tsv";
            userRoots = std::move(roots);
            LoadOwnHistory();
            affinityDirty = true;
        }
        RefreshAffinityIfNeeded(true);

        std::unique_lock lock(mutex);
        for (;;)
        {
            wake.wait(lock, [&] { return pending || Stopped(); });
            if (Stopped()) break;
            pending = false;
            if (query.empty()) continue;
            const uint64_t id = generation;
            const auto text = query;
            const auto types = enabled;
            lock.unlock();
            RefreshAffinityIfNeeded(false);
            AffinityData localAffinity;
            {
                std::lock_guard guard(affinityMutex);
                localAffinity = affinity;
            }
            std::vector<Hit> found;
            const bool incomplete = building;
            {
                std::shared_lock read(indexMutex);
                found = Search(index, localAffinity, text, generation, id, types);
            }
            lock.lock();
            if (id != generation || !notify) continue;
            hits = std::move(found);
            ready = true;
            partial = incomplete;
            PostMessageW(notify, kReady, 0, 0);
        }
        if (SUCCEEDED(comHr)) CoUninitialize();
    }

    // Local, disposable cache. A version/volume mismatch or incomplete write
    // falls back to the running background scan. Never load a network path.
    std::wstring cache;
    std::string signature = "LightDock-files-v3";
    void Load()
    {
        if (cache.empty()) return;
        std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(cache.c_str(), L"rb"), fclose);
        if (!file) return;
        auto read = [&](std::string& value, uint32_t limit)
        {
            uint32_t size = 0;
            if (fread(&size, sizeof(size), 1, file.get()) != 1 || size > limit) return false;
            value.resize(size);
            return fread(value.data(), 1, size, file.get()) == size;
        };
        auto readTimes = [&](std::vector<uint64_t>& value, uint32_t limit)
        {
            uint32_t count = 0;
            if (fread(&count, sizeof(count), 1, file.get()) != 1 || count > limit) return false;
            value.resize(count);
            return count == 0 || fread(value.data(), sizeof(uint64_t), count, file.get()) == count;
        };
        std::string path;
        if (!read(path, 1024 * 1024) || path != signature)
        {
            // Do not leave a previous privacy scope on disk while rebuilding.
            file.reset();
            DeleteFileW(cache.c_str());
            return;
        }

        Index saved;
        while (read(path, 131072) && !Stopped())
        {
            if (path.empty())
            {
                std::unique_lock write(indexMutex);
                index.swap(saved);
                return;
            }
            if (path.size() < 3 || path[0] < 'A' || path[0] > 'Z' || path[1] != ':'
                || path[2] != '\\' || path.back() != '\\' || path.find('\0') != path.npos)
                return;
            Listing& list = saved[Utf8ToWide(path)];
            if (!read(list.names, 64 * 1024 * 1024) || list.names.empty()
                || list.names.back() != '\0') return;
            if (!readTimes(list.modified, 4 * 1024 * 1024)) return;
            list.Prepare();
        }
    }

    void Save()
    {
        if (cache.empty()) return;
        const auto temp = cache + L".tmp";
        FILE* file = _wfopen(temp.c_str(), L"wb");
        if (!file) return;
        auto write = [&](const std::string& bytes)
        {
            const uint32_t size = static_cast<uint32_t>(bytes.size());
            return fwrite(&size, sizeof(size), 1, file) == 1
                && fwrite(bytes.data(), 1, size, file) == size;
        };
        auto writeTimes = [&](const std::vector<uint64_t>& values)
        {
            const uint32_t count = static_cast<uint32_t>(values.size());
            return fwrite(&count, sizeof(count), 1, file) == 1
                && (count == 0 || fwrite(values.data(), sizeof(uint64_t), count, file) == count);
        };
        // Only this scanner writes the index. Queries can keep reading.
        bool ok = write(signature);
        for (const auto& [path, list] : index)
        {
            if (!ok || Stopped()) { ok = false; break; }
            if (!list.names.empty())
                ok = write(WideToUtf8(path)) && write(list.names) && writeTimes(list.modified);
        }
        ok = ok && write({});
        if (fclose(file) == 0 && ok)
            MoveFileExW(temp.c_str(), cache.c_str(), MOVEFILE_REPLACE_EXISTING);
        else
            DeleteFileW(temp.c_str());
    }

    std::deque<std::wstring> todo;
    Paths changed;
    std::vector<std::unique_ptr<Watch>> watches;
    std::vector<HANDLE> events{stop};
    std::vector<std::wstring> roots;
    wchar_t systemDrive = 0;

    void Discover()
    {
        const auto windows = KnownFolder(FOLDERID_Windows);
        if (!windows.empty()) systemDrive = static_cast<wchar_t>(towupper(windows.front()));
        const auto local = KnownFolder(FOLDERID_LocalAppData);
        if (!local.empty() && EnsureDirectoryExists(local + L"\\LightDock"))
            cache = local + L"\\LightDock\\filenames.idx";

        // Fixed, local volumes only. Start at the profile separately so we
        // never descend into another account's home directory.
        for (const auto& path : excluded) signature += "|" + WideToUtf8(path);
        const DWORD drives = GetLogicalDrives();
        for (wchar_t letter = 'A'; letter <= 'Z'; ++letter)
        {
            if (!(drives & (1u << (letter - 'A')))) continue;
            std::wstring root = L"A:\\";
            root[0] = letter;
            if (excluded.contains(root) || GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
            DWORD serial = 0;
            wchar_t fs[64]{};
            if (!GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr,
                                       fs, ARRAYSIZE(fs)) || _wcsicmp(fs, L"NTFS") != 0)
                continue;
            roots.push_back(root);
            signature += "|" + WideToUtf8(root) + std::to_string(serial);
            auto watch = std::make_unique<Watch>();
            if (watch->Open(root))
            {
                events.push_back(watch->io.hEvent);
                watches.push_back(std::move(watch));
            }
        }
        const auto profile = KnownFolder(FOLDERID_Profile) + L"\\";
        const bool blocked = std::any_of(excluded.begin(), excluded.end(), [&](const auto& path) {
            return profile.size() >= path.size() && !_wcsnicmp(profile.c_str(), path.c_str(), path.size());
        });
        if (!blocked && profile.size() > 3 && std::any_of(roots.begin(), roots.end(),
            [&](const auto& root) { return profile.starts_with(root); }))
        {
            roots.push_back(profile);
        }
    }

    void Rescan()
    {
        building = true;
        todo.assign(roots.begin(), roots.end());
        std::unique_lock lock(indexMutex);
        for (auto& [path, list] : index) list.visited = false;
    }

    void RemoveTree(const std::wstring& path)
    {
        std::unique_lock lock(indexMutex);
        auto it = index.lower_bound(path);
        while (it != index.end()
               && _wcsnicmp(it->first.c_str(), path.c_str(), path.size()) == 0)
            it = index.erase(it);
    }

    void Scan(const std::wstring& path, bool update)
    {
        // Ignore notifications from excluded trees. New directories are
        // picked up when their nearest indexed parent is refreshed.
        auto old = index.find(path);
        if (update && old == index.end()) return;
        if (!update && old != index.end() && old->second.visited) return;
        const auto pattern = L"\\\\?\\" + path;
        const DWORD attrs = GetFileAttributesW(pattern.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            if (old != index.end()) RemoveTree(path);
            return;
        }

        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW((pattern + L"*").c_str(), FindExInfoBasic,
            &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE)
        {
            if (old != index.end()) RemoveTree(path);
            return;
        }
        Listing list;
        std::wstring names;
        do
        {
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN
                | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)) continue;
            const bool folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (folder)
            {
                if (SkipFolder(data.cFileName, path.size() == 3, path.front() == systemDrive)) continue;
                auto child = path + data.cFileName + L"\\";
                if (excluded.contains(child)) continue;
                if (!update || !index.contains(child)) todo.push_back(std::move(child));
            }
            names += folder ? L'\1' : L'\2';
            names += data.cFileName;
            names += L'\0';
            list.modified.push_back(FileTimeValue(data.ftLastWriteTime));
        } while (FindNextFileW(find, &data));
        FindClose(find);

        list.names = WideToUtf8(names);
        list.Prepare();
        list.visited = true;
        if (old != index.end() && old->second.names == list.names
            && old->second.modified == list.modified)
        {
            // The query thread only reads the immutable name buffers.
            old->second.visited = true;
            return;
        }
        std::unique_lock write(indexMutex);
        index[path] = std::move(list);
    }

    void Changes(Watch& watch)
    {
        DWORD bytes = 0;
        const bool ok = GetOverlappedResult(watch.dir, &watch.io, &bytes, FALSE);
        if (ok && bytes)
        {
            for (DWORD pos = 0; pos < bytes;)
            {
                const auto* entry = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(watch.data + pos);
                std::wstring path = watch.root;
                path.append(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
                const auto parent = path.substr(0, path.find_last_of(L'\\') + 1);
                if (index.contains(parent))
                {
                    changed.insert(parent);
                    if (entry->Action == FILE_ACTION_REMOVED ||
                        entry->Action == FILE_ACTION_RENAMED_OLD_NAME)
                    {
                        path += L'\\';
                        if (index.contains(path)) RemoveTree(path);
                    }
                }
                if (entry->NextEntryOffset == 0) break;
                pos += entry->NextEntryOffset;
            }
        }
        else if (ok || GetLastError() == ERROR_NOTIFY_ENUM_DIR)
        {
            // Windows discarded the batch. Reconcile in the background.
            Rescan();
        }
        if (!watch.Arm()) ResetEvent(watch.io.hEvent);
    }

    void RunScan()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        Discover();
        Load();
        RefreshQuery();
        Rescan();
        auto publish = Clock::now();
        auto flush = publish;
        while (!Stopped())
        {
            const DWORD delay = !todo.empty() || building ? 0 : changed.empty() ? INFINITE : 120;
            const auto signaled = WaitForMultipleObjects(static_cast<DWORD>(events.size()),
                                                         events.data(), FALSE, delay);
            if (signaled == WAIT_OBJECT_0 || signaled == WAIT_FAILED) break;
            if (signaled > WAIT_OBJECT_0 && signaled < WAIT_OBJECT_0 + events.size())
                Changes(*watches[signaled - WAIT_OBJECT_0 - 1]);

            bool dirty = !todo.empty();
            if (!changed.empty() && Clock::now() >= flush)
            {
                for (const auto& path : changed)
                {
                    if (Stopped()) return;
                    Scan(path, true);
                }
                changed.clear();
                flush = Clock::now() + 120ms;
                dirty = true;
            }
            for (int i = 0; i < 32 && !todo.empty() && !Stopped(); ++i)
            {
                auto path = std::move(todo.front());
                todo.pop_front();
                Scan(path, false);
            }
            if (todo.empty() && building && !Stopped())
            {
                {
                    std::unique_lock write(indexMutex);
                    std::erase_if(index, [](const auto& pair) { return !pair.second.visited; });
                }
                building = false;
                RefreshQuery();
                Save();
            }
            else if (dirty && (todo.empty() || Clock::now() >= publish))
            {
                RefreshQuery();
                publish = Clock::now() + 350ms;
            }
        }
    }
};

FileSearch::FileSearch() = default;
FileSearch::~FileSearch() { Stop(); }

void FileSearch::Start(const std::vector<std::wstring>& excluded)
{
    if (state_) return;
    auto state = std::make_unique<State>();
    if (!state->stop) return;
    for (const auto& path : excluded)
    {
        auto dir = SearchDirectory(path);
        if (dir.empty()) continue;
        if (dir.back() != L'\\') dir += L'\\';
        state->excluded.insert(std::move(dir));
    }
    state_ = std::move(state);
    state_->scanner = std::thread(&State::RunScan, state_.get());
    state_->searcher = std::thread(&State::RunSearch, state_.get());
}

void FileSearch::Stop()
{
    if (!state_) return;
    {
        std::lock_guard lock(state_->mutex);
        SetEvent(state_->stop);
        ++state_->generation;
        state_->wake.notify_one();
    }
    if (state_->searcher.joinable()) state_->searcher.join();
    if (state_->scanner.joinable()) state_->scanner.join();
    state_.reset();
}

void FileSearch::Request(HWND notify, const std::wstring& query, FileTypes types)
{
    if (!state_) return;
    std::lock_guard lock(state_->mutex);
    ++state_->generation;
    state_->notify = notify;
    state_->query = query;
    state_->enabled = types;
    state_->ready = false;
    state_->pending = !query.empty();
    if (state_->pending) state_->wake.notify_one();
}

bool FileSearch::Take(std::vector<Hit>& results, bool& indexing)
{
    if (!state_) return false;
    std::lock_guard lock(state_->mutex);
    if (!state_->ready) return false;
    state_->ready = false;
    results = std::move(state_->hits);
    indexing = state_->partial;
    return true;
}

void FileSearch::RecordOpen(const std::wstring& path)
{
    if (!state_ || path.empty()) return;
    const std::wstring norm = NormalizeAffinityPath(path);
    if (norm.empty()) return;
    const uint64_t now = NowFileTime();
    {
        std::lock_guard guard(state_->affinityMutex);
        auto& e = state_->ownHistory[norm];
        e.lastUsed = now;
        ++e.count;
        state_->affinity.Register(norm, e.lastUsed, e.count);
        state_->ownHistoryDirty = true;
    }
}

} // namespace ld
