#pragma once

#include "Common.h"

namespace ld
{

// A passive DWM surface immediately behind a layered foreground window.
// Panel coordinates are physical pixels relative to that window.
class GlassLayer
{
public:
    GlassLayer() = default;
    GlassLayer(const GlassLayer&) = delete;
    GlassLayer& operator=(const GlassLayer&) = delete;
    ~GlassLayer() { Reset(); }

    void Update(HWND foreground, bool enabled, bool visible,
                const D2D1_RECT_F& panel, float radius);
    void Sync(HWND foreground, bool reshape);
    void Reset();
    bool Active() const { return glass_ && glassVisible_; }
    bool Unavailable() const { return glassUnavailable_; }

private:
    HWND glass_ = nullptr;
    RECT glassPanel_{};
    int glassRadius_ = 0;
    bool glassVisible_ = false;
    bool glassUnavailable_ = false;
};

} // namespace ld
