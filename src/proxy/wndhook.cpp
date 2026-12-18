// One central WNDPROC subclass for the game's main window.
//
// netui (F8 Steam menu) and fovui (FOV panel in the video menu) both need window messages.
// Subclassing the window separately from each module made their WNDPROCs point at each other
// (netui -> fovui -> netui ...) as soon as both were installed: every message recursed until the
// stack overflowed and the game crashed. Here there is exactly one hook procedure; it keeps the
// real original game procedure and offers each message to the registered handlers in a fixed
// order before passing it on to the game. A handler returns true when it consumed the message.
// If the game replaces the window procedure later, the hook reinstalls itself once with the new
// original procedure (no ping-pong: only this file ever calls SetWindowLongPtr for the window).
#include "state.h"
#include "log.h"
#include <atomic>
#include <mutex>

namespace r6v2 {

static std::atomic<WNDPROC> g_origProc{nullptr};
static HWND g_hwnd = nullptr;
static WndHandler g_handlers[4] = {nullptr, nullptr, nullptr, nullptr};
static int g_handlerCount = 0;
static std::mutex g_mx;
static thread_local int t_depth = 0;

static LRESULT CALLBACK CentralWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    // Safety net: a message that somehow re-enters this procedure more than a few levels deep
    // (a proc that chains back to us) must never recurse without bound.
    if (t_depth > 8) return DefWindowProcW(h, m, w, l);
    ++t_depth;
    WndHandler hs[4];
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        n = g_handlerCount;
        for (int i = 0; i < n; ++i) hs[i] = g_handlers[i];
    }
    bool consumed = false;
    for (int i = 0; i < n && !consumed; ++i)
        if (hs[i] && hs[i](h, m, w, l)) consumed = true;
    LRESULT r = 0;
    if (!consumed) {
        WNDPROC orig = g_origProc.load();
        if (orig && orig != CentralWndProc) r = CallWindowProcW(orig, h, m, w, l);
        else r = DefWindowProcW(h, m, w, l);
    }
    --t_depth;
    return r;
}

void WndHookAdd(WndHandler fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lk(g_mx);
    for (int i = 0; i < g_handlerCount; ++i)
        if (g_handlers[i] == fn) return;
    if (g_handlerCount < 4) g_handlers[g_handlerCount++] = fn;
}

void WndHookInstall() {
    HWND h = g.mainWnd;
    if (!h) return;
    WNDPROC cur = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(h, GWLP_WNDPROC));
    if (cur == CentralWndProc) {
        g_hwnd = h;
        return;
    }
    // Only the game's own (or another tool's) procedure can be here: our hook is not installed.
    g_origProc.store(cur);
    SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(CentralWndProc));
    if (h != g_hwnd) Log("wndhook: subclass installed on %p (orig %p)", h, (void*)cur);
    else Log("wndhook: window procedure was replaced, re-applied (new orig %p)", (void*)cur);
    g_hwnd = h;
}

} // namespace r6v2
