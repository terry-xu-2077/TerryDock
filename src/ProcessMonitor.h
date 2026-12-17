#pragma once

#include "Common.h"

#include <string>
#include <vector>

namespace ld
{

/// Polls the running state of the dock's applications.
///
/// Batch queries index one Toolhelp snapshot and discard it after the call.
class ProcessMonitor
{
public:
    /// Fills `running` for every name in `names`, in the same order.
    static void Query(const std::vector<std::wstring>& names,
                      std::vector<bool>& running);

    /// Explorer's desktop and taskbar are also explorer.exe processes. For
    /// that entry, report running only while a user-facing folder window is
    /// open; all other apps continue to use process presence.
    static bool HasExplorerFolderWindow();

    static bool IsRunning(const std::wstring& processName);
};

} // namespace ld
