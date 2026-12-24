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
    /// Snapshots a visible foreground window into the small LRU cache.
    static void CaptureWindow(HWND hwnd);

    /// Frees all cached snapshots immediately.
    static void ClearCache();

    /// Disables/restores Windows' built-in minimize animation (non-persistent,
    /// no SPIF_UPDATEINIFILE) so it does not collide with the Genie funnel.
    static void SetSystemMinimizeAnimation(bool enabled);
    static void RestoreSystemMinimizeAnimation();

    /// Installs/removes a lightweight WH_MOUSE_LL hook that intercepts clicks
    /// on standard minimize buttons (HTMINBUTTON) so the Genie overlay can be
    /// placed over the still-visible window BEFORE calling SW_MINIMIZE (zero flash).
    static void SetMinimizeInterceptHook(bool enabled,
                                         HWND notifyWindow,
                                         UINT notifyMessage);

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
};

} // namespace ld
