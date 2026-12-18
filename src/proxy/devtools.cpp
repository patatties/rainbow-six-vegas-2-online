// Test and analysis hooks. Only active in test mode (--test): nothing here runs in a normal game.
//   - command file  Documents\My Games\<title>\cache\run\cmd.txt  (one command per line, appended by
//     the test script; executed in order, each line once)
//   - scripted input: in test mode the game sees ONLY scripted keys, never the real keyboard/mouse
//     (DirectInput GetDeviceState/GetDeviceData and GetAsyncKeyState/GetKeyState are filtered)
//   - back buffer screenshots on request, fps cap changes, D3D frame trace, memory peek and an image
//     dump of the (decrypted, in-memory) game module for offline analysis. Dumps go to the folder
//     given in the command (work\, never the repo).
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include <d3d9.h>
#include <vector>
#include <deque>
#include <string>
#include <cstdio>
#include <cstdarg>

namespace r6v2 {

// ------------------------------------------------------------ input ----
struct KeyName { const char* name; BYTE dik; BYTE vk; };
static const KeyName kKeys[] = {
    {"ESCAPE", 0x01, VK_ESCAPE}, {"RETURN", 0x1C, VK_RETURN}, {"ENTER", 0x1C, VK_RETURN}, {"SPACE", 0x39, VK_SPACE},
    {"UP", 0xC8, VK_UP},         {"DOWN", 0xD0, VK_DOWN},     {"LEFT", 0xCB, VK_LEFT},    {"RIGHT", 0xCD, VK_RIGHT},
    {"TAB", 0x0F, VK_TAB},       {"BACK", 0x0E, VK_BACK},     {"W", 0x11, 'W'},           {"A", 0x1E, 'A'},
    {"S", 0x1F, 'S'},            {"D", 0x20, 'D'},            {"E", 0x12, 'E'},           {"F", 0x21, 'F'},
    {"Q", 0x10, 'Q'},            {"R", 0x13, 'R'},            {"Y", 0x15, 'Y'},           {"N", 0x31, 'N'},
    {"1", 0x02, '1'},            {"2", 0x03, '2'},            {"3", 0x04, '3'},           {"F1", 0x3B, VK_F1},
    {"F10", 0x44, VK_F10},       {"F8", 0x42, VK_F8},         {"TILDE", 0x29, VK_OEM_3},   {"LSHIFT", 0x2A, VK_LSHIFT}, {"LCTRL", 0x1D, VK_LCONTROL},
};

static CRITICAL_SECTION g_inCs;
static BYTE g_dikDown[256];
static BYTE g_vkDown[256];
struct PendingUp { ULONGLONG at; BYTE dik, vk; int chan; };
static std::vector<PendingUp> g_ups;
struct DiEvent { BYTE dik; bool down; DWORD time; DWORD seq; };
static std::deque<DiEvent> g_events;
static DWORD g_seq = 1;
static bool g_mouseDown[3];
static ULONGLONG g_mouseUpAt[3] = {0,0,0};
static volatile LONG g_lookX = 0, g_lookY = 0;   // pending scripted mouse movement ("look dx dy")
static volatile LONG g_mouseUsedState = 0, g_mouseUsedData = 0;
static bool g_inputInit = false;

// "spin rx ry seconds": a constant scripted mouse speed in counts per second (real time, not per frame),
// so the view turns at the same angular speed at any frame rate. Used for the high-fps jitter tests.
static volatile LONG g_spinOn = 0;
static double g_spinRx = 0, g_spinRy = 0, g_spinAccX = 0, g_spinAccY = 0;
static LONGLONG g_spinLast = 0, g_spinEnd = 0, g_qpfreq = 0;
static void SpinTake(LONG& dx, LONG& dy) {
    dx = dy = 0;
    if (!g_spinOn) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG t = now.QuadPart < g_spinEnd ? now.QuadPart : g_spinEnd;
    double dt = double(t - g_spinLast) / double(g_qpfreq);
    if (dt < 0) dt = 0;
    g_spinLast = t;
    g_spinAccX += g_spinRx * dt;
    g_spinAccY += g_spinRy * dt;
    dx = (LONG)g_spinAccX; g_spinAccX -= dx;
    dy = (LONG)g_spinAccY; g_spinAccY -= dy;
    if (now.QuadPart >= g_spinEnd) { InterlockedExchange(&g_spinOn, 0); Log("spin: done"); }
}
static void SpinStart(double rx, double ry, double sec) {
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    g_qpfreq = f.QuadPart;
    g_spinRx = rx; g_spinRy = ry; g_spinAccX = g_spinAccY = 0;
    g_spinLast = now.QuadPart;
    g_spinEnd = now.QuadPart + (LONGLONG)(sec * f.QuadPart);
    InterlockedExchange(&g_spinOn, 1);
    Log("spin: %.1f / %.1f counts/s for %.1f s", rx, ry, sec);
}

static void InputInit() {
    if (g_inputInit) return;
    InitializeCriticalSection(&g_inCs);
    g_inputInit = true;
}

static int g_chan = 2 | 4; // 1 = DirectInput, 2 = window messages, 4 = GetKeyState/GetAsyncKeyState
// (the viewport releases a held key as soon as GetKeyState says it is up, so held keys need 4 as well)
static void Press(BYTE dik, BYTE vk, bool down, int chan) {
    if (chan & 1) {
        g_dikDown[dik] = down ? 0x80 : 0;
        g_events.push_back({dik, down, GetTickCount(), g_seq++});
        if (g_events.size() > 256) g_events.pop_front();
    }
    if (chan & 4) g_vkDown[vk] = down ? 0x80 : 0;
    if (!(chan & 2)) return;
    // The viewport may also read window messages: post them to the game window (our own process,
    // never the desktop, no focus change).
    if (g.mainWnd) PostMessageW(g.mainWnd, down ? WM_KEYDOWN : WM_KEYUP, vk, down ? 1 : 0xC0000001);
}

static bool TapKey(const std::string& name, int ms, int chan) {
    for (auto& k : kKeys) {
        if (_stricmp(k.name, name.c_str()) != 0) continue;
        EnterCriticalSection(&g_inCs);
        Press(k.dik, k.vk, true, chan);
        g_ups.push_back({GetTickCount64() + (ms > 0 ? ms : 120), k.dik, k.vk, chan});
        LeaveCriticalSection(&g_inCs);
        return true;
    }
    return false;
}

static void InputTick() {
    ULONGLONG now = GetTickCount64();
    EnterCriticalSection(&g_inCs);
    for (size_t i = 0; i < g_ups.size();) {
        if (g_ups[i].at <= now) { Press(g_ups[i].dik, g_ups[i].vk, false, g_ups[i].chan); g_ups.erase(g_ups.begin() + i); }
        else ++i;
    }
    for (int b = 0; b < 3; ++b) if (g_mouseDown[b] && g_mouseUpAt[b] && now >= g_mouseUpAt[b]) { g_mouseDown[b] = false; g_mouseUpAt[b] = 0; if (b == 0) { g_vkDown[VK_LBUTTON] = 0; if (g.mainWnd) PostMessageW(g.mainWnd, WM_LBUTTONUP, 0, 0); } }
    LeaveCriticalSection(&g_inCs);
}

// DirectInput device filter (test mode): the game only ever sees scripted input.
enum DevKind { DevOther = 0, DevKeyboard = 1, DevMouse = 2 };
using GetState_t = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DWORD, LPVOID);
using GetData_t = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DWORD, void*, LPDWORD, DWORD);
struct DevEntry { IUnknown* dev; int kind; };
static std::vector<DevEntry> g_devs;
struct VtEntry { void** vt; GetState_t st; GetData_t dt; };
static std::vector<VtEntry> g_vts;

static int KindOf(IUnknown* d) {
    for (auto& e : g_devs) if (e.dev == d) return e.kind;
    return DevOther;
}
static VtEntry* VtOf(IUnknown* d) {
    void** vt = *reinterpret_cast<void***>(d);
    for (auto& e : g_vts) if (e.vt == vt) return &e;
    return nullptr;
}

static HRESULT STDMETHODCALLTYPE hGetDeviceState(IUnknown* dev, DWORD cb, LPVOID data) {
    EnterCriticalSection(&g_inCs);
    VtEntry* v = VtOf(dev);
    GetState_t o = v ? v->st : nullptr;
    int kind = KindOf(dev);
    LeaveCriticalSection(&g_inCs);
    HRESULT hr = o ? o(dev, cb, data) : E_FAIL;
    if (!g.test || !data) return hr;
    memset(data, 0, cb);
    if (kind == DevKeyboard && cb >= 256) {
        EnterCriticalSection(&g_inCs);
        memcpy(data, g_dikDown, 256);
        LeaveCriticalSection(&g_inCs);
    } else if (kind == DevMouse && cb >= 16) {
        BYTE* b = static_cast<BYTE*>(data);
        for (int i = 0; i < 3; ++i) b[12 + i] = g_mouseDown[i] ? 0x80 : 0;
        if (!g_mouseUsedState) { g_mouseUsedState = 1; Log("test input: the game polls the mouse (GetDeviceState)"); }
        LONG* l = static_cast<LONG*>(data);
        LONG sx, sy;
        SpinTake(sx, sy);
        l[0] = InterlockedExchange(&g_lookX, 0) + sx;
        l[1] = InterlockedExchange(&g_lookY, 0) + sy;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE hGetDeviceData(IUnknown* dev, DWORD cbObj, void* rg, LPDWORD inout, DWORD flags) {
    EnterCriticalSection(&g_inCs);
    VtEntry* v = VtOf(dev);
    GetData_t o = v ? v->dt : nullptr;
    int kind = KindOf(dev);
    LeaveCriticalSection(&g_inCs);
    DWORD cap = inout ? *inout : 0;
    HRESULT hr = o ? o(dev, cbObj, rg, inout, flags) : E_FAIL;
    if (!g.test || !inout) return hr;
    DWORD n = 0;
    if (kind == DevKeyboard) {
        EnterCriticalSection(&g_inCs);
        bool peek = (flags & 1 /*DIGDD_PEEK*/) != 0;
        size_t avail = g_events.size();
        if (rg) {
            for (; n < cap && n < avail; ++n) {
                BYTE* p = static_cast<BYTE*>(rg) + n * cbObj;
                memset(p, 0, cbObj);
                DWORD* d = reinterpret_cast<DWORD*>(p);
                d[0] = g_events[n].dik;
                d[1] = g_events[n].down ? 0x80 : 0;
                d[2] = g_events[n].time;
                d[3] = g_events[n].seq;
            }
            if (!peek) for (DWORD i = 0; i < n; ++i) g_events.pop_front();
        } else {
            n = (DWORD)(cap == INFINITE ? avail : (avail < cap ? avail : cap));
            if (!peek) for (DWORD i = 0; i < n; ++i) g_events.pop_front();
        }
        LeaveCriticalSection(&g_inCs);
    }
    if (kind == DevMouse && rg && cap >= 1) {
        // Scripted mouse buttons ("mclick"): DirectInput buffered button events.
        static bool lastBtn[3] = {false, false, false};
        static struct { BYTE ofs; DWORD val; } btnQ[8];
        static int btnN = 0;
        for (int b = 0; b < 3; ++b) {
            bool cur = g_mouseDown[b];
            if (cur != lastBtn[b]) {
                lastBtn[b] = cur;
                if (btnN < 8) { btnQ[btnN].ofs = (BYTE)(12 + b); btnQ[btnN].val = cur ? 0x80 : 0; ++btnN; }
            }
        }
        if (btnN > 0) {
            BYTE* p = static_cast<BYTE*>(rg);
            memset(p, 0, cbObj);
            DWORD* d = reinterpret_cast<DWORD*>(p);
            d[0] = btnQ[0].ofs; d[1] = btnQ[0].val; d[2] = GetTickCount(); d[3] = g_seq++;
            for (int i = 1; i < btnN; ++i) btnQ[i - 1] = btnQ[i];
            --btnN;
            *inout = 1;
            return S_OK;
        }
        // The viewport reads one element per call (dwInOut = 1) and loops until none is left, so the
        // X and Y movement of a frame are handed out one per call.
        if (!g_mouseUsedData) { g_mouseUsedData = 1; Log("test input: the game reads buffered mouse data (GetDeviceData)"); }
        static LONG pendX = 0, pendY = 0;
        static bool havePend = false;
        if (!havePend) {
            LONG sx, sy;
            SpinTake(sx, sy);
            pendX = InterlockedExchange(&g_lookX, 0) + sx;
            pendY = InterlockedExchange(&g_lookY, 0) + sy;
            havePend = true;
        }
        for (int axis = 0; axis < 2 && n < cap; ++axis) {
            LONG& v = axis == 0 ? pendX : pendY;
            if (!v) continue;
            BYTE* p = static_cast<BYTE*>(rg) + n * cbObj;
            memset(p, 0, cbObj);
            DWORD* d = reinterpret_cast<DWORD*>(p);
            d[0] = axis == 0 ? 0 /*DIMOFS_X*/ : 4 /*DIMOFS_Y*/;
            d[1] = (DWORD)v; d[2] = GetTickCount(); d[3] = g_seq++;
            v = 0;
            ++n;
        }
        if (!pendX && !pendY && n == 0) havePend = false; // frame done: take new movement next call
    }
    *inout = n;
    return S_OK;
}

void DevRegisterInputDevice(IUnknown* dev, const GUID& guid) {
    if (!g.test || !dev) return;
    InputInit();
    static const GUID kKbd = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    static const GUID kMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    int kind = IsEqualGUID(guid, kKbd) ? DevKeyboard : IsEqualGUID(guid, kMouse) ? DevMouse : DevOther;
    EnterCriticalSection(&g_inCs);
    g_devs.push_back({dev, kind});
    void** vt = *reinterpret_cast<void***>(dev);
    if (!VtOf(dev)) {
        VtEntry e{vt, nullptr, nullptr};
        DWORD old;
        VirtualProtect(&vt[9], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
        e.st = reinterpret_cast<GetState_t>(vt[9]);
        e.dt = reinterpret_cast<GetData_t>(vt[10]);
        vt[9] = reinterpret_cast<void*>(hGetDeviceState);
        vt[10] = reinterpret_cast<void*>(hGetDeviceData);
        VirtualProtect(&vt[9], 2 * sizeof(void*), old, &old);
        g_vts.push_back(e);
    }
    LeaveCriticalSection(&g_inCs);
    Log("test input: DirectInput device %p is %s; real input is filtered out", dev,
        kind == DevKeyboard ? "the keyboard" : kind == DevMouse ? "the mouse" : "another device");
}

SHORT DevKeyState(int vk) {
    if (!g_inputInit) return 0;
    return (vk >= 0 && vk < 256 && g_vkDown[vk]) ? (SHORT)0x8000 : 0;
}

// Test mode: the game sees a fixed mouse position (client coordinates of the game window), never the
// real cursor. "mouse x y" moves it.
static POINT g_cursor = {4, 4};
bool DevCursor(POINT& pt) {
    if (!g.test || !g.mainWnd) return false;
    pt = g_cursor;
    ClientToScreen(g.mainWnd, &pt);
    return true;
}

// ------------------------------------------------------- frame requests ----
static volatile LONG g_shotReq = 0;
static char g_shotTag[64] = "cmd";
static volatile LONG g_traceReq = 0;
static int g_traceLines = 0;
bool g_tracing = false;

bool DevTakeShotRequest(char* tag, size_t n) {
    if (!InterlockedExchange(&g_shotReq, 0)) return false;
    strncpy_s(tag, n, g_shotTag, _TRUNCATE);
    return true;
}

void DevFrameBegin() {
    // Called at the start of a frame (right after Present returned).
    if (g_tracing) { g_tracing = false; Log("trace: frame end (%d lines)", g_traceLines); }
    if (g_traceReq) D3DReapplyTraceHooks();
    if (InterlockedExchange(&g_traceReq, 0)) { g_tracing = true; g_traceLines = 0; Log("trace: frame begin"); }
}

void DevTrace(const char* fmt, ...) {
    if (!g_tracing || g_traceLines > 6000) return;
    ++g_traceLines;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    Log("T %s", buf);
}

// -------------------------------------------------------------- memory ----
static void DumpImage(const std::string& dir) {
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    SIZE_T size = nt->OptionalHeader.SizeOfImage;
    char path[MAX_PATH];
    sprintf_s(path, "%s\\R6Vegas2_Game.%08X.img", dir.c_str(), (unsigned)(ULONG_PTR)base);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Log("dump: cannot create %s (%lu)", path, GetLastError()); return; }
    std::vector<BYTE> zero(0x1000, 0);
    SIZE_T unread = 0;
    for (SIZE_T off = 0; off < size; off += 0x1000) {
        MEMORY_BASIC_INFORMATION mbi;
        const BYTE* p = base + off;
        bool ok = VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                  !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        DWORD w;
        if (ok) WriteFile(f, p, 0x1000, &w, nullptr);
        else { WriteFile(f, zero.data(), 0x1000, &w, nullptr); unread += 0x1000; }
    }
    CloseHandle(f);
    Log("dump: %s (%lu bytes from %p, %lu unreadable)", path, (unsigned long)size, base, (unsigned long)unread);
}

static ULONG_PTR ParseAddr(const std::string& s) {
    // "rva:1234" (relative to the game module) or an absolute hex address
    if (_strnicmp(s.c_str(), "rva:", 4) == 0)
        return reinterpret_cast<ULONG_PTR>(GetModuleHandleW(nullptr)) + strtoul(s.c_str() + 4, nullptr, 16);
    return strtoul(s.c_str(), nullptr, 16);
}

static void Peek(ULONG_PTR a, int len) {
    if (len <= 0 || len > 1024) len = 64;
    char line[256];
    __try {
        for (int i = 0; i < len; i += 16) {
            int n = sprintf_s(line, "peek %08X:", (unsigned)(a + i));
            for (int k = 0; k < 16 && i + k < len; ++k) n += sprintf_s(line + n, sizeof line - n, " %02X", ((BYTE*)a)[i + k]);
            float* fl = reinterpret_cast<float*>(a + i);
            sprintf_s(line + n, sizeof line - n, "  | %g %g %g %g", fl[0], fl[1], fl[2], fl[3]);
            Log("%s", line);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("peek %08X: access violation", (unsigned)a); }
}

static void PokeFloat(ULONG_PTR a, float v) {
    __try {
        DWORD old;
        VirtualProtect(reinterpret_cast<void*>(a), 4, PAGE_EXECUTE_READWRITE, &old);
        float prev = *reinterpret_cast<float*>(a);
        *reinterpret_cast<float*>(a) = v;
        VirtualProtect(reinterpret_cast<void*>(a), 4, old, &old);
        Log("pokef %08X: %g -> %g", (unsigned)a, prev, v);
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("pokef %08X: access violation", (unsigned)a); }
}

// ------------------------------------------------------------ commands ----
static std::vector<std::string> Split(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t') ++j;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

static void Exec(const std::string& line) {
    auto a = Split(line);
    if (a.empty() || a[0][0] == '#') return;
    Log("cmd: %s", line.c_str());
    const std::string& c = a[0];
    if (c == "key" && a.size() >= 2) {
        int chan = 0;
        if (a.size() >= 4) { for (char ch : a[3]) chan |= ch == 'd' ? 1 : ch == 'm' ? 2 : ch == 'v' ? 4 : 0; }
        if (!chan) chan = g_chan;
        Log("key %s via%s%s%s", a[1].c_str(), chan & 1 ? " dinput" : "", chan & 2 ? " messages" : "", chan & 4 ? " keystate" : "");
        if (!TapKey(a[1], a.size() >= 3 ? atoi(a[2].c_str()) : 120, chan)) Log("cmd: unknown key %s", a[1].c_str());
    } else if (c == "shot") {
        strncpy_s(g_shotTag, a.size() >= 2 ? a[1].c_str() : "cmd", _TRUNCATE);
        InterlockedExchange(&g_shotReq, 1);
    } else if (c == "mouse" && a.size() >= 3) {
        g_cursor.x = atoi(a[1].c_str()); g_cursor.y = atoi(a[2].c_str());
    } else if (c == "look" && a.size() >= 2) {
        InterlockedExchangeAdd(&g_lookX, atoi(a[1].c_str()));
        if (a.size() >= 3) InterlockedExchangeAdd(&g_lookY, atoi(a[2].c_str()));
    } else if (c == "spin" && a.size() >= 4) {
        SpinStart(atof(a[1].c_str()), atof(a[2].c_str()), atof(a[3].c_str()));
    } else if (c == "focus") {
        FakeActivate();
    } else if (c == "burst" && a.size() >= 6) {
        D3DBurst(atoi(a[1].c_str()), atoi(a[2].c_str()), atoi(a[3].c_str()), atoi(a[4].c_str()), atoi(a[5].c_str()),
                 a.size() >= 7 ? a[6].c_str() : "burst");
    } else if (c == "vt") {
        D3DDebugVtbl();
    } else if (c == "trace") {
        InterlockedExchange(&g_traceReq, 1);
    } else if (c == "fps" && a.size() >= 2) {
        g.cfg.fpsCap = atoi(a[1].c_str());
        Log("fps cap now %d", g.cfg.fpsCap);
    } else if (c == "dump" && a.size() >= 2) {
        DumpImage(line.substr(line.find(a[1])));
    } else if (c == "peek" && a.size() >= 2) {
        Peek(ParseAddr(a[1]), a.size() >= 3 ? atoi(a[2].c_str()) : 64);
    } else if (c == "pokef" && a.size() >= 3) {
        PokeFloat(ParseAddr(a[1]), (float)atof(a[2].c_str()));
    } else if (c == "set" && a.size() >= 3) {
        DevSetVar(a[1].c_str(), (float)atof(a[2].c_str()));
    } else if (c == "netcmd" && a.size() >= 2) {
        NetCommand(line.substr(line.find(a[1])).c_str()); // test hook: command straight to the Steam helper
    } else if (c == "netui") {
        NetUiToggle();
    } else if (c == "click" && a.size() >= 3 && g.mainWnd) {
        LPARAM lp = MAKELPARAM(atoi(a[1].c_str()), atoi(a[2].c_str()));
        PostMessageW(g.mainWnd, WM_MOUSEMOVE, 0, lp);
        PostMessageW(g.mainWnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        PostMessageW(g.mainWnd, WM_LBUTTONUP, 0, lp);
    } else if (c == "fov" && a.size() >= 2) {
        FovSet(atoi(a[1].c_str()), false);
    } else if (c == "fovsave" && a.size() >= 2) {
        FovSet(atoi(a[1].c_str()), true);
    } else if (c == "projtest") {
        FovSelfTest();
    } else if (c == "fovui" && a.size() >= 2) {
        if (a[1] == "on") FovUiSetForce(1);
        else if (a[1] == "off") FovUiSetForce(-1);
        else FovUiSetForce(0);
    } else if (c == "mclick" && a.size() >= 3) {
        // Test hook: move the scripted cursor and press the DirectInput left button for ~120 ms.
        g_cursor.x = atoi(a[1].c_str()); g_cursor.y = atoi(a[2].c_str());
        EnterCriticalSection(&g_inCs);
        g_mouseDown[0] = true;
        g_vkDown[VK_LBUTTON] = 0x80;
        g_mouseUpAt[0] = GetTickCount64() + 140;
        LeaveCriticalSection(&g_inCs);
        if (g.mainWnd) {
            LPARAM lp = MAKELPARAM(g_cursor.x, g_cursor.y);
            PostMessageW(g.mainWnd, WM_MOUSEMOVE, 0, lp);
            PostMessageW(g.mainWnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        }
        Log("mclick %d,%d (DirectInput left button 140 ms)", g_cursor.x, g_cursor.y);
    } else {
        Log("cmd: unknown command");
    }
}

static DWORD WINAPI CmdThread(LPVOID) {
    std::wstring path = MyGamesSubDir(L"cache\\run") + L"cmd.txt";
    DeleteFileW(path.c_str());
    LogW(L"test commands: %s", path.c_str());
    size_t done = 0;
    for (;;) {
        InputTick();
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            if (GetFileSizeEx(f, &sz) && (size_t)sz.QuadPart > done && sz.QuadPart < (1 << 20)) {
                std::string buf((size_t)sz.QuadPart, '\0');
                DWORD r = 0;
                ReadFile(f, &buf[0], (DWORD)buf.size(), &r, nullptr);
                buf.resize(r);
                size_t end = buf.rfind('\n');
                if (end != std::string::npos && end + 1 > done) {
                    std::string chunk = buf.substr(done, end + 1 - done);
                    done = end + 1;
                    size_t p = 0;
                    while (p < chunk.size()) {
                        size_t q = chunk.find('\n', p);
                        std::string l = chunk.substr(p, q - p);
                        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
                        Exec(l);
                        p = q + 1;
                    }
                }
            }
            CloseHandle(f);
        }
        Sleep(50);
    }
}

void DevStart() {
    if (!g.test) return;
    InputInit();
    HANDLE t = CreateThread(nullptr, 0, CmdThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

// Named float variables for experiments (read by other modules through DevVar).
struct Var { char name[32]; float v; bool set; };
static Var g_vars[32];
void DevSetVar(const char* name, float v) {
    for (auto& x : g_vars) {
        if (x.set && _stricmp(x.name, name) == 0) { x.v = v; Log("var %s = %g", name, v); return; }
    }
    for (auto& x : g_vars) {
        if (!x.set) { strncpy_s(x.name, name, _TRUNCATE); x.v = v; x.set = true; Log("var %s = %g", name, v); return; }
    }
}
bool DevVar(const char* name, float& out) {
    for (auto& x : g_vars) if (x.set && _stricmp(x.name, name) == 0) { out = x.v; return true; }
    return false;
}

} // namespace r6v2
