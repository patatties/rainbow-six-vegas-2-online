// Mod core, shared by both builds of the mod DLL:
//   - dinput8.dll  (proxy: loaded by the game as a static import, i.e. before any game code runs)
//   - r6v2mod.dll  (injected: R6V2Launcher starts the game through Steam and injects this DLL
//                   into the running R6Vegas2_Game.exe; nothing in the Steam folder is changed)
// All patches are in memory only; the exe on disk and its Steam wrapper are never touched.
#include "state.h"
#include "log.h"
#include "vfs.h"
#include "steamnet.h"
#include <ws2tcpip.h>
#include <unknwn.h>
#include <tlhelp32.h>
#include <map>
#include <vector>

namespace r6v2 {
State g;

// ------------------------------------------------------- run options ----
// Per-run options come from the environment (proxy mode, game started by our launcher directly) or
// from Documents\My Games\<title>\cache\run\session.ini (written by R6V2Launcher right before it asks
// Steam to start the game: Steam does not pass our environment on to the game).
static std::wstring g_session;

static bool SessionValid(const std::wstring& path) {
    if (!FileExists(path)) return false;
    wchar_t buf[64];
    GetPrivateProfileStringW(L"run", L"expires", L"0", buf, 64, path.c_str());
    unsigned long long exp = _wcstoui64(buf, nullptr, 10);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long now = (unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    if (exp < now) { LogW(L"session file %s expired, ignored", path.c_str()); return false; }
    DWORD pid = GetPrivateProfileIntW(L"run", L"pid", 0, path.c_str());
    if (pid && pid != GetCurrentProcessId()) { LogW(L"session file is for pid %lu, ignored", pid); return false; }
    return true;
}

std::wstring Opt(const wchar_t* name) {
    std::wstring v = GetEnv(name);
    if (!v.empty() || g_session.empty()) return v;
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"run", name, L"", buf, 1024, g_session.c_str());
    return buf;
}
bool OptFlag(const wchar_t* name) {
    std::wstring v = Opt(name);
    return !v.empty() && v != L"0";
}

// ---------------------------------------------- DirectInput (test mode) ----
using SetCoop_t = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, HWND, DWORD);
using CreateDev_t = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFGUID, IUnknown**, IUnknown*);
using DI8Create_t = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
static std::map<void**, SetCoop_t> g_origCoop;
static std::map<void**, CreateDev_t> g_origCreateDev;
static CRITICAL_SECTION g_diCs;
static DI8Create_t oDirectInput8Create = nullptr;

static void PatchSlot(void** vt, int idx, void* hook, void** orig) {
    DWORD old;
    VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *orig = vt[idx];
    vt[idx] = hook;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
}

static HRESULT STDMETHODCALLTYPE hSetCooperativeLevel(IUnknown* dev, HWND w, DWORD fl) {
    void** vt = *reinterpret_cast<void***>(dev);
    EnterCriticalSection(&g_diCs);
    SetCoop_t o = g_origCoop[vt];
    LeaveCriticalSection(&g_diCs);
    DWORD nf = fl;
    if (g.noInputCapture) nf = (fl & ~(0x1 /*EXCLUSIVE*/ | 0x4 /*FOREGROUND*/ | 0x10 /*NOWINKEY*/)) | 0x2 /*NONEXCLUSIVE*/ | 0x8 /*BACKGROUND*/;
    Log("DInput SetCooperativeLevel(%p, %X -> %X)", w, fl, nf);
    return o(dev, w, nf);
}

// ------------------------------------------- mouse: small steps (high fps) ----
// Measured in the running game (work\notes\fase-3.md): a mouse movement of exactly one count in a
// frame does not turn the view at all, two counts and more turn it in proportion. At 60 fps a slow
// hand movement still gives several counts per frame, at 240+ fps it is split into many 1-count
// frames that are thrown away: slow aiming gets slower and uneven with the frame rate. The game reads
// the mouse with GetDeviceData (buffered, one element per call). This filter keeps the counts of
// every axis and hands them on only as steps of at least 2; a leftover single count waits for the
// next movement. Nothing is lost and the step size no longer depends on the frame rate.
using GetData_t = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DWORD, void*, LPDWORD, DWORD);
static std::map<void**, GetData_t> g_origGetData;
static IUnknown* g_mouseDev = nullptr;
static LONG g_mouseAcc[2];
static volatile LONG g_mouseHeld = 0, g_mousePassed = 0;

static bool MouseFixOn() {
    float v;
    if (DevVar("mousefix", v)) return v != 0; // test hook: "set mousefix 0|1"
    return g.cfg.mouseFix;
}

static HRESULT STDMETHODCALLTYPE hMouseGetDeviceData(IUnknown* dev, DWORD cbObj, void* rg, LPDWORD inout, DWORD flags) {
    void** vt = *reinterpret_cast<void***>(dev);
    EnterCriticalSection(&g_diCs);
    GetData_t o = g_origGetData[vt];
    LeaveCriticalSection(&g_diCs);
    if (dev == g_mouseDev && inout && !(flags & 1) && NetUiOpen()) { // the mod's Steam menu is open: the game gets no mouse input
        HRESULT hr = o(dev, cbObj, rg, inout, flags);
        *inout = 0;
        return hr;
    }
    if (dev != g_mouseDev || !rg || !inout || !*inout || (flags & 1 /*DIGDD_PEEK*/) || cbObj < 8 || !MouseFixOn())
        return o(dev, cbObj, rg, inout, flags);
    DWORD cap = *inout;
    for (;;) {
        DWORD n = cap;
        HRESULT hr = o(dev, cbObj, rg, &n, flags);
        if (FAILED(hr) || n == 0) { *inout = n; return hr; }
        DWORD kept = 0;
        for (DWORD i = 0; i < n; ++i) {
            BYTE* p = static_cast<BYTE*>(rg) + i * cbObj;
            DWORD* d = reinterpret_cast<DWORD*>(p);
            int axis = d[0] == 0 ? 0 : d[0] == 4 ? 1 : -1; // DIMOFS_X / DIMOFS_Y
            if (axis >= 0) {
                LONG acc = g_mouseAcc[axis] + (LONG)d[1];
                if (acc > -2 && acc < 2) { g_mouseAcc[axis] = acc; InterlockedIncrement(&g_mouseHeld); continue; }
                g_mouseAcc[axis] = 0;
                d[1] = (DWORD)acc;
                InterlockedIncrement(&g_mousePassed);
            }
            if (kept != i) memmove(static_cast<BYTE*>(rg) + kept * cbObj, p, cbObj);
            ++kept;
        }
        if (kept) { *inout = kept; return hr; }
        // everything in this batch was held back: read on, the game expects data or an empty buffer
    }
}

void MouseFixStats(LONG& held, LONG& passed) { held = g_mouseHeld; passed = g_mousePassed; }

static void HookMouse(IUnknown* dev) {
    g_mouseDev = dev;
    void** dvt = *reinterpret_cast<void***>(dev);
    EnterCriticalSection(&g_diCs);
    if (!g_origGetData.count(dvt)) {
        void* orig;
        PatchSlot(dvt, 10, reinterpret_cast<void*>(hMouseGetDeviceData), &orig);
        g_origGetData[dvt] = reinterpret_cast<GetData_t>(orig);
    }
    LeaveCriticalSection(&g_diCs);
    Log("mouse: small-step filter %s (mouse_fix=%d), device %p", g.cfg.mouseFix ? "on" : "off", g.cfg.mouseFix, dev);
}

static HRESULT STDMETHODCALLTYPE hCreateDevice(IUnknown* di, REFGUID guid, IUnknown** out, IUnknown* outer) {
    void** vt = *reinterpret_cast<void***>(di);
    EnterCriticalSection(&g_diCs);
    CreateDev_t o = g_origCreateDev[vt];
    LeaveCriticalSection(&g_diCs);
    HRESULT hr = o(di, guid, out, outer);
    if (SUCCEEDED(hr) && out && *out && g.noInputCapture) {
        void** dvt = *reinterpret_cast<void***>(*out);
        EnterCriticalSection(&g_diCs);
        if (!g_origCoop.count(dvt)) {
            void* orig;
            PatchSlot(dvt, 13, reinterpret_cast<void*>(hSetCooperativeLevel), &orig);
            g_origCoop[dvt] = reinterpret_cast<SetCoop_t>(orig);
        }
        LeaveCriticalSection(&g_diCs);
        DevRegisterInputDevice(*out, guid);
    }
    static const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(guid, kSysMouse)) HookMouse(*out); // after the test hook: filters its data too
    return hr;
}

void HookDirectInputObject(void* obj) {
    if (!obj || !g.patchesEnabled) return;
    void** vt = *reinterpret_cast<void***>(obj);
    EnterCriticalSection(&g_diCs);
    if (!g_origCreateDev.count(vt)) {
        void* orig;
        PatchSlot(vt, 3, reinterpret_cast<void*>(hCreateDevice), &orig);
        g_origCreateDev[vt] = reinterpret_cast<CreateDev_t>(orig);
    }
    LeaveCriticalSection(&g_diCs);
}

// Injected build: the game imports DirectInput8Create from the system dinput8.dll; hook its IAT slot.
static HRESULT WINAPI hDirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, IUnknown* outer) {
    HRESULT hr = oDirectInput8Create(inst, ver, riid, out, outer);
    Log("DirectInput8Create(ver=%X) -> %08X", ver, hr);
    if (SUCCEEDED(hr) && out) HookDirectInputObject(*out);
    return hr;
}

// ------------------------------------------------------ late attach ----
struct FindWnd { DWORD pid; HWND best; int area; int count; };
static BOOL CALLBACK EnumTop(HWND h, LPARAM lp) {
    auto* f = reinterpret_cast<FindWnd*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != f->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (wcsstr(cls, L"IME") || wcsstr(cls, L"MSCTF")) return TRUE;
    ++f->count;
    RECT rc;
    GetClientRect(h, &rc);
    int a = (rc.right - rc.left) * (rc.bottom - rc.top);
    if (a > f->area) { f->area = a; f->best = h; }
    return TRUE;
}

// Hang diagnostics: when Windows marks the game window as "not responding" (the main thread has
// not pumped messages for 5 s), write every thread's EIP and the code addresses on its stack to
// the log, so a hang on a machine we cannot reproduce can be diagnosed from the log alone.
static void DumpHangStacks() {
    struct Mod { DWORD base, end; wchar_t name[48]; };
    std::vector<Mod> mods;
    {
        // Walk the PEB loader list (in-process, no psapi needed).
        struct USTR { USHORT len, max; PWSTR buf; };
        struct LdrEntry { LIST_ENTRY inLoad, inMem, inInit; PVOID base; PVOID entry; ULONG size; USTR full; USTR baseName; };
        BYTE* peb = reinterpret_cast<BYTE*>(__readfsdword(0x30));
        if (peb) {
            BYTE* ldr = *reinterpret_cast<BYTE**>(peb + 0x0c);
            if (ldr) {
                LIST_ENTRY* head = reinterpret_cast<LIST_ENTRY*>(ldr + 0x14);
                for (LIST_ENTRY* e = head->Flink; e && e != head && mods.size() < 512; e = e->Flink) {
                    auto* le = reinterpret_cast<LdrEntry*>(reinterpret_cast<BYTE*>(e) - 0x8);
                    if (!le->base || !le->size) continue;
                    Mod m;
                    m.base = (DWORD)(uintptr_t)le->base;
                    m.end = m.base + le->size;
                    const wchar_t* b = le->full.buf ? wcsrchr(le->full.buf, L'\\') : nullptr;
                    wcsncpy_s(m.name, b ? b + 1 : (le->full.buf ? le->full.buf : L"?"), _TRUNCATE);
                    mods.push_back(m);
                }
            }
        }
    }
    auto nameOf = [&](DWORD a, wchar_t* out, size_t n) -> bool {
        for (auto& m : mods)
            if (a >= m.base && a < m.end) {
                swprintf_s(out, n, L"%ls+0x%lX", m.name, a - m.base);
                return true;
            }
        return false;
    };
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof te};
    DWORD me = GetCurrentThreadId();
    int shown = 0;
    for (BOOL ok = Thread32First(snap, &te); ok && shown < 80; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == me) continue;
        HANDLE th = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(th, &ctx)) {
                wchar_t nm[96] = L"?";
                nameOf(ctx.Eip, nm, 96);
                Log("HANG thread %lu eip=%08lX %ls esp=%08lX ebp=%08lX", te.th32ThreadID, ctx.Eip, nm, ctx.Esp, ctx.Ebp);
                DWORD sp = ctx.Esp;
                if (sp >= 0x10000) {
                    DWORD buf[64];
                    SIZE_T got = 0;
                    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(sp), buf, sizeof buf, &got)) {
                        int n = (int)(got / sizeof(DWORD));
                        for (int i = 0; i < n; ++i) {
                            wchar_t sn[96];
                            if (nameOf(buf[i], sn, 96)) Log("HANG   stack[%02d] %08lX %ls", i, buf[i], sn);
                        }
                    }
                }
                ++shown;
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
    Log("HANG: stack dump done (%d threads)", shown);
}

static DWORD WINAPI Worker(LPVOID) {
    // Runs after DllMain has returned (loader lock released).
    if (!g.mainWnd) {
        FindWnd f{GetCurrentProcessId(), nullptr, 0, 0};
        EnumWindows(EnumTop, reinterpret_cast<LPARAM>(&f));
        if (f.best) {
            Log("LATE injection: the game already has %d visible window(s); adopting %p", f.count, f.best);
            g.late = true;
            AdoptMainWindow(f.best);
            D3DLateAttach();
        } else {
            Log("early injection: no game window yet, all hooks are in place before window/device creation");
        }
    }
    // The Steam wrapper decrypts the game code after we are loaded; make sure nothing rewrote our IAT
    // slots in the meantime (re-applied hooks are logged).
    for (int i = 0; i < 400; ++i) {
        int n = ReapplyIatHooks();
        if (n) Log("IAT: re-applied %d hook(s) after %d ms", n, i * 50);
        if (i % 10 == 0) D3DWatchdog();
        Sleep(50);
    }
    // For the rest of the run: keep our D3D hooks in front (the Steam overlay attaches later) and log a
    // heartbeat, so a lost Present hook shows up in the log.
    unsigned last = 0, lastPresent = D3DPresentCount();
    DWORD lastPresentTick = GetTickCount();
    int hung = 0, hangDumped = 0;
    bool hangTest = OptFlag(L"R6V2MOD_HANGTEST");
    for (int i = 1;; ++i) {
        D3DWatchdog();
        unsigned n = D3DPresentCount();
        if (n != lastPresent) { lastPresent = n; lastPresentTick = GetTickCount(); }
        if (i % 60 == 0) {
            LONG held, passed;
            MouseFixStats(held, passed);
            Log("heartbeat: %u Present calls seen by the mod (+%u in 30 s); mouse steps held/passed %ld/%ld", n, n - last,
                held, passed);
            last = n;
        }
        // The game's main thread does not pump messages while the intro/loading movies play (the window
        // is "not responding" for Windows during that time, ~15 s, but frames keep coming). Only when the
        // window is hung AND Present has stopped for 5 s is the game really stuck: dump the thread stacks
        // once so the hang can be diagnosed from the log.
        if (g.mainWnd && IsWindow(g.mainWnd) && IsHungAppWindow(g.mainWnd) &&
            GetTickCount() - lastPresentTick > 5000) {
            if (++hung == 4 && !hangDumped) {
                hangDumped = 1;
                Log("HANG: main window %p is not responding and no frames for %lu s; dumping thread stacks",
                    g.mainWnd, (GetTickCount() - lastPresentTick) / 1000);
                DumpHangStacks();
            }
        } else {
            hung = 0;
        }
        if (hangTest && i == 30) { Log("HANG: self-test dump requested (R6V2MOD_HANGTEST)"); DumpHangStacks(); }
        Sleep(500);
    }
}

// ------------------------------------------------------------------ init ----
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    auto* r = ep->ExceptionRecord;
    auto* c = ep->ContextRecord;
    HMODULE hm = nullptr;
    wchar_t mod[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(r->ExceptionAddress), &hm) && hm)
        GetModuleFileNameW(hm, mod, MAX_PATH);
    Log("CRASH code=%08lX addr=%p module=%ls", r->ExceptionCode, r->ExceptionAddress, mod);
    auto* sp = reinterpret_cast<DWORD*>(c->Esp);
    Log("CRASH stack: %p %p %p %p %p %p %p %p", sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
    Log("CRASH regs: eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX",
        c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ModInit(bool injected) {
    InitializeCriticalSection(&g_diCs);
    LogOpen();
    SetUnhandledExceptionFilter(CrashFilter);
    g.injected = injected;
    Log("R6 Vegas 2 mod v%s (%s) starting, pid %lu", MOD_VERSION, injected ? "injected r6v2mod.dll" : "dinput8 proxy",
        GetCurrentProcessId());

    std::wstring sess = MyGamesDir() + L"cache\\run\\session.ini";
    if (SessionValid(sess)) {
        g_session = sess;
        LogW(L"run options from %s", sess.c_str());
    }

    // DPI awareness before the game creates any window (AGENTS.md 5.1). When injected late this can
    // fail (already set / windows exist): then Windows keeps scaling the game (logged).
    using SetCtx_t = BOOL(WINAPI*)(HANDLE);
    auto setCtx = reinterpret_cast<SetCtx_t>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"));
    BOOL dpi = setCtx ? setCtx(reinterpret_cast<HANDLE>(-4) /*PER_MONITOR_AWARE_V2*/) : FALSE;
    Log("DPI awareness PerMonitorV2: %s (err %lu)", dpi ? "set" : "not set", dpi ? 0 : GetLastError());

    // The game's main thread does not pump messages while the intro movies and the 10 s loading movie
    // play (the render thread keeps presenting frames). Windows therefore marks the window "not
    // responding" after 5 s and offers to close the game ("End task", exit code 0xCFFFFFFF) if the
    // player clicks the black loading screen. Ghosting off: the window just stays until the menu appears.
    using Ghosting_t = void(WINAPI*)();
    auto noGhost = reinterpret_cast<Ghosting_t>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "DisableProcessWindowsGhosting"));
    if (noGhost) { noGhost(); Log("window ghosting disabled (movie/loading screen stays responsive-looking)"); }
    else Log("DisableProcessWindowsGhosting not available");

    g.cfg = LoadSettings();
    g.test = OptFlag(L"R6V2MOD_TEST");
    g.park = !g.test && OptFlag(L"R6V2MOD_PARK"); // QA: normal gameplay, windows offscreen (no test-mode side effects)
    {
        std::wstring fd = Opt(L"R6V2MOD_FAKEDESK");
        size_t x = fd.find(L'x');
        if (x != std::wstring::npos) {
            int dw = _wtoi(fd.c_str()), dh = _wtoi(fd.c_str() + x + 1);
            if (dw > 0 && dh > 0) { g.fakeDeskW = dw; g.fakeDeskH = dh; }
        }
    }
    g.mute = OptFlag(L"R6V2MOD_MUTE") || g.test;
    g.noInputCapture = OptFlag(L"R6V2MOD_NOINPUTCAPTURE") || g.test;
    g.fakeFocus = g.test && !OptFlag(L"R6V2MOD_NOFAKEFOCUS");
    WindowMode m;
    if (ParseMode(Opt(L"R6V2MOD_MODE"), m)) g.cfg.mode = m;
    int w, h;
    if (ParseRes(Opt(L"R6V2MOD_RES"), w, h)) { g.cfg.width = w; g.cfg.height = h; }
    std::wstring fps = Opt(L"R6V2MOD_FPS");
    if (!fps.empty()) g.cfg.fpsCap = _wtoi(fps.c_str());
    if (g.test) g.cfg.mode = WindowMode::Windowed; // test: always windowed, and offscreen (see PlaceMainWindow)
    g.shotDir = Opt(L"R6V2MOD_SHOTDIR");
    if (!g.shotDir.empty() && g.shotDir.back() != L'\\') g.shotDir += L'\\';
    g.shotAt = Opt(L"R6V2MOD_SHOTAT");
    g.forceSize = !OptFlag(L"R6V2MOD_NOFORCESIZE");

    LogW(L"settings: %dx%d mode=%s fps_cap=%d vsync=%d hor_plus=%d fov=%d hud_16x9=%d show_version=%d | test=%d park=%d mute=%d "
         L"no_input_capture=%d fake_focus=%d",
         g.cfg.width, g.cfg.height, ModeName(g.cfg.mode), g.cfg.fpsCap, g.cfg.vsync, g.cfg.horPlus, g.cfg.fov,
         g.cfg.hud16x9, g.cfg.showVersion, g.test, g.park, g.mute, g.noInputCapture, g.fakeFocus);
    LogW(L"state dir: %s", MyGamesDir().c_str());
    if (g.cfg.hud16x9 != g.cfg.horPlus)
        Log("note: the game lays out HUD/menus with the same aspect value as the 3D view, so hud_16x9 follows hor_plus "
            "(on: HUD/menus 16:9 centred and not stretched)");

    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    std::wstring exeDir = ModuleDir(nullptr);
    g.installRoot = exeDir.substr(0, exeDir.size() - 1);
    g.installRoot = g.installRoot.substr(0, g.installRoot.find_last_of(L'\\') + 1);
    std::wstring name = exe;
    name = name.substr(name.find_last_of(L'\\') + 1);
    if (_wcsicmp(name.c_str(), L"R6Vegas2_Game.exe") != 0) {
        LogW(L"host exe is %s, not the game: patches disabled", name.c_str());
        // Test hook (one-PC test of the Steam virtual LAN): a dedicated server with
        // this dinput8.dll and R6V2MOD_SERVER_VIP=10.73.x.y in its environment shows that address as its own
        // (GetAdaptersInfo, gethostbyname), like a game in a Steam lobby does. Nothing else is changed.
        std::wstring vip = GetEnv(L"R6V2MOD_SERVER_VIP");
        IN_ADDR a{};
        if (_wcsicmp(name.c_str(), L"RainbowSixVegas2_SADS.exe") == 0 && !vip.empty() &&
            InetPtonW(AF_INET, vip.c_str(), &a) == 1) {
            LogW(L"TEST: dedicated server shows %s as its own address", vip.c_str());
            VnetSetIdentity(a.s_addr);
            g.patchesEnabled = true;
            InstallNetHooks(false);
        }
        return;
    }
    // The launcher hashes the exe before it injects and passes the result on; only hash here when it did not.
    std::wstring hash, src = L"computed";
    std::wstring sessExe = Opt(L"exe_path"), sessHash = Opt(L"exe_sha256");
    if (!sessHash.empty() && _wcsicmp(sessExe.c_str(), exe) == 0) { hash = sessHash; src = L"verified by the launcher"; }
    else hash = Sha256File(exe);
    LogW(L"game exe: %s sha256=%s (%s)", exe, hash.c_str(), src.c_str());
    if (_wcsicmp(hash.c_str(), kPinnedExeSha256) != 0) {
        LogW(L"HASH MISMATCH (expected %s): unknown game build, all patches disabled%s", kPinnedExeSha256,
             injected ? L"" : L"; dinput8 is forwarded only");
        return;
    }
    Log("hash OK");
    g.patchesEnabled = true;
    {
        std::wstring vfsExe = Opt(L"R6V2MOD_VFS_EXE");
        if (!vfsExe.empty()) LogW(L"vfs exe: %s", vfsExe.c_str());
        if (!vfsExe.empty() && VfsInit(g.installRoot, vfsExe)) Log("vfs: game files served directly from the repack .exe/.bins");
        else if (!vfsExe.empty()) Log("vfs: init failed, normal filesystem used");
    }
    InstallWin32Hooks();
    InstallRegistryHooks();
    InstallNetHooks();
    if (OptFlag(L"R6V2MOD_REGTEST")) RegistrySelfTest();
    InstallD3DHooks();
    InstallFovHooks();
    InstallFovUiHooks();
    if (injected) {
        void* prev = PatchIat(GetModuleHandleW(nullptr), "DINPUT8.dll", "DirectInput8Create",
                              reinterpret_cast<void*>(hDirectInput8Create));
        if (prev) oDirectInput8Create = reinterpret_cast<DI8Create_t>(prev);
        Log("dinput8 IAT hook %s", prev ? "installed" : "NOT installed");
    }
    if (g.mute) StartMuteThread();
    DevStart();
    if (injected) {
        HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    Log("init done");
}

} // namespace r6v2
