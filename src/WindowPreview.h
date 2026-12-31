#pragma once

#include "Common.h"

#include <dwmapi.h>

#include <string>
#include <vector>

namespace ld
{

/// Separate non-activating popup used for multi-window management.
///
/// DWM thumbnails cannot be reliably composed into LightDock's
/// UpdateLayeredWindow surface. This ordinary top-level popup gives DWM a
/// native destination HWND while remaining mouse-transparent so the main Dock
/// window keeps all interaction/hit-testing.
class WindowPreview
{
public:
    class Host
    {
    public:
        virtual ~Host() = default;

        /// User clicked one of the preview cards. Row is the current entry
        /// index shown by the preview popup.
        virtual void OnPreviewWindowActivated(int row) = 0;

        /// User clicked the close (X) button on one of the preview cards.
        virtual void OnPreviewWindowClosed(int row) = 0;

        /// Pointer moved across preview cards or left the preview popup.
        virtual void OnPreviewMouseMove(int row) { (void)row; }
        virtual void OnPreviewMouseLeave() {}
    };

    struct Entry
    {
        HWND hwnd = nullptr;
        std::wstring title;
        bool active = false;
        bool minimized = false;
    };

    WindowPreview() = default;
    ~WindowPreview();

    WindowPreview(const WindowPreview&) = delete;
    WindowPreview& operator=(const WindowPreview&) = delete;

    bool Initialize(HINSTANCE instance, HWND owner, Host* host);
    void Shutdown();

    void Show(const RECT& screenRect,
              const std::wstring& applicationName,
              const std::vector<Entry>& entries,
              int hoveredRow,
              float dpiScale,
              float scale,
              float cornerRadius,
              float opacity);
    void Hide();
    void SetHoveredRow(int hoveredRow);

    bool Visible() const { return visible_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message,
                                    WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    void ClearThumbnails();
    void RebuildThumbnails();
    void UpdateThumbnailRects();
    void InvalidateHoverTransition(int oldRow, int newRow);
    int EntryAtPoint(int x, int y) const;
    RECT CloseButtonRect(int row) const;
    bool PointInCloseButton(int row, int x, int y) const;
    void Paint();

    HINSTANCE instance_ = nullptr;
    HWND owner_ = nullptr;
    HWND hwnd_ = nullptr;
    Host* host_ = nullptr;

    // Ordinary popup HWND is required by DWM thumbnails. Use a D2D DC target
    // only for our own card chrome so thumbnail frames/hover stay antialiased.
    ComPtr<ID2D1Factory> d2dFactory_;
    ComPtr<ID2D1DCRenderTarget> d2dTarget_;

    std::wstring applicationName_;
    std::vector<Entry> entries_;
    std::vector<HTHUMBNAIL> thumbnails_;
    std::vector<RECT> thumbnailRects_;
    int hoveredRow_ = -1;
    int pressedRow_ = -1;
    int pressedCloseRow_ = -1;
    bool closeHovered_ = false;
    float dpiScale_ = 1.0f;
    float menuScale_ = 1.0f;
    float cornerRadius_ = 10.0f;
    float opacity_ = 1.0f;
    bool nativeRoundedCorners_ = false;
    int lastClientWidth_ = 0;
    int lastClientHeight_ = 0;
    bool visible_ = false;
    bool trackingMouseLeave_ = false;
};

} // namespace ld
