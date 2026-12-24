#include "FileSearch.h"

#include "Utils.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <thread>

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

struct Candidate
{
    uint64_t modified;
    int rank;
    size_t length;
    const std::wstring* parent;
    std::string_view name;
    bool directory;
    bool operator<(const Candidate& other) const
    {
        if (modified != other.modified) return modified > other.modified;
        if (rank != other.rank) return rank < other.rank;
        return length < other.length;
    }
};

std::vector<FileSearch::Hit> Search(const Index& index, std::wstring query,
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

    std::vector<Candidate> best;
    best.reserve(kLimit + 1);
    for (const auto& [parent, listing] : index)
    {
        if (generation.load(std::memory_order_relaxed) != id) return {};
        if (!scope.empty() && (parent.size() < scope.size() ||
            _wcsnicmp(parent.c_str() + parent.size() - scope.size(),
                      scope.c_str(), scope.size()) != 0)) continue;

        const std::string_view keys(listing.keys.empty() ? listing.names : listing.keys);
        size_t entryIndex = 0;
        size_t countedTo = 0;
        for (size_t i = 0;;)
        {
            const auto hit = keys.find(needle, i);
            if (hit == std::string_view::npos) break;
            const auto end = keys.find('\0', hit);
            if (end == std::string_view::npos) break;
            i = end + 1;
            const size_t start = keys.rfind('\0', hit) + 1;
            const auto name = keys.substr(start + 1, end - start - 1);
            if (words.size() > 1 && std::any_of(words.begin(), words.end(),
                    [&](auto word) { return name.find(word) == std::string_view::npos; }))
                continue;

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
                if (!types[static_cast<size_t>(kind)]) continue;
            }
            if (extension && (folder || !name.ends_with(pattern))) continue;
            entryIndex += static_cast<size_t>(
                std::count(keys.begin() + countedTo, keys.begin() + start, '\0'));
            countedTo = start;
            const uint64_t mtime = entryIndex < listing.modified.size()
                ? listing.modified[entryIndex] : 0;
            const bool prefix = name.starts_with(pattern);
            int rank = name == pattern ? 0
                : prefix && name.size() > pattern.size() && name[pattern.size()] == '.' ? 1
                : prefix ? 2 : name.starts_with(words.front()) ? 3 : 4;
            Candidate candidate{mtime, rank * 2 + !folder, name.size() + parent.size() / 3, &parent,
                std::string_view(listing.names).substr(start + 1, name.size()), folder};
            if (best.size() == kLimit && !(candidate < best.back())) continue;
            best.insert(std::upper_bound(best.begin(), best.end(), candidate), candidate);
            if (best.size() > kLimit) best.pop_back();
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

    void RunSearch()
    {
        std::unique_lock lock(mutex);
        for (;;)
        {
            wake.wait(lock, [&] { return pending || Stopped(); });
            if (Stopped()) return;
            pending = false;
            if (query.empty()) continue;
            const uint64_t id = generation;
            const auto text = query;
            const auto types = enabled;
            lock.unlock();
            std::vector<Hit> found;
            const bool incomplete = building;
            {
                std::shared_lock read(indexMutex);
                found = Search(index, text, generation, id, types);
            }
            lock.lock();
            if (id != generation || !notify) continue;
            hits = std::move(found);
            ready = true;
            partial = incomplete;
            PostMessageW(notify, kReady, 0, 0);
        }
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

} // namespace ld
