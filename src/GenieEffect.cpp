#include "GenieEffect.h"
#include "Utils.h"

#include <d3d11.h>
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
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace ld
{

namespace
{

constexpr wchar_t kGenieClass[] = L"LightDock_GenieOverlay";
constexpr UINT kGenieMsgReveal = WM_APP + 101;
constexpr UINT kGenieMsgFinish = WM_APP + 102;
constexpr UINT kGenieMsgCpuTick = WM_APP + 103;
constexpr double kMinimizeDurationSec = 0.92;
constexpr double kRestoreDurationSec = 0.62;
constexpr size_t kMaxCachedSnapshots = 8;
constexpr int kMaxSnapDim = 1440;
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

constexpr int kSearchHotkeyRegisteredId = 0x4C44484B; // 'LDHK'
constexpr UINT kHookThreadSyncMsg = WM_APP + 41;
constexpr UINT kHookThreadQuitMsg = WM_APP + 42;

struct CachedMinButton
{
    HWND hwnd = nullptr;
    int winW = 0;
    int winH = 0;
    int relRightLeft = 0;  // winRect.right - btnRect.left
    int relRightRight = 0; // winRect.right - btnRect.right
    int relTop = 0;        // btnRect.top - winRect.top
    int relBottom = 0;     // btnRect.bottom - winRect.top
    bool hasBtn = false;
};
constexpr size_t kMaxMinBtnCache = 64;
std::mutex gMinBtnMutex;
std::deque<CachedMinButton> gMinBtnCache;
std::atomic<bool> gUiaWorkerBusy{false};

struct ParsedSearchHotkey
{
    bool valid = false;
    bool needWin = false;
    bool needCtrl = false;
    bool needAlt = false;
    bool needShift = false;
    UINT vk = 0;
};

ParsedSearchHotkey ParseSearchHotkeyString(const std::wstring& raw)
{
    ParsedSearchHotkey hk;
    if (raw.empty())
    {
        return hk;
    }
    size_t start = 0;
    while (start < raw.size())
    {
        const size_t plus = raw.find(L'+', start);
        std::wstring tok = (plus == std::wstring::npos)
            ? raw.substr(start) : raw.substr(start, plus - start);
        start = (plus == std::wstring::npos) ? raw.size() : plus + 1;
        while (!tok.empty() && tok.front() == L' ') tok.erase(tok.begin());
        while (!tok.empty() && tok.back() == L' ') tok.pop_back();
        if (tok.empty()) continue;

        if (EqualsIgnoreCase(tok, L"Win")) hk.needWin = true;
        else if (EqualsIgnoreCase(tok, L"Ctrl")) hk.needCtrl = true;
        else if (EqualsIgnoreCase(tok, L"Alt")) hk.needAlt = true;
        else if (EqualsIgnoreCase(tok, L"Shift")) hk.needShift = true;
        else if (EqualsIgnoreCase(tok, L"Space")) hk.vk = VK_SPACE;
        else if (EqualsIgnoreCase(tok, L"Tab")) hk.vk = VK_TAB;
        else if (EqualsIgnoreCase(tok, L"Enter")) hk.vk = VK_RETURN;
        else if (tok.size() == 1)
        {
            const wchar_t c = static_cast<wchar_t>(towupper(tok[0]));
            if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9'))
            {
                hk.vk = static_cast<UINT>(c);
            }
        }
        else if ((tok[0] == L'F' || tok[0] == L'f') && tok.size() <= 3)
        {
            const int n = _wtoi(tok.c_str() + 1);
            if (n >= 1 && n <= 12) hk.vk = static_cast<UINT>(VK_F1 + n - 1);
        }
    }
    hk.valid = (hk.vk != 0) && (hk.needWin || hk.needCtrl || hk.needAlt || hk.needShift);
    return hk;
}

struct HookThreadState
{
    std::mutex mutex;
    HANDLE thread = nullptr;
    DWORD threadId = 0;
    HANDLE readyEvent = nullptr;

    bool wantMouseHook = false;
    HWND mouseNotifyHwnd = nullptr;
    UINT mouseNotifyMsg = 0;

    bool wantKeyHook = false;
    HWND keyNotifyHwnd = nullptr;
    UINT keyNotifyMsg = 0;
    ParsedSearchHotkey hotkey{};

    bool hotkeyRegisteredWithOs = false;
    HWND hotkeyOsOwner = nullptr;
};

HookThreadState gHooks;
HHOOK gThreadMouseHook = nullptr;
HHOOK gThreadKeyHook = nullptr;
std::atomic<HWND> gFastMouseNotifyHwnd{nullptr};
std::atomic<UINT> gFastMouseNotifyMsg{0};
std::atomic<HWND> gLastInterceptedHwndAtom{nullptr};
std::atomic<ULONGLONG> gLastInterceptedAtAtom{0};
HWND gHookThreadArmedMinHwnd = nullptr;
bool gHookThreadWinUsed = false;

struct UiaQueryRequest
{
    HWND root = nullptr;
    RECT winRect{};
};

bool SearchTitlebarMinButtonBounded(IUIAutomationTreeWalker* walker,
                                    IUIAutomationElement* parent,
                                    const RECT& winRect,
                                    int depth,
                                    RECT& outRect)
{
    if (!walker || !parent || depth > 4)
    {
        return false;
    }

    ComPtr<IUIAutomationElement> child;
    if (FAILED(walker->GetFirstChildElement(parent, child.AddressOf())) || !child)
    {
        return false;
    }

    int siblingCount = 0;
    while (child && siblingCount < 32)
    {
        ++siblingCount;
        RECT br{};
        const bool hasRect = SUCCEEDED(child->get_CurrentBoundingRectangle(&br))
            && br.right > br.left && br.bottom > br.top;

        // Prune any subtree completely below the top 110 px titlebar band.
        if (!hasRect || br.top <= winRect.top + 110)
        {
            CONTROLTYPEID ctrlType = 0;
            if (hasRect && SUCCEEDED(child->get_CurrentControlType(&ctrlType))
                && ctrlType == UIA_ButtonControlTypeId)
            {
                const int bw = br.right - br.left;
                const int bh = br.bottom - br.top;
                if (bw >= 12 && bw <= 120 && bh >= 12 && bh <= 90
                    && br.top >= winRect.top - 8
                    && br.bottom <= winRect.top + 100
                    && br.left >= winRect.right - 360
                    && br.right <= winRect.right + 8)
                {
                    BSTR name = nullptr;
                    if (SUCCEEDED(child->get_CurrentName(&name)) && name)
                    {
                        const bool match = (wcscmp(name, L"最小化") == 0
                            || _wcsicmp(name, L"Minimize") == 0);
                        SysFreeString(name);
                        if (match)
                        {
                            outRect = br;
                            return true;
                        }
                    }
                }
            }
            else if (depth < 4)
            {
                if (SearchTitlebarMinButtonBounded(walker, child.Get(), winRect, depth + 1, outRect))
                {
                    return true;
                }
            }
        }

        ComPtr<IUIAutomationElement> next;
        if (FAILED(walker->GetNextSiblingElement(child.Get(), next.AddressOf())))
        {
            break;
        }
        child = std::move(next);
    }
    return false;
}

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
            ComPtr<IUIAutomationTreeWalker> walker;
            if (SUCCEEDED(uia->ElementFromHandle(req->root, winElem.AddressOf()))
                && winElem
                && SUCCEEDED(uia->get_ControlViewWalker(walker.AddressOf()))
                && walker)
            {
                foundBtn = SearchTitlebarMinButtonBounded(
                    walker.Get(), winElem.Get(), req->winRect, 1, foundRect);
            }
        }
    }

    if (SUCCEEDED(comHr))
    {
        CoUninitialize();
    }

    const int winW = req->winRect.right - req->winRect.left;
    const int winH = req->winRect.bottom - req->winRect.top;

    std::lock_guard<std::mutex> lock(gMinBtnMutex);
    gMinBtnCache.erase(
        std::remove_if(gMinBtnCache.begin(), gMinBtnCache.end(),
                       [root = req->root](const CachedMinButton& e)
                       {
                           return e.hwnd == root || !IsWindow(e.hwnd);
                       }),
        gMinBtnCache.end());
    while (gMinBtnCache.size() >= kMaxMinBtnCache)
    {
        gMinBtnCache.pop_front();
    }

    CachedMinButton entry{};
    entry.hwnd = req->root;
    entry.winW = winW;
    entry.winH = winH;
    entry.hasBtn = foundBtn;
    if (foundBtn)
    {
        entry.relRightLeft = req->winRect.right - foundRect.left;
        entry.relRightRight = req->winRect.right - foundRect.right;
        entry.relTop = foundRect.top - req->winRect.top;
        entry.relBottom = foundRect.bottom - req->winRect.top;
    }
    gMinBtnCache.push_back(entry);
    return 0;
}

// Schedules bounded shallow UIA lookup at most ONCE per (hwnd, windowSize).
void RefreshCachedUiaMinButton(HWND root, const RECT& winRect)
{
    if (!root || !IsWindow(root))
    {
        return;
    }

    const int winW = winRect.right - winRect.left;
    const int winH = winRect.bottom - winRect.top;
    if (winW <= 0 || winH <= 0)
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(gMinBtnMutex);
        for (const auto& entry : gMinBtnCache)
        {
            if (entry.hwnd == root && entry.winW == winW && entry.winH == winH)
            {
                return; // Both positive AND negative results are permanently cached for this size.
            }
        }
    }

    // Standard Win32 / Explorer / classic caption windows already answer
    // WM_NCHITTEST -> HTMINBUTTON; record negative UIA entry immediately with
    // zero COM / UIA calls.
    bool skipUia = false;
    wchar_t cls[64]{};
    if (GetClassNameW(root, cls, ARRAYSIZE(cls)) > 0)
    {
        if (wcscmp(cls, L"CabinetWClass") == 0
            || wcscmp(cls, L"ExploreWClass") == 0
            || wcscmp(cls, L"Notepad") == 0
            || wcscmp(cls, L"#32770") == 0
            || wcscmp(cls, L"ConsoleWindowClass") == 0)
        {
            skipUia = true;
        }
    }

    if (!skipUia)
    {
        TITLEBARINFO tbi{};
        tbi.cbSize = sizeof(tbi);
        const LONG_PTR style = GetWindowLongPtrW(root, GWL_STYLE);
        if ((style & WS_CAPTION) == WS_CAPTION
            && (style & WS_MINIMIZEBOX) != 0
            && GetTitleBarInfo(root, &tbi)
            && (tbi.rgstate[2] & (STATE_SYSTEM_INVISIBLE | STATE_SYSTEM_OFFSCREEN | STATE_SYSTEM_UNAVAILABLE)) == 0
            && tbi.rcTitleBar.bottom > tbi.rcTitleBar.top)
        {
            // Check whether WM_NCHITTEST at the standard minimize button spot returns HTMINBUTTON.
            // Chromium / Electron with custom captions still carry WS_CAPTION, so only skip UIA
            // when the OS non-client bar is actually present.
            const int probeX = tbi.rcTitleBar.right - 120;
            const int probeY = (tbi.rcTitleBar.top + tbi.rcTitleBar.bottom) / 2;
            DWORD_PTR hit = HTNOWHERE;
            if (probeX > tbi.rcTitleBar.left
                && SendMessageTimeoutW(root, WM_NCHITTEST, 0, MAKELPARAM(probeX, probeY),
                                       SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 10, &hit)
                && (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE || hit == HTCAPTION))
            {
                // Keep UIA fallback for custom-caption Chromium/Electron if probe didn't hit a button;
                // only skip immediately if it's pure classic Win32 non-client caption.
                if (hit == HTMINBUTTON)
                {
                    skipUia = true;
                }
            }
        }
    }

    if (skipUia)
    {
        std::lock_guard<std::mutex> lock(gMinBtnMutex);
        while (gMinBtnCache.size() >= kMaxMinBtnCache)
        {
            gMinBtnCache.pop_front();
        }
        CachedMinButton entry{};
        entry.hwnd = root;
        entry.winW = winW;
        entry.winH = winH;
        entry.hasBtn = false;
        gMinBtnCache.push_back(entry);
        return;
    }

    bool expected = false;
    if (!gUiaWorkerBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
    {
        return;
    }

    auto* req = new (std::nothrow) UiaQueryRequest{root, winRect};
    if (!req || !QueueUserWorkItem(UiaMinButtonWorker, req, WT_EXECUTEDEFAULT))
    {
        delete req;
        gUiaWorkerBusy.store(false, std::memory_order_release);
    }
}

bool IsPointOnMinButton(HWND root, HWND child, POINT pt, HWND dockNotifyHwnd)
{
    if (!root || !IsWindow(root) || IsIconic(root) || root == dockNotifyHwnd)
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

    // 1. Pure-memory cached UIA minimize button hit test (window-relative so
    //    moving the window keeps the cached button valid).
    {
        std::unique_lock<std::mutex> lock(gMinBtnMutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            for (const auto& entry : gMinBtnCache)
            {
                if (entry.hwnd == root && entry.hasBtn)
                {
                    RECT r{
                        wr.right - entry.relRightLeft - 2,
                        wr.top + entry.relTop - 2,
                        wr.right - entry.relRightRight + 2,
                        wr.top + entry.relBottom + 2,
                    };
                    if (PtInRect(&r, pt))
                    {
                        return true;
                    }
                    break;
                }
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
    // Fast-path: 99.99% of hook traffic is WM_MOUSEMOVE / wheel; exit in 2
    // integer instructions without touching memory or locks.
    if (code == HC_ACTION
        && (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP
            || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)
        && lParam)
    {
        const HWND notifyHwnd = gFastMouseNotifyHwnd.load(std::memory_order_relaxed);
        const UINT notifyMsg = gFastMouseNotifyMsg.load(std::memory_order_relaxed);
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        if (notifyHwnd && notifyMsg != 0 && (ms->flags & LLMHF_INJECTED) == 0)
        {
            if (wParam == WM_LBUTTONDOWN)
            {
                gHookThreadArmedMinHwnd = nullptr;
                HWND w = WindowFromPoint(ms->pt);
                HWND root = w ? GetAncestor(w, GA_ROOT) : nullptr;
                if (root && IsPointOnMinButton(root, w, ms->pt, notifyHwnd))
                {
                    gHookThreadArmedMinHwnd = root;
                    return 1; // swallow until mouse-up so real window stays visible
                }
                // Custom captions may expose neither UIA nor HTMINBUTTON.
                // Pass the click through and prepare a frame before mouse-up.
                RECT bounds{};
                if (root && root != notifyHwnd && GetWindowRect(root, &bounds)
                    && ms->pt.y <= bounds.top + 96 && ms->pt.x >= bounds.right - 340)
                {
                    PostMessageW(notifyHwnd, GenieEffect::kPrepareSnapshot,
                                 reinterpret_cast<WPARAM>(root), 0);
                }
            }
            else if (wParam == WM_LBUTTONUP && gHookThreadArmedMinHwnd)
            {
                HWND target = gHookThreadArmedMinHwnd;
                gHookThreadArmedMinHwnd = nullptr;
                HWND w = WindowFromPoint(ms->pt);
                if (IsPointOnMinButton(target, w, ms->pt, notifyHwnd))
                {
                    gLastInterceptedHwndAtom.store(target, std::memory_order_relaxed);
                    gLastInterceptedAtAtom.store(GetTickCount64(), std::memory_order_relaxed);
                    PostMessageW(notifyHwnd, notifyMsg,
                                 reinterpret_cast<WPARAM>(target), 0);
                }
                return 1; // swallow release
            }
            else
            {
                gHookThreadArmedMinHwnd = nullptr;
            }
        }
    }
    return CallNextHookEx(gThreadMouseHook, code, wParam, lParam);
}

LRESULT CALLBACK SearchKeyHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && lParam)
    {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if ((kb->flags & LLKHF_INJECTED) == 0)
        {
            const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

            if (isUp && gHookThreadWinUsed
                && (kb->vkCode == VK_LWIN || kb->vkCode == VK_RWIN))
            {
                gHookThreadWinUsed = false;
                keybd_event(0xE8, 0, 0, 0);
                keybd_event(0xE8, 0, KEYEVENTF_KEYUP, 0);
            }

            ParsedSearchHotkey hk{};
            HWND notifyHwnd = nullptr;
            UINT notifyMsg = 0;
            {
                std::lock_guard<std::mutex> lock(gHooks.mutex);
                hk = gHooks.hotkey;
                notifyHwnd = gHooks.keyNotifyHwnd;
                notifyMsg = gHooks.keyNotifyMsg;
            }

            if (isDown && hk.valid && notifyHwnd && kb->vkCode == hk.vk)
            {
                const bool winDown = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
                    || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

                if (winDown == hk.needWin
                    && ctrlDown == hk.needCtrl
                    && altDown == hk.needAlt
                    && shiftDown == hk.needShift)
                {
                    if (hk.needWin)
                    {
                        gHookThreadWinUsed = true;
                        keybd_event(0xE8, 0, 0, 0);
                        keybd_event(0xE8, 0, KEYEVENTF_KEYUP, 0);
                    }
                    PostMessageW(notifyHwnd, notifyMsg, 0, 0);
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(gThreadKeyHook, code, wParam, lParam);
}

void ApplyHooksOnHookThread()
{
    bool wantMouse = false;
    bool wantKey = false;
    {
        std::lock_guard<std::mutex> lock(gHooks.mutex);
        wantMouse = gHooks.wantMouseHook && gHooks.mouseNotifyHwnd && gHooks.mouseNotifyMsg != 0;
        wantKey = gHooks.wantKeyHook && gHooks.hotkey.valid && gHooks.keyNotifyHwnd;
        gFastMouseNotifyHwnd.store(wantMouse ? gHooks.mouseNotifyHwnd : nullptr,
                                   std::memory_order_relaxed);
        gFastMouseNotifyMsg.store(wantMouse ? gHooks.mouseNotifyMsg : 0,
                                  std::memory_order_relaxed);
    }

    HINSTANCE mod = GetModuleHandleW(nullptr);
    if (wantMouse && !gThreadMouseHook)
    {
        gThreadMouseHook = SetWindowsHookExW(WH_MOUSE_LL, GenieMouseHookProc, mod, 0);
    }
    else if (!wantMouse && gThreadMouseHook)
    {
        UnhookWindowsHookEx(gThreadMouseHook);
        gThreadMouseHook = nullptr;
        gHookThreadArmedMinHwnd = nullptr;
    }

    if (wantKey && !gThreadKeyHook)
    {
        gThreadKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, SearchKeyHookProc, mod, 0);
    }
    else if (!wantKey && gThreadKeyHook)
    {
        UnhookWindowsHookEx(gThreadKeyHook);
        gThreadKeyHook = nullptr;
        gHookThreadWinUsed = false;
    }
}

DWORD WINAPI DedicatedHookThreadProc(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Force win32k message queue creation before signaling readyEvent.
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    ApplyHooksOnHookThread();
    if (gHooks.readyEvent)
    {
        SetEvent(gHooks.readyEvent);
    }

    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (msg.message == kHookThreadSyncMsg)
        {
            ApplyHooksOnHookThread();
        }
        else if (msg.message == kHookThreadQuitMsg)
        {
            break;
        }
        else
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (gThreadMouseHook)
    {
        UnhookWindowsHookEx(gThreadMouseHook);
        gThreadMouseHook = nullptr;
    }
    if (gThreadKeyHook)
    {
        UnhookWindowsHookEx(gThreadKeyHook);
        gThreadKeyHook = nullptr;
    }
    gHookThreadArmedMinHwnd = nullptr;
    gHookThreadWinUsed = false;
    return 0;
}

void SyncDedicatedHookThread()
{
    HANDLE threadToJoin = nullptr;
    {
        std::lock_guard<std::mutex> lock(gHooks.mutex);
        const bool needThread =
            (gHooks.wantMouseHook && gHooks.mouseNotifyHwnd && gHooks.mouseNotifyMsg != 0)
            || (gHooks.wantKeyHook && gHooks.hotkey.valid && gHooks.keyNotifyHwnd);

        if (needThread)
        {
            if (!gHooks.thread)
            {
                if (!gHooks.readyEvent)
                {
                    gHooks.readyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                }
                DWORD tid = 0;
                HANDLE th = CreateThread(
                    nullptr, 65536, DedicatedHookThreadProc, nullptr,
                    STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
                if (th)
                {
                    gHooks.thread = th;
                    gHooks.threadId = tid;
                    if (gHooks.readyEvent)
                    {
                        WaitForSingleObject(gHooks.readyEvent, 1000);
                    }
                }
            }
            else if (gHooks.threadId != 0)
            {
                PostThreadMessageW(gHooks.threadId, kHookThreadSyncMsg, 0, 0);
            }
        }
        else if (gHooks.thread)
        {
            gFastMouseNotifyHwnd.store(nullptr, std::memory_order_relaxed);
            gFastMouseNotifyMsg.store(0, std::memory_order_relaxed);
            if (gHooks.threadId != 0)
            {
                PostThreadMessageW(gHooks.threadId, kHookThreadQuitMsg, 0, 0);
            }
            threadToJoin = gHooks.thread;
            gHooks.thread = nullptr;
            gHooks.threadId = 0;
        }
    }

    if (threadToJoin)
    {
        WaitForSingleObject(threadToJoin, 1000);
        CloseHandle(threadToJoin);
    }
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
                           bool allowScreenBlt = true, bool allowPrint = true)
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
    if (!rawDc || !rawBmp || !rawBits)
    {
        if (rawBmp) DeleteObject(rawBmp);
        if (rawDc) DeleteDC(rawDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    HGDIOBJ oldRaw = SelectObject(rawDc, rawBmp);
    int srcX = 0;
    int srcY = 0;
    BOOL captured = FALSE;

    // For the active foreground window (uncovered on screen), BitBlt directly
    // from the desktop DC at extRect — but ONLY when `allowScreenBlt` is true,
    // the window is uncloaked, and WindowFromPoint at its center confirms it is
    // actually composited on top (never grabbing a window behind it).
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

    if (canScreenBlt)
    {
        captured = BitBlt(rawDc, 0, 0, extW, extH,
                          screenDc, extRect.left, extRect.top, SRCCOPY);
    }

    if (!captured && allowPrint)
    {
        srcX = cropX;
        srcY = cropY;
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
                const uint32_t* row = px + static_cast<size_t>(srcY + y) * rawW + srcX;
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
    }

    if (!captured && canScreenBlt)
    {
        srcX = 0;
        srcY = 0;
        captured = BitBlt(rawDc, 0, 0, extW, extH,
                          screenDc, extRect.left, extRect.top, SRCCOPY);
    }

    bool ok = false;
    if (captured)
    {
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
        if (snapDc && snapBmp && snapBits)
        {
            HGDIOBJ oldSnap = SelectObject(snapDc, snapBmp);
            SetStretchBltMode(snapDc, HALFTONE);
            StretchBlt(snapDc, 0, 0, snapW, snapH,
                       rawDc, srcX, srcY, extW, extH, SRCCOPY);
            SelectObject(snapDc, oldSnap);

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
        if (snapBmp) DeleteObject(snapBmp);
        if (snapDc) DeleteDC(snapDc);
    }

    SelectObject(rawDc, oldRaw);
    DeleteObject(rawBmp);
    DeleteDC(rawDc);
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

// --- Hardware D3D11 + DirectComposition Strip-Mesh Genie Pipeline ----------

constexpr int kGenieSlices = 192;
constexpr int kGenieCrossSections = kGenieSlices + 3; // +2 outer 1px AA end caps
constexpr int kGenieVertexCount = kGenieCrossSections * 4;
constexpr int kGenieIndexCount = (kGenieCrossSections - 1) * 3 * 6;

struct GenieVertex
{
    float x;
    float y;
    float u;
    float v;
    float cov;
    float blur;
};

struct alignas(16) GenieShaderCB
{
    float invViewW;
    float invViewH;
    float blurDirX;
    float blurDirY;
};

using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

constexpr char kGenieHlsl[] = R"(
cbuffer GenieCB : register(b0)
{
    float2 invView;
    float2 blurDir;
};
Texture2D snapTex : register(t0);
SamplerState linSamp : register(s0);

struct VSIn
{
    float2 pos  : POSITION;
    float2 uv   : TEXCOORD0;
    float  cov  : TEXCOORD1;
    float  blur : TEXCOORD2;
};

struct PSIn
{
    float4 svPos : SV_POSITION;
    float2 uv    : TEXCOORD0;
    float  cov   : TEXCOORD1;
    float  blur  : TEXCOORD2;
};

PSIn VSMain(VSIn v)
{
    PSIn o;
    o.svPos = float4(v.pos.x * invView.x * 2.0 - 1.0,
                     1.0 - v.pos.y * invView.y * 2.0,
                     0.0, 1.0);
    o.uv = v.uv;
    o.cov = v.cov;
    o.blur = v.blur;
    return o;
}

float4 PSMain(PSIn p) : SV_TARGET
{
    float a = saturate(p.cov);
    if (a <= 0.001) return float4(0.0, 0.0, 0.0, 0.0);
    float2 d = blurDir * p.blur;
    float3 col;
    if (p.blur > 0.0012)
    {
        float3 c0 = snapTex.Sample(linSamp, p.uv - d).rgb;
        float3 c1 = snapTex.Sample(linSamp, p.uv - d * 0.5).rgb;
        float3 c2 = snapTex.Sample(linSamp, p.uv).rgb;
        float3 c3 = snapTex.Sample(linSamp, p.uv + d * 0.5).rgb;
        float3 c4 = snapTex.Sample(linSamp, p.uv + d).rgb;
        col = c0 * 0.10 + c1 * 0.22 + c2 * 0.36 + c3 * 0.22 + c4 * 0.10;
    }
    else
    {
        col = snapTex.Sample(linSamp, p.uv).rgb;
    }
    return float4(col * a, a);
}
)";

struct GenieGpuPipeline
{
    bool initialized = false;
    bool failed = false;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIDevice1> dxgiDevice;
    ComPtr<IDXGIFactory2> dxgiFactory;
    ComPtr<IDCompositionDevice> dcompDevice;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> vertexBuffer;
    ComPtr<ID3D11Buffer> indexBuffer;
    ComPtr<ID3D11Buffer> constantBuffer;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> rasterizer;

    bool EnsureInitialized(bool requireDComp = true)
    {
        if (initialized)
        {
            return !requireDComp || (dcompDevice != nullptr && dxgiFactory != nullptr);
        }
        if (failed)
        {
            return false;
        }

        HMODULE compilerMod = LoadLibraryW(L"d3dcompiler_47.dll");
        auto compileFn = compilerMod
            ? reinterpret_cast<FnD3DCompile>(GetProcAddress(compilerMod, "D3DCompile"))
            : nullptr;
        if (!compileFn)
        {
            failed = true;
            return false;
        }

        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            kLevels, ARRAYSIZE(kLevels), D3D11_SDK_VERSION,
            device.AddressOf(), &level, context.AddressOf());
        if (FAILED(hr) || !device || !context)
        {
            failed = true;
            return false;
        }

        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.AddressOf())))
            && dxgiDevice)
        {
            dxgiDevice->SetMaximumFrameLatency(1);
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.AddressOf())) && adapter)
            {
                adapter->GetParent(IID_PPV_ARGS(dxgiFactory.AddressOf()));
            }
            DCompositionCreateDevice(
                dxgiDevice.Get(), __uuidof(IDCompositionDevice),
                reinterpret_cast<void**>(dcompDevice.AddressOf()));
        }

        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        ComPtr<ID3DBlob> errBlob;
        constexpr UINT kCompileOptimizationLevel3 = (1u << 15);
        if (FAILED(compileFn(kGenieHlsl, sizeof(kGenieHlsl) - 1, "Genie.hlsl",
                             nullptr, nullptr, "VSMain", "vs_4_0",
                             kCompileOptimizationLevel3, 0,
                             vsBlob.AddressOf(), errBlob.AddressOf()))
            || !vsBlob)
        {
            failed = true;
            return false;
        }
        errBlob.Reset();
        if (FAILED(compileFn(kGenieHlsl, sizeof(kGenieHlsl) - 1, "Genie.hlsl",
                             nullptr, nullptr, "PSMain", "ps_4_0",
                             kCompileOptimizationLevel3, 0,
                             psBlob.AddressOf(), errBlob.AddressOf()))
            || !psBlob)
        {
            failed = true;
            return false;
        }

        if (FAILED(device->CreateVertexShader(
                vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                nullptr, vs.AddressOf()))
            || FAILED(device->CreatePixelShader(
                psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                nullptr, ps.AddressOf())))
        {
            failed = true;
            return false;
        }

        static constexpr D3D11_INPUT_ELEMENT_DESC kInputDesc[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8,  D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,    0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32_FLOAT,    0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        if (FAILED(device->CreateInputLayout(
                kInputDesc, ARRAYSIZE(kInputDesc),
                vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                layout.AddressOf())))
        {
            failed = true;
            return false;
        }

        D3D11_BUFFER_DESC vbDesc{};
        vbDesc.ByteWidth = sizeof(GenieVertex) * kGenieVertexCount;
        vbDesc.Usage = D3D11_USAGE_DYNAMIC;
        vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&vbDesc, nullptr, vertexBuffer.AddressOf())))
        {
            failed = true;
            return false;
        }

        std::vector<uint16_t> indices;
        indices.reserve(kGenieIndexCount);
        for (int row = 0; row < kGenieCrossSections - 1; ++row)
        {
            const uint16_t base0 = static_cast<uint16_t>(row * 4);
            const uint16_t base1 = static_cast<uint16_t>((row + 1) * 4);
            for (uint16_t col = 0; col < 3; ++col)
            {
                const uint16_t i00 = base0 + col;
                const uint16_t i01 = base0 + col + 1;
                const uint16_t i10 = base1 + col;
                const uint16_t i11 = base1 + col + 1;
                indices.push_back(i00);
                indices.push_back(i01);
                indices.push_back(i10);
                indices.push_back(i10);
                indices.push_back(i01);
                indices.push_back(i11);
            }
        }

        D3D11_BUFFER_DESC ibDesc{};
        ibDesc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(uint16_t));
        ibDesc.Usage = D3D11_USAGE_IMMUTABLE;
        ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA ibData{};
        ibData.pSysMem = indices.data();
        if (FAILED(device->CreateBuffer(&ibDesc, &ibData, indexBuffer.AddressOf())))
        {
            failed = true;
            return false;
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(GenieShaderCB);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbDesc, nullptr, constantBuffer.AddressOf())))
        {
            failed = true;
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
            failed = true;
            return false;
        }

        D3D11_RASTERIZER_DESC rsDesc{};
        rsDesc.FillMode = D3D11_FILL_SOLID;
        rsDesc.CullMode = D3D11_CULL_NONE;
        rsDesc.DepthClipEnable = TRUE;
        if (FAILED(device->CreateRasterizerState(&rsDesc, rasterizer.AddressOf())))
        {
            failed = true;
            return false;
        }

        initialized = true;
        return !requireDComp || (dcompDevice != nullptr && dxgiFactory != nullptr);
    }
};

std::mutex gGenieGpuMutex;
GenieGpuPipeline gGenieGpu;

void BuildGenieStripVertices(const RECT& overlayRect,
                             const RECT& sourceRect,
                             const RECT& targetRect,
                             DockEdge edge,
                             bool reverse,
                             double durationSec,
                             int snapW,
                             int snapH,
                             float progress,
                             GenieVertex* outVerts,
                             bool& outHasGeometry,
                             bool& outVerticalDock)
{
    outHasGeometry = false;
    progress = std::clamp(progress, 0.0f, 1.0f);

    const float srcL = static_cast<float>(sourceRect.left - overlayRect.left);
    const float srcT = static_cast<float>(sourceRect.top - overlayRect.top);
    const float srcR = static_cast<float>(sourceRect.right - overlayRect.left);
    const float srcB = static_cast<float>(sourceRect.bottom - overlayRect.top);

    const float dstL = static_cast<float>(targetRect.left - overlayRect.left);
    const float dstT = static_cast<float>(targetRect.top - overlayRect.top);
    const float dstR = static_cast<float>(targetRect.right - overlayRect.left);
    const float dstB = static_cast<float>(targetRect.bottom - overlayRect.top);

    const float playT = reverse ? (1.0f - progress) : progress;
    const float easedPlay = EaseOutQuart(playT);
    const float eased = reverse ? (1.0f - easedPlay) : easedPlay;
    const float easedDeriv = EaseOutQuartDeriv(playT);

    const float pinchPhase = SmootherStep(eased / 0.44f);
    const float nearPhase = SmootherStep(eased / 0.58f);
    const float farPhase = SmootherStep((eased - 0.18f) / 0.82f);

    const float invDur = static_cast<float>(0.42 / durationSec);
    const float nearVel = (SmootherStepDeriv(eased / 0.58f) / 0.58f) * easedDeriv * invDur;
    const float farVel = (SmootherStepDeriv((eased - 0.18f) / 0.82f) / 0.82f) * easedDeriv * invDur;
    const float alpha = reverse
        ? (SmoothStep(playT / 0.16f) * (1.0f - SmoothStep((playT - 0.72f) / 0.28f)))
        : (1.0f - SmoothStep((eased - 0.76f) / 0.24f));

    outVerticalDock = (edge == DockEdge::Left || edge == DockEdge::Right);
    if (alpha <= 0.001f)
    {
        return;
    }

    if (!outVerticalDock)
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
        if (spanY < 0.75f)
        {
            return;
        }

        const float totalTravel = (std::max)(1.0f, std::fabs(targetY - startFarY));
        const float invSnapH = 1.0f / static_cast<float>((std::max)(1, snapH));

        auto emitRow = [&](int rowIdx, float yPos, float uRaw, float rowCov)
        {
            const float uFromFar = toBottom ? uRaw : (1.0f - uRaw);
            const float distFromFar = std::fabs(yPos - startFarY);
            const float funnelT = std::clamp(distFromFar / totalTravel, 0.0f, 1.0f);
            const float wallMix = (std::max)(
                CosineS(funnelT) * pinchPhase,
                farPhase * (0.45f + 0.55f * uFromFar));

            const float xL = srcL + (dstL - srcL) * wallMix;
            const float xR = srcR + (dstR - srcR) * wallMix;
            const float rowW = (std::max)(0.0f, xR - xL);
            const float midX = (xL + xR) * 0.5f;
            const float inL = (rowW >= 1.0f) ? (xL + 0.5f) : midX;
            const float inR = (rowW >= 1.0f) ? (xR - 0.5f) : midX;
            const float coreAlpha = rowCov * std::clamp(rowW, 0.0f, 1.0f);

            const float rowVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
            const float blurUv = std::clamp(rowVel * 4.2f, 0.0f, 22.0f) * invSnapH;

            GenieVertex* v = outVerts + rowIdx * 4;
            v[0] = {xL - 0.75f, yPos, 0.0f, uRaw, 0.0f,      blurUv};
            v[1] = {inL,        yPos, 0.0f, uRaw, coreAlpha, blurUv};
            v[2] = {inR,        yPos, 1.0f, uRaw, coreAlpha, blurUv};
            v[3] = {xR + 0.75f, yPos, 1.0f, uRaw, 0.0f,      blurUv};
        };

        const float coreTop = (spanY >= 1.5f) ? (topY + 0.5f) : ((topY + botY) * 0.5f);
        const float coreBot = (spanY >= 1.5f) ? (botY - 0.5f) : ((topY + botY) * 0.5f);
        const float capAlpha = alpha * std::clamp(spanY, 0.0f, 1.0f);

        emitRow(0, topY - 0.75f, 0.0f, 0.0f);
        for (int i = 0; i <= kGenieSlices; ++i)
        {
            const float s = static_cast<float>(i) / static_cast<float>(kGenieSlices);
            const float yPos = coreTop + (coreBot - coreTop) * s;
            emitRow(i + 1, yPos, s, capAlpha);
        }
        emitRow(kGenieSlices + 2, botY + 0.75f, 1.0f, 0.0f);
        outHasGeometry = true;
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
        if (spanX < 0.75f)
        {
            return;
        }

        const float totalTravel = (std::max)(1.0f, std::fabs(targetX - startFarX));
        const float invSnapW = 1.0f / static_cast<float>((std::max)(1, snapW));

        auto emitCol = [&](int colIdx, float xPos, float uRaw, float colCov)
        {
            const float uFromFar = toRight ? uRaw : (1.0f - uRaw);
            const float distFromFar = std::fabs(xPos - startFarX);
            const float funnelT = std::clamp(distFromFar / totalTravel, 0.0f, 1.0f);
            const float wallMix = (std::max)(
                CosineS(funnelT) * pinchPhase,
                farPhase * (0.45f + 0.55f * uFromFar));

            const float yT = srcT + (dstT - srcT) * wallMix;
            const float yB = srcB + (dstB - srcB) * wallMix;
            const float colH = (std::max)(0.0f, yB - yT);
            const float midY = (yT + yB) * 0.5f;
            const float inT = (colH >= 1.0f) ? (yT + 0.5f) : midY;
            const float inB = (colH >= 1.0f) ? (yB - 0.5f) : midY;
            const float coreAlpha = colCov * std::clamp(colH, 0.0f, 1.0f);

            const float colVel = farVel * (1.0f - uFromFar) + nearVel * uFromFar;
            const float blurUv = std::clamp(colVel * 4.2f, 0.0f, 22.0f) * invSnapW;

            GenieVertex* v = outVerts + colIdx * 4;
            v[0] = {xPos, yT - 0.75f, uRaw, 0.0f, 0.0f,      blurUv};
            v[1] = {xPos, inT,        uRaw, 0.0f, coreAlpha, blurUv};
            v[2] = {xPos, inB,        uRaw, 1.0f, coreAlpha, blurUv};
            v[3] = {xPos, yB + 0.75f, uRaw, 1.0f, 0.0f,      blurUv};
        };

        const float coreL = (spanX >= 1.5f) ? (leftX + 0.5f) : ((leftX + rightX) * 0.5f);
        const float coreR = (spanX >= 1.5f) ? (rightX - 0.5f) : ((leftX + rightX) * 0.5f);
        const float capAlpha = alpha * std::clamp(spanX, 0.0f, 1.0f);

        emitCol(0, leftX - 0.75f, 0.0f, 0.0f);
        for (int i = 0; i <= kGenieSlices; ++i)
        {
            const float s = static_cast<float>(i) / static_cast<float>(kGenieSlices);
            const float xPos = coreL + (coreR - coreL) * s;
            emitCol(i + 1, xPos, s, capAlpha);
        }
        emitCol(kGenieSlices + 2, rightX + 0.75f, 1.0f, 0.0f);
        outHasGeometry = true;
    }
}

void SubmitGenieGpuFrame(GenieGpuPipeline& gpu,
                         ID3D11RenderTargetView* rtv,
                         ID3D11ShaderResourceView* snapSrv,
                         int viewW,
                         int viewH,
                         const GenieVertex* verts,
                         bool hasGeometry,
                         bool verticalDock)
{
    ID3D11DeviceContext* ctx = gpu.context.Get();
    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->ClearRenderTargetView(rtv, clearColor);

    if (!hasGeometry)
    {
        return;
    }

    D3D11_MAPPED_SUBRESOURCE mappedVb{};
    if (SUCCEEDED(ctx->Map(gpu.vertexBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedVb)))
    {
        std::memcpy(mappedVb.pData, verts, sizeof(GenieVertex) * kGenieVertexCount);
        ctx->Unmap(gpu.vertexBuffer.Get(), 0);
    }

    D3D11_MAPPED_SUBRESOURCE mappedCb{};
    if (SUCCEEDED(ctx->Map(gpu.constantBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb)))
    {
        auto* cb = static_cast<GenieShaderCB*>(mappedCb.pData);
        cb->invViewW = 1.0f / static_cast<float>((std::max)(1, viewW));
        cb->invViewH = 1.0f / static_cast<float>((std::max)(1, viewH));
        cb->blurDirX = verticalDock ? 1.0f : 0.0f;
        cb->blurDirY = verticalDock ? 0.0f : 1.0f;
        ctx->Unmap(gpu.constantBuffer.Get(), 0);
    }

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(viewW);
    vp.Height = static_cast<float>(viewH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    const UINT stride = sizeof(GenieVertex);
    const UINT offset = 0;
    ID3D11Buffer* vb = gpu.vertexBuffer.Get();
    ID3D11Buffer* cb = gpu.constantBuffer.Get();
    ID3D11SamplerState* samp = gpu.sampler.Get();

    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    ctx->RSSetState(gpu.rasterizer.Get());
    ctx->RSSetViewports(1, &vp);
    ctx->IASetInputLayout(gpu.layout.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->IASetIndexBuffer(gpu.indexBuffer.Get(), DXGI_FORMAT_R16_UINT, 0);
    ctx->VSSetShader(gpu.vs.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShader(gpu.ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShaderResources(0, 1, &snapSrv);
    ctx->PSSetSamplers(0, 1, &samp);
    ctx->DrawIndexed(kGenieIndexCount, 0, 0);

    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);
    ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
}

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
    int64_t framePeriodNs = 8333333;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> revealPosted{false};
    std::atomic<bool> finishPosted{false};
    std::atomic<bool> cpuTickPending{false};

    // GPU DirectComposition state (preferred zero-CPU-pixel path).
    bool gpuActive = false;
    bool dcompCommitted = false;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> backBufferRtv;
    ComPtr<ID3D11Texture2D> snapTexture;
    ComPtr<ID3D11ShaderResourceView> snapSrv;
    std::vector<GenieVertex> scratchVerts;

    // Fallback CPU layered-window state.
    HDC surfaceDc = nullptr;
    HBITMAP surfaceBitmap = nullptr;
    HGDIOBJ surfaceOld = nullptr;
    uint32_t* surfaceBits = nullptr;
    int overlayW = 0;
    int overlayH = 0;

    std::vector<uint32_t> snapPixels;
    int snapW = 0;
    int snapH = 0;

    bool InitGpu()
    {
        if (!hwnd || snapPixels.empty() || snapW <= 0 || snapH <= 0)
        {
            return false;
        }

        std::lock_guard<std::mutex> gpuLock(gGenieGpuMutex);
        if (!gGenieGpu.EnsureInitialized(true))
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
        initData.SysMemPitch = static_cast<UINT>(snapW * 4);
        if (FAILED(gGenieGpu.device->CreateTexture2D(&texDesc, &initData, snapTexture.AddressOf()))
            || !snapTexture
            || FAILED(gGenieGpu.device->CreateShaderResourceView(
                snapTexture.Get(), nullptr, snapSrv.AddressOf()))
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
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = static_cast<DXGI_SWAP_EFFECT>(4); // DXGI_SWAP_EFFECT_FLIP_DISCARD
        scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        if (FAILED(gGenieGpu.dxgiFactory->CreateSwapChainForComposition(
                gGenieGpu.dxgiDevice.Get(), &scDesc, nullptr, swapChain.AddressOf()))
            || !swapChain)
        {
            scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            if (FAILED(gGenieGpu.dxgiFactory->CreateSwapChainForComposition(
                    gGenieGpu.dxgiDevice.Get(), &scDesc, nullptr, swapChain.AddressOf()))
                || !swapChain)
            {
                return false;
            }
        }

        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.AddressOf())))
            || !backBuffer
            || FAILED(gGenieGpu.device->CreateRenderTargetView(
                backBuffer.Get(), nullptr, backBufferRtv.AddressOf()))
            || !backBufferRtv)
        {
            backBufferRtv.Reset();
            swapChain.Reset();
            return false;
        }

        if (FAILED(gGenieGpu.dcompDevice->CreateTargetForHwnd(hwnd, TRUE, dcompTarget.AddressOf()))
            || !dcompTarget
            || FAILED(gGenieGpu.dcompDevice->CreateVisual(dcompVisual.AddressOf()))
            || !dcompVisual
            || FAILED(dcompVisual->SetContent(swapChain.Get()))
            || FAILED(dcompTarget->SetRoot(dcompVisual.Get())))
        {
            dcompVisual.Reset();
            dcompTarget.Reset();
            backBufferRtv.Reset();
            swapChain.Reset();
            return false;
        }

        scratchVerts.resize(kGenieVertexCount);
        // Free CPU pixel vector once immutable GPU texture is uploaded!
        snapPixels.clear();
        snapPixels.shrink_to_fit();
        gpuActive = true;
        return true;
    }

    void DetachDComp()
    {
        cancelled.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> gpuLock(gGenieGpuMutex);
        if (dcompTarget)
        {
            dcompTarget->SetRoot(nullptr);
        }
        dcompVisual.Reset();
        dcompTarget.Reset();
        if (gpuActive && gGenieGpu.dcompDevice)
        {
            gGenieGpu.dcompDevice->Commit();
        }
    }

    void Cleanup()
    {
        cancelled.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> gpuLock(gGenieGpuMutex);
            if (dcompTarget)
            {
                dcompTarget->SetRoot(nullptr);
            }
            dcompVisual.Reset();
            dcompTarget.Reset();
            if (gpuActive && gGenieGpu.dcompDevice)
            {
                gGenieGpu.dcompDevice->Commit();
            }
            backBufferRtv.Reset();
            swapChain.Reset();
            snapSrv.Reset();
            snapTexture.Reset();
            gpuActive = false;
        }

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

    void RenderFrameGpu(float progress)
    {
        std::lock_guard<std::mutex> gpuLock(gGenieGpuMutex);
        if (cancelled.load(std::memory_order_acquire)
            || !swapChain || !backBufferRtv || !snapSrv
            || scratchVerts.size() < kGenieVertexCount)
        {
            return;
        }

        bool hasGeometry = false;
        bool verticalDock = false;
        BuildGenieStripVertices(overlayRect, sourceRect, targetRect, edge, reverse,
                                durationSec, snapW, snapH, progress,
                                scratchVerts.data(), hasGeometry, verticalDock);
        SubmitGenieGpuFrame(gGenieGpu, backBufferRtv.Get(), snapSrv.Get(),
                            overlayW, overlayH, scratchVerts.data(),
                            hasGeometry, verticalDock);

        DXGI_PRESENT_PARAMETERS params{};
        swapChain->Present1(0, 0, &params);
        if (!dcompCommitted && gGenieGpu.dcompDevice)
        {
            gGenieGpu.dcompDevice->Commit();
            dcompCommitted = true;
        }
    }

    // `progress` is in [0, 1]: 0 = full window at sourceRect, 1 = fully sucked into targetRect.
    void RenderFrame(float progress)
    {
        if (gpuActive)
        {
            RenderFrameGpu(progress);
            return;
        }
        if (!hwnd || !surfaceBits || !surfaceDc || snapPixels.empty())
        {
            return;
        }

        progress = std::clamp(progress, 0.0f, 1.0f);
        std::memset(surfaceBits, 0,
                    static_cast<size_t>(overlayW) * static_cast<size_t>(overlayH) * 4);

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
                        if (blurRadius > 3.5f)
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
                        else if (blurRadius > 0.6f)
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
                        if (blurRadius > 3.5f)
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
                        else if (blurRadius > 0.6f)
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

// On-demand VSync render driver: spawns a lightweight thread ONLY while at
// least one Genie animation is active (0.6-0.9s), syncs to DWM VBlank via
// DwmFlush() for full native refresh rate (60/120/144/240Hz) with zero idle
// overhead and zero global timeBeginPeriod(1) power impact, then exits as soon
// as the last animation finishes.
struct GenieVSyncDriver
{
    std::mutex mutex;
    std::vector<std::shared_ptr<GenieSession>> sessions;
    HANDLE thread = nullptr;
    bool running = false;
};

GenieVSyncDriver gGenieDriver;

DWORD WINAPI GenieVSyncThreadProc(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    HANDLE fallbackTimer = nullptr;
    int fastFlushStreak = 0;

    while (true)
    {
        std::vector<std::shared_ptr<GenieSession>> active;
        int64_t minPeriodNs = 16666667;
        {
            std::lock_guard<std::mutex> lock(gGenieDriver.mutex);
            gGenieDriver.sessions.erase(
                std::remove_if(gGenieDriver.sessions.begin(), gGenieDriver.sessions.end(),
                               [](const std::shared_ptr<GenieSession>& s)
                               {
                                   return !s || s->cancelled.load(std::memory_order_acquire)
                                       || s->finishPosted.load(std::memory_order_acquire);
                               }),
                gGenieDriver.sessions.end());
            if (gGenieDriver.sessions.empty())
            {
                gGenieDriver.running = false;
                break;
            }
            active = gGenieDriver.sessions;
            for (const auto& s : active)
            {
                if (s->framePeriodNs > 0 && s->framePeriodNs < minPeriodNs)
                {
                    minPeriodNs = s->framePeriodNs;
                }
            }
        }

        const auto waitStart = std::chrono::steady_clock::now();
        const HRESULT flushHr = DwmFlush();
        const auto afterFlush = std::chrono::steady_clock::now();
        const double waitedMs =
            std::chrono::duration<double, std::milli>(afterFlush - waitStart).count();

        if (SUCCEEDED(flushHr) && waitedMs >= 0.8)
        {
            fastFlushStreak = 0;
        }
        else
        {
            ++fastFlushStreak;
            if (FAILED(flushHr) || fastFlushStreak >= 2)
            {
                if (!fallbackTimer)
                {
                    constexpr ULONG kHighResFlag = 0x00000002u;
                    fallbackTimer = CreateWaitableTimerExW(
                        nullptr, nullptr, kHighResFlag, TIMER_ALL_ACCESS);
                    if (!fallbackTimer)
                    {
                        fallbackTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
                    }
                }
                if (fallbackTimer)
                {
                    LARGE_INTEGER due{};
                    due.QuadPart = -((std::max)(int64_t{2000000}, minPeriodNs) / 100);
                    if (SetWaitableTimer(fallbackTimer, &due, 0, nullptr, nullptr, FALSE))
                    {
                        WaitForSingleObject(fallbackTimer, 32);
                    }
                }
                else
                {
                    Sleep(static_cast<DWORD>((std::max)(int64_t{4}, minPeriodNs / 1000000)));
                }
            }
        }

        const auto now = std::chrono::steady_clock::now();
        for (const auto& session : active)
        {
            if (!session || session->cancelled.load(std::memory_order_acquire))
            {
                continue;
            }
            const double elapsed =
                std::chrono::duration<double>(now - session->startedAt).count();
            const float t = static_cast<float>(elapsed / session->durationSec);
            if (session->reverse && t >= 0.42f
                && !session->revealPosted.exchange(true, std::memory_order_acq_rel))
            {
                PostMessageW(session->hwnd, kGenieMsgReveal, 0, 0);
            }
            if (t >= 1.0f)
            {
                if (session->reverse
                    && !session->revealPosted.exchange(true, std::memory_order_acq_rel))
                {
                    PostMessageW(session->hwnd, kGenieMsgReveal, 0, 0);
                }
                if (!session->finishPosted.exchange(true, std::memory_order_acq_rel))
                {
                    PostMessageW(session->hwnd, kGenieMsgFinish, 0, 0);
                }
                continue;
            }

            if (session->gpuActive)
            {
                const float progress = session->reverse ? (1.0f - t) : t;
                session->RenderFrameGpu(progress);
            }
            else if (!session->cpuTickPending.exchange(true, std::memory_order_acq_rel))
            {
                PostMessageW(session->hwnd, kGenieMsgCpuTick, 0, 0);
            }
        }
    }

    if (fallbackTimer)
    {
        CloseHandle(fallbackTimer);
    }
    return 0;
}

bool RegisterGenieSession(const std::shared_ptr<GenieSession>& session)
{
    std::lock_guard<std::mutex> lock(gGenieDriver.mutex);
    gGenieDriver.sessions.push_back(session);
    if (!gGenieDriver.running)
    {
        if (gGenieDriver.thread)
        {
            CloseHandle(gGenieDriver.thread);
            gGenieDriver.thread = nullptr;
        }
        gGenieDriver.running = true;
        HANDLE th = CreateThread(
            nullptr, 0, GenieVSyncThreadProc, nullptr, 0, nullptr);
        if (th)
        {
            gGenieDriver.thread = th;
        }
        else
        {
            gGenieDriver.running = false;
            gGenieDriver.sessions.pop_back();
            return false;
        }
    }
    return true;
}

void StopGenieDriverForShutdown()
{
    HANDLE threadToJoin = nullptr;
    {
        std::lock_guard<std::mutex> lock(gGenieDriver.mutex);
        for (const auto& s : gGenieDriver.sessions)
        {
            if (s)
            {
                s->cancelled.store(true, std::memory_order_release);
            }
        }
        gGenieDriver.sessions.clear();
        threadToJoin = gGenieDriver.thread;
        gGenieDriver.thread = nullptr;
        gGenieDriver.running = false;
    }
    if (threadToJoin)
    {
        WaitForSingleObject(threadToJoin, 500);
        CloseHandle(threadToJoin);
    }
}

using GenieSessionHolder = std::shared_ptr<GenieSession>;

LRESULT CALLBACK GenieWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* holder = reinterpret_cast<GenieSessionHolder*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    GenieSession* session = (holder && *holder) ? holder->get() : nullptr;

    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (msg == kGenieMsgReveal && session)
    {
        if (session->reverse && !session->revealed && session->onRevealWindow)
        {
            session->revealed = true;
            session->onRevealWindow();
        }
        return 0;
    }
    if (msg == kGenieMsgFinish && session)
    {
        if (session->reverse && !session->revealed && session->onRevealWindow)
        {
            session->revealed = true;
            session->onRevealWindow();
        }
        DestroyWindow(hwnd);
        return 0;
    }
    if (msg == kGenieMsgCpuTick && session)
    {
        session->cpuTickPending.store(false, std::memory_order_release);
        if (!session->cancelled.load(std::memory_order_acquire))
        {
            const auto now = std::chrono::steady_clock::now();
            const double elapsed =
                std::chrono::duration<double>(now - session->startedAt).count();
            const float t = static_cast<float>(elapsed / session->durationSec);
            if (t < 1.0f)
            {
                const float progress = session->reverse ? (1.0f - t) : t;
                session->RenderFrame(progress);
            }
        }
        return 0;
    }
    if (msg == WM_NCDESTROY && holder)
    {
        if (session)
        {
            session->DetachDComp();
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete holder;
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

// Only the Dock UI thread touches the staged window. It is not registered
// with the animation driver until Windows confirms a minimize.
struct PendingMinimize
{
    CachedSnapshot snapshot;
    GenieSessionHolder session;
    ULONGLONG releasedAt = 0;
};
PendingMinimize gPending;

bool StartGenieSession(HINSTANCE instance,
                       const RECT& srcRect,
                       const RECT& iconScreenRect,
                       DockEdge dockEdge,
                       int snapW,
                       int snapH,
                       std::vector<uint32_t> pixels,
                       bool reverse,
                       std::function<void()> onRevealWindow,
                       HWND minimizeAfterShow = nullptr, HWND stageBehind = nullptr)
{
    if (!instance || pixels.empty() || snapW <= 0 || snapH <= 0)
    {
        return false;
    }

    EnsureGenieClass(instance);

    auto session = std::make_shared<GenieSession>();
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

    bool tryGpu = false;
    {
        std::lock_guard<std::mutex> gpuLock(gGenieGpuMutex);
        tryGpu = gGenieGpu.EnsureInitialized(true);
    }
    const DWORD exStyle = tryGpu
        ? (WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT
           | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST)
        : (WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW
           | WS_EX_NOACTIVATE | WS_EX_TOPMOST);

    auto* holder = new GenieSessionHolder(session);
    HWND hwnd = CreateWindowExW(
        exStyle,
        kGenieClass,
        L"",
        WS_POPUP,
        session->overlayRect.left,
        session->overlayRect.top,
        ovW,
        ovH,
        nullptr,
        nullptr,
        instance,
        holder);
    if (!hwnd)
    {
        delete holder;
        return false;
    }

    session->hwnd = hwnd;
    if (!tryGpu || !session->InitGpu())
    {
        if (tryGpu)
        {
            // Downgrade HWND style cleanly to classic layered window fallback.
            LONG_PTR curEx = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            curEx &= ~WS_EX_NOREDIRECTIONBITMAP;
            curEx |= WS_EX_LAYERED;
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, curEx);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER
                             | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }

        BITMAPINFO ovInfo{};
        ovInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        ovInfo.bmiHeader.biWidth = ovW;
        ovInfo.bmiHeader.biHeight = -ovH;
        ovInfo.bmiHeader.biPlanes = 1;
        ovInfo.bmiHeader.biBitCount = 32;
        ovInfo.bmiHeader.biCompression = BI_RGB;
        void* ovBits = nullptr;
        session->surfaceDc = CreateCompatibleDC(nullptr);
        session->surfaceBitmap = CreateDIBSection(
            nullptr, &ovInfo, DIB_RGB_COLORS, &ovBits, nullptr, 0);
        if (!session->surfaceDc || !session->surfaceBitmap || !ovBits)
        {
            DestroyWindow(hwnd);
            return false;
        }
        session->surfaceOld = SelectObject(session->surfaceDc, session->surfaceBitmap);
        session->surfaceBits = static_cast<uint32_t*>(ovBits);
    }

    HMONITOR mon = MonitorFromRect(&session->overlayRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (mon && GetMonitorInfoW(mon, &mi)
        && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
        && dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 500)
    {
        session->framePeriodNs = 1000000000LL / static_cast<int64_t>(dm.dmDisplayFrequency);
    }

    // Push the first rendered frame BEFORE showing the overlay so the very first
    // composited frame is already filled (zero empty-window flash).
    session->RenderFrame(reverse ? 0.96f : 0.0f);
    if (stageBehind)
    {
        // Leave the real caption in front, including its hover/pressed state.
        // When it disappears DWM can already composite our stationary frame.
        if (!IsWindow(stageBehind)
            || !SetWindowPos(hwnd, stageBehind, 0, 0, 0, 0,
                             SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW))
        {
            DestroyWindow(hwnd);
            return false;
        }
        gPending.session = session;
        return true;
    }
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    if (minimizeAfterShow && IsWindow(minimizeAfterShow))
    {
        ShowWindowAsync(minimizeAfterShow, SW_MINIMIZE);
    }
    // Anchor the animation clock right after the first frame is on screen so
    // window-creation / ShowWindow latency never causes an initial jump.
    session->startedAt = std::chrono::steady_clock::now();
    if (!RegisterGenieSession(session))
    {
        DestroyWindow(hwnd);
        return false;
    }
    return true;
}

} // namespace

bool GenieEffect::PrepareMinimize(HINSTANCE instance, HWND hwnd, const RECT& icon, DockEdge edge)
{
    DiscardPendingSnapshot();
    CachedSnapshot snap;
    snap.hwnd = hwnd;
    snap.capturedAt = GetTickCount64();
    if (!QueryVisibleWindowRect(hwnd, snap.rect)
        || !CaptureBitmapToPixels(hwnd, snap.rect, snap.width, snap.height,
                                  snap.pixels, true, false))
        return false;

    // Even if staging fails, retain the bitmap for the normal event path.
    StartGenieSession(instance, snap.rect, icon, edge, snap.width, snap.height,
                      snap.pixels, false, {}, nullptr, hwnd);
    gPending.snapshot = std::move(snap);
    return true;
}

bool GenieEffect::CheckPendingMinimize()
{
    const auto& snap = gPending.snapshot;
    if (!snap.hwnd) return false;
    const ULONGLONG now = GetTickCount64();
    if (!gPending.releasedAt && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000))
        gPending.releasedAt = now;

    RECT rect{};
    if (!IsWindow(snap.hwnd) || now - snap.capturedAt >= 2000
        || (gPending.releasedAt && now - gPending.releasedAt >= 80)
        || (QueryVisibleWindowRect(snap.hwnd, rect) && !EqualRect(&rect, &snap.rect)))
    {
        DiscardPendingSnapshot();
        return false;
    }
    return true;
}

void GenieEffect::DiscardPendingSnapshot()
{
    auto session = std::move(gPending.session);
    gPending = {};
    if (session) DestroyWindow(session->hwnd);
}

void GenieEffect::NotifyForegroundWindow(HWND hwnd)
{
    RECT rect{};
    if (!QueryVisibleWindowRect(hwnd, rect))
    {
        return;
    }
    RefreshCachedUiaMinButton(hwnd, rect);
}

void GenieEffect::EvictWindow(HWND hwnd)
{
    if (!hwnd)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(gCacheMutex);
        gCache.erase(
            std::remove_if(gCache.begin(), gCache.end(),
                           [hwnd](const CachedSnapshot& s)
                           {
                               return s.hwnd == hwnd || !IsWindow(s.hwnd);
                           }),
            gCache.end());
    }
}

void GenieEffect::ClearCache()
{
    DiscardPendingSnapshot();
    StopGenieDriverForShutdown();
    {
        std::lock_guard<std::mutex> lock(gCacheMutex);
        gCache.clear();
        gCache.shrink_to_fit();
    }
    {
        std::lock_guard<std::mutex> lock(gMinBtnMutex);
        gMinBtnCache.clear();
    }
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
    {
        std::lock_guard<std::mutex> lock(gHooks.mutex);
        gHooks.wantMouseHook = enabled && notifyWindow && notifyMessage != 0;
        gHooks.mouseNotifyHwnd = enabled ? notifyWindow : nullptr;
        gHooks.mouseNotifyMsg = enabled ? notifyMessage : 0;
    }
    if (!enabled)
    {
        std::lock_guard<std::mutex> lock(gMinBtnMutex);
        gMinBtnCache.clear();
    }
    SyncDedicatedHookThread();
}

void GenieEffect::SetSearchHotkey(HWND notifyWindow,
                                  UINT notifyMessage,
                                  const std::wstring& hotkeyStr)
{
    HWND prevOsOwner = nullptr;
    {
        std::lock_guard<std::mutex> lock(gHooks.mutex);
        if (gHooks.hotkeyRegisteredWithOs && gHooks.hotkeyOsOwner)
        {
            prevOsOwner = gHooks.hotkeyOsOwner;
            gHooks.hotkeyRegisteredWithOs = false;
            gHooks.hotkeyOsOwner = nullptr;
        }
    }
    if (prevOsOwner && IsWindow(prevOsOwner))
    {
        UnregisterHotKey(prevOsOwner, kSearchHotkeyRegisteredId);
    }

    const ParsedSearchHotkey hk = ParseSearchHotkeyString(hotkeyStr);
    bool registeredWithOs = false;
    if (hk.valid && notifyWindow && IsWindow(notifyWindow))
    {
        UINT mods = MOD_NOREPEAT;
        if (hk.needWin) mods |= MOD_WIN;
        if (hk.needCtrl) mods |= MOD_CONTROL;
        if (hk.needAlt) mods |= MOD_ALT;
        if (hk.needShift) mods |= MOD_SHIFT;
        if (RegisterHotKey(notifyWindow, kSearchHotkeyRegisteredId, mods, hk.vk))
        {
            registeredWithOs = true;
        }
    }

    {
        std::lock_guard<std::mutex> lock(gHooks.mutex);
        gHooks.hotkeyRegisteredWithOs = registeredWithOs;
        gHooks.hotkeyOsOwner = registeredWithOs ? notifyWindow : nullptr;
        gHooks.wantKeyHook = hk.valid && notifyWindow && !registeredWithOs;
        gHooks.keyNotifyHwnd = gHooks.wantKeyHook ? notifyWindow : nullptr;
        gHooks.keyNotifyMsg = gHooks.wantKeyHook ? notifyMessage : 0;
        gHooks.hotkey = gHooks.wantKeyHook ? hk : ParsedSearchHotkey{};
    }
    SyncDedicatedHookThread();
}

bool GenieEffect::WasRecentlyIntercepted(HWND hwnd)
{
    return hwnd
        && hwnd == gLastInterceptedHwndAtom.load(std::memory_order_relaxed)
        && (GetTickCount64() - gLastInterceptedAtAtom.load(std::memory_order_relaxed)) < 700;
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

    auto cacheSnapshotForRestore = [&]()
    {
        if (pixels.empty())
        {
            return;
        }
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
    };

    // When we intercepted the click before Windows minimized the window,
    // the window is still 100% visible on screen — capture an exact live frame
    // right now so there is zero staleness and zero flash!
    if (minimizeAfterOverlay && QueryVisibleWindowRect(targetWindow, srcRect))
    {
        CaptureBitmapToPixels(targetWindow, srcRect, snapW, snapH, pixels);
        cacheSnapshotForRestore();
    }

    if (!minimizeAfterOverlay && gPending.snapshot.hwnd == targetWindow)
    {
        auto pending = std::move(gPending);
        gPending = {};
        srcRect = pending.snapshot.rect;
        snapW = pending.snapshot.width;
        snapH = pending.snapshot.height;
        pixels = std::move(pending.snapshot.pixels);
        auto& session = pending.session;
        if (session)
        {
            if (SetWindowPos(session->hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE))
            {
                session->startedAt = std::chrono::steady_clock::now();
                if (RegisterGenieSession(session))
                {
                    cacheSnapshotForRestore();
                    return;
                }
            }
            DestroyWindow(session->hwnd);
        }
        cacheSnapshotForRestore();
    }

    // Fallback to live PrintWindow capture when minimized via shortcut/taskbar
    // (never BitBlt from screenDc here because Windows may be hiding it).
    if (pixels.empty() && QueryVisibleWindowRect(targetWindow, srcRect))
    {
        CaptureBitmapToPixels(targetWindow, srcRect, snapW, snapH, pixels, false);
        cacheSnapshotForRestore();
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
        for (auto it = gCache.begin(); it != gCache.end(); ++it)
        {
            if (it->hwnd == targetWindow && !it->pixels.empty())
            {
                srcRect = it->rect;
                snapW = it->width;
                snapH = it->height;
                pixels = std::move(it->pixels);
                gCache.erase(it);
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

GenieEffect::BenchmarkStats GenieEffect::RunBenchmark(int overlayWidth,
                                                      int overlayHeight,
                                                      int frames)
{
    BenchmarkStats stats{};
    if (overlayWidth <= 0 || overlayHeight <= 0 || frames <= 0)
    {
        return stats;
    }

    if (!gGenieGpu.EnsureInitialized(false))
    {
        return stats;
    }

    const int snapW = 1440;
    const int snapH = 900;
    std::vector<uint32_t> synthetic(static_cast<size_t>(snapW) * snapH);
    for (int y = 0; y < snapH; ++y)
    {
        for (int x = 0; x < snapW; ++x)
        {
            const uint32_t r = static_cast<uint32_t>((x * 255) / snapW);
            const uint32_t g = static_cast<uint32_t>((y * 255) / snapH);
            const uint32_t b = 180u;
            synthetic[static_cast<size_t>(y) * snapW + x] =
                0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }

    D3D11_TEXTURE2D_DESC snapDesc{};
    snapDesc.Width = static_cast<UINT>(snapW);
    snapDesc.Height = static_cast<UINT>(snapH);
    snapDesc.MipLevels = 1;
    snapDesc.ArraySize = 1;
    snapDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    snapDesc.SampleDesc.Count = 1;
    snapDesc.Usage = D3D11_USAGE_IMMUTABLE;
    snapDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA snapData{};
    snapData.pSysMem = synthetic.data();
    snapData.SysMemPitch = static_cast<UINT>(snapW * 4);

    ComPtr<ID3D11Texture2D> snapTex;
    ComPtr<ID3D11ShaderResourceView> snapSrv;
    if (FAILED(gGenieGpu.device->CreateTexture2D(&snapDesc, &snapData, snapTex.AddressOf()))
        || FAILED(gGenieGpu.device->CreateShaderResourceView(snapTex.Get(), nullptr, snapSrv.AddressOf())))
    {
        return stats;
    }

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = static_cast<UINT>(overlayWidth);
    rtDesc.Height = static_cast<UINT>(overlayHeight);
    rtDesc.MipLevels = 1;
    rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> targetTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(gGenieGpu.device->CreateTexture2D(&rtDesc, nullptr, targetTex.AddressOf()))
        || FAILED(gGenieGpu.device->CreateRenderTargetView(targetTex.Get(), nullptr, rtv.AddressOf())))
    {
        return stats;
    }

    const RECT overlayRc{0, 0, overlayWidth, overlayHeight};
    const RECT sourceRc{120, 80, overlayWidth - 120, overlayHeight - 180};
    const RECT iconRc{overlayWidth / 2 - 36, overlayHeight - 96, overlayWidth / 2 + 36, overlayHeight - 24};

    std::vector<GenieVertex> verts(kGenieVertexCount);
    // Warmup pass so driver shader JIT is excluded from steady-state frame timing.
    for (int w = 0; w < 4; ++w)
    {
        bool hasGeo = false;
        bool vertDock = false;
        BuildGenieStripVertices(overlayRc, sourceRc, iconRc, DockEdge::Bottom, false,
                                kMinimizeDurationSec, snapW, snapH, 0.25f,
                                verts.data(), hasGeo, vertDock);
        SubmitGenieGpuFrame(gGenieGpu, rtv.Get(), snapSrv.Get(),
                            overlayWidth, overlayHeight, verts.data(), hasGeo, vertDock);
        gGenieGpu.context->Flush();
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double toMs = 1000.0 / static_cast<double>(freq.QuadPart);

    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(frames));
    double sum = 0.0;

    for (int i = 0; i < frames; ++i)
    {
        const float progress = static_cast<float>(i + 1) / static_cast<float>(frames + 1);
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);

        bool hasGeo = false;
        bool vertDock = false;
        BuildGenieStripVertices(overlayRc, sourceRc, iconRc, DockEdge::Bottom, false,
                                kMinimizeDurationSec, snapW, snapH, progress,
                                verts.data(), hasGeo, vertDock);
        SubmitGenieGpuFrame(gGenieGpu, rtv.Get(), snapSrv.Get(),
                            overlayWidth, overlayHeight, verts.data(), hasGeo, vertDock);
        gGenieGpu.context->Flush();

        QueryPerformanceCounter(&t1);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * toMs;
        samples.push_back(ms);
        sum += ms;
    }

    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) -> double
    {
        const size_t idx = std::min(
            samples.size() - 1,
            static_cast<size_t>(std::floor(p * static_cast<double>(samples.size() - 1))));
        return samples[idx];
    };

    stats.usedGpu = true;
    stats.frames = frames;
    stats.meanMs = sum / static_cast<double>(frames);
    stats.p50Ms = pct(0.50);
    stats.p95Ms = pct(0.95);
    stats.p99Ms = pct(0.99);
    stats.maxMs = samples.back();

    // Measure 8 reference frames of the legacy CPU 4K bilinear + 5-tap motion-blur
    // pixel loop on the exact same resolution & snapshot for direct speedup comparison.
    {
        std::vector<uint32_t> cpuOut(static_cast<size_t>(overlayWidth) * overlayHeight, 0);
        const uint32_t* src = synthetic.data();
        double cpuSumMs = 0.0;
        constexpr int kCpuFrames = 8;
        for (int f = 0; f < kCpuFrames; ++f)
        {
            const float progress = static_cast<float>(f + 1) / static_cast<float>(kCpuFrames + 1);
            LARGE_INTEGER c0{}, c1{};
            QueryPerformanceCounter(&c0);

            std::memset(cpuOut.data(), 0, cpuOut.size() * sizeof(uint32_t));
            const float srcL = static_cast<float>(sourceRc.left);
            const float srcT = static_cast<float>(sourceRc.top);
            const float srcR = static_cast<float>(sourceRc.right);
            const float srcB = static_cast<float>(sourceRc.bottom);
            const float dstL = static_cast<float>(iconRc.left);
            const float dstT = static_cast<float>(iconRc.top);
            const float dstR = static_cast<float>(iconRc.right);

            const float eased = EaseOutQuart(progress);
            const float easedDeriv = EaseOutQuartDeriv(progress);
            const float pinchPhase = SmootherStep(eased / 0.44f);
            const float nearPhase = SmootherStep(eased / 0.58f);
            const float farPhase = SmootherStep((eased - 0.18f) / 0.82f);
            const float invDur = static_cast<float>(0.42 / kMinimizeDurationSec);
            const float nearVel = (SmootherStepDeriv(eased / 0.58f) / 0.58f) * easedDeriv * invDur;
            const float farVel = (SmootherStepDeriv((eased - 0.18f) / 0.82f) / 0.82f) * easedDeriv * invDur;
            const float alpha = 1.0f - SmoothStep((eased - 0.76f) / 0.24f);

            const float curNearY = srcB + (dstT - srcB) * nearPhase;
            const float curFarY = srcT + (dstT - srcT) * farPhase;
            const float topY = (std::min)(curNearY, curFarY);
            const float botY = (std::max)(curNearY, curFarY);
            const float spanY = botY - topY;
            if (spanY >= 1.0f)
            {
                const int yStart = (std::max)(0, static_cast<int>(std::floor(topY)));
                const int yEnd = (std::min)(overlayHeight - 1, static_cast<int>(std::ceil(botY)));
                const float totalTravel = (std::max)(1.0f, std::fabs(dstT - srcT));
                for (int y = yStart; y <= yEnd; ++y)
                {
                    const float fyScreen = static_cast<float>(y) + 0.5f;
                    const float uRaw = std::clamp((fyScreen - topY) / spanY, 0.0f, 1.0f);
                    const float funnelT = std::clamp(std::fabs(fyScreen - srcT) / totalTravel, 0.0f, 1.0f);
                    const float wallMix = (std::max)(CosineS(funnelT) * pinchPhase,
                                                     farPhase * (0.45f + 0.55f * uRaw));
                    const float xL = srcL + (dstL - srcL) * wallMix;
                    const float xR = srcR + (dstR - srcR) * wallMix;
                    const float rowW = xR - xL;
                    if (rowW < 0.75f) continue;
                    const float rowVel = farVel * (1.0f - uRaw) + nearVel * uRaw;
                    const float blurRadius = std::clamp(rowVel * 4.2f, 0.0f, 22.0f);
                    const int xStart = (std::max)(0, static_cast<int>(std::floor(xL)));
                    const int xEnd = (std::min)(overlayWidth - 1, static_cast<int>(std::ceil(xR)));
                    const float vCenter = uRaw * static_cast<float>(snapH - 1);
                    const float invRowW = static_cast<float>(snapW - 1) / rowW;
                    uint32_t* dstRow = cpuOut.data() + static_cast<size_t>(y) * overlayWidth;
                    for (int x = xStart; x <= xEnd; ++x)
                    {
                        const float fx = (static_cast<float>(x) + 0.5f - xL) * invRowW;
                        float b = 0.0f, g = 0.0f, r = 0.0f;
                        if (blurRadius > 3.5f)
                        {
                            const float s1 = blurRadius * 0.5f;
                            float b0, g0, r0, b1, g1, r1, b2, g2, r2, b3, g3, r3, b4, g4, r4;
                            SampleBilinear(src, snapW, snapH, fx, vCenter - blurRadius, b0, g0, r0);
                            SampleBilinear(src, snapW, snapH, fx, vCenter - s1,         b1, g1, r1);
                            SampleBilinear(src, snapW, snapH, fx, vCenter,              b2, g2, r2);
                            SampleBilinear(src, snapW, snapH, fx, vCenter + s1,         b3, g3, r3);
                            SampleBilinear(src, snapW, snapH, fx, vCenter + blurRadius, b4, g4, r4);
                            b = 0.10f * b0 + 0.22f * b1 + 0.36f * b2 + 0.22f * b3 + 0.10f * b4;
                            g = 0.10f * g0 + 0.22f * g1 + 0.36f * g2 + 0.22f * g3 + 0.10f * g4;
                            r = 0.10f * r0 + 0.22f * r1 + 0.36f * r2 + 0.22f * r3 + 0.10f * r4;
                        }
                        else
                        {
                            SampleBilinear(src, snapW, snapH, fx, vCenter, b, g, r);
                        }
                        dstRow[x] = PackPremulBgra(b, g, r, alpha);
                    }
                }
            }

            QueryPerformanceCounter(&c1);
            cpuSumMs += static_cast<double>(c1.QuadPart - c0.QuadPart) * toMs;
        }
        stats.cpuReferenceMeanMs = cpuSumMs / static_cast<double>(kCpuFrames);
    }

    return stats;
}

} // namespace ld
