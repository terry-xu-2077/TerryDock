#pragma once

#include "SearchOptions.h"

#include <cstdint>

namespace ld
{

// The owner never enumerates directories or waits for a query on the UI thread.
// Notifications contain no pointers. Take() only returns the latest request.
class FileSearch
{
public:
    struct Hit
    {
        std::wstring path;
        bool directory = false;
    };
    static constexpr UINT kReady = WM_APP + 47;

    struct BenchmarkStats
    {
        bool usedMappedV4 = false;
        uint32_t indexedDirs = 0;
        uint32_t indexedFiles = 0;
        uint64_t mappedBytes = 0;
        int queryCount = 0;
        int totalHits = 0;
        double loadMs = 0.0;
        double meanMs = 0.0;
        double p50Ms = 0.0;
        double p95Ms = 0.0;
        double p99Ms = 0.0;
        double maxMs = 0.0;
    };

    FileSearch();
    ~FileSearch();
    void Start(const std::vector<std::wstring>& excluded = SystemExclusions());
    void Stop();
    void Request(HWND notify, const std::wstring& query, FileTypes types = kAllTypes);
    bool Take(std::vector<Hit>& results, bool& indexing);
    void RecordOpen(const std::wstring& path);

    /// Runs a deterministic multi-query benchmark (ASCII, Chinese, full Pinyin,
    /// Pinyin initials, GBK Level-2/rare Hanzi, extension, and multi-term)
    /// against the real memory-mapped v4 file index (upgrading v3 -> v4 if needed).
    static BenchmarkStats RunBenchmark(const std::vector<std::wstring>& excluded = SystemExclusions());

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ld
