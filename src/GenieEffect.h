#pragma once

#include "Common.h"
#include "Config.h"

#include <functional>

namespace ld
{

/// Plays a smooth per-pixel anti-aliased macOS Genie funnel animation with
/// directional motion blur when minimizing or restoring windows to/from
/// their Dock icon.
class GenieEffect
{
public:
    static constexpr UINT kPrepareSnapshot = WM_APP + 15;

    static bool PrepareMinimize(HINSTANCE instance, HWND hwnd, const RECT& icon, DockEdge edge);
    static bool CheckPendingMinimize();
    static void DiscardPendingSnapshot();

    /// Passively caches the minimize-button hit region on foreground changes
    /// without capturing window bitmaps or polling UIA.
    static void NotifyForegroundWindow(HWND hwnd);

    /// Evicts any cached minimize snapshot for `hwnd` once restored or closed.
    static void EvictWindow(HWND hwnd);

    /// Frees all cached snapshots immediately.
    static void ClearCache();

    /// Disables/restores Windows' built-in minimize animation (non-persistent,
    /// no SPIF_UPDATEINIFILE) so it does not collide with the Genie funnel.
    static void SetSystemMinimizeAnimation(bool enabled);
    static void RestoreSystemMinimizeAnimation();

    /// Installs/removes a lightweight WH_MOUSE_LL hook on a dedicated
    /// real-time hook thread so UI work never stalls system mouse input.
    static void SetMinimizeInterceptHook(bool enabled,
                                         HWND notifyWindow,
                                         UINT notifyMessage);

    /// Registers a global search shortcut via kernel `RegisterHotKey` first,
    /// falling back to `WH_KEYBOARD_LL` on the isolated hook thread only for
    /// OS-reserved Win+Key combinations.
    static void SetSearchHotkey(HWND notifyWindow,
                                UINT notifyMessage,
                                const std::wstring& hotkeyStr);

    /// Returns true if `hwnd` was just minimized by our intercept hook (so the
    /// fallback EVENT_SYSTEM_MINIMIZESTART should not play a duplicate Genie).
    static bool WasRecentlyIntercepted(HWND hwnd);

    /// Plays the Genie minimize funnel from the window into `iconScreenRect`.
    /// When `minimizeAfterOverlay` is true, hides the real window with
    /// `ShowWindowAsync(targetWindow, SW_MINIMIZE)` only AFTER the opaque first
    /// frame of the Genie overlay is already visible on screen.
    static void PlayMinimize(HINSTANCE instance,
                             HWND targetWindow,
                             const RECT& iconScreenRect,
                             DockEdge dockEdge,
                             bool minimizeAfterOverlay = false);

    /// Plays the reverse Genie restore funnel from `iconScreenRect` back to
    /// the window's pre-minimize bounds, invoking `onRevealWindow` just before
    /// the overlay fades away. Returns true if a cached snapshot was found and
    /// the animation started; returns false if the caller should activate the
    /// window immediately without animation.
    static bool PlayRestore(HINSTANCE instance,
                            HWND targetWindow,
                            const RECT& iconScreenRect,
                            DockEdge dockEdge,
                            std::function<void()> onRevealWindow);

    struct BenchmarkStats
    {
        bool usedGpu = false;
        int frames = 0;
        double meanMs = 0.0;
        double p50Ms = 0.0;
        double p95Ms = 0.0;
        double p99Ms = 0.0;
        double maxMs = 0.0;
        double cpuReferenceMeanMs = 0.0;
    };

    /// Runs a deterministic offscreen 4K GPU strip-mesh Genie benchmark.
    static BenchmarkStats RunBenchmark(int overlayWidth = 3840,
                                       int overlayHeight = 2160,
                                       int frames = 120);
};

} // namespace ld
