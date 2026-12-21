#pragma once

#include "Common.h"

#include <functional>

namespace ld::ui
{

/// Shows a custom HSV color picker popup anchored near `anchorScreen`,
/// supporting 2D saturation-value selection, a vertical hue bar, hex input,
/// a screen eyedropper, and real-time live preview via `onPreview`.
/// Returns true if confirmed, false if cancelled (Esc / Cancel button).
bool ShowColorPicker(HWND owner,
                     COLORREF initial,
                     POINT anchorScreen,
                     COLORREF& outColor,
                     std::function<void(COLORREF)> onPreview);

} // namespace ld::ui
