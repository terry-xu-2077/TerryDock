#include "FileSearch.h"

#include "Pinyin.h"
#include "Utils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <objbase.h>
#include <set>
#include <shared_mutex>
#include <shobjidl.h>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ld
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t kLimit = 30;

// --- Zero-Copy Memory-Mapped SoA + Inverted Bigram Index (LightDockIdxV05) ---

constexpr char kMagicV5[16] = {
    'L', 'i', 'g', 'h', 't', 'D', 'o', 'c',
    'k', 'I', 'd', 'x', 'V', '0', '5', '\0'
};
constexpr char kMagicV4Legacy[16] = {
    'L', 'i', 'g', 'h', 't', 'D', 'o', 'c',
    'k', 'I', 'd', 'x', 'V', '0', '4', '\0'
};
constexpr uint32_t kBigramBuckets = 4096;

inline uint16_t BigramBucket12(uint8_t b0, uint8_t b1) noexcept
{
    if (b0 >= 'A' && b0 <= 'Z') b0 = static_cast<uint8_t>(b0 - 'A' + 'a');
    if (b1 >= 'A' && b1 <= 'Z') b1 = static_cast<uint8_t>(b1 - 'A' + 'a');
    const uint32_t mix = (static_cast<uint32_t>(b0) * 2654435761u)
        ^ (static_cast<uint32_t>(b1) * 2246822519u);
    return static_cast<uint16_t>((mix >> 20) & (kBigramBuckets - 1));
}

void CollectFileBigramBuckets(std::string_view utf8Name,
                              bool hasChinesePinyin,
                              std::vector<uint16_t>& outUniqueBuckets)
{
    outUniqueBuckets.clear();
    auto addPairs = [&](std::string_view s)
    {
        if (s.size() < 2) return;
        for (size_t i = 0; i + 1 < s.size(); ++i)
        {
            outUniqueBuckets.push_back(
                BigramBucket12(static_cast<uint8_t>(s[i]), static_cast<uint8_t>(s[i + 1])));
        }
    };

    addPairs(utf8Name);
    if (hasChinesePinyin)
    {
        const std::string full = pinyin::ToFullPinyinUtf8(utf8Name, nullptr);
        const std::string init = pinyin::ToInitialsUtf8(utf8Name, nullptr);
        addPairs(full);
        addPairs(init);
    }

    if (outUniqueBuckets.size() > 1)
    {
        std::sort(outUniqueBuckets.begin(), outUniqueBuckets.end());
        outUniqueBuckets.erase(
            std::unique(outUniqueBuckets.begin(), outUniqueBuckets.end()),
            outUniqueBuckets.end());
    }
}

constexpr uint8_t kMetaFlagFolder = 1u << 0;
constexpr uint8_t kMetaKindShift = 1u;
constexpr uint8_t kMetaKindMask = 0x7u;
constexpr uint8_t kMetaFlagChinesePinyin = 1u << 4;
constexpr uint8_t kMetaFlagUpperAscii = 1u << 5;

struct alignas(64) HeaderV4
{
    char magic[16];
    uint64_t signatureHash;
    uint64_t savedAtFileTime;
    uint32_t dirCount;
    uint32_t fileCount;
    uint64_t dirsOffset;
    uint64_t filesOffset;
    uint64_t mtimesOffset;
    uint64_t stringsOffset;
    uint64_t bigramOffsetsOffset;
    uint64_t bigramPostingsOffset;
    uint64_t bigramPostingCount;
    uint64_t totalBytes;
};
static_assert(sizeof(HeaderV4) == 128);

struct DirRecordV4
{
    uint32_t pathOffset;
    uint32_t pathLen;
    uint16_t widePathLen;
    uint16_t flags;
    uint32_t firstFileIndex;
    uint32_t fileCount;
    uint32_t pad0;
    uint64_t dirWriteTime;
};
static_assert(sizeof(DirRecordV4) == 32);

struct FileMetaV4
{
    uint32_t letterMask;
    uint32_t nameOffset;
    uint16_t nameLen;
    uint8_t flags;
    uint8_t firstChar;
    uint32_t dirIndex;
};
static_assert(sizeof(FileMetaV4) == 16);

inline uint64_t AlignUp64(uint64_t v) noexcept
{
    return (v + 63ull) & ~63ull;
}

uint64_t Fnv1a64(std::string_view bytes, uint64_t seed = 14695981039346656037ull) noexcept
{
    uint64_t h = seed;
    for (unsigned char b : bytes)
    {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

// Case-insensitive UTF-8 path hash (normalizes '/' -> '\\', trims trailing '\\' > root,
// folds ASCII 'A'..'Z' -> 'a'..'z'). Avoids per-file UTF-16 conversion + LCMapStringEx.
uint64_t HashNormalizedUtf8Path(std::string_view parentWithSlash,
                                std::string_view childName = {}) noexcept
{
    uint64_t h = 14695981039346656037ull;
    auto feed = [&](std::string_view part, bool trimFinalSlash)
    {
        size_t end = part.size();
        if (trimFinalSlash)
        {
            while (end > 3 && (part[end - 1] == '\\' || part[end - 1] == '/'))
            {
                --end;
            }
        }
        for (size_t i = 0; i < end; ++i)
        {
            unsigned char c = static_cast<unsigned char>(part[i]);
            if (c == '/') c = '\\';
            else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
            h ^= c;
            h *= 1099511628211ull;
        }
    };
    if (childName.empty())
    {
        feed(parentWithSlash, true);
    }
    else
    {
        feed(parentWithSlash, false);
        feed(childName, true);
    }
    return h;
}

FileKind ClassifyUtf8Name(std::string_view name, bool isFolder) noexcept
{
    if (isFolder) return FileKind::Folder;
    const size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size() || name.size() - dot > 6)
    {
        return FileKind::Other;
    }
    const std::string_view extUtf8 = name.substr(dot + 1);
    wchar_t extWide[8]{};
    size_t wLen = 0;
    for (unsigned char c : extUtf8)
    {
        if (c >= 0x80u || wLen >= 7) return FileKind::Other;
        extWide[wLen++] = static_cast<wchar_t>(c);
    }
    return ClassifyFile(std::wstring_view(extWide, wLen), false);
}

struct MappedIndexV4
{
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
    const uint8_t* base = nullptr;
    uint64_t mappedBytes = 0;
    const HeaderV4* header = nullptr;
    const DirRecordV4* dirs = nullptr;
    const FileMetaV4* files = nullptr;
    const uint64_t* mtimes = nullptr;
    const char* strings = nullptr;
    uint64_t stringsSize = 0;
    const uint32_t* bigramOffsets = nullptr;
    const uint32_t* bigramPostings = nullptr;
    uint64_t bigramPostingCount = 0;

    ~MappedIndexV4() { Close(); }
    MappedIndexV4() = default;
    MappedIndexV4(const MappedIndexV4&) = delete;
    MappedIndexV4& operator=(const MappedIndexV4&) = delete;

    MappedIndexV4(MappedIndexV4&& o) noexcept
    {
        *this = std::move(o);
    }

    MappedIndexV4& operator=(MappedIndexV4&& o) noexcept
    {
        if (this != &o)
        {
            Close();
            file = o.file; o.file = INVALID_HANDLE_VALUE;
            mapping = o.mapping; o.mapping = nullptr;
            base = o.base; o.base = nullptr;
            mappedBytes = o.mappedBytes; o.mappedBytes = 0;
            header = o.header; o.header = nullptr;
            dirs = o.dirs; o.dirs = nullptr;
            files = o.files; o.files = nullptr;
            mtimes = o.mtimes; o.mtimes = nullptr;
            strings = o.strings; o.strings = nullptr;
            stringsSize = o.stringsSize; o.stringsSize = 0;
            bigramOffsets = o.bigramOffsets; o.bigramOffsets = nullptr;
            bigramPostings = o.bigramPostings; o.bigramPostings = nullptr;
            bigramPostingCount = o.bigramPostingCount; o.bigramPostingCount = 0;
        }
        return *this;
    }

    bool Valid() const noexcept { return base != nullptr && header != nullptr; }

    void Close() noexcept
    {
        if (base)
        {
            UnmapViewOfFile(base);
            base = nullptr;
        }
        if (mapping)
        {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (file != INVALID_HANDLE_VALUE)
        {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
        mappedBytes = 0;
        header = nullptr;
        dirs = nullptr;
        files = nullptr;
        mtimes = nullptr;
        strings = nullptr;
        stringsSize = 0;
        bigramOffsets = nullptr;
        bigramPostings = nullptr;
        bigramPostingCount = 0;
    }

    bool Open(const std::wstring& path, uint64_t expectedSigHash) noexcept
    {
        Close();
        if (path.empty()) return false;

        HANDLE f = CreateFileW(
            path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(f, &fileSize)
            || fileSize.QuadPart < static_cast<LONGLONG>(sizeof(HeaderV4)))
        {
            CloseHandle(f);
            return false;
        }

        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!m)
        {
            CloseHandle(f);
            return false;
        }

        const auto* ptr = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
        if (!ptr)
        {
            CloseHandle(m);
            CloseHandle(f);
            return false;
        }

        const auto* hdr = reinterpret_cast<const HeaderV4*>(ptr);
        const uint64_t total = static_cast<uint64_t>(fileSize.QuadPart);
        if (std::memcmp(hdr->magic, kMagicV5, sizeof(kMagicV5)) != 0
            || hdr->totalBytes != total
            || hdr->signatureHash != expectedSigHash)
        {
            UnmapViewOfFile(ptr);
            CloseHandle(m);
            CloseHandle(f);
            return false;
        }

        const uint64_t dirsEnd = hdr->dirsOffset
            + static_cast<uint64_t>(hdr->dirCount) * sizeof(DirRecordV4);
        const uint64_t filesEnd = hdr->filesOffset
            + static_cast<uint64_t>(hdr->fileCount) * sizeof(FileMetaV4);
        const uint64_t mtimesEnd = hdr->mtimesOffset
            + static_cast<uint64_t>(hdr->fileCount) * sizeof(uint64_t);
        const uint64_t offsetsEnd = hdr->bigramOffsetsOffset
            + static_cast<uint64_t>(kBigramBuckets + 1) * sizeof(uint32_t);
        const uint64_t postingsEnd = hdr->bigramPostingsOffset
            + hdr->bigramPostingCount * sizeof(uint32_t);
        if (hdr->dirsOffset < sizeof(HeaderV4)
            || dirsEnd > hdr->filesOffset
            || filesEnd > hdr->mtimesOffset
            || mtimesEnd > hdr->stringsOffset
            || hdr->stringsOffset > hdr->bigramOffsetsOffset
            || offsetsEnd > hdr->bigramPostingsOffset
            || postingsEnd > total)
        {
            UnmapViewOfFile(ptr);
            CloseHandle(m);
            CloseHandle(f);
            return false;
        }

        file = f;
        mapping = m;
        base = ptr;
        mappedBytes = total;
        header = hdr;
        dirs = reinterpret_cast<const DirRecordV4*>(ptr + hdr->dirsOffset);
        files = reinterpret_cast<const FileMetaV4*>(ptr + hdr->filesOffset);
        mtimes = reinterpret_cast<const uint64_t*>(ptr + hdr->mtimesOffset);
        strings = reinterpret_cast<const char*>(ptr + hdr->stringsOffset);
        stringsSize = hdr->bigramOffsetsOffset - hdr->stringsOffset;
        bigramOffsets = reinterpret_cast<const uint32_t*>(ptr + hdr->bigramOffsetsOffset);
        bigramPostings = reinterpret_cast<const uint32_t*>(ptr + hdr->bigramPostingsOffset);
        bigramPostingCount = hdr->bigramPostingCount;
        return true;
    }

    std::string_view DirPath(uint32_t dirIdx) const noexcept
    {
        const DirRecordV4& d = dirs[dirIdx];
        if (static_cast<uint64_t>(d.pathOffset) + d.pathLen > stringsSize) return {};
        return std::string_view(strings + d.pathOffset, d.pathLen);
    }

    std::string_view FileName(const FileMetaV4& meta) const noexcept
    {
        if (static_cast<uint64_t>(meta.nameOffset) + meta.nameLen > stringsSize) return {};
        return std::string_view(strings + meta.nameOffset, meta.nameLen);
    }
};

// Small in-memory listing used ONLY during background crawl or live delta overlay.
struct Listing
{
    struct Entry
    {
        uint32_t letterMask = 0;
        uint32_t nameOffset = 0;
        uint16_t nameLen = 0;
        uint8_t flags = 0;
        uint8_t firstChar = 0;
        uint64_t modified = 0;
    };
    std::string arena;
    std::vector<Entry> entries;
    uint64_t dirWriteTime = 0;
    bool visited = false;
    bool deleted = false;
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
    if (name.empty() || name.front() == L'.' || name.front() == L'$') return true;
    for (auto skip : {L"node_modules", L"__pycache__", L"site-packages", L"venv",
                      L"AppData", L"System Volume Information"})
    {
        if (EqualsIgnoreCase(name, skip)) return true;
    }
    if (atRoot)
    {
        if (EqualsIgnoreCase(name, L"Users")) return true;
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
            DWORD ignored = 0;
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

uint64_t FileTimeValue(const FILETIME& ft) noexcept
{
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

uint64_t NowFileTime() noexcept
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeValue(ft);
}

uint64_t QueryDirectoryWriteTime(const std::wstring& dirWithSlash) noexcept
{
    const std::wstring extPath = L"\\\\?\\" + dirWithSlash;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(extPath.c_str(), GetFileExInfoStandard, &fad))
    {
        return 0;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    {
        return 0;
    }
    return FileTimeValue(fad.ftLastWriteTime);
}

std::wstring NormalizeAffinityPath(const std::wstring& raw)
{
    std::wstring path = raw;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    if (path.empty()) return path;
    for (wchar_t& c : path)
    {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return path;
}

std::string NormalizeAffinityUtf8(std::string_view raw)
{
    std::string out(raw);
    for (char& c : out)
    {
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (out.size() > 3 && out.back() == '\\') out.pop_back();
    return out;
}

std::string ParentOfNormalizedUtf8(std::string_view path)
{
    const size_t slash = path.find_last_of('\\');
    if (slash == std::string_view::npos || slash < 2) return {};
    if (slash == 2 && path.size() >= 3 && path[1] == ':') return std::string(path.substr(0, 3));
    return std::string(path.substr(0, slash));
}

double RecencyPoints(uint64_t nowFt, uint64_t ft, double maxPts) noexcept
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

// Zero-allocation hash-indexed affinity table: O(1) per directory + O(1) per item.
struct AffinityData
{
    std::unordered_map<uint64_t, AffinityEntry> itemsByHash;
    std::unordered_map<uint64_t, uint64_t> itemDirsByHash;
    std::unordered_map<uint64_t, uint64_t> parentsByHash;
    std::unordered_map<uint64_t, uint64_t> ancestorsByHash;
    std::vector<std::string> userRootsUtf8;

    static void Bump(std::unordered_map<uint64_t, uint64_t>& map,
                     uint64_t key, uint64_t ts)
    {
        if (key == 0 || ts == 0) return;
        auto& cur = map[key];
        if (ts > cur) cur = ts;
    }

    void RegisterUtf8(std::string_view rawUtf8, uint64_t ts, uint32_t clicks)
    {
        if (rawUtf8.empty() || ts == 0) return;
        const std::string norm = NormalizeAffinityUtf8(rawUtf8);
        if (norm.empty()) return;

        const uint64_t itemHash = HashNormalizedUtf8Path(norm);
        auto& e = itemsByHash[itemHash];
        if (ts > e.lastUsed) e.lastUsed = ts;
        if (clicks > e.count) e.count = clicks;

        const std::string parent = ParentOfNormalizedUtf8(norm);
        if (!parent.empty())
        {
            const uint64_t parentHash = HashNormalizedUtf8Path(parent);
            Bump(itemDirsByHash, parentHash, ts);
            Bump(parentsByHash, parentHash, ts);
        }
        Bump(parentsByHash, itemHash, ts);

        std::string anc = parent;
        for (int depth = 0; depth < 2 && !anc.empty(); ++depth)
        {
            anc = ParentOfNormalizedUtf8(anc);
            if (anc.size() <= 3) break;
            Bump(ancestorsByHash, HashNormalizedUtf8Path(anc), ts);
        }
    }

    void Register(const std::wstring& normalizedWide, uint64_t ts, uint32_t clicks)
    {
        RegisterUtf8(WideToUtf8(normalizedWide), ts, clicks);
    }

    double ComputeDirBaseScore(std::string_view dirPathWithSlash,
                               uint64_t nowFt,
                               bool& outHasDirectItems) const
    {
        const uint64_t dirHash = HashNormalizedUtf8Path(dirPathWithSlash);
        outHasDirectItems = (itemDirsByHash.find(dirHash) != itemDirsByHash.end());

        double pts = 0.0;
        if (auto it = parentsByHash.find(dirHash); it != parentsByHash.end())
        {
            pts += RecencyPoints(nowFt, it->second, 24.0);
        }
        else if (!ancestorsByHash.empty())
        {
            std::string cur = NormalizeAffinityUtf8(dirPathWithSlash);
            for (int depth = 0; depth < 2 && !cur.empty(); ++depth)
            {
                cur = ParentOfNormalizedUtf8(cur);
                if (cur.size() <= 3) break;
                if (auto ait = ancestorsByHash.find(HashNormalizedUtf8Path(cur));
                    ait != ancestorsByHash.end())
                {
                    pts += RecencyPoints(nowFt, ait->second, depth == 0 ? 13.0 : 8.0);
                    break;
                }
            }
        }

        if (!userRootsUtf8.empty())
        {
            for (const std::string& root : userRootsUtf8)
            {
                if (dirPathWithSlash.size() >= root.size())
                {
                    bool match = true;
                    for (size_t i = 0; i < root.size(); ++i)
                    {
                        unsigned char a = static_cast<unsigned char>(dirPathWithSlash[i]);
                        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
                        if (a != static_cast<unsigned char>(root[i]))
                        {
                            match = false;
                            break;
                        }
                    }
                    if (match)
                    {
                        pts += 2.0;
                        break;
                    }
                }
            }
        }
        return pts;
    }

    double LookupItemBonus(std::string_view dirPathWithSlash,
                           std::string_view fileNameUtf8,
                           uint64_t nowFt) const noexcept
    {
        if (itemsByHash.empty()) return 0.0;
        const uint64_t fullHash = HashNormalizedUtf8Path(dirPathWithSlash, fileNameUtf8);
        auto it = itemsByHash.find(fullHash);
        if (it == itemsByHash.end()) return 0.0;
        return RecencyPoints(nowFt, it->second.lastUsed, 40.0)
            + (std::min)(it->second.count, 10u) * 2.5;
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

bool EndsWithAsciiIgnoreCase(std::string_view hay, std::string_view suffixLower) noexcept
{
    if (hay.size() < suffixLower.size()) return false;
    const size_t off = hay.size() - suffixLower.size();
    for (size_t i = 0; i < suffixLower.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(hay[off + i]);
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c != static_cast<unsigned char>(suffixLower[i])) return false;
    }
    return true;
}

struct Candidate
{
    double score = 0.0;
    uint64_t modified = 0;
    int rank = 0;
    size_t length = 0;
    std::string_view parentUtf8;
    const std::wstring* parentWide = nullptr;
    std::string_view nameUtf8;
    bool directory = false;

    bool operator<(const Candidate& other) const noexcept
    {
        if (score != other.score) return score > other.score;
        if (modified != other.modified) return modified > other.modified;
        if (rank != other.rank) return rank < other.rank;
        return length < other.length;
    }
};

void AppendListingEntry(Listing& list, std::string_view utf8Name, bool folder, uint64_t mtime)
{
    if (utf8Name.empty() || utf8Name.size() > 65000) return;

    bool hasZhPy = false;
    bool hasUpper = false;
    uint8_t firstLower = 0;
    const uint32_t mask = pinyin::ComputeUtf8NameBloom(utf8Name, hasZhPy, hasUpper, firstLower);
    const FileKind kind = ClassifyUtf8Name(utf8Name, folder);

    uint8_t flags = 0;
    if (folder) flags |= kMetaFlagFolder;
    flags |= static_cast<uint8_t>((static_cast<uint8_t>(kind) & kMetaKindMask) << kMetaKindShift);
    if (hasZhPy) flags |= kMetaFlagChinesePinyin;
    if (hasUpper) flags |= kMetaFlagUpperAscii;

    Listing::Entry entry{};
    entry.letterMask = mask;
    entry.nameOffset = static_cast<uint32_t>(list.arena.size());
    entry.nameLen = static_cast<uint16_t>(utf8Name.size());
    entry.flags = flags;
    entry.firstChar = firstLower;
    entry.modified = mtime;

    list.arena.append(utf8Name);
    list.arena.push_back('\0');
    list.entries.push_back(entry);
}

bool WriteIndexV4Atomically(const std::wstring& cachePath,
                            uint64_t signatureHash,
                            const MappedIndexV4* baseMapped,
                            const std::vector<uint8_t>& baseDirOverridden,
                            const Index& overlay,
                            const std::atomic<bool>* stopFlag = nullptr)
{
    if (cachePath.empty()) return false;

    struct TempDirRef
    {
        std::string pathUtf8;
        uint16_t widePathLen = 0;
        uint64_t dirWriteTime = 0;
        bool fromMapped = false;
        uint32_t mappedDirIdx = 0;
        const Listing* listing = nullptr;
    };

    std::vector<TempDirRef> mergedDirs;
    const uint32_t baseDirs = (baseMapped && baseMapped->Valid()) ? baseMapped->header->dirCount : 0;
    mergedDirs.reserve(baseDirs + overlay.size());

    for (uint32_t d = 0; d < baseDirs; ++d)
    {
        if (d < baseDirOverridden.size() && baseDirOverridden[d] != 0)
        {
            continue;
        }
        const DirRecordV4& rec = baseMapped->dirs[d];
        if (rec.fileCount == 0) continue;
        const std::string_view p = baseMapped->DirPath(d);
        if (p.empty()) continue;
        TempDirRef ref{};
        ref.pathUtf8.assign(p);
        ref.widePathLen = rec.widePathLen;
        ref.dirWriteTime = rec.dirWriteTime;
        ref.fromMapped = true;
        ref.mappedDirIdx = d;
        mergedDirs.push_back(std::move(ref));
    }

    for (const auto& [widePath, list] : overlay)
    {
        if (list.deleted || list.entries.empty()) continue;
        TempDirRef ref{};
        ref.pathUtf8 = WideToUtf8(widePath);
        ref.widePathLen = static_cast<uint16_t>((std::min)(widePath.size(), size_t{65535}));
        ref.dirWriteTime = list.dirWriteTime;
        ref.fromMapped = false;
        ref.listing = &list;
        mergedDirs.push_back(std::move(ref));
    }

    std::sort(mergedDirs.begin(), mergedDirs.end(),
              [](const TempDirRef& a, const TempDirRef& b)
              {
                  return a.pathUtf8 < b.pathUtf8;
              });

    uint64_t totalFiles64 = 0;
    uint64_t approxStrings = 16;
    for (const TempDirRef& d : mergedDirs)
    {
        const uint32_t cnt = d.fromMapped
            ? baseMapped->dirs[d.mappedDirIdx].fileCount
            : static_cast<uint32_t>(d.listing->entries.size());
        totalFiles64 += cnt;
        approxStrings += d.pathUtf8.size() + 1;
        if (d.fromMapped)
        {
            approxStrings += static_cast<uint64_t>(cnt) * 28ull;
        }
        else
        {
            approxStrings += d.listing->arena.size();
        }
    }
    if (totalFiles64 > 0x7FFFFFFFull) return false;

    const uint32_t dirCount = static_cast<uint32_t>(mergedDirs.size());
    const uint32_t fileCount = static_cast<uint32_t>(totalFiles64);

    std::vector<DirRecordV4> dirRecords(dirCount);
    std::vector<FileMetaV4> fileMetas;
    std::vector<uint64_t> fileMtimes;
    std::string stringArena;
    fileMetas.reserve(fileCount);
    fileMtimes.reserve(fileCount);
    stringArena.reserve(static_cast<size_t>((std::min)(approxStrings, uint64_t{256 * 1024 * 1024})));

    for (uint32_t dIdx = 0; dIdx < dirCount; ++dIdx)
    {
        if (stopFlag && stopFlag->load(std::memory_order_relaxed)) return false;
        const TempDirRef& src = mergedDirs[dIdx];

        DirRecordV4 rec{};
        rec.pathOffset = static_cast<uint32_t>(stringArena.size());
        rec.pathLen = static_cast<uint32_t>(src.pathUtf8.size());
        rec.widePathLen = src.widePathLen;
        rec.flags = 0;
        rec.firstFileIndex = static_cast<uint32_t>(fileMetas.size());
        rec.dirWriteTime = src.dirWriteTime;

        stringArena.append(src.pathUtf8);
        stringArena.push_back('\0');

        if (src.fromMapped)
        {
            const DirRecordV4& oldRec = baseMapped->dirs[src.mappedDirIdx];
            rec.fileCount = oldRec.fileCount;
            for (uint32_t k = 0; k < oldRec.fileCount; ++k)
            {
                const uint32_t oldIdx = oldRec.firstFileIndex + k;
                FileMetaV4 fm = baseMapped->files[oldIdx];
                const std::string_view nm = baseMapped->FileName(fm);
                fm.nameOffset = static_cast<uint32_t>(stringArena.size());
                fm.nameLen = static_cast<uint16_t>(nm.size());
                fm.dirIndex = dIdx;
                stringArena.append(nm);
                stringArena.push_back('\0');
                fileMetas.push_back(fm);
                fileMtimes.push_back(baseMapped->mtimes[oldIdx]);
            }
        }
        else
        {
            const Listing& list = *src.listing;
            rec.fileCount = static_cast<uint32_t>(list.entries.size());
            for (const Listing::Entry& e : list.entries)
            {
                FileMetaV4 fm{};
                fm.letterMask = e.letterMask;
                fm.nameOffset = static_cast<uint32_t>(stringArena.size());
                fm.nameLen = e.nameLen;
                fm.flags = e.flags;
                fm.firstChar = e.firstChar;
                fm.dirIndex = dIdx;
                stringArena.append(list.arena.data() + e.nameOffset, e.nameLen);
                stringArena.push_back('\0');
                fileMetas.push_back(fm);
                fileMtimes.push_back(e.modified);
            }
        }
        dirRecords[dIdx] = rec;
    }

    // Build 4,096-bucket CSR inverted bigram posting index in ascending fileIdx order.
    std::vector<uint32_t> bucketCounts(kBigramBuckets, 0u);
    std::vector<uint16_t> fileBucketsScratch;
    fileBucketsScratch.reserve(128);

    // Pass 1: count postings per bucket so we allocate one flat CSR vector with zero waste.
    for (uint32_t fIdx = 0; fIdx < fileCount; ++fIdx)
    {
        if ((fIdx & 8191u) == 0 && stopFlag && stopFlag->load(std::memory_order_relaxed))
        {
            return false;
        }
        const FileMetaV4& fm = fileMetas[fIdx];
        const std::string_view nm(stringArena.data() + fm.nameOffset, fm.nameLen);
        CollectFileBigramBuckets(nm, (fm.flags & kMetaFlagChinesePinyin) != 0, fileBucketsScratch);
        for (uint16_t b : fileBucketsScratch)
        {
            ++bucketCounts[b];
        }
    }

    std::vector<uint32_t> bigramOffsets(kBigramBuckets + 1, 0u);
    uint64_t totalPostings64 = 0;
    for (uint32_t b = 0; b < kBigramBuckets; ++b)
    {
        bigramOffsets[b] = static_cast<uint32_t>(totalPostings64);
        totalPostings64 += bucketCounts[b];
    }
    if (totalPostings64 > 0xFFFFFFFFull) return false;
    bigramOffsets[kBigramBuckets] = static_cast<uint32_t>(totalPostings64);

    std::vector<uint32_t> bigramPostings(static_cast<size_t>(totalPostings64));
    std::vector<uint32_t> writeHeads(bigramOffsets.begin(), bigramOffsets.begin() + kBigramBuckets);

    // Pass 2: populate sorted fileIdx postings into CSR buckets.
    for (uint32_t fIdx = 0; fIdx < fileCount; ++fIdx)
    {
        const FileMetaV4& fm = fileMetas[fIdx];
        const std::string_view nm(stringArena.data() + fm.nameOffset, fm.nameLen);
        CollectFileBigramBuckets(nm, (fm.flags & kMetaFlagChinesePinyin) != 0, fileBucketsScratch);
        for (uint16_t b : fileBucketsScratch)
        {
            bigramPostings[writeHeads[b]++] = fIdx;
        }
    }

    HeaderV4 hdr{};
    std::memcpy(hdr.magic, kMagicV5, sizeof(kMagicV5));
    hdr.signatureHash = signatureHash;
    hdr.savedAtFileTime = NowFileTime();
    hdr.dirCount = dirCount;
    hdr.fileCount = fileCount;
    hdr.dirsOffset = AlignUp64(sizeof(HeaderV4));
    hdr.filesOffset = AlignUp64(hdr.dirsOffset + static_cast<uint64_t>(dirCount) * sizeof(DirRecordV4));
    hdr.mtimesOffset = AlignUp64(hdr.filesOffset + static_cast<uint64_t>(fileCount) * sizeof(FileMetaV4));
    hdr.stringsOffset = AlignUp64(hdr.mtimesOffset + static_cast<uint64_t>(fileCount) * sizeof(uint64_t));
    hdr.bigramOffsetsOffset = AlignUp64(hdr.stringsOffset + stringArena.size());
    hdr.bigramPostingsOffset = AlignUp64(
        hdr.bigramOffsetsOffset + static_cast<uint64_t>(kBigramBuckets + 1) * sizeof(uint32_t));
    hdr.bigramPostingCount = totalPostings64;
    hdr.totalBytes = hdr.bigramPostingsOffset + totalPostings64 * sizeof(uint32_t);

    const std::wstring tempPath = cachePath + L".v4.tmp";
    HANDLE out = CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;

    uint64_t cursor = 0;
    auto writeChunk = [&](const void* data, uint64_t len) -> bool
    {
        const auto* ptr = static_cast<const uint8_t*>(data);
        uint64_t rem = len;
        while (rem > 0)
        {
            const DWORD step = static_cast<DWORD>((std::min)(rem, uint64_t{16 * 1024 * 1024}));
            DWORD written = 0;
            if (!WriteFile(out, ptr, step, &written, nullptr) || written != step)
            {
                return false;
            }
            ptr += step;
            rem -= step;
        }
        cursor += len;
        return true;
    };
    auto padTo = [&](uint64_t targetOffset) -> bool
    {
        if (targetOffset < cursor) return false;
        if (targetOffset == cursor) return true;
        static constexpr uint8_t kZeros[64]{};
        while (cursor < targetOffset)
        {
            const uint64_t diff = targetOffset - cursor;
            if (!writeChunk(kZeros, (std::min)(diff, uint64_t{sizeof(kZeros)})))
            {
                return false;
            }
        }
        return true;
    };

    const bool ok = writeChunk(&hdr, sizeof(hdr))
        && padTo(hdr.dirsOffset)
        && writeChunk(dirRecords.data(), static_cast<uint64_t>(dirCount) * sizeof(DirRecordV4))
        && padTo(hdr.filesOffset)
        && writeChunk(fileMetas.data(), static_cast<uint64_t>(fileCount) * sizeof(FileMetaV4))
        && padTo(hdr.mtimesOffset)
        && writeChunk(fileMtimes.data(), static_cast<uint64_t>(fileCount) * sizeof(uint64_t))
        && padTo(hdr.stringsOffset)
        && writeChunk(stringArena.data(), stringArena.size())
        && padTo(hdr.bigramOffsetsOffset)
        && writeChunk(bigramOffsets.data(), static_cast<uint64_t>(kBigramBuckets + 1) * sizeof(uint32_t))
        && padTo(hdr.bigramPostingsOffset)
        && writeChunk(bigramPostings.data(), totalPostings64 * sizeof(uint32_t))
        && (cursor == hdr.totalBytes)
        && (FlushFileBuffers(out) != FALSE);

    CloseHandle(out);
    if (!ok)
    {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

bool TryUpgradeExistingV4FileToV5(const std::wstring& cachePath,
                                  uint64_t expectedSigHash,
                                  const std::atomic<bool>* stopFlag = nullptr)
{
    if (cachePath.empty()) return false;
    HANDLE f = CreateFileW(
        cachePath.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;

    struct OldHeaderV4
    {
        char magic[16];
        uint64_t signatureHash;
        uint64_t savedAtFileTime;
        uint32_t dirCount;
        uint32_t fileCount;
        uint64_t dirsOffset;
        uint64_t filesOffset;
        uint64_t mtimesOffset;
        uint64_t stringsOffset;
        uint64_t totalBytes;
        uint64_t pad[3];
    };

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(OldHeaderV4)))
    {
        CloseHandle(f);
        return false;
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m)
    {
        CloseHandle(f);
        return false;
    }
    const auto* ptr = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    if (!ptr)
    {
        CloseHandle(m);
        CloseHandle(f);
        return false;
    }

    const auto* oldHdr = reinterpret_cast<const OldHeaderV4*>(ptr);
    const uint64_t total = static_cast<uint64_t>(sz.QuadPart);
    Index converted;
    bool parsedOk = false;

    if (std::memcmp(oldHdr->magic, kMagicV4Legacy, sizeof(kMagicV4Legacy)) == 0
        && oldHdr->totalBytes == total
        && oldHdr->signatureHash == expectedSigHash
        && oldHdr->stringsOffset <= total)
    {
        const auto* dirs = reinterpret_cast<const DirRecordV4*>(ptr + oldHdr->dirsOffset);
        const auto* files = reinterpret_cast<const FileMetaV4*>(ptr + oldHdr->filesOffset);
        const auto* mtimes = reinterpret_cast<const uint64_t*>(ptr + oldHdr->mtimesOffset);
        const auto* strings = reinterpret_cast<const char*>(ptr + oldHdr->stringsOffset);
        const uint64_t strSize = total - oldHdr->stringsOffset;

        for (uint32_t d = 0; d < oldHdr->dirCount; ++d)
        {
            if (stopFlag && stopFlag->load(std::memory_order_relaxed)) break;
            const DirRecordV4& dr = dirs[d];
            if (static_cast<uint64_t>(dr.pathOffset) + dr.pathLen > strSize) break;
            const std::wstring wideDir = Utf8ToWide(std::string_view(strings + dr.pathOffset, dr.pathLen));
            Listing list;
            list.dirWriteTime = dr.dirWriteTime;
            list.visited = true;
            list.entries.reserve(dr.fileCount);
            for (uint32_t k = 0; k < dr.fileCount; ++k)
            {
                const uint32_t fi = dr.firstFileIndex + k;
                if (fi >= oldHdr->fileCount) break;
                const FileMetaV4& fm = files[fi];
                if (static_cast<uint64_t>(fm.nameOffset) + fm.nameLen > strSize) break;
                Listing::Entry e{};
                e.letterMask = fm.letterMask;
                e.nameOffset = static_cast<uint32_t>(list.arena.size());
                e.nameLen = fm.nameLen;
                e.flags = fm.flags;
                e.firstChar = fm.firstChar;
                e.modified = mtimes[fi];
                list.arena.append(strings + fm.nameOffset, fm.nameLen);
                list.arena.push_back('\0');
                list.entries.push_back(e);
            }
            if (!list.entries.empty())
            {
                converted.emplace(wideDir, std::move(list));
            }
            if (d + 1 == oldHdr->dirCount) parsedOk = true;
        }
    }

    UnmapViewOfFile(ptr);
    CloseHandle(m);
    CloseHandle(f);

    if (!parsedOk) return false;
    if (!WriteIndexV4Atomically(cachePath, expectedSigHash, nullptr, {}, converted, stopFlag))
    {
        return false;
    }
    const std::wstring tempPath = cachePath + L".v4.tmp";
    if (!MoveFileExW(tempPath.c_str(), cachePath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

bool TryTranscodeLegacyV3File(const std::wstring& cachePath,
                              const std::string& expectedV3Signature,
                              uint64_t signatureHashV4,
                              const std::atomic<bool>* stopFlag = nullptr)
{
    if (cachePath.empty()) return false;
    std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(cachePath.c_str(), L"rb"), fclose);
    if (!file) return false;

    auto readStr = [&](std::string& value, uint32_t limit)
    {
        uint32_t size = 0;
        if (fread(&size, sizeof(size), 1, file.get()) != 1 || size > limit) return false;
        value.resize(size);
        return size == 0 || fread(value.data(), 1, size, file.get()) == size;
    };
    auto readTimes = [&](std::vector<uint64_t>& value, uint32_t limit)
    {
        uint32_t count = 0;
        if (fread(&count, sizeof(count), 1, file.get()) != 1 || count > limit) return false;
        value.resize(count);
        return count == 0 || fread(value.data(), sizeof(uint64_t), count, file.get()) == count;
    };

    std::string sig;
    if (!readStr(sig, 1024 * 1024) || sig != expectedV3Signature)
    {
        return false;
    }

    Index converted;
    std::string pathUtf8;
    std::string rawNames;
    std::vector<uint64_t> modified;

    while (readStr(pathUtf8, 131072))
    {
        if (stopFlag && stopFlag->load(std::memory_order_relaxed)) return false;
        if (pathUtf8.empty())
        {
            file.reset();
            if (!WriteIndexV4Atomically(cachePath, signatureHashV4, nullptr, {}, converted, stopFlag))
            {
                return false;
            }
            const std::wstring tempPath = cachePath + L".v4.tmp";
            if (!MoveFileExW(tempPath.c_str(), cachePath.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                DeleteFileW(tempPath.c_str());
                return false;
            }
            return true;
        }

        if (pathUtf8.size() < 3 || pathUtf8[0] < 'A' || pathUtf8[0] > 'Z'
            || pathUtf8[1] != ':' || pathUtf8[2] != '\\' || pathUtf8.back() != '\\'
            || pathUtf8.find('\0') != std::string::npos)
        {
            return false;
        }
        if (!readStr(rawNames, 64 * 1024 * 1024) || rawNames.empty() || rawNames.back() != '\0')
        {
            return false;
        }
        if (!readTimes(modified, 4 * 1024 * 1024))
        {
            return false;
        }

        const std::wstring wideDir = Utf8ToWide(pathUtf8);
        Listing list;
        list.dirWriteTime = QueryDirectoryWriteTime(wideDir);
        list.arena.reserve(rawNames.size());
        list.entries.reserve(modified.size());

        size_t entryIdx = 0;
        for (size_t pos = 0; pos < rawNames.size();)
        {
            const size_t nul = rawNames.find('\0', pos);
            if (nul == std::string::npos) break;
            if (nul > pos + 1)
            {
                const bool isFolder = (rawNames[pos] == 1);
                const std::string_view nm(rawNames.data() + pos + 1, nul - pos - 1);
                const uint64_t mtime = entryIdx < modified.size() ? modified[entryIdx] : 0;
                AppendListingEntry(list, nm, isFolder, mtime);
            }
            ++entryIdx;
            pos = nul + 1;
        }
        list.visited = true;
        if (!list.entries.empty())
        {
            converted.emplace(wideDir, std::move(list));
        }
    }
    return false;
}

std::vector<FileSearch::Hit> ExecuteSearch(const MappedIndexV4& mapped,
                                           const std::vector<uint8_t>& mappedDirOverridden,
                                           const std::vector<float>& mappedDirBaseAffinity,
                                           const std::vector<uint8_t>& mappedDirHasItems,
                                           const Index& overlay,
                                           const AffinityData& affinity,
                                           std::wstring query,
                                           const std::atomic<uint64_t>* generation,
                                           uint64_t id,
                                           const FileTypes& types)
{
    std::replace(query.begin(), query.end(), L'/', L'\\');
    while (query.size() > 1 && query.back() == L'\\') query.pop_back();
    const size_t slash = query.find_last_of(L'\\');
    const std::wstring scopeWide = (slash == std::wstring::npos)
        ? std::wstring{} : query.substr(0, slash + 1);
    std::string scopeLowerUtf8 = WideToUtf8(scopeWide);
    for (char& c : scopeLowerUtf8)
    {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }

    std::string pattern = WideToUtf8(
        (slash == std::wstring::npos) ? query : query.substr(slash + 1));
    for (char& c : pattern)
    {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }

    const bool extension = pattern.starts_with("*.") && pattern.size() > 2;
    if (extension) pattern.erase(0, 1);

    std::vector<std::string_view> words;
    words.reserve(4);
    for (size_t i = 0; i < pattern.size();)
    {
        if (pattern[i] == ' ') { ++i; continue; }
        size_t end = pattern.find(' ', i);
        if (end == std::string::npos) end = pattern.size();
        words.emplace_back(pattern.data() + i, end - i);
        i = end;
    }
    if (words.empty()) return {};

    const std::string_view needle = *std::max_element(
        words.begin(), words.end(),
        [](auto a, auto b) { return a.size() < b.size(); });

    const bool tryPinyin = !extension && words.size() == 1
        && needle.size() >= 2 && pinyin::IsAsciiQueryUtf8(needle);

    uint32_t queryMask = 0;
    for (std::string_view w : words)
    {
        queryMask |= pinyin::ComputeUtf8QueryBloom(w);
    }

    uint8_t enabledKindsMask = 0x7Fu;
    const bool filterTypes = (types != kAllTypes);
    if (filterTypes)
    {
        enabledKindsMask = 0;
        for (size_t k = 0; k < kFileKinds; ++k)
        {
            if (types[k]) enabledKindsMask |= static_cast<uint8_t>(1u << k);
        }
        if (enabledKindsMask == 0) return {};
    }
    if (extension)
    {
        enabledKindsMask &= static_cast<uint8_t>(~(1u << static_cast<uint8_t>(FileKind::Folder)));
        if (enabledKindsMask == 0) return {};
    }

    const uint64_t nowFt = NowFileTime();
    std::vector<Candidate> best;
    best.reserve(kLimit + 1);
    double minWorstScore = -1e9;

    static constexpr double kRankPoints[] = {45.0, 35.0, 22.0, 14.0, 6.0};
    static constexpr int kPyToRank[] = {0, 2, 2, 3, 4};

    auto matchNameAndComputeRank = [&](uint8_t flags,
                                       std::string_view rawName,
                                       int& outRank) -> bool
    {
        const uint8_t kindVal = (flags >> kMetaKindShift) & kMetaKindMask;
        if ((enabledKindsMask & (1u << kindVal)) == 0) return false;

        const bool folder = (flags & kMetaFlagFolder) != 0;
        char foldedBuf[1024];
        std::string_view folded = rawName;
        if ((flags & kMetaFlagUpperAscii) != 0)
        {
            const size_t n = (std::min)(rawName.size(), sizeof(foldedBuf));
            for (size_t i = 0; i < n; ++i)
            {
                char c = rawName[i];
                foldedBuf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
            }
            folded = std::string_view(foldedBuf, n);
        }

        int rank = -1;
        if (extension)
        {
            if (folder || !folded.ends_with(pattern)) return false;
        }
        else if (!tryPinyin)
        {
            if (folded.find(needle) == std::string_view::npos) return false;
            if (words.size() > 1)
            {
                for (std::string_view w : words)
                {
                    if (w.data() != needle.data() && folded.find(w) == std::string_view::npos)
                    {
                        return false;
                    }
                }
            }
        }
        else
        {
            if (folded.find(needle) == std::string_view::npos)
            {
                if ((flags & kMetaFlagChinesePinyin) == 0) return false;
                const int pyRank = pinyin::MatchRankUtf8PreNormalized(rawName, needle);
                if (pyRank < 0) return false;
                rank = kPyToRank[pyRank];
            }
        }

        if (rank < 0)
        {
            const bool prefix = folded.starts_with(pattern);
            rank = (folded == pattern) ? 0
                : (prefix && folded.size() > pattern.size() && folded[pattern.size()] == '.') ? 1
                : prefix ? 2
                : folded.starts_with(words.front()) ? 3 : 4;
        }
        outRank = rank;
        return true;
    };

    auto scoreMatchedCandidate = [&](int rank,
                                     uint8_t flags,
                                     std::string_view rawName,
                                     uint64_t mtime,
                                     size_t parentWideLen,
                                     double dirAffinity,
                                     bool dirHasItemAffinity,
                                     std::string_view parentUtf8,
                                     const std::wstring* parentWidePtr)
    {
        const bool folder = (flags & kMetaFlagFolder) != 0;
        const size_t conciseLen = rawName.size() + parentWideLen / 3;
        const double baseUpperBound = kRankPoints[rank]
            + (folder ? 5.0 : 0.0)
            + 18.0
            + dirAffinity
            - 0.04 * static_cast<double>((std::min)(conciseLen, size_t{200}));

        if (!dirHasItemAffinity && best.size() == kLimit && baseUpperBound < minWorstScore)
        {
            return;
        }

        double score = kRankPoints[rank]
            + (folder ? 5.0 : 0.0)
            + RecencyPoints(nowFt, mtime, 18.0)
            + dirAffinity
            - 0.04 * static_cast<double>((std::min)(conciseLen, size_t{200}));
        if (dirHasItemAffinity)
        {
            score += affinity.LookupItemBonus(parentUtf8, rawName, nowFt);
        }

        Candidate cand{
            score,
            mtime,
            rank * 2 + !folder,
            conciseLen,
            parentUtf8,
            parentWidePtr,
            rawName,
            folder
        };
        if (best.size() == kLimit && !(cand < best.back())) return;
        best.insert(std::upper_bound(best.begin(), best.end(), cand), cand);
        if (best.size() > kLimit) best.pop_back();
        if (best.size() == kLimit) minWorstScore = best.back().score;
    };

    // 1. Scan zero-copy memory-mapped v4 SoA index (hot 16B FileMetaV4 linear sweep).
    if (mapped.Valid() && mapped.header->fileCount > 0)
    {
        const uint32_t dirCount = mapped.header->dirCount;
        const uint32_t fileCount = mapped.header->fileCount;
        const FileMetaV4* files = mapped.files;
        const uint64_t* mtimes = mapped.mtimes;
        const DirRecordV4* dirs = mapped.dirs;
        const bool hasOverridden = !mappedDirOverridden.empty();
        const bool hasPrecompAff = (mappedDirBaseAffinity.size() == dirCount);

        if (!scopeLowerUtf8.empty())
        {
            // Scoped directory search: jump directly to matching directories' file slices!
            for (uint32_t d = 0; d < dirCount; ++d)
            {
                if ((d & 511u) == 0 && generation
                    && generation->load(std::memory_order_relaxed) != id)
                {
                    return {};
                }
                if (hasOverridden && d < mappedDirOverridden.size() && mappedDirOverridden[d] != 0)
                {
                    continue;
                }
                const std::string_view dirUtf8 = mapped.DirPath(d);
                if (!EndsWithAsciiIgnoreCase(dirUtf8, scopeLowerUtf8))
                {
                    continue;
                }
                bool hasItemAff = false;
                const double dirAff = hasPrecompAff
                    ? (hasItemAff = (mappedDirHasItems[d] != 0), static_cast<double>(mappedDirBaseAffinity[d]))
                    : affinity.ComputeDirBaseScore(dirUtf8, nowFt, hasItemAff);

                const uint32_t start = dirs[d].firstFileIndex;
                const uint32_t end = start + dirs[d].fileCount;
                for (uint32_t idx = start; idx < end && idx < fileCount; ++idx)
                {
                    const FileMetaV4& fm = files[idx];
                    if ((fm.letterMask & queryMask) != queryMask) continue;
                    const std::string_view rawName = mapped.FileName(fm);
                    int rank = -1;
                    if (!matchNameAndComputeRank(fm.flags, rawName, rank)) continue;
                    scoreMatchedCandidate(rank, fm.flags, rawName, mtimes[idx],
                                          dirs[d].widePathLen, dirAff, hasItemAff,
                                          dirUtf8, nullptr);
                }
            }
        }
        else
        {
            auto evalFileIndex = [&](uint32_t idx)
            {
                const FileMetaV4& fm = files[idx];
                if ((fm.letterMask & queryMask) != queryMask) return;

                const std::string_view rawName = mapped.FileName(fm);
                int rank = -1;
                if (!matchNameAndComputeRank(fm.flags, rawName, rank)) return;

                const uint32_t d = fm.dirIndex;
                if (d >= dirCount) return;
                if (hasOverridden && d < mappedDirOverridden.size() && mappedDirOverridden[d] != 0)
                {
                    return;
                }

                const std::string_view dirUtf8 = mapped.DirPath(d);
                bool hasItemAff = false;
                const double dirAff = hasPrecompAff
                    ? (hasItemAff = (mappedDirHasItems[d] != 0), static_cast<double>(mappedDirBaseAffinity[d]))
                    : affinity.ComputeDirBaseScore(dirUtf8, nowFt, hasItemAff);

                scoreMatchedCandidate(rank, fm.flags, rawName, mtimes[idx],
                                      dirs[d].widePathLen, dirAff, hasItemAff,
                                      dirUtf8, nullptr);
            };

            // Collect all required 12-bit bigram buckets across query words (or extension pattern).
            std::vector<uint16_t> queryBuckets;
            if (mapped.bigramOffsets && mapped.bigramPostings)
            {
                queryBuckets.reserve(16);
                if (extension)
                {
                    for (size_t k = 0; k + 1 < pattern.size(); ++k)
                    {
                        queryBuckets.push_back(BigramBucket12(
                            static_cast<uint8_t>(pattern[k]), static_cast<uint8_t>(pattern[k + 1])));
                    }
                }
                else
                {
                    for (std::string_view w : words)
                    {
                        for (size_t k = 0; k + 1 < w.size(); ++k)
                        {
                            queryBuckets.push_back(BigramBucket12(
                                static_cast<uint8_t>(w[k]), static_cast<uint8_t>(w[k + 1])));
                        }
                    }
                }
            }

            if (!queryBuckets.empty())
            {
                std::sort(queryBuckets.begin(), queryBuckets.end());
                queryBuckets.erase(
                    std::unique(queryBuckets.begin(), queryBuckets.end()),
                    queryBuckets.end());

                // Order buckets from rarest posting list to largest.
                std::sort(queryBuckets.begin(), queryBuckets.end(),
                          [&](uint16_t a, uint16_t b)
                          {
                              return (mapped.bigramOffsets[a + 1] - mapped.bigramOffsets[a])
                                  < (mapped.bigramOffsets[b + 1] - mapped.bigramOffsets[b]);
                          });

                const uint16_t b0 = queryBuckets[0];
                const uint32_t s0 = mapped.bigramOffsets[b0];
                const uint32_t e0 = mapped.bigramOffsets[b0 + 1];
                if (e0 <= s0)
                {
                    // Zero files in the entire volume contain this required bigram!
                }
                else if (queryBuckets.size() == 1 || (e0 - s0) <= 64)
                {
                    for (uint32_t p = s0; p < e0; ++p)
                    {
                        if (((p - s0) & 2047u) == 0 && generation
                            && generation->load(std::memory_order_relaxed) != id)
                        {
                            return {};
                        }
                        const uint32_t idx = mapped.bigramPostings[p];
                        if (idx < fileCount) evalFileIndex(idx);
                    }
                }
                else
                {
                    // Intersect the two rarest sorted posting lists (and optional 3rd filter)
                    // using galloping lower_bound so only ~5..150 files are ever inspected!
                    const uint16_t b1 = queryBuckets[1];
                    const uint32_t* p0 = mapped.bigramPostings + s0;
                    const uint32_t* p0End = mapped.bigramPostings + e0;
                    const uint32_t* p1 = mapped.bigramPostings + mapped.bigramOffsets[b1];
                    const uint32_t* p1End = mapped.bigramPostings + mapped.bigramOffsets[b1 + 1];

                    const bool hasB2 = queryBuckets.size() >= 3;
                    const uint32_t* p2 = hasB2
                        ? (mapped.bigramPostings + mapped.bigramOffsets[queryBuckets[2]]) : nullptr;
                    const uint32_t* p2End = hasB2
                        ? (mapped.bigramPostings + mapped.bigramOffsets[queryBuckets[2] + 1]) : nullptr;

                    uint32_t step = 0;
                    while (p0 < p0End && p1 < p1End)
                    {
                        if ((++step & 2047u) == 0 && generation
                            && generation->load(std::memory_order_relaxed) != id)
                        {
                            return {};
                        }
                        const uint32_t target = *p0;
                        if (*p1 < target)
                        {
                            p1 = std::lower_bound(p1 + 1, p1End, target);
                            if (p1 == p1End) break;
                        }
                        if (*p1 == target)
                        {
                            bool ok2 = true;
                            if (hasB2)
                            {
                                p2 = std::lower_bound(p2, p2End, target);
                                ok2 = (p2 < p2End && *p2 == target);
                            }
                            if (ok2 && target < fileCount)
                            {
                                evalFileIndex(target);
                            }
                            ++p0;
                            ++p1;
                        }
                        else
                        {
                            p0 = std::lower_bound(p0 + 1, p0End, *p1);
                        }
                    }
                }
            }
            else
            {
                // Single-character fallback: flat sequential sweep over 16B FileMetaV4[].
                for (uint32_t idx = 0; idx < fileCount; ++idx)
                {
                    if ((idx & 16383u) == 0 && generation
                        && generation->load(std::memory_order_relaxed) != id)
                    {
                        return {};
                    }
                    evalFileIndex(idx);
                }
            }
        }
    }

    // 2. Scan live in-memory delta overlay (typically 0..20 directories).
    for (const auto& [parentWide, list] : overlay)
    {
        if (generation && generation->load(std::memory_order_relaxed) != id) return {};
        if (list.deleted || list.entries.empty()) continue;
        if (!scopeWide.empty()
            && (parentWide.size() < scopeWide.size()
                || _wcsnicmp(parentWide.c_str() + parentWide.size() - scopeWide.size(),
                             scopeWide.c_str(), scopeWide.size()) != 0))
        {
            continue;
        }

        const std::string parentUtf8 = WideToUtf8(parentWide);
        bool hasItemAff = false;
        const double dirAff = affinity.ComputeDirBaseScore(parentUtf8, nowFt, hasItemAff);

        for (const Listing::Entry& e : list.entries)
        {
            if ((e.letterMask & queryMask) != queryMask) continue;
            const std::string_view nm(list.arena.data() + e.nameOffset, e.nameLen);
            int rank = -1;
            if (!matchNameAndComputeRank(e.flags, nm, rank)) continue;
            scoreMatchedCandidate(rank, e.flags, nm, e.modified, parentWide.size(),
                                  dirAff, hasItemAff, parentUtf8, &parentWide);
        }
    }

    // Convert ONLY the final <= 30 top results to UTF-16 full paths.
    std::vector<FileSearch::Hit> results;
    results.reserve(best.size());
    for (const Candidate& c : best)
    {
        if (c.parentWide)
        {
            results.push_back({*c.parentWide + Utf8ToWide(c.nameUtf8), c.directory});
        }
        else
        {
            std::string combined;
            combined.reserve(c.parentUtf8.size() + c.nameUtf8.size());
            combined.append(c.parentUtf8);
            combined.append(c.nameUtf8);
            results.push_back({Utf8ToWide(combined), c.directory});
        }
    }
    return results;
}

} // namespace

struct FileSearch::State
{
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> stopFlag{false};
    std::thread scanner, searcher;

    std::shared_mutex indexMutex;
    MappedIndexV4 mapped;
    std::vector<uint8_t> mappedDirOverridden;
    std::unordered_map<uint64_t, uint32_t> mappedDirLookup;
    uint64_t indexRevision = 1;
    Index overlay;

    std::mutex affinityMutex;
    std::unordered_map<std::wstring, AffinityEntry> ownHistory;
    std::vector<std::pair<std::wstring, uint64_t>> recentSnapshot;
    AffinityData affinity;
    uint64_t affinityRevision = 1;
    std::wstring affinityFile;
    std::vector<std::string> userRootsUtf8;
    ULONGLONG lastRecentRefresh = 0;
    bool affinityDirty = true;
    bool ownHistoryDirty = false;

    // Per-directory precomputed affinity cache owned by searcher thread.
    std::vector<float> cachedDirBaseAffinity;
    std::vector<uint8_t> cachedDirHasItems;
    uint64_t cachedAffIndexRev = 0;
    uint64_t cachedAffDataRev = 0;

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

    bool Stopped() const noexcept
    {
        return stopFlag.load(std::memory_order_relaxed);
    }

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
            const char* tab1 = strchr(line, '\t');
            if (!tab1) continue;
            const char* tab2 = strchr(tab1 + 1, '\t');
            if (!tab2) continue;
            const uint64_t ts = _strtoui64(line, nullptr, 10);
            const uint32_t count = static_cast<uint32_t>(strtoul(tab1 + 1, nullptr, 10));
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

        std::string content;
        content.reserve(rows.size() * 64);
        for (const auto& r : rows)
        {
            content.append(std::to_string(r.ts));
            content.push_back('\t');
            content.append(std::to_string(r.count));
            content.push_back('\t');
            content.append(WideToUtf8(r.path));
            content.push_back('\n');
        }
        WriteFileAtomically(affinityFile, content);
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
            rebuilt.userRootsUtf8 = userRootsUtf8;
            for (const auto& [path, ts] : recentSnapshot)
                rebuilt.Register(path, ts, 0);
            for (const auto& [path, entry] : ownHistory)
                rebuilt.Register(path, entry.lastUsed, entry.count);
            affinity = std::move(rebuilt);
            ++affinityRevision;
            affinityDirty = false;
        }
    }

    void EnsureDirAffinityPrecomputedLocked(const AffinityData& localAff, uint64_t affRev)
    {
        if (!mapped.Valid())
        {
            cachedDirBaseAffinity.clear();
            cachedDirHasItems.clear();
            return;
        }
        if (cachedAffIndexRev == indexRevision && cachedAffDataRev == affRev
            && cachedDirBaseAffinity.size() == mapped.header->dirCount)
        {
            return;
        }

        const uint32_t dirCount = mapped.header->dirCount;
        cachedDirBaseAffinity.resize(dirCount);
        cachedDirHasItems.resize(dirCount);
        const uint64_t nowFt = NowFileTime();

        for (uint32_t d = 0; d < dirCount; ++d)
        {
            bool hasItems = false;
            const double pts = localAff.ComputeDirBaseScore(mapped.DirPath(d), nowFt, hasItems);
            cachedDirBaseAffinity[d] = static_cast<float>(pts);
            cachedDirHasItems[d] = hasItems ? 1u : 0u;
        }
        cachedAffIndexRev = indexRevision;
        cachedAffDataRev = affRev;
    }

    void RunSearch()
    {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        {
            const auto local = KnownFolder(FOLDERID_LocalAppData);
            std::vector<std::string> rootsUtf8;
            for (const auto& fid : {FOLDERID_Desktop, FOLDERID_Documents, FOLDERID_Downloads})
            {
                auto folder = KnownFolder(fid);
                if (!folder.empty())
                {
                    folder = NormalizeAffinityPath(folder);
                    if (folder.back() != L'\\') folder += L'\\';
                    rootsUtf8.push_back(WideToUtf8(folder));
                }
            }
            std::lock_guard guard(affinityMutex);
            if (!local.empty() && EnsureDirectoryExists(local + L"\\LightDock"))
                affinityFile = local + L"\\LightDock\\search-affinity.tsv";
            userRootsUtf8 = std::move(rootsUtf8);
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
            uint64_t localAffRev = 0;
            {
                std::lock_guard guard(affinityMutex);
                localAffinity = affinity;
                localAffRev = affinityRevision;
            }

            std::vector<Hit> found;
            const bool incomplete = building.load(std::memory_order_relaxed);
            {
                std::shared_lock read(indexMutex);
                EnsureDirAffinityPrecomputedLocked(localAffinity, localAffRev);
                found = ExecuteSearch(mapped, mappedDirOverridden,
                                      cachedDirBaseAffinity, cachedDirHasItems,
                                      overlay, localAffinity, text, &generation, id, types);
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

    std::wstring cache;
    std::string legacyV3Signature = "LightDock-files-v3";
    uint64_t signatureHashV4 = 0;

    std::deque<std::wstring> todo;
    Paths changed;
    std::vector<std::unique_ptr<Watch>> watches;
    std::vector<HANDLE> events{stop};
    std::vector<std::wstring> roots;
    wchar_t systemDrive = 0;

    void RebuildMappedDirLookupLocked()
    {
        mappedDirLookup.clear();
        mappedDirOverridden.clear();
        if (!mapped.Valid()) return;
        const uint32_t dirCount = mapped.header->dirCount;
        mappedDirOverridden.assign(dirCount, 0u);
        mappedDirLookup.reserve(dirCount);
        for (uint32_t d = 0; d < dirCount; ++d)
        {
            mappedDirLookup[HashNormalizedUtf8Path(mapped.DirPath(d))] = d;
        }
        ++indexRevision;
    }

    bool HasIndexedDirectoryLocked(const std::wstring& dirWithSlash) const
    {
        auto it = overlay.find(dirWithSlash);
        if (it != overlay.end())
        {
            return !it->second.deleted;
        }
        if (!mapped.Valid()) return false;
        const uint64_t h = HashNormalizedUtf8Path(WideToUtf8(dirWithSlash));
        auto mit = mappedDirLookup.find(h);
        if (mit == mappedDirLookup.end()) return false;
        const uint32_t idx = mit->second;
        return idx >= mappedDirOverridden.size() || mappedDirOverridden[idx] == 0;
    }

    void Discover(bool openWatchers = true)
    {
        const auto windows = KnownFolder(FOLDERID_Windows);
        if (!windows.empty()) systemDrive = static_cast<wchar_t>(towupper(windows.front()));
        const auto local = KnownFolder(FOLDERID_LocalAppData);
        if (!local.empty() && EnsureDirectoryExists(local + L"\\LightDock"))
            cache = local + L"\\LightDock\\filenames.idx";

        std::string v4Sig = "LightDock-files-v4";
        for (const auto& path : excluded)
        {
            const std::string u = WideToUtf8(path);
            legacyV3Signature += "|" + u;
            v4Sig += "|" + u;
        }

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
            const std::string tail = "|" + WideToUtf8(root) + std::to_string(serial);
            legacyV3Signature += tail;
            v4Sig += tail;
            if (openWatchers)
            {
                auto watch = std::make_unique<Watch>();
                if (watch->Open(root))
                {
                    events.push_back(watch->io.hEvent);
                    watches.push_back(std::move(watch));
                }
            }
        }
        signatureHashV4 = Fnv1a64(v4Sig);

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

    bool LoadOrUpgradeCache()
    {
        if (cache.empty()) return false;

        MappedIndexV4 candidate;
        if (candidate.Open(cache, signatureHashV4))
        {
            std::unique_lock write(indexMutex);
            mapped = std::move(candidate);
            overlay.clear();
            RebuildMappedDirLookupLocked();
            return true;
        }

        // Seamless one-time v4 -> v5 or v3 -> v5 upgrade without re-crawling 340k files on disk.
        if ((TryUpgradeExistingV4FileToV5(cache, signatureHashV4, &stopFlag)
             || TryTranscodeLegacyV3File(cache, legacyV3Signature, signatureHashV4, &stopFlag))
            && candidate.Open(cache, signatureHashV4))
        {
            std::unique_lock write(indexMutex);
            mapped = std::move(candidate);
            overlay.clear();
            RebuildMappedDirLookupLocked();
            return true;
        }

        return false;
    }

    bool CompactToMappedV4()
    {
        if (cache.empty() || Stopped()) return false;

        if (!WriteIndexV4Atomically(cache, signatureHashV4, &mapped,
                                    mappedDirOverridden, overlay, &stopFlag))
        {
            return false;
        }

        const std::wstring tempPath = cache + L".v4.tmp";
        std::unique_lock write(indexMutex);
        mapped.Close();
        if (!MoveFileExW(tempPath.c_str(), cache.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            DeleteFileW(tempPath.c_str());
            mapped.Open(cache, signatureHashV4);
            RebuildMappedDirLookupLocked();
            return false;
        }

        if (!mapped.Open(cache, signatureHashV4))
        {
            RebuildMappedDirLookupLocked();
            return false;
        }
        overlay.clear();
        RebuildMappedDirLookupLocked();
        return true;
    }

    void MarkDirectoryDeletedInTree(const std::wstring& prefixWithSlash)
    {
        std::unique_lock write(indexMutex);
        auto it = overlay.lower_bound(prefixWithSlash);
        while (it != overlay.end()
               && _wcsnicmp(it->first.c_str(), prefixWithSlash.c_str(), prefixWithSlash.size()) == 0)
        {
            it = overlay.erase(it);
        }

        if (mapped.Valid())
        {
            const std::string prefixLower = NormalizeAffinityUtf8(WideToUtf8(prefixWithSlash)) + "\\";
            const uint32_t dirCount = mapped.header->dirCount;
            for (uint32_t d = 0; d < dirCount; ++d)
            {
                const std::string_view dp = mapped.DirPath(d);
                if (dp.size() < prefixLower.size()) continue;
                bool match = true;
                for (size_t i = 0; i < prefixLower.size(); ++i)
                {
                    unsigned char c = static_cast<unsigned char>(dp[i]);
                    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
                    if (c != static_cast<unsigned char>(prefixLower[i]))
                    {
                        match = false;
                        break;
                    }
                }
                if (match && d < mappedDirOverridden.size())
                {
                    mappedDirOverridden[d] = 1u;
                }
            }
        }
    }

    void ScanDirectory(const std::wstring& path, bool incrementalUpdate)
    {
        {
            std::shared_lock read(indexMutex);
            if (incrementalUpdate && !HasIndexedDirectoryLocked(path)) return;
            if (!incrementalUpdate)
            {
                auto it = overlay.find(path);
                if (it != overlay.end() && it->second.visited) return;
            }
        }

        const std::wstring pattern = L"\\\\?\\" + path;
        WIN32_FILE_ATTRIBUTE_DATA dirAttr{};
        if (!GetFileAttributesExW(pattern.c_str(), GetFileExInfoStandard, &dirAttr)
            || (dirAttr.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            MarkDirectoryDeletedInTree(path);
            return;
        }

        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileExW((pattern + L"*").c_str(), FindExInfoBasic,
            &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (find == INVALID_HANDLE_VALUE)
        {
            MarkDirectoryDeletedInTree(path);
            return;
        }

        Listing list;
        list.dirWriteTime = FileTimeValue(dirAttr.ftLastWriteTime);
        list.visited = true;

        do
        {
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN
                | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))
            {
                continue;
            }
            const bool folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (folder)
            {
                if (SkipFolder(data.cFileName, path.size() == 3, path.front() == systemDrive))
                    continue;
                std::wstring child = path + data.cFileName + L"\\";
                if (excluded.contains(child)) continue;
                bool alreadyIndexed = false;
                if (incrementalUpdate)
                {
                    std::shared_lock read(indexMutex);
                    alreadyIndexed = HasIndexedDirectoryLocked(child);
                }
                if (!incrementalUpdate || !alreadyIndexed)
                {
                    todo.push_back(std::move(child));
                }
            }
            const std::string utf8Name = WideToUtf8(data.cFileName);
            AppendListingEntry(list, utf8Name, folder, FileTimeValue(data.ftLastWriteTime));
        } while (FindNextFileW(find, &data));
        FindClose(find);

        std::unique_lock write(indexMutex);
        if (mapped.Valid())
        {
            const uint64_t h = HashNormalizedUtf8Path(WideToUtf8(path));
            auto mit = mappedDirLookup.find(h);
            if (mit != mappedDirLookup.end() && mit->second < mappedDirOverridden.size())
            {
                mappedDirOverridden[mit->second] = 1u;
            }
        }
        overlay[path] = std::move(list);
    }

    void StartFullCrawl()
    {
        building.store(true, std::memory_order_relaxed);
        todo.assign(roots.begin(), roots.end());
        std::unique_lock write(indexMutex);
        mapped.Close();
        mappedDirLookup.clear();
        mappedDirOverridden.clear();
        overlay.clear();
        ++indexRevision;
    }

    // Lightweight background verification of mapped v4 directories via directory mtime:
    // skips FindFirstFileExW and avoids 16 MB disk rewrite when directories haven't changed.
    void VerifyMappedStampsIncrementally(uint32_t& verifyCursor)
    {
        std::vector<std::pair<uint32_t, std::wstring>> batch;
        batch.reserve(64);
        {
            std::shared_lock read(indexMutex);
            if (!mapped.Valid() || verifyCursor >= mapped.header->dirCount)
            {
                verifyCursor = UINT32_MAX;
                return;
            }
            const uint32_t end = (std::min)(mapped.header->dirCount, verifyCursor + 64u);
            for (uint32_t d = verifyCursor; d < end; ++d)
            {
                if (d < mappedDirOverridden.size() && mappedDirOverridden[d] != 0) continue;
                batch.emplace_back(d, Utf8ToWide(mapped.DirPath(d)));
            }
            verifyCursor = end;
            if (verifyCursor >= mapped.header->dirCount) verifyCursor = UINT32_MAX;
        }

        bool anyChanged = false;
        for (const auto& [dirIdx, wideDir] : batch)
        {
            if (Stopped()) return;
            const uint64_t liveWrite = QueryDirectoryWriteTime(wideDir);
            uint64_t recordedWrite = 0;
            {
                std::shared_lock read(indexMutex);
                if (!mapped.Valid() || dirIdx >= mapped.header->dirCount) return;
                recordedWrite = mapped.dirs[dirIdx].dirWriteTime;
            }
            if (liveWrite == 0)
            {
                MarkDirectoryDeletedInTree(wideDir);
                anyChanged = true;
            }
            else if (recordedWrite != 0 && liveWrite != recordedWrite)
            {
                ScanDirectory(wideDir, true);
                anyChanged = true;
            }
        }
        if (anyChanged)
        {
            RefreshQuery();
        }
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
                bool parentKnown = false;
                {
                    std::shared_lock read(indexMutex);
                    parentKnown = HasIndexedDirectoryLocked(parent);
                }
                if (parentKnown)
                {
                    changed.insert(parent);
                    if (entry->Action == FILE_ACTION_REMOVED
                        || entry->Action == FILE_ACTION_RENAMED_OLD_NAME)
                    {
                        MarkDirectoryDeletedInTree(path + L"\\");
                    }
                }
                if (entry->NextEntryOffset == 0) break;
                pos += entry->NextEntryOffset;
            }
        }
        else if (ok || GetLastError() == ERROR_NOTIFY_ENUM_DIR)
        {
            StartFullCrawl();
        }
        if (!watch.Arm()) ResetEvent(watch.io.hEvent);
    }

    void RunScan()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        Discover(true);

        uint32_t verifyCursor = UINT32_MAX;
        if (LoadOrUpgradeCache())
        {
            building.store(false, std::memory_order_relaxed);
            const uint64_t nowFt = NowFileTime();
            const uint64_t savedFt = mapped.Valid() ? mapped.header->savedAtFileTime : 0;
            // Only run the 24k-directory mtime sweep when the persisted index is older
            // than 30 minutes (e.g. across reboots); live changes are tracked by watchers.
            constexpr uint64_t kThirtyMinutesFt = 1800ull * 10000000ull;
            if (savedFt == 0 || nowFt < savedFt || (nowFt - savedFt) > kThirtyMinutesFt)
            {
                verifyCursor = 0;
            }
            RefreshQuery();
        }
        else
        {
            StartFullCrawl();
        }

        auto publish = Clock::now();
        auto flush = publish;
        while (!Stopped())
        {
            const bool verifying = (verifyCursor != UINT32_MAX);
            const DWORD delay = (!todo.empty() || building.load(std::memory_order_relaxed)) ? 0
                : !changed.empty() ? 120
                : verifying ? 15
                : INFINITE;

            const DWORD signaled = WaitForMultipleObjects(
                static_cast<DWORD>(events.size()), events.data(), FALSE, delay);
            if (signaled == WAIT_OBJECT_0 || signaled == WAIT_FAILED) break;
            if (signaled > WAIT_OBJECT_0 && signaled < WAIT_OBJECT_0 + events.size())
            {
                Changes(*watches[signaled - WAIT_OBJECT_0 - 1]);
            }

            bool dirty = !todo.empty();
            if (!changed.empty() && Clock::now() >= flush)
            {
                for (const auto& path : changed)
                {
                    if (Stopped()) return;
                    ScanDirectory(path, true);
                }
                changed.clear();
                flush = Clock::now() + 120ms;
                dirty = true;
            }

            for (int i = 0; i < 32 && !todo.empty() && !Stopped(); ++i)
            {
                auto path = std::move(todo.front());
                todo.pop_front();
                ScanDirectory(path, !building.load(std::memory_order_relaxed));
            }

            if (todo.empty() && building.load(std::memory_order_relaxed) && !Stopped())
            {
                CompactToMappedV4();
                building.store(false, std::memory_order_relaxed);
                verifyCursor = UINT32_MAX;
                RefreshQuery();
            }
            else if (todo.empty() && !building.load(std::memory_order_relaxed) && verifying && !Stopped())
            {
                VerifyMappedStampsIncrementally(verifyCursor);
                // If background verification accumulated > 96 modified folders, compact back to mmap.
                size_t overlayCount = 0;
                {
                    std::shared_lock read(indexMutex);
                    overlayCount = overlay.size();
                }
                if (verifyCursor == UINT32_MAX && overlayCount > 96)
                {
                    CompactToMappedV4();
                }
            }
            else if (dirty && (todo.empty() || Clock::now() >= publish))
            {
                RefreshQuery();
                publish = Clock::now() + 350ms;
                size_t overlayCount = 0;
                {
                    std::shared_lock read(indexMutex);
                    overlayCount = overlay.size();
                }
                if (!building.load(std::memory_order_relaxed) && todo.empty() && overlayCount > 128)
                {
                    CompactToMappedV4();
                }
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
        state_->stopFlag.store(true, std::memory_order_release);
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
        ++state_->affinityRevision;
        state_->ownHistoryDirty = true;
    }
}

FileSearch::BenchmarkStats FileSearch::RunBenchmark(const std::vector<std::wstring>& excluded)
{
    BenchmarkStats stats{};
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double toMs = 1000.0 / static_cast<double>(freq.QuadPart);

    State benchState;
    for (const auto& path : excluded)
    {
        auto dir = SearchDirectory(path);
        if (dir.empty()) continue;
        if (dir.back() != L'\\') dir += L'\\';
        benchState.excluded.insert(std::move(dir));
    }
    benchState.Discover(false);

    // Measure cold/warm mmap open latency (upgrading v4/v3 -> v5 once beforehand if needed).
    if (!benchState.mapped.Open(benchState.cache, benchState.signatureHashV4))
    {
        if (!TryUpgradeExistingV4FileToV5(benchState.cache, benchState.signatureHashV4, nullptr))
        {
            TryTranscodeLegacyV3File(benchState.cache, benchState.legacyV3Signature,
                                     benchState.signatureHashV4, nullptr);
        }
    }

    LARGE_INTEGER loadT0{}, loadT1{};
    QueryPerformanceCounter(&loadT0);
    const bool opened = benchState.mapped.Open(benchState.cache, benchState.signatureHashV4);
    QueryPerformanceCounter(&loadT1);
    stats.loadMs = static_cast<double>(loadT1.QuadPart - loadT0.QuadPart) * toMs;

    if (!opened || !benchState.mapped.Valid())
    {
        return stats;
    }

    benchState.RebuildMappedDirLookupLocked();
    {
        const auto local = KnownFolder(FOLDERID_LocalAppData);
        if (!local.empty())
            benchState.affinityFile = local + L"\\LightDock\\search-affinity.tsv";
        for (const auto& fid : {FOLDERID_Desktop, FOLDERID_Documents, FOLDERID_Downloads})
        {
            auto folder = KnownFolder(fid);
            if (!folder.empty())
            {
                folder = NormalizeAffinityPath(folder);
                if (folder.back() != L'\\') folder += L'\\';
                benchState.userRootsUtf8.push_back(WideToUtf8(folder));
            }
        }
        benchState.LoadOwnHistory();
        benchState.affinity.userRootsUtf8 = benchState.userRootsUtf8;
        for (const auto& [path, entry] : benchState.ownHistory)
            benchState.affinity.Register(path, entry.lastUsed, entry.count);
        benchState.EnsureDirAffinityPrecomputedLocked(benchState.affinity, 1);
    }

    // 100 diverse real-world Spotlight queries: ASCII prefixes, full names,
    // extensions, multi-word, Chinese literals, full Pinyin, Pinyin initials,
    // GBK Level-2 / rare / traditional Hanzi Pinyin, and scoped folder queries.
    static constexpr const wchar_t* kQueries[100] = {
        L"lightdock", L"dockrenderer", L"filesearch", L"genieeffect", L"cmakelists",
        L"readme.md", L"config.json", L"package.json", L"tsconfig", L"webpack",
        L"main.cpp", L"utils.h", L"launcher", L"trayservice", L"windowpreview",
        L"*.pdf", L"*.xlsx", L"*.docx", L"*.png", L"*.mp4",
        L"*.zip", L"*.exe", L"*.dll", L"*.json", L"*.cpp",
        L"project report", L"design spec", L"build bat", L"user config", L"test data",
        L"yuancheng", L"diannao", L"sheji", L"kaifa", L"wendang",
        L"xiazai", L"zhuomian", L"tupian", L"shipin", L"yinyue",
        L"baogao", L"hetong", L"fapiao", L"jianli", L"huiyi",
        L"yc", L"dn", L"sj", L"kf", L"wd",
        L"xz", L"zm", L"tp", L"sp", L"yy",
        L"bg", L"ht", L"fp", L"jl", L"hy",
        L"远程", L"设计", L"开发", L"文档", L"报告",
        L"下载", L"图片", L"视频", L"会议", L"总结",
        L"rong", L"zhe", L"miao", L"xin", L"xuan",
        L"qi", L"rui", L"han", L"xi", L"dangan",
        L"ziliao", L"wangluo", L"lvse", L"nvshi", L"celue",
        L"TerryDock\\App.cpp", L"TerryDock\\CMake", L"src\\Dock", L"src\\Pinyin", L"Desktop\\readme",
        L"python", L"vscode", L"chrome", L"wechat", L"powershell",
        L"backup", L"screenshot", L"invoice", L"architecture", L"benchmark",
    };

    // Warm OS page cache across the mapped v4 file once before steady-state QPC replay.
    {
        std::atomic<uint64_t> gen{1};
        (void)ExecuteSearch(benchState.mapped, benchState.mappedDirOverridden,
                            benchState.cachedDirBaseAffinity, benchState.cachedDirHasItems,
                            benchState.overlay, benchState.affinity,
                            L"lightdock", &gen, 1, kAllTypes);
    }

    std::vector<double> samples;
    samples.reserve(100);
    double sumMs = 0.0;
    int totalHits = 0;
    std::atomic<uint64_t> gen{1};

    for (int i = 0; i < 100; ++i)
    {
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        auto res = ExecuteSearch(benchState.mapped, benchState.mappedDirOverridden,
                                 benchState.cachedDirBaseAffinity, benchState.cachedDirHasItems,
                                 benchState.overlay, benchState.affinity,
                                 kQueries[i], &gen, 1, kAllTypes);
        QueryPerformanceCounter(&t1);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * toMs;
        samples.push_back(ms);
        sumMs += ms;
        totalHits += static_cast<int>(res.size());
    }

    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) -> double
    {
        const size_t idx = std::min(
            samples.size() - 1,
            static_cast<size_t>(std::floor(p * static_cast<double>(samples.size() - 1))));
        return samples[idx];
    };

    stats.usedMappedV4 = true;
    stats.indexedDirs = benchState.mapped.header->dirCount;
    stats.indexedFiles = benchState.mapped.header->fileCount;
    stats.mappedBytes = benchState.mapped.mappedBytes;
    stats.queryCount = 100;
    stats.totalHits = totalHits;
    stats.meanMs = sumMs / 100.0;
    stats.p50Ms = pct(0.50);
    stats.p95Ms = pct(0.95);
    stats.p99Ms = pct(0.99);
    stats.maxMs = samples.back();
    return stats;
}

} // namespace ld
