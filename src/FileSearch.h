#pragma once

#include "SearchOptions.h"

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

    FileSearch();
    ~FileSearch();
    void Start(const std::vector<std::wstring>& excluded = SystemExclusions());
    void Stop();
    void Request(HWND notify, const std::wstring& query, FileTypes types = kAllTypes);
    bool Take(std::vector<Hit>& results, bool& indexing);
    void RecordOpen(const std::wstring& path);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ld
