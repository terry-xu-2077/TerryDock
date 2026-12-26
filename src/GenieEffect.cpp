#include "GenieEffect.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

namespace ld
{

namespace
{

constexpr wchar_t kGenieClass[] = L"LightDock_GenieOverlay";
constexpr UINT_PTR kGenieTimerId = 1;
constexpr double kMinimizeDurationSec = 0.92;
constexpr double kRestoreDurationSec = 0.62;
constexpr size_t kMaxCachedSnapshots = 8;
constexpr int kMaxSnapDim = 1280;
constexpr ULONGLONG kBgCaptureFreshMs = 5000;
constexpr float kPi = 3.14159265358979323846f;

inline float SmoothStep(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float SmootherStep(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

inline float SmootherStepDeriv(float t)
{
    if (t <= 0.0f || t >= 1.0f)
    {
        return 0.0f;
    }
    return 30.0f * t * t * (1.0f - t) * (1.0f - t);
}

// Quartic ease-out (先快后慢): immediate brisk launch, silky deceleration.
inline float EaseOutQuart(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    const float f = 1.0f - t;
    return 1.0f - f * f * f * f;
}

inline float EaseOutQuartDeriv(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    const float f = 1.0f - t;
    return 4.0f * f * f * f;
}

inline float CosineS(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return 0.5f * (1.0f - std::cos(kPi * t));
}

struct CachedSnapshot
{
    HWND hwnd = nullptr;
    RECT rect{};
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
    ULONGLONG capturedAt = 0;
};

std::mutex gCacheMutex;
std::deque<CachedSnapshot> gCache;
bool gSavedMinAnimValid = false;
int gSavedMinAnim = 1;

HHOOK gMouseHook = nullptr;
HWND gHookNotifyWindow = nullptr;
UINT gHookNotifyMsg = 0;
HWND gArmedMinHwnd = nullptr;
HWND gLastInterceptedHwnd = nullptr;
ULONGLONG gLastInterceptedAt = 0;

struct CachedMinButton
{
    HWND hwnd = nullptr;
    RECT winRect{};
    RECT btnRect{};
    bool hasBtn = false;
    ULONGLONG queriedAt = 0;
};
std::mutex gMinBtnMutex;
CachedMinButton gCachedMinBtn;
std::atomic<bool> gUiaWorkerBusy{false};

struct UiaQueryRequest
{
    HWND root = nullptr;
    RECT winRect{};
};

DWORD WINAPI UiaMinButtonWorker(LPVOID param)
{
    std::unique_ptr<UiaQueryRequest> req(static_cast<UiaQueryRequest*>(param));
    struct BusyReset { ~BusyReset() { gUiaWorkerBusy.store(false, std::memory_order_release); } } reset;

    if (!req || !req->root || !IsWindow(req->root))
    {
        return 0;
    }

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RECT foundRect{};
    bool foundBtn = false;

    {
        ComPtr<IUIAutomation> uia;
        if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(uia.AddressOf()))) && uia)
        {
            ComPtr<IUIAutomationElement> winElem;
            if (SUCCEEDED(uia->ElementFromHandle(req->root, winElem.AddressOf())) && winElem)
            {
                VARIANT vBtn{};
                vBtn.vt = VT_I4;
                vBtn.lVal = UIA_ButtonControlTypeId;
                ComPtr<IUIAutomationCondition> condBtn;
                if (SUCCEEDED(uia->CreatePropertyCondition(
                        UIA_ControlTypePropertyId, vBtn, condBtn.AddressOf())) && condBtn)
                {
                    auto makeNameCond = [&](const wchar_t* text) -> ComPtr<IUIAutomationCondition>
                    {
                        VARIANT v{};
                        v.vt = VT_BSTR;
                        v.bstrVal = SysAllocString(text);
                        ComPtr<IUIAutomationCondition> c;
                        if (v.bstrVal)
                        {
                            uia->CreatePropertyCondition(UIA_NamePropertyId, v, c.AddressOf());
                            SysFreeString(v.bstrVal);
                        }
                        return c;
                    };
                    ComPtr<IUIAutomationCondition> cZh = makeNameCond(L"最小化");
                    ComPtr<IUIAutomationCondition> cEn = makeNameCond(L"Minimize");
                    ComPtr<IUIAutomationCondition> cNameOr;
                    ComPtr<IUIAutomationCondition> condAll;
                    if (cZh && cEn
                        && SUCCEEDED(uia->CreateOrCondition(cZh.Get(), cEn.Get(), cNameOr.AddressOf()))
                        && cNameOr
                        && SUCCEEDED(uia->CreateAndCondition(condBtn.Get(), cNameOr.Get(), condAll.AddressOf()))
                        && condAll)
                    {
                        ComPtr<IUIAutomationElement> found;
                        if (SUCCEEDED(winElem->FindFirst(TreeScope_Descendants, condAll.Get(), found.AddressOf()))
                            && found)
                        {
                            RECT br{};
                            if (SUCCEEDED(found->get_CurrentBoundingRectangle(&br)))
                            {
                                const int bw = br.right - br.left;
                                const int bh = br.bottom - br.top;
                                if (bw >= 12 && bw <= 120 && bh >= 12 && bh <= 90
                                    && br.top >= req->winRect.top - 8
                                    && br.bottom <= req->winRect.top + 100
                                    && br.left >= req->winRect.right - 360
                                    && br.right <= req->winRect.right + 8)
                                {
                                    foundRect = br;
                                    foundBtn = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (SUCCEEDED(comHr))
    {
        CoUninitialize();
    }

    std::lock_guard<std::mutex> lock(gMinBtnMutex);
    gCachedMinBtn.hwnd = req->root;
    gCachedMinBtn.winRect = req->winRect;
    gCachedMinBtn.btnRect = foundRect;
    gCachedMinBtn.hasBtn = foundBtn;
    gCachedMinBtn.queriedAt = GetTickCount64();
    return 0;
}

// Schedules UIA lookup on a background thread so the main UI thread and
// WH_MOUSE_LL hook are NEVER blocked (even on huge File Explorer trees).
void RefreshCachedUiaMinButton(HWND root, const RECT& winRect)
{
    if (!root || !IsWindow(root))
    {
        return;
    }

    // Standard Win32 / Explorer windows already return HTMINBUTTON via
    // WM_NCHITTEST; skip UIA completely so large folder views are never walked.
    wchar_t cls[64]{};
    if (GetClassNameW(root, cls, ARRAYSIZE(cls)) > 0)
    {
        if (wcscmp(cls, L"CabinetWClass") == 0
            || wcscmp(cls, L"ExploreWClass") == 0
            || wcscmp(cls, L"Notepad") == 0)
        {
            return;
        }
    }

    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(gMinBtnMutex);
        if (gCachedMinBtn.hwnd == root && EqualRect(&gCachedMinBtn.winRect, &winRect)
            && (gCachedMinBtn.hasBtn || (now - gCachedMinBtn.queriedAt) < 4000))
        {
            return;
        }
    }

    bool expected = false;
    if (!gUiaWorkerBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    auto* req = new (std::nothrow) UiaQueryRequest{root, winRect};
    if (!req || !QueueUserWorkItem(UiaMinButtonWorker, req, WT_EXECUTELONGFUNCTION))
    {
        delete req;
        gUiaWorkerBusy.store(false, std::memory_order_release);
    }
}

bool IsPointOnMinButton(HWND root, HWND child, POINT pt)
{
    if (!root || !IsWindow(root) || IsIconic(root) || root == gHookNotifyWindow)
    {
        return false;
    }

    // Fast geometry pre-filter: 99.9% of clicks are outside the top-right
    // titlebar corner; reject immediately with zero cross-process messages.
    RECT wr{};
    if (!GetWindowRect(root, &wr)
        || pt.y < wr.top - 8 || pt.y > wr.top + 96
        || pt.x < wr.right - 340 || pt.x > wr.right + 8)
    {
        return false;
    }

    // 1. Pure-memory cached UIA minimize button hit test (try_lock so
    //    WH_MOUSE_LL never waits on the background UIA worker).
    {
        std::unique_lock<std::mutex> lock(gMinBtnMutex, std::try_to_lock);
        if (lock.owns_lock() && gCachedMinBtn.hasBtn && gCachedMinBtn.hwnd == root)
        {
            RECT r = gCachedMinBtn.btnRect;
            InflateRect(&r, 2, 2);
            if (PtInRect(&r, pt))
            {
                return true;
            }
        }
    }

    // 2. Standard Win32 / Explorer / Chrome HTMINBUTTON check.
    DWORD_PTR hit = HTNOWHERE;
    if (SendMessageTimeoutW(
            root, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y),
            SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 15, &hit) != 0
        && hit == HTMINBUTTON)
    {
        return true;
    }
    if (child && child != root && IsWindow(child))
    {
        hit = HTNOWHERE;
        if (SendMessageTimeoutW(
                child, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y),
                SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 15, &hit) != 0
            && hit == HTMINBUTTON)
        {
            return true;
        }
    }
    return false;
}

LRESULT CALLBACK GenieMouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && lParam && gHookNotifyWindow && gHookNotifyMsg != 0)
    {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        // Ignore injected events.
        if ((ms->flags & LLMHF_INJECTED) == 0)
        {
            if (wParam == WM_LBUTTONDOWN)
            {
                gArmedMinHwnd = nullptr;
                HWND w = WindowFromPoint(ms->pt);
                HWND root = w ? GetAncestor(w, GA_ROOT) : nullptr;
                if (root && IsPointOnMinButton(root, w, ms->pt))
                {
                    gArmedMinHwnd = root;
                    return 1; // swallow until mouse-up so real window stays visible
                }
            }
            else if (wParam == WM_LBUTTONUP && gArmedMinHwnd)
            {
                HWND target = gArmedMinHwnd;
                gArmedMinHwnd = nullptr;
                HWND w = WindowFromPoint(ms->pt);
                if (IsPointOnMinButton(target, w, ms->pt))
                {
                    gLastInterceptedHwnd = target;
                    gLastInterceptedAt = GetTickCount64();
                    PostMessageW(gHookNotifyWindow, gHookNotifyMsg,
                                 reinterpret_cast<WPARAM>(target), 0);
                }
                return 1; // swallow release
            }
            else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)
            {
                gArmedMinHwnd = nullptr;
            }
        }
    }
    return CallNextHookEx(gMouseHook, code, wParam, lParam);
}

bool QueryVisibleWindowRect(HWND hwnd, RECT& out)
{
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd))
    {
        return false;
    }
    if (FAILED(DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(out))))
    {
        if (!GetWindowRect(hwnd, &out))
        {
            return false;
        }
    }
    const int w = out.right - out.left;
    const int h = out.bottom - out.top;
    if (w < 80 || h < 80 || w > 7680 || h > 4320)
    {
        return false;
    }
    if (out.left < -16000 || out.top < -16000)
    {
        return false;
    }
    return true;
}

bool CaptureBitmapToPixels(HWND hwnd,
                           const RECT& extRect,
                           int& outW,
                           int& outH,
                           std::vector<uint32_t>& outPixels,
                           bool allowScreenBlt = true)
{
    const int extW = extRect.right - extRect.left;
    const int extH = extRect.bottom - extRect.top;
    if (extW < 64 || extH < 64 || extW > 7680 || extH > 4320)
    {
        return false;
    }

    // PrintWindow renders from GetWindowRect's (0, 0), which includes the
    // invisible Windows 10/11 resize shadow border (~7px left/right/bottom).
    // Capture into a DIB sized to GetWindowRect, then crop to extRect so the
    // Genie overlay aligns to the exact pixel with zero offset.
    RECT winRect = extRect;
    GetWindowRect(hwnd, &winRect);
    const int winW = winRect.right - winRect.left;
    const int winH = winRect.bottom - winRect.top;
    const bool validWinRect = winW >= extW && winH >= extH
        && winW <= 7680 && winH <= 4320
        && extRect.left >= winRect.left && extRect.top >= winRect.top
        && extRect.right <= winRect.right && extRect.bottom <= winRect.bottom;
    const int rawW = validWinRect ? winW : extW;
    const int rawH = validWinRect ? winH : extH;
    const int cropX = validWinRect ? (extRect.left - winRect.left) : 0;
    const int cropY = validWinRect ? (extRect.top - winRect.top) : 0;

    const float snapScale = (std::min)(
        1.0f, static_cast<float>(kMaxSnapDim) / static_cast<float>((std::max)(extW, extH)));
    const int snapW = (std::max)(32, static_cast<int>(std::lround(extW * snapScale)));
    const int snapH = (std::max)(32, static_cast<int>(std::lround(extH * snapScale)));

    HDC screenDc = GetDC(nullptr);
    if (!screenDc)
    {
        return false;
    }

    // For the active foreground window (uncovered on screen), StretchBlt directly
    // from the desktop DC at extRect into the compact snapshot DIB — avoiding a
    // 33 MB 4K intermediate DIB allocation and copy — but ONLY when `allowScreenBlt`
    // is true, the window is uncloaked, and WindowFromPoint at its center confirms
    // it is actually composited on top (never grabbing a window behind it).
    bool canScreenBlt = allowScreenBlt && hwnd == GetForegroundWindow()
        && !IsIconic(hwnd) && IsWindowVisible(hwnd);
    if (canScreenBlt)
    {
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(
                hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
            && cloaked != 0)
        {
            canScreenBlt = false;
        }
        else
        {
            const POINT center{
                (extRect.left + extRect.right) / 2,
                (extRect.top + extRect.bottom) / 2,
            };
            HWND atCenter = WindowFromPoint(center);
            if (!atCenter || GetAncestor(atCenter, GA_ROOT) != hwnd)
            {
                canScreenBlt = false;
            }
        }
    }

    HDC snapDc = CreateCompatibleDC(screenDc);
    BITMAPINFO snapInfo{};
    snapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    snapInfo.bmiHeader.biWidth = snapW;
    snapInfo.bmiHeader.biHeight = -snapH;
    snapInfo.bmiHeader.biPlanes = 1;
    snapInfo.bmiHeader.biBitCount = 32;
    snapInfo.bmiHeader.biCompression = BI_RGB;
    void* snapBits = nullptr;
    HBITMAP snapBmp = CreateDIBSection(screenDc, &snapInfo, DIB_RGB_COLORS, &snapBits, nullptr, 0);
    if (!snapDc || !snapBmp || !snapBits)
    {
        if (snapBmp) DeleteObject(snapBmp);
        if (snapDc) DeleteDC(snapDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    HGDIOBJ oldSnap = SelectObject(snapDc, snapBmp);
    SetStretchBltMode(snapDc, HALFTONE);
    SetBrushOrgEx(snapDc, 0, 0, nullptr);

    BOOL captured = FALSE;
    if (canScreenBlt)
    {
        captured = StretchBlt(snapDc, 0, 0, snapW, snapH,
                              screenDc, extRect.left, extRect.top, extW, extH, SRCCOPY);
    }

    if (!captured)
    {
        HDC rawDc = CreateCompatibleDC(screenDc);
        BITMAPINFO rawInfo{};
        rawInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        rawInfo.bmiHeader.biWidth = rawW;
        rawInfo.bmiHeader.biHeight = -rawH;
        rawInfo.bmiHeader.biPlanes = 1;
        rawInfo.bmiHeader.biBitCount = 32;
        rawInfo.bmiHeader.biCompression = BI_RGB;
        void* rawBits = nullptr;
        HBITMAP rawBmp = CreateDIBSection(screenDc, &rawInfo, DIB_RGB_COLORS, &rawBits, nullptr, 0);
        if (rawDc && rawBmp && rawBits)
        {
            HGDIOBJ oldRaw = SelectObject(rawDc, rawBmp);
            captured = PrintWindow(hwnd, rawDc, PW_RENDERFULLCONTENT);
            if (captured)
            {
                // Verify PrintWindow did not return an all-black GPU surface.
                const auto* px = static_cast<const uint32_t*>(rawBits);
                size_t lit = 0;
                const size_t totalCheck = static_cast<size_t>(extW) * static_cast<size_t>(extH);
                const size_t step = (std::max)(size_t{1}, totalCheck / 4096);
                size_t sampled = 0;
                for (int y = 0; y < extH; y += static_cast<int>((std::max)(size_t{1}, step / (std::max)(1, extW))))
                {
                    const uint32_t* row = px + static_cast<size_t>(cropY + y) * rawW + cropX;
                    for (int x = 0; x < extW; x += 8)
                    {
                        if ((row[x] & 0x00F0F0F0u) != 0)
                        {
                            ++lit;
                        }
                        ++sampled;
                    }
                }
                if (sampled > 0 && lit * 100 <= sampled)
                {
                    captured = FALSE;
                }
            }
            if (captured)
            {
                captured = StretchBlt(snapDc, 0, 0, snapW, snapH,
                                      rawDc, cropX, cropY, extW, extH, SRCCOPY);
            }
            SelectObject(rawDc, oldRaw);
        }
        if (rawBmp) DeleteObject(rawBmp);
        if (rawDc) DeleteDC(rawDc);
    }

    SelectObject(snapDc, oldSnap);

    bool ok = false;
    if (captured)
    {
        const size_t total = static_cast<size_t>(snapW) * static_cast<size_t>(snapH);
        outPixels.resize(total);
        const auto* srcPx = static_cast<const uint32_t*>(snapBits);
        for (size_t i = 0; i < total; ++i)
        {
            outPixels[i] = srcPx[i] | 0xFF000000u;
        }
        outW = snapW;
        outH = snapH;
        ok = true;
    }

    DeleteObject(snapBmp);
    DeleteDC(snapDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

// Fast bilinear sample of a 32bpp BGRA pixel from `src` at floating-point (fx, fy).
inline void SampleBilinear(const uint32_t* src,
                           int w,
                           int h,
                           float fx,
                           float fy,
                           float& outB,
                           float& outG,
                           float& outR)
{
    fx = std::clamp(fx, 0.0f, static_cast<float>(w - 1));
    fy = std::clamp(fy, 0.0f, static_cast<float>(h - 1));

    const int x0 = static_cast<int>(fx);
    const int y0 = static_cast<int>(fy);
    const int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
    const int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);

    const uint32_t* row0 = src + static_cast<size_t>(y0) * w;
    const uint32_t* row1 = src + static_cast<size_t>(y1) * w;
    const uint32_t c00 = row0[x0];
    const uint32_t c10 = row0[x1];
    const uint32_t c01 = row1[x0];
    const uint32_t c11 = row1[x1];

    const float w00 = (1.0f - tx) * (1.0f - ty);
    const float w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty;
    const float w11 = tx * ty;

    outB = (c00 & 0xFFu) * w00 + (c10 & 0xFFu) * w10 + (c01 & 0xFFu) * w01 + (c11 & 0xFFu) * w11;
    outG = ((c00 >> 8) & 0xFFu) * w00 + ((c10 >> 8) & 0xFFu) * w10
         + ((c01 >> 8) & 0xFFu) * w01 + ((c11 >> 8) & 0xFFu) * w11;
    outR = ((c00 >> 16) & 0xFFu) * w00 + ((c10 >> 16) & 0xFFu) * w10
         + ((c01 >> 16) & 0xFFu) * w01 + ((c11 >> 16) & 0xFFu) * w11;
}

inline uint32_t PackPremulBgra(float b, float g, float r, float alpha)
{
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    const uint32_t pb = static_cast<uint32_t>(std::clamp(b * a, 0.0f, 255.0f) + 0.5f);
    const uint32_t pg = static_cast<uint32_t>(std::clamp(g * a, 0.0f, 255.0f) + 0.5f);
    const uint32_t pr = static_cast<uint32_t>(std::clamp(r * a, 0.0f, 255.0f) + 0.5f);
    const uint32_t pa = static_cast<uint32_t>(a * 255.0f + 0.5f);
    return pb | (pg << 8) | (pr << 16) | (pa << 24);
}

// ---------------------------------------------------------------------------
// Direct3D 11 + DirectComposition GPU renderer for 4K/high-DPI Genie animation
// ---------------------------------------------------------------------------

struct GenieGpuConstants
{
    float srcRect[4];    // left, top, right, bottom (overlay-local pixels)
    float dstRect[4];    // left, top, right, bottom (overlay-local pixels)
    float phases[4];     // pinchPhase, nearPhase, farPhase, alpha
    float velocities[4]; // nearVel, farVel, snapW, snapH
    float layout[4];     // verticalDock (0/1), toPositiveEdge (0/1), 0, 0
};
static_assert(sizeof(GenieGpuConstants) == 80, "16-byte aligned cbuffer");

constexpr char kGenieVsHlsl[] = R"(
struct VSOut {
    float4 pos : SV_Position;
};
VSOut main(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}
)";

constexpr char kGeniePsHlsl[] = R"(
Texture2D<float4> gSnap : register(t0);
SamplerState gSamp : register(s0);

cbuffer GenieParams : register(b0) {
    float4 srcRect;    // (srcL, srcT, srcR, srcB)
    float4 dstRect;    // (dstL, dstT, dstR, dstB)
    float4 phases;     // (pinchPhase, nearPhase, farPhase, alpha)
    float4 velocities; // (nearVel, farVel, snapW, snapH)
    float4 layout;     // (verticalDock, toPositiveEdge, 0, 0)
};

float4 main(float4 pos : SV_Position) : SV_Target {
    const float kPi = 3.14159265358979323846f;
    float px = pos.x;
    float py = pos.y;
    float pinchPhase = phases.x;
    float nearPhase  = phases.y;
    float farPhase   = phases.z;
    float alpha      = phases.w;
    float nearVel    = velocities.x;
    float farVel     = velocities.y;
    float snapW      = velocities.z;
    float snapH      = velocities.w;

    if (layout.x < 0.5f) {
        bool toBottom    = (layout.y > 0.5f);
        float targetY    = toBottom ? dstRect.y : dstRect.w;
        float startNearY = toBottom ? srcRect.w : srcRect.y;
        float startFarY  = toBottom ? srcRect.y : srcRect.w;

        float curNearY = lerp(startNearY, targetY, nearPhase);
        float curFarY  = lerp(startFarY,  targetY, farPhase);
        float topY = min(curNearY, curFarY);
        float botY = max(curNearY, curFarY);
        float spanY = botY - topY;
        if (spanY < 1.0f) return float4(0, 0, 0, 0);

        float covY = saturate(py + 0.5f - topY) * saturate(botY - (py - 0.5f));
        float rowAlpha = alpha * covY;
        if (rowAlpha <= 0.002f) return float4(0, 0, 0, 0);

        float uRaw = saturate((py - topY) / spanY);
        float uFromFar = toBottom ? uRaw : (1.0f - uRaw);
        float totalTravel = max(1.0f, abs(targetY - startFarY));
        float funnelT = saturate(abs(py - startFarY) / totalTravel);
        float cosS = 0.5f * (1.0f - cos(kPi * funnelT));
        float wallMix = max(cosS * pinchPhase, farPhase * (0.45f + 0.55f * uFromFar));

        float xL = lerp(srcRect.x, dstRect.x, wallMix);
        float xR = lerp(srcRect.z, dstRect.z, wallMix);
        float rowW = xR - xL;
        if (rowW < 0.75f) return float4(0, 0, 0, 0);

        float covX = saturate(px + 0.5f - xL) * saturate(xR - (px - 0.5f));
        float cov = rowAlpha * covX;
        if (cov <= 0.002f) return float4(0, 0, 0, 0);

        float u = (((px - xL) / rowW) * (snapW - 1.0f) + 0.5f) / snapW;
        float v = (uRaw * (snapH - 1.0f) + 0.5f) / snapH;
        float rowVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
        float blurRadius = clamp(rowVel * 4.2f, 0.0f, 22.0f);

        float3 rgb;
        if (blurRadius > 3.5f) {
            float s1 = (blurRadius * 0.5f) / snapH;
            float s2 = blurRadius / snapH;
            rgb = 0.10f * gSnap.Sample(gSamp, float2(u, v - s2)).rgb
                + 0.22f * gSnap.Sample(gSamp, float2(u, v - s1)).rgb
                + 0.36f * gSnap.Sample(gSamp, float2(u, v)).rgb
                + 0.22f * gSnap.Sample(gSamp, float2(u, v + s1)).rgb
                + 0.10f * gSnap.Sample(gSamp, float2(u, v + s2)).rgb;
        } else if (blurRadius > 0.6f) {
            float s = blurRadius / snapH;
            rgb = 0.25f * gSnap.Sample(gSamp, float2(u, v - s)).rgb
                + 0.50f * gSnap.Sample(gSamp, float2(u, v)).rgb
                + 0.25f * gSnap.Sample(gSamp, float2(u, v + s)).rgb;
        } else {
            rgb = gSnap.Sample(gSamp, float2(u, v)).rgb;
        }
        return float4(rgb * cov, cov);
    } else {
        bool toRight     = (layout.y > 0.5f);
        float targetX    = toRight ? dstRect.x : dstRect.z;
        float startNearX = toRight ? srcRect.z : srcRect.x;
        float startFarX  = toRight ? srcRect.x : srcRect.z;

        float curNearX = lerp(startNearX, targetX, nearPhase);
        float curFarX  = lerp(startFarX,  targetX, farPhase);
        float leftX = min(curNearX, curFarX);
        float rightX = max(curNearX, curFarX);
        float spanX = rightX - leftX;
        if (spanX < 1.0f) return float4(0, 0, 0, 0);

        float covX = saturate(px + 0.5f - leftX) * saturate(rightX - (px - 0.5f));
        float colAlpha = alpha * covX;
        if (colAlpha <= 0.002f) return float4(0, 0, 0, 0);

        float uRaw = saturate((px - leftX) / spanX);
        float uFromFar = toRight ? uRaw : (1.0f - uRaw);
        float totalTravel = max(1.0f, abs(targetX - startFarX));
        float funnelT = saturate(abs(px - startFarX) / totalTravel);
        float cosS = 0.5f * (1.0f - cos(kPi * funnelT));
        float wallMix = max(cosS * pinchPhase, farPhase * (0.45f + 0.55f * uFromFar));

        float yT = lerp(srcRect.y, dstRect.y, wallMix);
        float yB = lerp(srcRect.w, dstRect.w, wallMix);
        float colH = yB - yT;
        if (colH < 0.75f) return float4(0, 0, 0, 0);

        float covY = saturate(py + 0.5f - yT) * saturate(yB - (py - 0.5f));
        float cov = colAlpha * covY;
        if (cov <= 0.002f) return float4(0, 0, 0, 0);

        float u = (uRaw * (snapW - 1.0f) + 0.5f) / snapW;
        float v = (((py - yT) / colH) * (snapH - 1.0f) + 0.5f) / snapH;
        float colVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
        float blurRadius = clamp(colVel * 4.2f, 0.0f, 22.0f);

        float3 rgb;
        if (blurRadius > 3.5f) {
            float s1 = (blurRadius * 0.5f) / snapW;
            float s2 = blurRadius / snapW;
            rgb = 0.10f * gSnap.Sample(gSamp, float2(u - s2, v)).rgb
                + 0.22f * gSnap.Sample(gSamp, float2(u - s1, v)).rgb
                + 0.36f * gSnap.Sample(gSamp, float2(u, v)).rgb
                + 0.22f * gSnap.Sample(gSamp, float2(u + s1, v)).rgb
                + 0.10f * gSnap.Sample(gSamp, float2(u + s2, v)).rgb;
        } else if (blurRadius > 0.6f) {
            float s = blurRadius / snapW;
            rgb = 0.25f * gSnap.Sample(gSamp, float2(u - s, v)).rgb
                + 0.50f * gSnap.Sample(gSamp, float2(u, v)).rgb
                + 0.25f * gSnap.Sample(gSamp, float2(u + s, v)).rgb;
        } else {
            rgb = gSnap.Sample(gSamp, float2(u, v)).rgb;
        }
        return float4(rgb * cov, cov);
    }
}
)";

struct GenieGpuContext
{
    bool attempted = false;
    bool ready = false;
    HMODULE compilerMod = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIFactory2> dxgiFactory;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cbuffer;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11BlendState> blendState;

    void Reset()
    {
        blendState.Reset();
        sampler.Reset();
        cbuffer.Reset();
        ps.Reset();
        vs.Reset();
        dcompDevice.Reset();
        dxgiFactory.Reset();
        context.Reset();
        device.Reset();
        ready = false;
        attempted = false;
    }

    bool EnsureInitialized()
    {
        if (ready)
        {
            if (device && SUCCEEDED(device->GetDeviceRemovedReason()))
            {
                return true;
            }
            Reset();
        }
        if (attempted)
        {
            return false;
        }
        attempted = true;

        if (!compilerMod)
        {
            compilerMod = LoadLibraryW(L"d3dcompiler_47.dll");
        }
        auto compileFn = compilerMod
            ? reinterpret_cast<pD3DCompile>(GetProcAddress(compilerMod, "D3DCompile"))
            : nullptr;
        if (!compileFn)
        {
            return false;
        }

        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            ARRAYSIZE(levels),
            D3D11_SDK_VERSION,
            device.AddressOf(),
            nullptr,
            context.AddressOf());
        if (FAILED(hr) || !device || !context)
        {
            Reset();
            attempted = true;
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.AddressOf()))) || !dxgiDevice
            || FAILED(dxgiDevice->GetAdapter(adapter.AddressOf())) || !adapter
            || FAILED(adapter->GetParent(IID_PPV_ARGS(dxgiFactory.AddressOf()))) || !dxgiFactory)
        {
            Reset();
            attempted = true;
            return false;
        }

        if (FAILED(DCompositionCreateDevice(
                dxgiDevice.Get(), IID_PPV_ARGS(dcompDevice.AddressOf())))
            || !dcompDevice)
        {
            Reset();
            attempted = true;
            return false;
        }

        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        if (FAILED(compileFn(kGenieVsHlsl, std::strlen(kGenieVsHlsl), "GenieVS",
                             nullptr, nullptr, "main", "vs_4_0",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                             vsBlob.AddressOf(), nullptr))
            || !vsBlob
            || FAILED(compileFn(kGeniePsHlsl, std::strlen(kGeniePsHlsl), "GeniePS",
                                nullptr, nullptr, "main", "ps_4_0",
                                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                psBlob.AddressOf(), nullptr))
            || !psBlob)
        {
            Reset();
            attempted = true;
            return false;
        }

        if (FAILED(device->CreateVertexShader(
                vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, vs.AddressOf()))
            || FAILED(device->CreatePixelShader(
                psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, ps.AddressOf())))
        {
            Reset();
            attempted = true;
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(GenieGpuConstants);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbDesc, nullptr, cbuffer.AddressOf())))
        {
            Reset();
            attempted = true;
            return false;
        }

        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sampDesc, sampler.AddressOf())))
        {
            Reset();
            attempted = true;
            return false;
        }

        D3D11_BLEND_DESC blendDesc{};
        blendDesc.RenderTarget[0].BlendEnable = FALSE;
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&blendDesc, blendState.AddressOf())))
        {
            Reset();
            attempted = true;
            return false;
        }

        ready = true;
        return true;
    }
};

GenieGpuContext gGpu;

struct GenieSession
{
    HWND hwnd = nullptr;
    RECT overlayRect{};
    RECT sourceRect{};
    RECT targetRect{};
    DockEdge edge = DockEdge::Bottom;
    bool reverse = false;
    double durationSec = kMinimizeDurationSec;
    std::function<void()> onRevealWindow;
    bool revealed = false;
    std::chrono::steady_clock::time_point startedAt{};

    // GPU (D3D11 + DirectComposition) state
    bool useGpu = false;
    bool dcompCommitted = false;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<ID3D11Texture2D> snapTex;
    ComPtr<ID3D11ShaderResourceView> snapSrv;

    // CPU fallback state
    HDC surfaceDc = nullptr;
    HBITMAP surfaceBitmap = nullptr;
    HGDIOBJ surfaceOld = nullptr;
    uint32_t* surfaceBits = nullptr;
    int lastDirtyYMin = 0;
    int lastDirtyYMax = -1;

    int overlayW = 0;
    int overlayH = 0;

    std::vector<uint32_t> snapPixels;
    int snapW = 0;
    int snapH = 0;

    bool InitGpu(HWND targetHwnd)
    {
        if (!gGpu.EnsureInitialized() || overlayW <= 0 || overlayH <= 0
            || overlayW > 8192 || overlayH > 8192 || snapPixels.empty())
        {
            return false;
        }

        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = static_cast<UINT>(snapW);
        texDesc.Height = static_cast<UINT>(snapH);
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texDesc.SampleDesc.Count = 1;
        texDesc.Usage = D3D11_USAGE_IMMUTABLE;
        texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA initData{};
        initData.pSysMem = snapPixels.data();
        initData.SysMemPitch = static_cast<UINT>(snapW) * 4u;
        if (FAILED(gGpu.device->CreateTexture2D(&texDesc, &initData, snapTex.AddressOf()))
            || !snapTex)
        {
            return false;
        }
        if (FAILED(gGpu.device->CreateShaderResourceView(snapTex.Get(), nullptr, snapSrv.AddressOf()))
            || !snapSrv)
        {
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = static_cast<UINT>(overlayW);
        scDesc.Height = static_cast<UINT>(overlayH);
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(gGpu.dxgiFactory->CreateSwapChainForComposition(
                gGpu.device.Get(), &scDesc, nullptr, swapChain.AddressOf()))
            || !swapChain)
        {
            return false;
        }

        ComPtr<ID3D11Texture2D> backBuf;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(backBuf.AddressOf()))) || !backBuf
            || FAILED(gGpu.device->CreateRenderTargetView(backBuf.Get(), nullptr, rtv.AddressOf()))
            || !rtv)
        {
            return false;
        }

        if (FAILED(gGpu.dcompDevice->CreateTargetForHwnd(targetHwnd, TRUE, dcompTarget.AddressOf()))
            || !dcompTarget
            || FAILED(gGpu.dcompDevice->CreateVisual(dcompVisual.AddressOf()))
            || !dcompVisual
            || FAILED(dcompVisual->SetContent(swapChain.Get()))
            || FAILED(dcompTarget->SetRoot(dcompVisual.Get())))
        {
            return false;
        }

        useGpu = true;
        // Texture is uploaded to GPU; release the CPU copy immediately.
        snapPixels.clear();
        snapPixels.shrink_to_fit();
        return true;
    }

    void Cleanup()
    {
        if (dcompTarget && gGpu.dcompDevice)
        {
            dcompTarget->SetRoot(nullptr);
            gGpu.dcompDevice->Commit();
        }
        dcompVisual.Reset();
        dcompTarget.Reset();
        rtv.Reset();
        swapChain.Reset();
        snapSrv.Reset();
        snapTex.Reset();
        useGpu = false;
        dcompCommitted = false;

        if (surfaceDc)
        {
            SelectObject(surfaceDc, surfaceOld);
            DeleteDC(surfaceDc);
            surfaceDc = nullptr;
            surfaceOld = nullptr;
        }
        if (surfaceBitmap)
        {
            DeleteObject(surfaceBitmap);
            surfaceBitmap = nullptr;
        }
        surfaceBits = nullptr;
    }

    ~GenieSession()
    {
        Cleanup();
    }

    void RenderFrameGpu(float srcL, float srcT, float srcR, float srcB,
                        float dstL, float dstT, float dstR, float dstB,
                        float pinchPhase, float nearPhase, float farPhase, float alpha,
                        float nearVel, float farVel)
    {
        if (!useGpu || !gGpu.ready || !swapChain || !rtv || !snapSrv)
        {
            return;
        }

        const bool verticalDock = (edge == DockEdge::Left || edge == DockEdge::Right);
        const bool toPositive = verticalDock ? (edge == DockEdge::Right) : (edge == DockEdge::Bottom);

        GenieGpuConstants cb{};
        cb.srcRect[0] = srcL; cb.srcRect[1] = srcT; cb.srcRect[2] = srcR; cb.srcRect[3] = srcB;
        cb.dstRect[0] = dstL; cb.dstRect[1] = dstT; cb.dstRect[2] = dstR; cb.dstRect[3] = dstB;
        cb.phases[0] = pinchPhase; cb.phases[1] = nearPhase; cb.phases[2] = farPhase; cb.phases[3] = alpha;
        cb.velocities[0] = nearVel; cb.velocities[1] = farVel;
        cb.velocities[2] = static_cast<float>(snapW);
        cb.velocities[3] = static_cast<float>(snapH);
        cb.layout[0] = verticalDock ? 1.0f : 0.0f;
        cb.layout[1] = toPositive ? 1.0f : 0.0f;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(gGpu.context->Map(gGpu.cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            return;
        }
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        gGpu.context->Unmap(gGpu.cbuffer.Get(), 0);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(overlayW);
        vp.Height = static_cast<float>(overlayH);
        vp.MaxDepth = 1.0f;

        ID3D11RenderTargetView* rtvPtr = rtv.Get();
        ID3D11Buffer* cbPtr = gGpu.cbuffer.Get();
        ID3D11ShaderResourceView* srvPtr = snapSrv.Get();
        ID3D11SamplerState* sampPtr = gGpu.sampler.Get();
        const float blendFactor[4] = {0, 0, 0, 0};

        gGpu.context->RSSetViewports(1, &vp);
        gGpu.context->OMSetRenderTargets(1, &rtvPtr, nullptr);
        gGpu.context->OMSetBlendState(gGpu.blendState.Get(), blendFactor, 0xFFFFFFFFu);
        gGpu.context->IASetInputLayout(nullptr);
        gGpu.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        gGpu.context->VSSetShader(gGpu.vs.Get(), nullptr, 0);
        gGpu.context->PSSetShader(gGpu.ps.Get(), nullptr, 0);
        gGpu.context->PSSetConstantBuffers(0, 1, &cbPtr);
        gGpu.context->PSSetShaderResources(0, 1, &srvPtr);
        gGpu.context->PSSetSamplers(0, 1, &sampPtr);
        gGpu.context->Draw(3, 0);

        ID3D11RenderTargetView* nullRtv = nullptr;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        gGpu.context->OMSetRenderTargets(1, &nullRtv, nullptr);
        gGpu.context->PSSetShaderResources(0, 1, &nullSrv);

        const HRESULT hr = swapChain->Present(0, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            gGpu.Reset();
            return;
        }
        if (!dcompCommitted && gGpu.dcompDevice)
        {
            gGpu.dcompDevice->Commit();
            dcompCommitted = true;
        }
    }

    // `progress` is in [0, 1]: 0 = full window at sourceRect, 1 = fully sucked into targetRect.
    void RenderFrame(float progress)
    {
        if (!hwnd)
        {
            return;
        }

        progress = std::clamp(progress, 0.0f, 1.0f);

        const float srcL = static_cast<float>(sourceRect.left - overlayRect.left);
        const float srcT = static_cast<float>(sourceRect.top - overlayRect.top);
        const float srcR = static_cast<float>(sourceRect.right - overlayRect.left);
        const float srcB = static_cast<float>(sourceRect.bottom - overlayRect.top);

        const float dstL = static_cast<float>(targetRect.left - overlayRect.left);
        const float dstT = static_cast<float>(targetRect.top - overlayRect.top);
        const float dstR = static_cast<float>(targetRect.right - overlayRect.left);
        const float dstB = static_cast<float>(targetRect.bottom - overlayRect.top);

        // Fast-then-slow easing (先快后慢, EaseOutQuart) in playback direction:
        // minimize: progress 0 -> 1 starts fast and eases softly into the icon.
        // restore:  progress 1 -> 0 starts fast out of the icon and eases softly to rest.
        const float playT = reverse ? (1.0f - progress) : progress;
        const float easedPlay = EaseOutQuart(playT);
        const float eased = reverse ? (1.0f - easedPlay) : easedPlay;
        const float easedDeriv = EaseOutQuartDeriv(playT); // peaks at 4.0 at launch, 0 at rest

        const float pinchPhase = SmootherStep(eased / 0.44f);
        const float nearPhase = SmootherStep(eased / 0.58f);
        const float farPhase = SmootherStep((eased - 0.18f) / 0.82f);

        // Actual instantaneous phase velocities (d(phase)/d(playT)), scaled by
        // 1/duration so the fast start gets smooth directional blur and the
        // slow landing settles razor-sharp.
        const float invDur = static_cast<float>(0.42 / durationSec);
        const float nearVel = (SmootherStepDeriv(eased / 0.58f) / 0.58f) * easedDeriv * invDur;
        const float farVel = (SmootherStepDeriv((eased - 0.18f) / 0.82f) / 0.82f) * easedDeriv * invDur;
        const float alpha = reverse
            ? (SmoothStep(playT / 0.16f) * (1.0f - SmoothStep((playT - 0.72f) / 0.28f)))
            : (1.0f - SmoothStep((eased - 0.76f) / 0.24f));

        if (useGpu)
        {
            RenderFrameGpu(srcL, srcT, srcR, srcB, dstL, dstT, dstR, dstB,
                           pinchPhase, nearPhase, farPhase, alpha, nearVel, farVel);
            return;
        }

        if (!surfaceBits || !surfaceDc || snapPixels.empty())
        {
            return;
        }

        // Only clear the rows dirtied by the previous frame.
        if (lastDirtyYMin <= lastDirtyYMax)
        {
            const int clearY0 = (std::max)(0, lastDirtyYMin);
            const int clearY1 = (std::min)(overlayH - 1, lastDirtyYMax);
            if (clearY0 <= clearY1)
            {
                std::memset(
                    surfaceBits + static_cast<size_t>(clearY0) * overlayW,
                    0,
                    static_cast<size_t>(clearY1 - clearY0 + 1) * static_cast<size_t>(overlayW) * 4);
            }
        }
        else
        {
            std::memset(surfaceBits, 0,
                        static_cast<size_t>(overlayW) * static_cast<size_t>(overlayH) * 4);
        }
        lastDirtyYMin = overlayH;
        lastDirtyYMax = -1;

        const bool largeOverlay = (static_cast<int64_t>(overlayW) * overlayH) > 2'000'000;
        const uint32_t* src = snapPixels.data();
        const bool verticalDock = (edge == DockEdge::Left || edge == DockEdge::Right);

        if (!verticalDock)
        {
            const bool toBottom = (edge == DockEdge::Bottom);
            const float targetY = toBottom ? dstT : dstB;
            const float startNearY = toBottom ? srcB : srcT;
            const float startFarY = toBottom ? srcT : srcB;

            const float curNearY = startNearY + (targetY - startNearY) * nearPhase;
            const float curFarY = startFarY + (targetY - startFarY) * farPhase;

            const float topY = (std::min)(curNearY, curFarY);
            const float botY = (std::max)(curNearY, curFarY);
            const float spanY = botY - topY;
            if (spanY >= 1.0f)
            {
                const int yStart = (std::max)(0, static_cast<int>(std::floor(topY)));
                const int yEnd = (std::min)(overlayH - 1, static_cast<int>(std::ceil(botY)));
                lastDirtyYMin = yStart;
                lastDirtyYMax = yEnd;
                const float totalTravel = (std::max)(1.0f, std::fabs(targetY - startFarY));

                for (int y = yStart; y <= yEnd; ++y)
                {
                    const float fyScreen = static_cast<float>(y) + 0.5f;
                    const float uRaw = std::clamp((fyScreen - topY) / spanY, 0.0f, 1.0f);
                    const float uFromFar = toBottom ? uRaw : (1.0f - uRaw);

                    // Top/bottom sub-pixel AA coverage.
                    float rowAlpha = alpha;
                    if (y == yStart)
                    {
                        rowAlpha *= std::clamp(static_cast<float>(y + 1) - topY, 0.0f, 1.0f);
                    }
                    else if (y == yEnd)
                    {
                        rowAlpha *= std::clamp(botY - static_cast<float>(y), 0.0f, 1.0f);
                    }
                    if (rowAlpha <= 0.002f)
                    {
                        continue;
                    }

                    const float distFromFar = std::fabs(fyScreen - startFarY);
                    const float funnelT = std::clamp(distFromFar / totalTravel, 0.0f, 1.0f);
                    const float wallMix = (std::max)(
                        CosineS(funnelT) * pinchPhase,
                        farPhase * (0.45f + 0.55f * uFromFar));

                    const float xL = srcL + (dstL - srcL) * wallMix;
                    const float xR = srcR + (dstR - srcR) * wallMix;
                    const float rowW = xR - xL;
                    if (rowW < 0.75f)
                    {
                        continue;
                    }

                    // Per-row physical velocity: early on the dock-facing edge
                    // moves fastest; later the far edge accelerates down.
                    const float rowVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
                    const float blurRadius = std::clamp(rowVel * 4.2f, 0.0f, 22.0f);

                    const int xStart = (std::max)(0, static_cast<int>(std::floor(xL)));
                    const int xEnd = (std::min)(overlayW - 1, static_cast<int>(std::ceil(xR)));
                    const float vCenter = uRaw * static_cast<float>(snapH - 1);
                    const float invRowW = static_cast<float>(snapW - 1) / rowW;
                    uint32_t* dstRow = surfaceBits + static_cast<size_t>(y) * overlayW;

                    for (int x = xStart; x <= xEnd; ++x)
                    {
                        float cov = rowAlpha;
                        if (x == xStart)
                        {
                            cov *= std::clamp(static_cast<float>(x + 1) - xL, 0.0f, 1.0f);
                        }
                        else if (x == xEnd)
                        {
                            cov *= std::clamp(xR - static_cast<float>(x), 0.0f, 1.0f);
                        }
                        if (cov <= 0.002f)
                        {
                            continue;
                        }

                        const float fx = (static_cast<float>(x) + 0.5f - xL) * invRowW;
                        float b = 0.0f, g = 0.0f, r = 0.0f;
                        if (!largeOverlay && blurRadius > 3.5f)
                        {
                            // 5-tap Gaussian directional motion blur at high speed.
                            const float s1 = blurRadius * 0.5f;
                            const float s2 = blurRadius;
                            float b0, g0, r0, b1, g1, r1, b2, g2, r2, b3, g3, r3, b4, g4, r4;
                            SampleBilinear(src, snapW, snapH, fx, vCenter - s2, b0, g0, r0);
                            SampleBilinear(src, snapW, snapH, fx, vCenter - s1, b1, g1, r1);
                            SampleBilinear(src, snapW, snapH, fx, vCenter,      b2, g2, r2);
                            SampleBilinear(src, snapW, snapH, fx, vCenter + s1, b3, g3, r3);
                            SampleBilinear(src, snapW, snapH, fx, vCenter + s2, b4, g4, r4);
                            b = 0.10f * b0 + 0.22f * b1 + 0.36f * b2 + 0.22f * b3 + 0.10f * b4;
                            g = 0.10f * g0 + 0.22f * g1 + 0.36f * g2 + 0.22f * g3 + 0.10f * g4;
                            r = 0.10f * r0 + 0.22f * r1 + 0.36f * r2 + 0.22f * r3 + 0.10f * r4;
                        }
                        else if (!largeOverlay && blurRadius > 0.6f)
                        {
                            // 3-tap soft blur at moderate speed.
                            float b0, g0, r0, b1, g1, r1, b2, g2, r2;
                            SampleBilinear(src, snapW, snapH, fx, vCenter - blurRadius, b0, g0, r0);
                            SampleBilinear(src, snapW, snapH, fx, vCenter,              b1, g1, r1);
                            SampleBilinear(src, snapW, snapH, fx, vCenter + blurRadius, b2, g2, r2);
                            b = 0.25f * b0 + 0.50f * b1 + 0.25f * b2;
                            g = 0.25f * g0 + 0.50f * g1 + 0.25f * g2;
                            r = 0.25f * r0 + 0.50f * r1 + 0.25f * r2;
                        }
                        else
                        {
                            SampleBilinear(src, snapW, snapH, fx, vCenter, b, g, r);
                        }
                        dstRow[x] = PackPremulBgra(b, g, r, cov);
                    }
                }
            }
        }
        else
        {
            const bool toRight = (edge == DockEdge::Right);
            const float targetX = toRight ? dstL : dstR;
            const float startNearX = toRight ? srcR : srcL;
            const float startFarX = toRight ? srcL : srcR;

            const float curNearX = startNearX + (targetX - startNearX) * nearPhase;
            const float curFarX = startFarX + (targetX - startFarX) * farPhase;

            const float leftX = (std::min)(curNearX, curFarX);
            const float rightX = (std::max)(curNearX, curFarX);
            const float spanX = rightX - leftX;
            if (spanX >= 1.0f)
            {
                const int xStart = (std::max)(0, static_cast<int>(std::floor(leftX)));
                const int xEnd = (std::min)(overlayW - 1, static_cast<int>(std::ceil(rightX)));
                const float totalTravel = (std::max)(1.0f, std::fabs(targetX - startFarX));

                for (int x = xStart; x <= xEnd; ++x)
                {
                    const float fxScreen = static_cast<float>(x) + 0.5f;
                    const float uRaw = std::clamp((fxScreen - leftX) / spanX, 0.0f, 1.0f);
                    const float uFromFar = toRight ? uRaw : (1.0f - uRaw);

                    float colAlpha = alpha;
                    if (x == xStart)
                    {
                        colAlpha *= std::clamp(static_cast<float>(x + 1) - leftX, 0.0f, 1.0f);
                    }
                    else if (x == xEnd)
                    {
                        colAlpha *= std::clamp(rightX - static_cast<float>(x), 0.0f, 1.0f);
                    }
                    if (colAlpha <= 0.002f)
                    {
                        continue;
                    }

                    const float distFromFar = std::fabs(fxScreen - startFarX);
                    const float funnelT = std::clamp(distFromFar / totalTravel, 0.0f, 1.0f);
                    const float wallMix = (std::max)(
                        CosineS(funnelT) * pinchPhase,
                        farPhase * (0.45f + 0.55f * uFromFar));

                    const float yT = srcT + (dstT - srcT) * wallMix;
                    const float yB = srcB + (dstB - srcB) * wallMix;
                    const float colH = yB - yT;
                    if (colH < 0.75f)
                    {
                        continue;
                    }

                    const float colVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
                    const float blurRadius = std::clamp(colVel * 4.2f, 0.0f, 22.0f);

                    const int yStart = (std::max)(0, static_cast<int>(std::floor(yT)));
                    const int yEnd = (std::min)(overlayH - 1, static_cast<int>(std::ceil(yB)));
                    lastDirtyYMin = (std::min)(lastDirtyYMin, yStart);
                    lastDirtyYMax = (std::max)(lastDirtyYMax, yEnd);
                    const float uCenter = uRaw * static_cast<float>(snapW - 1);
                    const float invColH = static_cast<float>(snapH - 1) / colH;

                    for (int y = yStart; y <= yEnd; ++y)
                    {
                        float cov = colAlpha;
                        if (y == yStart)
                        {
                            cov *= std::clamp(static_cast<float>(y + 1) - yT, 0.0f, 1.0f);
                        }
                        else if (y == yEnd)
                        {
                            cov *= std::clamp(yB - static_cast<float>(y), 0.0f, 1.0f);
                        }
                        if (cov <= 0.002f)
                        {
                            continue;
                        }

                        const float fy = (static_cast<float>(y) + 0.5f - yT) * invColH;
                        float b = 0.0f, g = 0.0f, r = 0.0f;
                        if (!largeOverlay && blurRadius > 3.5f)
                        {
                            const float s1 = blurRadius * 0.5f;
                            const float s2 = blurRadius;
                            float b0, g0, r0, b1, g1, r1, b2, g2, r2, b3, g3, r3, b4, g4, r4;
                            SampleBilinear(src, snapW, snapH, uCenter - s2, fy, b0, g0, r0);
                            SampleBilinear(src, snapW, snapH, uCenter - s1, fy, b1, g1, r1);
                            SampleBilinear(src, snapW, snapH, uCenter,      fy, b2, g2, r2);
                            SampleBilinear(src, snapW, snapH, uCenter + s1, fy, b3, g3, r3);
                            SampleBilinear(src, snapW, snapH, uCenter + s2, fy, b4, g4, r4);
                            b = 0.10f * b0 + 0.22f * b1 + 0.36f * b2 + 0.22f * b3 + 0.10f * b4;
                            g = 0.10f * g0 + 0.22f * g1 + 0.36f * g2 + 0.22f * g3 + 0.10f * g4;
                            r = 0.10f * r0 + 0.22f * r1 + 0.36f * r2 + 0.22f * r3 + 0.10f * r4;
                        }
                        else if (!largeOverlay && blurRadius > 0.6f)
                        {
                            float b0, g0, r0, b1, g1, r1, b2, g2, r2;
                            SampleBilinear(src, snapW, snapH, uCenter - blurRadius, fy, b0, g0, r0);
                            SampleBilinear(src, snapW, snapH, uCenter,              fy, b1, g1, r1);
                            SampleBilinear(src, snapW, snapH, uCenter + blurRadius, fy, b2, g2, r2);
                            b = 0.25f * b0 + 0.50f * b1 + 0.25f * b2;
                            g = 0.25f * g0 + 0.50f * g1 + 0.25f * g2;
                            r = 0.25f * r0 + 0.50f * r1 + 0.25f * r2;
                        }
                        else
                        {
                            SampleBilinear(src, snapW, snapH, uCenter, fy, b, g, r);
                        }
                        surfaceBits[static_cast<size_t>(y) * overlayW + x] =
                            PackPremulBgra(b, g, r, cov);
                    }
                }
            }
        }

        POINT ptDst{overlayRect.left, overlayRect.top};
        SIZE sz{overlayW, overlayH};
        POINT ptSrc{0, 0};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        HDC screen = GetDC(nullptr);
        UpdateLayeredWindow(hwnd, screen, &ptDst, &sz, surfaceDc, &ptSrc, 0, &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screen);
    }
};

LRESULT CALLBACK GenieWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* session = reinterpret_cast<GenieSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == WM_NCHITTEST)
    {
        return HTTRANSPARENT;
    }
    if (msg == WM_ERASEBKGND)
    {
        return 1;
    }
    if (msg == WM_TIMER && wParam == kGenieTimerId && session)
    {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - session->startedAt).count();
        const float t = static_cast<float>(elapsed / session->durationSec);
        if (session->reverse && !session->revealed && t >= 0.42f && session->onRevealWindow)
        {
            session->revealed = true;
            session->onRevealWindow();
        }
        if (t >= 1.0f)
        {
            if (session->reverse && !session->revealed && session->onRevealWindow)
            {
                session->revealed = true;
                session->onRevealWindow();
            }
            KillTimer(hwnd, kGenieTimerId);
            DestroyWindow(hwnd);
            return 0;
        }
        const float progress = session->reverse ? (1.0f - t) : t;
        session->RenderFrame(progress);
        return 0;
    }
    if (msg == WM_NCDESTROY && session)
    {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete session;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnsureGenieClass(HINSTANCE instance)
{
    static bool registered = false;
    if (registered)
    {
        return;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = GenieWndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kGenieClass;
    RegisterClassExW(&wc);
    registered = true;
}

bool StartGenieSession(HINSTANCE instance,
                       const RECT& srcRect,
                       const RECT& iconScreenRect,
                       DockEdge dockEdge,
                       int snapW,
                       int snapH,
                       std::vector<uint32_t> pixels,
                       bool reverse,
                       std::function<void()> onRevealWindow,
                       HWND minimizeAfterShow = nullptr)
{
    if (!instance || pixels.empty() || snapW <= 0 || snapH <= 0)
    {
        return false;
    }

    EnsureGenieClass(instance);

    auto session = std::make_unique<GenieSession>();
    session->sourceRect = srcRect;
    session->targetRect = iconScreenRect;
    session->edge = dockEdge;
    session->reverse = reverse;
    session->durationSec = reverse ? kRestoreDurationSec : kMinimizeDurationSec;
    session->onRevealWindow = std::move(onRevealWindow);
    session->snapW = snapW;
    session->snapH = snapH;
    session->snapPixels = std::move(pixels);

    session->overlayRect.left = (std::min)(srcRect.left, iconScreenRect.left) - 4;
    session->overlayRect.top = (std::min)(srcRect.top, iconScreenRect.top) - 4;
    session->overlayRect.right = (std::max)(srcRect.right, iconScreenRect.right) + 4;
    session->overlayRect.bottom = (std::max)(srcRect.bottom, iconScreenRect.bottom) + 4;

    const int ovW = session->overlayRect.right - session->overlayRect.left;
    const int ovH = session->overlayRect.bottom - session->overlayRect.top;
    if (ovW <= 0 || ovH <= 0)
    {
        return false;
    }
    session->overlayW = ovW;
    session->overlayH = ovH;

    // Prefer GPU (D3D11 + DirectComposition) for silky 4K performance.
    const bool tryGpu = (ovW <= 8192 && ovH <= 8192 && gGpu.EnsureInitialized());
    HWND hwnd = nullptr;
    GenieSession* rawSession = nullptr;

    if (tryGpu)
    {
        rawSession = session.release();
        hwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW
                | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kGenieClass,
            L"",
            WS_POPUP,
            rawSession->overlayRect.left,
            rawSession->overlayRect.top,
            ovW,
            ovH,
            nullptr,
            nullptr,
            instance,
            rawSession);
        if (hwnd)
        {
            if (!rawSession->InitGpu(hwnd))
            {
                // GPU swapchain/DComp init failed; recover session and fall back to CPU.
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                DestroyWindow(hwnd);
                hwnd = nullptr;
                session.reset(rawSession);
                rawSession = nullptr;
                session->Cleanup();
            }
        }
        else
        {
            session.reset(rawSession);
            rawSession = nullptr;
        }
    }

    if (!hwnd)
    {
        BITMAPINFO ovInfo{};
        ovInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        ovInfo.bmiHeader.biWidth = ovW;
        ovInfo.bmiHeader.biHeight = -ovH;
        ovInfo.bmiHeader.biPlanes = 1;
        ovInfo.bmiHeader.biBitCount = 32;
        ovInfo.bmiHeader.biCompression = BI_RGB;
        void* ovBits = nullptr;
        session->surfaceDc = CreateCompatibleDC(nullptr);
        session->surfaceBitmap = CreateDIBSection(nullptr, &ovInfo, DIB_RGB_COLORS, &ovBits, nullptr, 0);
        if (!session->surfaceDc || !session->surfaceBitmap || !ovBits)
        {
            return false;
        }
        session->surfaceOld = SelectObject(session->surfaceDc, session->surfaceBitmap);
        session->surfaceBits = static_cast<uint32_t*>(ovBits);

        rawSession = session.release();
        hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW
                | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kGenieClass,
            L"",
            WS_POPUP,
            rawSession->overlayRect.left,
            rawSession->overlayRect.top,
            ovW,
            ovH,
            nullptr,
            nullptr,
            instance,
            rawSession);
        if (!hwnd)
        {
            delete rawSession;
            return false;
        }
    }

    rawSession->hwnd = hwnd;
    rawSession->startedAt = std::chrono::steady_clock::now();
    // Push the first rendered frame BEFORE showing the overlay so the very first
    // composited frame is already filled (zero empty-window flash).
    rawSession->RenderFrame(reverse ? 0.96f : (minimizeAfterShow ? 0.0f : 0.04f));
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    if (minimizeAfterShow && IsWindow(minimizeAfterShow))
    {
        // Now that the opaque Genie overlay covers the window on screen,
        // minimize the real window underneath so the desktop never flashes.
        ShowWindowAsync(minimizeAfterShow, SW_MINIMIZE);
    }
    SetTimer(hwnd, kGenieTimerId, 8, nullptr);
    return true;
}

std::atomic<bool> gCaptureWorkerBusy{false};

struct BgCaptureRequest
{
    HWND hwnd = nullptr;
    RECT rect{};
};

DWORD WINAPI BgCaptureWorker(LPVOID param)
{
    std::unique_ptr<BgCaptureRequest> req(static_cast<BgCaptureRequest*>(param));
    struct BusyReset { ~BusyReset() { gCaptureWorkerBusy.store(false, std::memory_order_release); } } reset;

    if (!req || !req->hwnd || !IsWindow(req->hwnd) || IsIconic(req->hwnd))
    {
        return 0;
    }

    int w = 0;
    int h = 0;
    std::vector<uint32_t> pixels;
    if (!CaptureBitmapToPixels(req->hwnd, req->rect, w, h, pixels))
    {
        return 0;
    }

    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(gCacheMutex);
    gCache.erase(
        std::remove_if(gCache.begin(), gCache.end(),
                       [target = req->hwnd](const CachedSnapshot& s)
                       {
                           return s.hwnd == target || !IsWindow(s.hwnd);
                       }),
        gCache.end());
    while (gCache.size() >= kMaxCachedSnapshots)
    {
        gCache.pop_front();
    }
    CachedSnapshot snap;
    snap.hwnd = req->hwnd;
    snap.rect = req->rect;
    snap.width = w;
    snap.height = h;
    snap.pixels = std::move(pixels);
    snap.capturedAt = now;
    gCache.push_back(std::move(snap));
    return 0;
}

} // namespace

void GenieEffect::CaptureWindow(HWND hwnd)
{
    RECT rect{};
    if (!QueryVisibleWindowRect(hwnd, rect))
    {
        return;
    }

    // Refresh cached UIA minimize-button rect for custom-titlebar apps
    // (runs safely on a background worker, outside WH_MOUSE_LL).
    RefreshCachedUiaMinButton(hwnd, rect);

    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(gCacheMutex);
        for (const auto& entry : gCache)
        {
            if (entry.hwnd == hwnd && (now - entry.capturedAt) < kBgCaptureFreshMs
                && EqualRect(&entry.rect, &rect))
            {
                return;
            }
        }
    }

    // Run periodic 4K window snapshot on a background worker so the Dock UI
    // thread never stalls during PollProcesses().
    bool expected = false;
    if (!gCaptureWorkerBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    auto* req = new (std::nothrow) BgCaptureRequest{hwnd, rect};
    if (!req || !QueueUserWorkItem(BgCaptureWorker, req, WT_EXECUTEDEFAULT))
    {
        delete req;
        gCaptureWorkerBusy.store(false, std::memory_order_release);
    }
}

void GenieEffect::ClearCache()
{
    std::lock_guard<std::mutex> lock(gCacheMutex);
    gCache.clear();
}

void GenieEffect::SetSystemMinimizeAnimation(bool enabled)
{
    if (!gSavedMinAnimValid)
    {
        ANIMATIONINFO current{};
        current.cbSize = sizeof(current);
        if (SystemParametersInfoW(SPI_GETANIMATION, sizeof(current), &current, 0))
        {
            gSavedMinAnim = current.iMinAnimate;
            gSavedMinAnimValid = true;
        }
    }

    ANIMATIONINFO ai{};
    ai.cbSize = sizeof(ai);
    ai.iMinAnimate = enabled ? 1 : 0;
    SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
}

void GenieEffect::RestoreSystemMinimizeAnimation()
{
    if (!gSavedMinAnimValid)
    {
        return;
    }
    ANIMATIONINFO ai{};
    ai.cbSize = sizeof(ai);
    ai.iMinAnimate = gSavedMinAnim;
    SystemParametersInfoW(SPI_SETANIMATION, sizeof(ai), &ai, 0);
}

void GenieEffect::SetMinimizeInterceptHook(bool enabled,
                                           HWND notifyWindow,
                                           UINT notifyMessage)
{
    if (!enabled)
    {
        if (gMouseHook)
        {
            UnhookWindowsHookEx(gMouseHook);
            gMouseHook = nullptr;
        }
        gHookNotifyWindow = nullptr;
        gHookNotifyMsg = 0;
        gArmedMinHwnd = nullptr;
        {
            std::lock_guard<std::mutex> lock(gMinBtnMutex);
            gCachedMinBtn = {};
        }
        return;
    }

    gHookNotifyWindow = notifyWindow;
    gHookNotifyMsg = notifyMessage;
    if (!gMouseHook)
    {
        gMouseHook = SetWindowsHookExW(
            WH_MOUSE_LL, GenieMouseHookProc, GetModuleHandleW(nullptr), 0);
    }
}

bool GenieEffect::WasRecentlyIntercepted(HWND hwnd)
{
    return hwnd && hwnd == gLastInterceptedHwnd
        && (GetTickCount64() - gLastInterceptedAt) < 700;
}

void GenieEffect::PlayMinimize(HINSTANCE instance,
                               HWND targetWindow,
                               const RECT& iconScreenRect,
                               DockEdge dockEdge,
                               bool minimizeAfterOverlay)
{
    if (!instance || !targetWindow || !IsWindow(targetWindow))
    {
        return;
    }

    RECT srcRect{};
    int snapW = 0;
    int snapH = 0;
    std::vector<uint32_t> pixels;

    // When we intercepted the click before Windows minimized the window,
    // the window is still 100% visible on screen — capture an exact live frame
    // right now so there is zero staleness and zero flash!
    if (minimizeAfterOverlay && QueryVisibleWindowRect(targetWindow, srcRect))
    {
        CaptureBitmapToPixels(targetWindow, srcRect, snapW, snapH, pixels);
        if (!pixels.empty())
        {
            std::lock_guard<std::mutex> lock(gCacheMutex);
            gCache.erase(
                std::remove_if(gCache.begin(), gCache.end(),
                               [targetWindow](const CachedSnapshot& s)
                               {
                                   return s.hwnd == targetWindow || !IsWindow(s.hwnd);
                               }),
                gCache.end());
            while (gCache.size() >= kMaxCachedSnapshots)
            {
                gCache.pop_front();
            }
            CachedSnapshot snap;
            snap.hwnd = targetWindow;
            snap.rect = srcRect;
            snap.width = snapW;
            snap.height = snapH;
            snap.pixels = pixels;
            snap.capturedAt = GetTickCount64();
            gCache.push_back(std::move(snap));
        }
    }

    // Otherwise (or if live capture failed), prefer the pre-captured cache.
    if (pixels.empty())
    {
        std::lock_guard<std::mutex> lock(gCacheMutex);
        for (auto it = gCache.rbegin(); it != gCache.rend(); ++it)
        {
            if (it->hwnd == targetWindow && !it->pixels.empty())
            {
                srcRect = it->rect;
                snapW = it->width;
                snapH = it->height;
                pixels = it->pixels;
                break;
            }
        }
    }

    // Fallback to live PrintWindow capture (never BitBlt from screenDc here
    // because Windows may have already hidden the minimizing window).
    if (pixels.empty() && QueryVisibleWindowRect(targetWindow, srcRect))
    {
        CaptureBitmapToPixels(targetWindow, srcRect, snapW, snapH, pixels, false);
    }

    if (!StartGenieSession(instance, srcRect, iconScreenRect, dockEdge,
                           snapW, snapH, std::move(pixels), false, {},
                           minimizeAfterOverlay ? targetWindow : nullptr))
    {
        // Never leave a window un-minimized if overlay creation failed.
        if (minimizeAfterOverlay)
        {
            ShowWindowAsync(targetWindow, SW_MINIMIZE);
        }
    }
}

bool GenieEffect::PlayRestore(HINSTANCE instance,
                              HWND targetWindow,
                              const RECT& iconScreenRect,
                              DockEdge dockEdge,
                              std::function<void()> onRevealWindow)
{
    if (!instance || !targetWindow || !IsWindow(targetWindow))
    {
        return false;
    }

    RECT srcRect{};
    int snapW = 0;
    int snapH = 0;
    std::vector<uint32_t> pixels;
    {
        std::lock_guard<std::mutex> lock(gCacheMutex);
        for (auto it = gCache.rbegin(); it != gCache.rend(); ++it)
        {
            if (it->hwnd == targetWindow && !it->pixels.empty())
            {
                srcRect = it->rect;
                snapW = it->width;
                snapH = it->height;
                pixels = it->pixels;
                break;
            }
        }
    }

    if (pixels.empty())
    {
        return false;
    }

    return StartGenieSession(instance, srcRect, iconScreenRect, dockEdge,
                             snapW, snapH, std::move(pixels), true,
                             std::move(onRevealWindow));
}

} // namespace ld
