// R6 Vegas 2 mod launcher (v0.1.0, ISO/vanilla edition). Own code, MIT licence.
//
// Starts the vanilla game directly from the vanilla folder (no installer, no Steam needed),
// injects r6v2mod.dll into the new process and waits for the game to exit. Nothing is written
// into the vanilla folder: the game's ini's, logs and saves are redirected to
// Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\ by the mod DLL.
//
//   R6V2Launcher.exe [--vanilla <folder>] [--game-dir <folder>]
//                    [--res WxH] [--mode windowed|borderless|fullscreen] [--windowed]
//                    [--borderless] [--fullscreen] [--fps N] [--vsync on|off]
//                    [--hor-plus on|off] [--hud-16x9 on|off] [--show-version on|off]
//                    [--mouse-fix on|off] [--test] [--mute] [--no-input-capture]
//                    [--no-inject] [--dll <r6v2mod.dll>] [--timeout <s>] [--no-wait]
//                    [--prepare-only] [--screenshot-dir <dir>] [--screenshot-at 10,20]
//                    [--no-update] [--postpone-updates on|off] [--update-api <url>]
//                    [--no-steam-net] [--steam-net on|off] [+connect_lobby <id>]
//                    [--connect-lobby <id>] [--lan-broadcast-fix on|off]
//                    [--net-log on|off] [--diag] [--extract-only] [-- extra game args]
//
// Vanilla folder detection, in order:
//   1. --vanilla <folder> / --game-dir <folder>   (folder containing Binaries\R6Vegas2_Game.exe)
//   2. environment variable R6V2_VANILLA
//   3. Documents\My Games\<title>\config\r6v2mod.ini   [paths] vanilla=<folder>
//   4. next to the launcher: .\vanilla, ..\vanilla, ..\..\vanilla
//
// Normal runs remember --res/--mode/--fps/... in Documents\My Games\<title>\config\r6v2mod.ini.
// --test never changes the remembered settings and forces windowed, muted, no input capture,
// no focus stealing (AGENTS.md section 8).
#include "../common/common.h"
#include "update.h"
#include <tlhelp32.h>
#include <shellapi.h>
#include <cstdio>
#include <vector>
#include <set>

using namespace r6v2;

constexpr const wchar_t* kGameExe = L"R6Vegas2_Game.exe";
constexpr const wchar_t* kPinnedExeSha = L"94F62D74EC9EC4F6CD69C1EB30645B7AD144E8703DEECC4144CFA94714B86CB4";
static bool g_test = false;
static bool g_appendLog = false;

namespace r6v2 { void Out(const wchar_t* fmt, ...); }
void r6v2::Out(const wchar_t* fmt, ...) {
    wchar_t buf[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, 4096, _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t ts[32];
    swprintf_s(ts, L"%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string s = Narrow(std::wstring(ts) + buf) + "\r\n";
    DWORD w;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    static HANDLE log = INVALID_HANDLE_VALUE;
    if (log == INVALID_HANDLE_VALUE)
        log = CreateFileW((MyGamesSubDir(L"logs") + L"launcher.log").c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, g_appendLog ? OPEN_ALWAYS : CREATE_ALWAYS, 0, nullptr);
    if (log != INVALID_HANDLE_VALUE) WriteFile(log, s.data(), (DWORD)s.size(), &w, nullptr);
}

static int Fail(int code, const std::wstring& msg) {
    Out(L"ERROR %d: %s", code, msg.c_str());
    if (!g_test) MessageBoxW(nullptr, (msg + L"\n\nLog: " + MyGamesSubDir(L"logs") + L"launcher.log").c_str(),
                             L"Rainbow Six Vegas 2 (mod)", MB_OK | MB_ICONERROR);
    return code;
}
static void Notice(const std::wstring& msg) {
    Out(L"NOTICE: %s", msg.c_str());
    if (!g_test) MessageBoxW(nullptr, msg.c_str(), L"Rainbow Six Vegas 2 (mod)", MB_OK | MB_ICONINFORMATION);
}
static bool OnOff(const std::wstring& v, bool& out) {
    if (v == L"on" || v == L"1" || v == L"true") { out = true; return true; }
    if (v == L"off" || v == L"0" || v == L"false") { out = false; return true; }
    return false;
}
static std::wstring FullPath(const std::wstring& p) {
    wchar_t full[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH * 2, full, nullptr);
    return (n && n < MAX_PATH * 2) ? std::wstring(full, n) : p;
}
static std::wstring TrimSlash(std::wstring p) {
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

static bool SameFile(const std::wstring& a, const std::wstring& b) {
    if (_wcsicmp(a.c_str(), b.c_str()) == 0) return true;
    auto id = [](const std::wstring& p, BY_HANDLE_FILE_INFORMATION& i) {
        HANDLE f = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        bool ok = GetFileInformationByHandle(f, &i) != 0;
        CloseHandle(f);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION x, y;
    return id(a, x) && id(b, y) && x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}
static std::vector<DWORD> GamePids() {
    std::vector<DWORD> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, kGameExe) == 0) out.push_back(pe.th32ProcessID);
    CloseHandle(snap);
    return out;
}
static std::wstring ProcessPath(HANDLE h) {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = MAX_PATH * 2;
    return QueryFullProcessImageNameW(h, 0, buf, &n) ? std::wstring(buf, n) : L"";
}

static bool Inject(HANDLE h, const std::wstring& dll) {
    size_t cb = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(h, nullptr, cb, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { Out(L"inject: VirtualAllocEx failed (%lu)", GetLastError()); return false; }
    bool ok = false;
    if (WriteProcessMemory(h, mem, dll.c_str(), cb, nullptr)) {
        auto ll = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        DWORD t0 = GetTickCount();
        HANDLE th = CreateRemoteThread(h, nullptr, 0, ll, mem, 0, nullptr);
        if (th) {
            DWORD w = WaitForSingleObject(th, 60000);
            DWORD code = 0;
            GetExitCodeThread(th, &code);
            CloseHandle(th);
            ok = w == WAIT_OBJECT_0 && code != 0;
            Out(L"inject: LoadLibraryW -> %08lX in %lu ms (%s)", code, GetTickCount() - t0, ok ? L"OK" : L"FAILED");
        } else {
            Out(L"inject: CreateRemoteThread failed (%lu)", GetLastError());
        }
    } else {
        Out(L"inject: WriteProcessMemory failed (%lu)", GetLastError());
    }
    VirtualFreeEx(h, mem, 0, MEM_RELEASE);
    return ok;
}

static void PrepareIni(const std::wstring& dir, const Settings& s) {
    std::wstring src = dir + L"\\KellerGame\\Config\\";
    std::wstring dst = MyGamesSubDir(L"config");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"PCKeller*.ini").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring to = dst + fd.cFileName;
            if (!FileExists(to) && CopyFileW((src + fd.cFileName).c_str(), to.c_str(), TRUE))
                Out(L"config: seeded %s", fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::wstring eng = dst + L"PCKellerEngine.ini";
    if (!FileExists(eng)) { Out(L"WARNING: %s missing, resolution not written", eng.c_str()); return; }
    const wchar_t* sec = L"WinDrv.WindowsClient";
    WritePrivateProfileStringW(sec, L"StartupResolutionX", std::to_wstring(s.width).c_str(), eng.c_str());
    WritePrivateProfileStringW(sec, L"StartupResolutionY", std::to_wstring(s.height).c_str(), eng.c_str());
    WritePrivateProfileStringW(sec, L"StartupFullscreen", L"False", eng.c_str());
    Out(L"config: %s -> StartupResolution %dx%d", eng.c_str(), s.width, s.height);
}

static std::wstring SessionPath() { return MyGamesSubDir(L"cache\\run") + L"session.ini"; }
static void SessionSet(const wchar_t* k, const std::wstring& v) {
    WritePrivateProfileStringW(L"run", k, v.c_str(), SessionPath().c_str());
}

static std::wstring FindVanilla(const std::wstring& optDir) {
    auto check = [](const std::wstring& d) -> std::wstring {
        if (d.empty()) return L"";
        std::wstring p = FullPath(TrimSlash(d));
        if (FileExists(p + L"\\Binaries\\" + kGameExe)) return p;
        return L"";
    };
    if (auto r = check(optDir); !r.empty()) return r;
    if (auto r = check(GetEnv(L"R6V2_VANILLA")); !r.empty()) return r;
    {
        wchar_t buf[1024];
        GetPrivateProfileStringW(L"paths", L"vanilla", L"", buf, 1024, SettingsPath().c_str());
        if (auto r = check(buf); !r.empty()) return r;
    }
    std::wstring base = ModuleDir(nullptr);
    for (const wchar_t* rel : {L"vanilla", L"..\\vanilla", L"..\\..\\vanilla", L"..\\..\\..\\vanilla"})
        if (auto r = check(base + rel); !r.empty()) return r;
    return L"";
}

// --------------------------------------------------------- Steam LAN helper ----
struct HelperOpts { std::wstring connectLobby, bridge; };
static std::vector<wchar_t> HelperEnv() {
    std::vector<wchar_t> env;
    wchar_t* block = GetEnvironmentStringsW();
    for (const wchar_t* p = block; p && *p; p += wcslen(p) + 1) {
        std::wstring v = p, key = v.substr(0, v.find(L'='));
        if (!_wcsicmp(key.c_str(), L"SteamAppId") || !_wcsicmp(key.c_str(), L"SteamGameId") ||
            !_wcsicmp(key.c_str(), L"SteamOverlayGameId") || !_wcsicmp(key.c_str(), L"SteamClientLaunch"))
            continue;
        env.insert(env.end(), v.begin(), v.end());
        env.push_back(0);
    }
    if (block) FreeEnvironmentStringsW(block);
    for (const wchar_t* add : {L"SteamAppId=480", L"SteamGameId=480"}) {
        env.insert(env.end(), add, add + wcslen(add));
        env.push_back(0);
    }
    env.push_back(0);
    return env;
}
static void StartHelper(DWORD gamePid, const HelperOpts& o) {
    std::wstring dir = ModuleDir(nullptr), exe = dir + L"r6v2net.exe";
    if (!FileExists(exe) || !FileExists(dir + L"steam_api.dll")) {
        Out(L"steam LAN: helper or steam_api.dll missing: Steam online off (plain LAN works)");
        return;
    }
    std::wstring work = MyGamesSubDir(L"cache\\steamnet");
    HANDLE f = CreateFileW((work + L"steam_appid.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, "480", 3, &w, nullptr); CloseHandle(f); }
    std::wstring cmd = L"\"" + exe + L"\" --pid " + std::to_wstring(gamePid);
    if (!o.connectLobby.empty()) cmd += L" --connect-lobby " + o.connectLobby;
    if (!o.bridge.empty()) cmd += L" --bridge " + o.bridge;
    std::vector<wchar_t> cl(cmd.begin(), cmd.end());
    cl.push_back(0);
    auto env = HelperEnv();
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(),
                        work.c_str(), &si, &pi)) {
        Out(L"steam LAN: could not start helper (%lu): Steam online off (plain LAN works)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Out(L"steam LAN: helper started (pid %lu, app 480, folder %s)", pi.dwProcessId, work.c_str());
}

// ---------------------------------------------------------------------- main ----
int wmain(int argc, wchar_t** argv) {
    std::vector<std::wstring> allArgs;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--after-update")) g_appendLog = true;
        else allArgs.push_back(argv[i]);
    }
    std::vector<wchar_t*> av(argv, argv + argc);
    std::wstring envArgs = GetEnv(L"R6V2_TEST_ARGS");
    if (!envArgs.empty()) {
        int n = 0;
        if (wchar_t** e = CommandLineToArgvW((L"x " + envArgs).c_str(), &n)) av.insert(av.begin() + 1, e + 1, e + n);
        argc = (int)av.size();
        argv = av.data();
    }
    UpdateOptions upd;
    int postpone = -1;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    Settings s = LoadSettings();
    bool changed = false, test = false, mute = false, noCapture = false, wait = true, prepareOnly = false, inject = true;
    bool extractOnly = false;
    std::wstring gameDir, shotDir, shotAt, extra, dll, netLog, bcastFix, bcastLoop, vfsExe;
    bool diag = false;
    DWORD timeoutS = 0;
    bool steamNet = GetPrivateProfileIntW(L"steamnet", L"enabled", 1, SettingsPath().c_str()) != 0;
    HelperOpts helper;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        WindowMode m;
        bool b;
        if (a == L"--test") test = true;
        else if (a == L"--mute") mute = true;
        else if (a == L"--no-input-capture") noCapture = true;
        else if (a == L"--windowed") { s.mode = WindowMode::Windowed; changed = true; }
        else if (a == L"--borderless") { s.mode = WindowMode::Borderless; changed = true; }
        else if (a == L"--fullscreen") { s.mode = WindowMode::Fullscreen; changed = true; }
        else if (a == L"--mode" && ParseMode(next(), m)) { s.mode = m; changed = true; }
        else if (a == L"--res") {
            if (!ParseRes(next(), s.width, s.height)) { Out(L"bad --res, expected WxH"); return 2; }
            changed = true;
        }
        else if (a == L"--fps") { s.fpsCap = _wtoi(next().c_str()); if (s.fpsCap < 0) s.fpsCap = 0; changed = true; }
        else if (a == L"--vsync" && OnOff(next(), b)) { s.vsync = b; changed = true; }
        else if (a == L"--hor-plus" && OnOff(next(), b)) { s.horPlus = b; changed = true; }
        else if (a == L"--fov") { s.fov = _wtoi(next().c_str()); if (s.fov < 70) s.fov = 70; if (s.fov > 130) s.fov = 130; changed = true; }
        else if (a == L"--hud-16x9" && OnOff(next(), b)) { s.hud16x9 = b; changed = true; }
        else if (a == L"--show-version" && OnOff(next(), b)) { s.showVersion = b; changed = true; }
        else if (a == L"--mouse-fix" && OnOff(next(), b)) { s.mouseFix = b; changed = true; }
        else if (a == L"--net-log" && OnOff(next(), b)) netLog = b ? L"1" : L"0";
        else if (a == L"--lan-broadcast-fix" && OnOff(next(), b)) bcastFix = b ? L"1" : L"0";
        else if (a == L"--lan-loopback" && OnOff(next(), b)) bcastLoop = b ? L"1" : L"0";
        else if (a == L"--no-steam-net") steamNet = false;
        else if (a == L"--steam-net" && OnOff(next(), b)) steamNet = b;
        else if (a == L"+connect_lobby" || a == L"--connect-lobby") {
            std::wstring v = next();
            helper.connectLobby = std::to_wstring(_wcstoui64(v.c_str(), nullptr, 10));
        }
        else if (a == L"--steam-net-bridge") helper.bridge = next();
        else if (a == L"--vanilla" || a == L"--game-dir") gameDir = next();
        else if (a == L"--vfs-exe") vfsExe = next();
        else if (a == L"--dll") dll = next();
        else if (a == L"--no-inject") inject = false;
        else if (a == L"--timeout") timeoutS = (DWORD)_wtoi(next().c_str());
        else if (a == L"--no-wait") wait = false;
        else if (a == L"--no-update") { upd.enabled = false; upd.why = L"--no-update"; }
        else if (a == L"--after-update") { upd.enabled = false; upd.why = L"just updated"; }
        else if (a == L"--update-api") upd.api = next();
        else if (a == L"--postpone-updates" && OnOff(next(), b)) postpone = b ? 1 : 0;
        else if (a == L"--prepare-only") prepareOnly = true;
        else if (a == L"--extract-only") extractOnly = true;
        else if (a == L"--diag") { diag = true; upd.enabled = false; upd.why = L"--diag"; }
        else if (a == L"--screenshot-dir") shotDir = next();
        else if (a == L"--screenshot-at") shotAt = next();
        else if (a == L"--") { for (++i; i < argc; ++i) { extra += L" "; extra += argv[i]; } }
        else if (a == L"--help" || a == L"-h" || a == L"/?") {
            Out(L"R6V2Launcher v%s - see source header for options", _CRT_WIDE(MOD_VERSION));
            return 0;
        } else { Out(L"unknown option: %s", a.c_str()); return 2; }
    }
    if (test) { mute = true; noCapture = true; }
    g_test = test;

    if (!test && s.mode == WindowMode::Windowed) {
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
        int ww = mi.rcWork.right - mi.rcWork.left, wh = mi.rcWork.bottom - mi.rcWork.top;
        if (s.width > ww || s.height > wh) {
            s.mode = WindowMode::Borderless;
            changed = true;
            Out(L"%dx%d does not fit in a window on this screen (work area %dx%d): using borderless", s.width, s.height, ww, wh);
        }
    }

    Out(L"R6 Vegas 2 mod launcher v%s", _CRT_WIDE(MOD_VERSION));
    Out(L"state dir: %s", MyGamesDir().c_str());

    if (postpone >= 0) {
        SetUpdatesPostponed(postpone == 1);
        Out(L"updates %s (remembered)", postpone ? L"postponed" : L"on");
    }
    {
        int code = 0;
        if (RunUpdater(upd, allArgs, code) == UpdateResult::Relaunched) return code;
    }
    // TwoFly runs "R6V2Launcher.exe --test --extract-only" on UPDATE: install the update (if any), never start the game.
    if (extractOnly) { Out(L"--extract-only: not starting the game"); return 0; }

    std::wstring vdir = FindVanilla(gameDir);
    if (vdir.empty())
        return Fail(3, L"Vanilla game folder not found (need Binaries\\" + std::wstring(kGameExe) +
                          L").\n\nPass --vanilla <folder>, set R6V2_VANILLA, or set [paths] vanilla=<folder> in " +
                          SettingsPath() + L".");
    std::wstring bin = vdir + L"\\Binaries";
    std::wstring exe = bin + L"\\" + kGameExe;
    Out(L"vanilla: %s", vdir.c_str());
    if (diag) {
        Out(L"--diag: vanilla found, game exe present: %s", FileExists(exe) ? L"yes" : L"no");
        return 0;
    }
    if (changed && !test) Out(SaveSettings(s) ? L"settings saved: %s" : L"WARNING: could not save settings to %s", SettingsPath().c_str());
    else if (!FileExists(SettingsPath()) && !test) SaveSettings(s);
    Settings run = s;
    if (test && run.mode == WindowMode::Fullscreen) run.mode = WindowMode::Windowed;

    std::wstring hash = Sha256File(exe);
    bool hashOk = _wcsicmp(hash.c_str(), kPinnedExeSha) == 0;
    Out(L"game exe sha256 %s: %s", hash.c_str(), hashOk ? L"OK (vanilla 1.00 ISO)" : L"MISMATCH");

    if (dll.empty()) dll = ModuleDir(nullptr) + L"r6v2mod.dll";
    dll = FullPath(dll);
    if (!hashOk && inject) {
        Notice(L"This R6Vegas2_Game.exe is not the build the mod was made for.\n\nThe game starts without the mod.");
        inject = false;
    }
    if (inject && !FileExists(dll)) return Fail(8, L"The mod file is missing: " + dll);
    if (inject) Out(L"mod dll: %s", dll.c_str());

    PrepareIni(vdir, run);
    if (prepareOnly) { Out(L"--prepare-only: not starting the game"); return 0; }

    for (DWORD p : GamePids()) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
        std::wstring path = h ? ProcessPath(h) : L"";
        if (h) CloseHandle(h);
        if (!path.empty() && SameFile(path, exe))
            return Fail(6, L"Rainbow Six Vegas 2 is already running (pid " + std::to_wstring(p) + L"). Close it first.");
    }

    DeleteFileW(SessionPath().c_str());
    {
        HANDLE f = CreateFileW(SessionPath().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, "\xFF\xFE", 2, &w, nullptr); CloseHandle(f); }
    }
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long exp = ((unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime) +
                             (unsigned long long)(timeoutS ? timeoutS : 600) * 10000000ULL;
    SessionSet(L"expires", std::to_wstring(exp));
    SessionSet(L"R6V2MOD_TEST", test ? L"1" : L"0");
    SessionSet(L"R6V2MOD_MUTE", mute ? L"1" : L"0");
    SessionSet(L"R6V2MOD_NOINPUTCAPTURE", noCapture ? L"1" : L"0");
    if (test) {
        SessionSet(L"R6V2MOD_MODE", ModeName(run.mode));
        SessionSet(L"R6V2MOD_RES", std::to_wstring(run.width) + L"x" + std::to_wstring(run.height));
        SessionSet(L"R6V2MOD_FPS", std::to_wstring(run.fpsCap));
    }
    if (!shotDir.empty()) {
        SessionSet(L"R6V2MOD_SHOTDIR", FullPath(shotDir));
        SessionSet(L"R6V2MOD_SHOTAT", shotAt.empty() ? L"15" : shotAt);
    }
    if (!netLog.empty()) SessionSet(L"R6V2MOD_NETLOG", netLog);
    if (!bcastFix.empty()) SessionSet(L"R6V2MOD_BCASTFIX", bcastFix);
    if (!bcastLoop.empty()) SessionSet(L"R6V2MOD_BCASTLOOP", bcastLoop);
    SessionSet(L"R6V2MOD_STEAMNET", steamNet && inject ? L"1" : L"0");
    if (!vfsExe.empty()) SessionSet(L"R6V2MOD_VFS_EXE", FullPath(vfsExe));
    if (hashOk) { SessionSet(L"exe_path", exe); SessionSet(L"exe_sha256", hash); }

    std::wstring gameArgs;
    gameArgs += L" -windowed ResX=" + std::to_wstring(run.width) + L" ResY=" + std::to_wstring(run.height);
    if (mute) gameArgs += L" -nosound";
    gameArgs += extra;
    std::wstring cmd = L"\"" + exe + L"\"" + gameArgs;
    std::vector<wchar_t> cl(cmd.begin(), cmd.end());
    cl.push_back(0);

    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = test ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_SUSPENDED;
    if (!CreateProcessW(exe.c_str(), cl.data(), nullptr, nullptr, FALSE, flags, nullptr, bin.c_str(), &si, &pi)) {
        DeleteFileW(SessionPath().c_str());
        return Fail(7, L"Could not start the game (" + exe + L", error " + std::to_wstring(GetLastError()) + L").");
    }
    Out(L"game started (suspended), pid %lu: %s", pi.dwProcessId, cmd.c_str());
    if (inject) {
        if (!Inject(pi.hProcess, dll)) {
            Out(L"WARNING: injection failed; game starts without the mod");
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    if (steamNet && inject && !helper.connectLobby.empty()) StartHelper(pi.dwProcessId, helper);
    else if (steamNet && inject) StartHelper(pi.dwProcessId, helper);

    if (!wait) { CloseHandle(pi.hProcess); return 0; }
    DWORD wr = WaitForSingleObject(pi.hProcess, timeoutS ? timeoutS * 1000 : INFINITE);
    DWORD exitCode = 0;
    if (wr == WAIT_TIMEOUT) {
        Out(L"timeout after %lu s: leaving the game running", timeoutS);
        CloseHandle(pi.hProcess);
        return 0;
    }
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    Out(L"game exited, code %lu", exitCode);
    return (int)exitCode;
}
