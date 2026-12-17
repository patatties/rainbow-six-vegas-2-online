// Win32 hooks on the game exe's IAT: window style/placement, focus & cursor
// behaviour (test mode), display mode changes (borderless) and redirection of
// the game's writable files (ini files, User, logs, profiles) to Documents\My Games.
#include "state.h"
#include "log.h"
#include <mutex>
#include <set>
#include <cwctype>

namespace r6v2 {

// ---------------------------------------------------------------- files ----
static std::wstring g_cfgPrefix, g_logPrefix, g_cfgDir, g_logDir;
static std::wstring g_userFile;                 // <install>\Binaries\User (relative "User", player settings)
static std::wstring g_ubiPrefix, g_savesDir;     // Documents\My Games\Ubisoft\R6Vegas2 -> My Games\<title>\saves
static std::mutex g_fileMx;
static std::set<std::wstring> g_seenWrites;

static bool StartsWithI(const std::wstring& s, const std::wstring& p) {
    return s.size() >= p.size() && _wcsnicmp(s.c_str(), p.c_str(), p.size()) == 0;
}

static void Seed(const std::wstring& src, const std::wstring& dst, const wchar_t* what) {
    if (!FileExists(dst) && FileExists(src)) {
        BOOL ok = CopyFileW(src.c_str(), dst.c_str(), TRUE);
        LogW(L"%s: seeded %s -> %s (%s)", what, src.c_str(), dst.c_str(), ok ? L"ok" : L"FAILED");
    }
}

// Returns redirected path or empty if not redirected. Everything the game writes goes to
// Documents\My Games\<title>\{config,saves,logs} (AGENTS.md 5.4); nothing into the Steam folder.
static std::wstring Redirect(const wchar_t* in) {
    if (!in || !*in) return {};
    wchar_t full[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(in, MAX_PATH * 2, full, nullptr);
    if (!n || n >= MAX_PATH * 2) return {};
    std::wstring p(full, n);
    if (StartsWithI(p, g_cfgPrefix)) {
        // the game's writable ini files: PCKeller*.ini, Keller*.ini and KellerPecConfig.ini
        // (the read-only Default*.ini stay in the vanilla folder)
        std::wstring name = p.substr(g_cfgPrefix.size());
        if (name.find(L'\\') != std::wstring::npos) return {};
        if (_wcsnicmp(name.c_str(), L"PCKeller", 8) != 0 && _wcsnicmp(name.c_str(), L"Keller", 6) != 0) return {};
        std::wstring dst = g_cfgDir + name;
        Seed(p, dst, L"config");
        return dst;
    }
    if (StartsWithI(p, g_logPrefix)) {
        std::wstring name = p.substr(g_logPrefix.size());
        if (name.find(L'\\') != std::wstring::npos) return {};
        return g_logDir + name;
    }
    if (!g_userFile.empty() && _wcsicmp(p.c_str(), g_userFile.c_str()) == 0) {
        std::wstring dst = g_cfgDir + L"User";
        Seed(p, dst, L"config");
        return dst;
    }
    if (!g_ubiPrefix.empty()) {
        if (StartsWithI(p, g_ubiPrefix)) return g_savesDir + p.substr(g_ubiPrefix.size());
        // the folder itself (CreateDirectory / attributes without trailing backslash)
        if (p.size() + 1 == g_ubiPrefix.size() && StartsWithI(g_ubiPrefix, p)) return g_savesDir.substr(0, g_savesDir.size() - 1);
    }
    return {};
}

// One time: copy (never move) existing profiles from the game's own folder into saves\.
static void ImportUbisoftSaves() {
    std::wstring marker = g_savesDir + L"imported-from-ubisoft-folder.txt";
    if (FileExists(marker)) return;
    std::wstring src = g_ubiPrefix;
    int copied = 0, kept = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) { LogW(L"saves: nothing to import from %s", src.c_str()); }
    else {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring d = g_savesDir + fd.cFileName;
            if (FileExists(d)) { ++kept; continue; }
            if (CopyFileW((src + fd.cFileName).c_str(), d.c_str(), TRUE)) ++copied;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        LogW(L"saves: imported %d file(s) from %s (copied, originals untouched; %d already present)", copied, src.c_str(), kept);
    }
    HANDLE f = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const char txt[] = "Profiles were copied once from Documents\\My Games\\Ubisoft\\R6Vegas2\\ (originals untouched).\r\n"
                           "Delete this file to import again (existing files here are never overwritten).\r\n";
        DWORD w;
        WriteFile(f, txt, sizeof txt - 1, &w, nullptr);
        CloseHandle(f);
    }
}

static void NoteWrite(const wchar_t* path, const wchar_t* redirected) {
    std::lock_guard<std::mutex> lk(g_fileMx);
    std::wstring key = path ? path : L"";
    if (g_seenWrites.size() > 2000 || !g_seenWrites.insert(key).second) return;
    LogW(L"write-open: %s%s%s", key.c_str(), redirected ? L" => " : L"", redirected ? redirected : L"");
}

// ----------------------------------------------------------- map state ----
// The game loads levels as <name>.rmpc packages. The front end (main menu) is the PEC HQ map
// ([URL] LocalMap=PEC_HQ_Map.rmpc); any other .rmpc that gets opened means a mission/hunt/MP level.
static volatile LONG g_inGameMap = 0;
static wchar_t g_mapName[128] = L"";

static volatile LONG g_frontEnd = 0;
bool InGameMap() { return g_inGameMap != 0; }
bool InFrontEnd() { return g_frontEnd != 0; }

static void NoteMapOpen(const wchar_t* path) {
    if (!path) return;
    size_t n = wcslen(path);
    if (n < 6 || _wcsicmp(path + n - 5, L".rmpc") != 0) return;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    bool front = _wcsnicmp(name, L"PEC_HQ_Map", 10) == 0;
    std::lock_guard<std::mutex> lk(g_fileMx);
    if (_wcsicmp(name, g_mapName) == 0) return;
    wcsncpy_s(g_mapName, name, _TRUNCATE);
    InterlockedExchange(&g_inGameMap, front ? 0 : 1);
    InterlockedExchange(&g_frontEnd, front ? 1 : 0);
    LogW(L"map: %s opened -> %s", name, front ? L"front end (main menu)" : L"in-game level");
}

using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using GetFileAttributesW_t = DWORD(WINAPI*)(LPCWSTR);
using GetFileAttributesExW_t = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using DeleteFileW_t = BOOL(WINAPI*)(LPCWSTR);
using MoveFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR);
using FindFirstFileW_t = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
static CreateFileW_t oCreateFileW = CreateFileW;
static CreateFileA_t oCreateFileA = CreateFileA;
static GetFileAttributesW_t oGetFileAttributesW = GetFileAttributesW;
static GetFileAttributesExW_t oGetFileAttributesExW = GetFileAttributesExW;
static DeleteFileW_t oDeleteFileW = DeleteFileW;
static MoveFileW_t oMoveFileW = MoveFileW;
static FindFirstFileW_t oFindFirstFileW = FindFirstFileW;

static bool IsWrite(DWORD access, DWORD disp) {
    return (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_ALL)) ||
           disp == CREATE_ALWAYS || disp == CREATE_NEW || disp == TRUNCATE_EXISTING;
}

static HANDLE WINAPI hCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                  DWORD flags, HANDLE tmpl) {
    std::wstring r = Redirect(name);
    NoteMapOpen(name);
    if (IsWrite(access, disp)) NoteWrite(name, r.empty() ? nullptr : r.c_str());
    return oCreateFileW(r.empty() ? name : r.c_str(), access, share, sa, disp, flags, tmpl);
}
static HANDLE WINAPI hCreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                  DWORD flags, HANDLE tmpl) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    NoteMapOpen(w.c_str());
    if (IsWrite(access, disp)) NoteWrite(w.c_str(), r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateFileW(r.c_str(), access, share, sa, disp, flags, tmpl);
    return oCreateFileA(name, access, share, sa, disp, flags, tmpl);
}
static DWORD WINAPI hGetFileAttributesW(LPCWSTR name) {
    std::wstring r = Redirect(name);
    return oGetFileAttributesW(r.empty() ? name : r.c_str());
}
static BOOL WINAPI hGetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS lvl, LPVOID info) {
    std::wstring r = Redirect(name);
    return oGetFileAttributesExW(r.empty() ? name : r.c_str(), lvl, info);
}
static BOOL WINAPI hDeleteFileW(LPCWSTR name) {
    std::wstring r = Redirect(name);
    NoteWrite(name, r.empty() ? nullptr : r.c_str());
    return oDeleteFileW(r.empty() ? name : r.c_str());
}
static BOOL WINAPI hMoveFileW(LPCWSTR a, LPCWSTR b) {
    std::wstring ra = Redirect(a), rb = Redirect(b);
    NoteWrite(b, rb.empty() ? nullptr : rb.c_str());
    return oMoveFileW(ra.empty() ? a : ra.c_str(), rb.empty() ? b : rb.c_str());
}
using CreateDirectoryW_t = BOOL(WINAPI*)(LPCWSTR, LPSECURITY_ATTRIBUTES);
using CreateDirectoryA_t = BOOL(WINAPI*)(LPCSTR, LPSECURITY_ATTRIBUTES);
static CreateDirectoryW_t oCreateDirectoryW = CreateDirectoryW;
static CreateDirectoryA_t oCreateDirectoryA = CreateDirectoryA;
static BOOL WINAPI hCreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa) {
    std::wstring r = Redirect(name);
    NoteWrite(name, r.empty() ? nullptr : r.c_str());
    return oCreateDirectoryW(r.empty() ? name : r.c_str(), sa);
}
static BOOL WINAPI hCreateDirectoryA(LPCSTR name, LPSECURITY_ATTRIBUTES sa) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    NoteWrite(w.c_str(), r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateDirectoryW(r.c_str(), sa);
    return oCreateDirectoryA(name, sa);
}
static HANDLE WINAPI hFindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW fd) {
    std::wstring r = Redirect(name);
    return oFindFirstFileW(r.empty() ? name : r.c_str(), fd);
}

// --------------------------------------------------------------- window ----
using CreateWindowExW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using CreateWindowExA_t = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using ShowWindow_t = BOOL(WINAPI*)(HWND, int);
using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindow_t = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
using HwndFn_t = HWND(WINAPI*)(HWND);
using BoolHwnd_t = BOOL(WINAPI*)(HWND);
using GetHwnd_t = HWND(WINAPI*)();
using ClipCursor_t = BOOL(WINAPI*)(const RECT*);
using SetCursorPos_t = BOOL(WINAPI*)(int, int);
using ChangeDisplaySettingsW_t = LONG(WINAPI*)(DEVMODEW*, DWORD);
using ChangeDisplaySettingsA_t = LONG(WINAPI*)(DEVMODEA*, DWORD);
using ChangeDisplaySettingsExW_t = LONG(WINAPI*)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
using SetWindowLongW_t = LONG(WINAPI*)(HWND, int, LONG);

static CreateWindowExW_t oCreateWindowExW = CreateWindowExW;
static CreateWindowExA_t oCreateWindowExA = CreateWindowExA;
static ShowWindow_t oShowWindow = ShowWindow;
static SetWindowPos_t oSetWindowPos = SetWindowPos;
static MoveWindow_t oMoveWindow = MoveWindow;
static BoolHwnd_t oSetForegroundWindow = SetForegroundWindow;
static HwndFn_t oSetActiveWindow = SetActiveWindow;
static HwndFn_t oSetFocus = SetFocus;
static BoolHwnd_t oBringWindowToTop = BringWindowToTop;
static GetHwnd_t oGetForegroundWindow = GetForegroundWindow;
static GetHwnd_t oGetActiveWindow = GetActiveWindow;
static GetHwnd_t oGetFocus = GetFocus;
static ClipCursor_t oClipCursor = ClipCursor;
static SetCursorPos_t oSetCursorPos = SetCursorPos;
static ChangeDisplaySettingsW_t oChangeDisplaySettingsW = ChangeDisplaySettingsW;
static ChangeDisplaySettingsA_t oChangeDisplaySettingsA = ChangeDisplaySettingsA;
static ChangeDisplaySettingsExW_t oChangeDisplaySettingsExW = ChangeDisplaySettingsExW;
static SetWindowLongW_t oSetWindowLongW = SetWindowLongW;

static bool IsMain(HWND h) { return h && h == g.mainWnd; }

static DWORD StyleFor(DWORD style) {
    DWORD keepVis = style & WS_VISIBLE;
    if (g.cfg.mode == WindowMode::Windowed) return WS_OVERLAPPEDWINDOW | keepVis;
    return WS_POPUP | keepVis; // borderless & fullscreen
}

static RECT MonitorRectFor(HWND h) {
    HMONITOR mon = h ? MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    return mi.rcMonitor;
}

// Size and place the main window. Windowed: client area = render size (may exceed the screen).
// Borderless: covers the monitor; D3D scales the back buffer into it.
void PlaceMainWindow(HWND hwnd, int clientW, int clientH) {
    if (!hwnd) return;
    UINT flags = SWP_NOACTIVATE | SWP_FRAMECHANGED;
    HWND after = g.test ? HWND_BOTTOM : HWND_TOP;
    if (g.test) flags |= SWP_NOOWNERZORDER;
    if (g.cfg.mode == WindowMode::Windowed) {
        RECT rc{0, 0, clientW, clientH};
        DWORD st = (DWORD)GetWindowLongW(hwnd, GWL_STYLE), ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
        AdjustWindowRectEx(&rc, st, FALSE, ex);
        RECT mon = MonitorRectFor(hwnd);
        int x = mon.left + 32, y = mon.top + 32;
        oSetWindowPos(hwnd, after, x, y, rc.right - rc.left, rc.bottom - rc.top, flags);
    } else {
        RECT mon = MonitorRectFor(hwnd);
        oSetWindowPos(hwnd, after, mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top, flags);
    }
}

// The game's viewport becomes the main window; a splash screen (UE3 shows one while loading) does not.
static bool IsSplash(const wchar_t* cls, DWORD ex) {
    if (ex & WS_EX_TOOLWINDOW) return true;
    if (!cls) return false;
    std::wstring c = cls;
    for (auto& ch : c) ch = (wchar_t)towlower(ch);
    return c.find(L"splash") != std::wstring::npos;
}

static HWND WINAPI hCreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int w, int h,
                                    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    wchar_t clsBuf[64] = L"#atom";
    if (cls && HIWORD(cls)) wcsncpy_s(clsBuf, cls, _TRUNCATE);
    bool top = !parent && !(style & WS_CHILD);
    bool candidate = top && w > 0 && h > 0 && !g.mainWnd && !IsSplash(cls && HIWORD(cls) ? clsBuf : nullptr, ex);
    DWORD origStyle = style, origEx = ex;
    if (candidate) {
        style = StyleFor(style);
        ex &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    }
    // Test mode: no top-level window of the game may take focus or sit on top (splash included).
    if (g.test && top) { ex &= ~WS_EX_TOPMOST; ex |= WS_EX_NOACTIVATE; style &= ~WS_VISIBLE; }
    HWND r = oCreateWindowExW(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    LogW(L"CreateWindowExW cls=%s title=%s style=%08X->%08X ex=%08X->%08X %dx%d at %d,%d parent=%p -> %p%s",
         clsBuf, title ? title : L"", origStyle, style, origEx, ex, w, h, x, y, parent, r, candidate ? L" [main]" : L"");
    if (candidate && r) {
        g.mainWnd = r;
        PlaceMainWindow(r, g.cfg.width, g.cfg.height);
    }
    if (g.test && top && r && (origStyle & WS_VISIBLE)) {
        oShowWindow(r, SW_SHOWNOACTIVATE);
        oSetWindowPos(r, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return r;
}

static HWND WINAPI hCreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                                    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    // The game uses the W variant for its viewport; A windows are only logged (and kept in the background in test mode).
    bool top = !parent && !(style & WS_CHILD);
    DWORD origStyle = style;
    if (g.test && top) { ex &= ~WS_EX_TOPMOST; ex |= WS_EX_NOACTIVATE; style &= ~WS_VISIBLE; }
    HWND r = oCreateWindowExA(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    Log("CreateWindowExA cls=%s title=%s style=%08X %dx%d -> %p", (cls && HIWORD(cls)) ? cls : "#atom",
        title ? title : "", origStyle, w, h, r);
    if (g.test && top && r && (origStyle & WS_VISIBLE)) {
        oShowWindow(r, SW_SHOWNOACTIVATE);
        oSetWindowPos(r, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return r;
}

// Make hwnd the main window after the fact: when the D3D device turns out to render into another
// window than the one picked at creation, or when the DLL was injected after the window existed.
void AdoptMainWindow(HWND hwnd) {
    if (!hwnd) return;
    if (g.mainWnd != hwnd) Log("main window: %p (was %p)", hwnd, g.mainWnd);
    g.mainWnd = hwnd;
    DWORD st = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
    DWORD ns = StyleFor(st);
    DWORD ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
    DWORD nex = ex & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    if (g.test) nex = (nex & ~WS_EX_TOPMOST) | WS_EX_NOACTIVATE;
    if (ns != st) oSetWindowLongW(hwnd, GWL_STYLE, (LONG)ns);
    if (nex != ex) oSetWindowLongW(hwnd, GWL_EXSTYLE, (LONG)nex);
    Log("main window style %08X->%08X ex %08X->%08X", st, ns, ex, nex);
    PlaceMainWindow(hwnd, g.cfg.width, g.cfg.height);
}

static BOOL WINAPI hShowWindow(HWND h, int cmd) {
    if (g.test && IsMain(h)) {
        if (cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT || cmd == SW_SHOWMAXIMIZED)
            cmd = SW_SHOWNOACTIVATE;
        BOOL r = oShowWindow(h, cmd);
        oSetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return r;
    }
    if (IsMain(h) && cmd == SW_SHOWMAXIMIZED) cmd = SW_SHOWNORMAL;
    return oShowWindow(h, cmd);
}

static BOOL WINAPI hSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (IsMain(h)) {
        // Keep our own placement: the game sizes the window for its own (16:9-era) idea of the screen.
        Log("SetWindowPos(main) after=%p %d,%d %dx%d flags=%X (overridden)", after, x, y, cx, cy, flags);
        if (g.test) { flags |= SWP_NOACTIVATE; after = HWND_BOTTOM; flags &= ~SWP_NOZORDER; }
        else if (after == HWND_TOPMOST) after = HWND_TOP;
        flags |= SWP_NOMOVE | SWP_NOSIZE;
        return oSetWindowPos(h, after, x, y, cx, cy, flags);
    }
    return oSetWindowPos(h, after, x, y, cx, cy, flags);
}

static BOOL WINAPI hMoveWindow(HWND h, int x, int y, int w, int hh, BOOL repaint) {
    if (IsMain(h)) {
        Log("MoveWindow(main) %d,%d %dx%d (ignored)", x, y, w, hh);
        return TRUE;
    }
    return oMoveWindow(h, x, y, w, hh, repaint);
}

static LONG WINAPI hSetWindowLongW(HWND h, int idx, LONG v) {
    if (IsMain(h) && idx == GWL_STYLE) {
        LONG nv = (LONG)StyleFor((DWORD)v);
        Log("SetWindowLongW(main, GWL_STYLE, %08X -> %08X)", v, nv);
        v = nv;
    } else if (IsMain(h) && idx == GWL_EXSTYLE && g.test) {
        v = (v & ~WS_EX_TOPMOST) | WS_EX_NOACTIVATE;
    }
    return oSetWindowLongW(h, idx, v);
}

static BOOL WINAPI hSetForegroundWindow(HWND h) {
    if (g.test) { Log("SetForegroundWindow blocked (test mode)"); return TRUE; }
    return oSetForegroundWindow(h);
}
static HWND WINAPI hSetActiveWindow(HWND h) {
    if (g.test) return g.mainWnd;
    return oSetActiveWindow(h);
}
static HWND WINAPI hSetFocus(HWND h) {
    if (g.test) return g.mainWnd;
    return oSetFocus(h);
}
static BOOL WINAPI hBringWindowToTop(HWND h) {
    if (g.test) return TRUE;
    return oBringWindowToTop(h);
}
static HWND WINAPI hGetForegroundWindow() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetForegroundWindow();
}
static HWND WINAPI hGetActiveWindow() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetActiveWindow();
}
static HWND WINAPI hGetFocus() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetFocus();
}

using KeyState_t = SHORT(WINAPI*)(int);
static KeyState_t oGetAsyncKeyState = GetAsyncKeyState;
static KeyState_t oGetKeyState = GetKeyState;
// Test mode: the game sees only scripted keys (devtools.cpp), never what the user types elsewhere.
static SHORT WINAPI hGetAsyncKeyState(int vk) {
    if (g.test) return DevKeyState(vk);
    return oGetAsyncKeyState(vk);
}
static SHORT WINAPI hGetKeyState(int vk) {
    if (g.test) return DevKeyState(vk);
    return oGetKeyState(vk);
}

using GetCursorPos_t = BOOL(WINAPI*)(LPPOINT);
static GetCursorPos_t oGetCursorPos = GetCursorPos;
static BOOL WINAPI hGetCursorPos(LPPOINT p) {
    if (p && DevCursor(*p)) return TRUE;
    return oGetCursorPos(p);
}

// Test mode: the viewport's CaptureMouseInput calls SetCapture + ShowCursor(FALSE) (until the count is
// negative). Neither may affect the real desktop cursor, so they are answered without doing anything.
using SetCapture_t = HWND(WINAPI*)(HWND);
using ReleaseCapture_t = BOOL(WINAPI*)();
using ShowCursor_t = int(WINAPI*)(BOOL);
static SetCapture_t oSetCapture = SetCapture;
static ReleaseCapture_t oReleaseCapture = ReleaseCapture;
static ShowCursor_t oShowCursor = ShowCursor;
static HWND g_fakeCapture = nullptr;
static int g_fakeCursorCount = 0;
static HWND WINAPI hSetCapture(HWND h) {
    if (!g.noInputCapture) return oSetCapture(h);
    HWND prev = g_fakeCapture;
    g_fakeCapture = h;
    if (prev != h) Log("SetCapture(%p): the game captures the mouse (test mode: not applied to the desktop)", h);
    return prev;
}
static BOOL WINAPI hReleaseCapture() {
    if (!g.noInputCapture) return oReleaseCapture();
    g_fakeCapture = nullptr;
    return TRUE;
}
static int WINAPI hShowCursor(BOOL show) {
    if (!g.noInputCapture) return oShowCursor(show);
    g_fakeCursorCount += show ? 1 : -1;
    return g_fakeCursorCount;
}

// Test hook ("focus" command): tell the game's viewport it was activated and got the keyboard focus,
// by sending the activation messages to its own window procedure. Nothing changes on the desktop:
// the window stays WS_EX_NOACTIVATE at the bottom of the z-order, the real focus stays where it is.
// Together with the GetFocus/GetForegroundWindow answers this makes the viewport capture "the mouse"
// (bCapturingMouseInput), so it reads the scripted DirectInput mouse data.
void FakeActivate() {
    HWND w = g.mainWnd;
    if (!w || !g.fakeFocus) { Log("focus: no main window or fake focus off"); return; }
    PostMessageW(w, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageW(w, WM_NCACTIVATE, TRUE, 0);
    PostMessageW(w, WM_ACTIVATE, MAKEWPARAM(WA_ACTIVE, 0), 0);
    PostMessageW(w, WM_SETFOCUS, 0, 0);
    Log("focus: posted WM_ACTIVATEAPP/WM_NCACTIVATE/WM_ACTIVATE/WM_SETFOCUS to %p (no real focus change; capture %p)", w,
        g_fakeCapture);
}

static BOOL WINAPI hClipCursor(const RECT* r) {
    if (g.noInputCapture) return TRUE;
    return oClipCursor(r);
}
static BOOL WINAPI hSetCursorPos(int x, int y) {
    if (g.noInputCapture) return TRUE;
    return oSetCursorPos(x, y);
}

static bool BlockDisplayChange() { return g.test || g.cfg.mode != WindowMode::Fullscreen; }
static LONG WINAPI hChangeDisplaySettingsW(DEVMODEW* dm, DWORD fl) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsW blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsW(dm, fl);
}
static LONG WINAPI hChangeDisplaySettingsA(DEVMODEA* dm, DWORD fl) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsA blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsA(dm, fl);
}
static LONG WINAPI hChangeDisplaySettingsExW(LPCWSTR dev, DEVMODEW* dm, HWND w, DWORD fl, LPVOID p) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsExW blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsExW(dev, dm, w, fl, p);
}

template <typename T>
static void Hook(const char* dll, const char* fn, T hook, T& orig) {
    void* prev = PatchIat(GetModuleHandleW(nullptr), dll, fn, reinterpret_cast<void*>(hook));
    if (prev) orig = reinterpret_cast<T>(prev);
}

void InstallWin32Hooks() {
    g_cfgPrefix = g.installRoot + L"KellerGame\\Config\\";
    g_logPrefix = g.installRoot + L"KellerGame\\Logs\\";
    g_cfgDir = MyGamesSubDir(L"config");
    g_logDir = MyGamesSubDir(L"logs");
    g_userFile = g.installRoot + L"Binaries\\User";
    g_savesDir = MyGamesSubDir(L"saves");
    {   // MyGamesDir() = <Documents>\My Games\<title>\  ->  <Documents>\My Games\Ubisoft\R6Vegas2\ (where the game keeps profiles)
        std::wstring mg = MyGamesDir();
        std::wstring parent = mg.substr(0, mg.size() - 1);
        parent = parent.substr(0, parent.find_last_of(L'\\') + 1);
        g_ubiPrefix = parent + L"Ubisoft\\R6Vegas2\\";
    }
    LogW(L"saves: %s => %s", g_ubiPrefix.c_str(), g_savesDir.c_str());
    ImportUbisoftSaves();

    Hook("KERNEL32.dll", "CreateFileW", hCreateFileW, oCreateFileW);
    Hook("KERNEL32.dll", "CreateFileA", hCreateFileA, oCreateFileA);
    Hook("KERNEL32.dll", "GetFileAttributesW", hGetFileAttributesW, oGetFileAttributesW);
    Hook("KERNEL32.dll", "GetFileAttributesExW", hGetFileAttributesExW, oGetFileAttributesExW);
    Hook("KERNEL32.dll", "DeleteFileW", hDeleteFileW, oDeleteFileW);
    Hook("KERNEL32.dll", "MoveFileW", hMoveFileW, oMoveFileW);
    Hook("KERNEL32.dll", "FindFirstFileW", hFindFirstFileW, oFindFirstFileW);
    Hook("KERNEL32.dll", "CreateDirectoryW", hCreateDirectoryW, oCreateDirectoryW);
    Hook("KERNEL32.dll", "CreateDirectoryA", hCreateDirectoryA, oCreateDirectoryA);

    Hook("USER32.dll", "CreateWindowExW", hCreateWindowExW, oCreateWindowExW);
    Hook("USER32.dll", "CreateWindowExA", hCreateWindowExA, oCreateWindowExA);
    Hook("USER32.dll", "ShowWindow", hShowWindow, oShowWindow);
    Hook("USER32.dll", "SetWindowPos", hSetWindowPos, oSetWindowPos);
    Hook("USER32.dll", "MoveWindow", hMoveWindow, oMoveWindow);
    Hook("USER32.dll", "SetWindowLongW", hSetWindowLongW, oSetWindowLongW);
    Hook("USER32.dll", "SetForegroundWindow", hSetForegroundWindow, oSetForegroundWindow);
    Hook("USER32.dll", "SetActiveWindow", hSetActiveWindow, oSetActiveWindow);
    Hook("USER32.dll", "SetFocus", hSetFocus, oSetFocus);
    Hook("USER32.dll", "BringWindowToTop", hBringWindowToTop, oBringWindowToTop);
    Hook("USER32.dll", "GetForegroundWindow", hGetForegroundWindow, oGetForegroundWindow);
    Hook("USER32.dll", "GetActiveWindow", hGetActiveWindow, oGetActiveWindow);
    Hook("USER32.dll", "GetFocus", hGetFocus, oGetFocus);
    Hook("USER32.dll", "ClipCursor", hClipCursor, oClipCursor);
    Hook("USER32.dll", "GetCursorPos", hGetCursorPos, oGetCursorPos);
    Hook("USER32.dll", "GetAsyncKeyState", hGetAsyncKeyState, oGetAsyncKeyState);
    Hook("USER32.dll", "GetKeyState", hGetKeyState, oGetKeyState);
    Hook("USER32.dll", "SetCursorPos", hSetCursorPos, oSetCursorPos);
    Hook("USER32.dll", "SetCapture", hSetCapture, oSetCapture);
    Hook("USER32.dll", "ReleaseCapture", hReleaseCapture, oReleaseCapture);
    Hook("USER32.dll", "ShowCursor", hShowCursor, oShowCursor);
    Hook("USER32.dll", "ChangeDisplaySettingsW", hChangeDisplaySettingsW, oChangeDisplaySettingsW);
    Hook("USER32.dll", "ChangeDisplaySettingsA", hChangeDisplaySettingsA, oChangeDisplaySettingsA);
    Hook("USER32.dll", "ChangeDisplaySettingsExW", hChangeDisplaySettingsExW, oChangeDisplaySettingsExW);
}

} // namespace r6v2
