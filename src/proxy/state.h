#pragma once
#include "../common/common.h"
#include <unknwn.h>

namespace r6v2 {

// Exact game build these patches are written and tested against (ISO retail 1.00, no-DVD exe).
constexpr const wchar_t* kPinnedExeSha256 = L"94F62D74EC9EC4F6CD69C1EB30645B7AD144E8703DEECC4144CFA94714B86CB4";

struct State {
    Settings cfg;
    bool patchesEnabled = false; // false on hash mismatch: only forward dinput8, log, nothing else
    bool injected = false;       // r6v2mod.dll injected by the launcher (vs. dinput8 proxy)
    bool late = false;           // injected after the game had already created its window
    bool test = false;           // --test: windowed, muted, no capture, no focus stealing
    bool park = false;           // QA hook (R6V2MOD_PARK): normal mode, but every window is kept offscreen/no-activate
    int fakeDeskW = 0, fakeDeskH = 0; // QA hook (R6V2MOD_FAKEDESK=WxH): make the game believe the desktop is WxH
    bool mute = false;
    bool noInputCapture = false;
    bool fakeFocus = false;      // test hook: game believes it has focus while in the background
    bool forceSize = true;       // force the back buffer to the configured resolution
    std::wstring shotDir;        // test hook: backbuffer screenshots
    std::wstring shotAt;         // comma separated seconds after first frame
    std::wstring installRoot;    // game folder (parent of Binaries)
    HWND mainWnd = nullptr;
};

extern State g;

// core.cpp
void ModInit(bool injected);
std::wstring Opt(const wchar_t* name);
bool OptFlag(const wchar_t* name);
void HookDirectInputObject(void* obj);
void MouseFixStats(LONG& held, LONG& passed);

// iat.cpp
void* PatchIat(HMODULE mod, const char* dll, const char* func, void* hook);
int ReapplyIatHooks();

// hooks.cpp
void InstallWin32Hooks();
void PlaceMainWindow(HWND hwnd, int clientW, int clientH);
void AdoptMainWindow(HWND hwnd);
void FakeActivate();

// d3d.cpp
void InstallD3DHooks();
void D3DLateAttach();
int D3DWatchdog();             // re-applies D3D vtable hooks that something else replaced
unsigned D3DPresentCount();

// net.cpp (LAN: Winsock log + broadcast fix; hook point for the Steam virtual LAN)
void InstallNetHooks(bool game = true);

// registry.cpp
void InstallRegistryHooks();
void RegistrySelfTest();

// audio.cpp
void StartMuteThread();

// devtools.cpp (test mode only)
void DevStart();

// wndhook.cpp: one central WNDPROC subclass for the main window (handlers return true = consumed)
typedef bool (*WndHandler)(HWND h, UINT m, WPARAM w, LPARAM l);
void WndHookAdd(WndHandler fn);
void WndHookInstall();
bool NetUiWndProc(HWND h, UINT m, WPARAM w, LPARAM l); // netui.cpp
bool FovUiWndProc(HWND h, UINT m, WPARAM w, LPARAM l); // fovui.cpp

// fov.cpp
void FovUpdate(int w, int h);
void InstallFovHooks();
int FovCurrent();
float FovVerticalDegrees();
void FovSet(int deg, bool save);
void FovSelfTest();
// fovui.cpp (FOV control in the game's video menu)
void InstallFovUiHooks();
void FovUiFrame();
void FovUiDraw(void* d3dDevice, int bbW, int bbH);
void FovUiDevLost();
void FovUiDevReset();
void FovUiSetForce(int mode);   // 0 auto (video menu), 1 forced on, -1 forced off
bool FovUiActive();
void D3DReapplyTraceHooks();
bool DevCursor(POINT& pt);

void D3DDebugVtbl();
void D3DBurst(int frames, int x, int y, int w, int h, const char* tag);
void DevRegisterInputDevice(IUnknown* dev, const GUID& guid);
SHORT DevKeyState(int vk);
bool DevTakeShotRequest(char* tag, size_t n);
void DevFrameBegin();
void DevTrace(const char* fmt, ...);
extern bool g_tracing;
void DevSetVar(const char* name, float v);
bool DevVar(const char* name, float& out);

// map tracking (hooks.cpp): true while a level other than the front-end map is loaded
bool InGameMap();
// true once the front end (main menu) map is loaded and no level is
bool InFrontEnd();

} // namespace r6v2
