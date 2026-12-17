// dinput8.dll proxy build: forwards DirectInput to the system DLL and runs the mod core
// (core.cpp) from DllMain. Only for a manual install next to the game exe; the normal way is
// r6v2mod.dll, injected by R6V2Launcher (see inject.cpp).
#include "state.h"
#include "log.h"
#include <unknwn.h>

using namespace r6v2;

static HMODULE g_real = nullptr;
static HMODULE Real() {
    if (!g_real) {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH); // WOW64 redirects System32 -> SysWOW64 for this 32-bit process
        g_real = LoadLibraryW((std::wstring(sys) + L"\\dinput8.dll").c_str());
        if (!g_real) Log("FATAL: cannot load system dinput8.dll (%lu)", GetLastError());
    }
    return g_real;
}
template <typename T>
static T RealFn(const char* name) {
    HMODULE m = Real();
    return m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, IUnknown* outer) {
    using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
    static Fn real = RealFn<Fn>("DirectInput8Create");
    if (!real) return E_FAIL;
    HRESULT hr = real(inst, ver, riid, out, outer);
    Log("DirectInput8Create(ver=%X) -> %08X", ver, hr);
    if (SUCCEEDED(hr) && out) HookDirectInputObject(*out);
    return hr;
}
extern "C" HRESULT WINAPI DllCanUnloadNow() {
    auto f = RealFn<HRESULT(WINAPI*)()>("DllCanUnloadNow");
    return f ? f() : S_FALSE;
}
extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID* o) {
    auto f = RealFn<HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*)>("DllGetClassObject");
    return f ? f(c, i, o) : CLASS_E_CLASSNOTAVAILABLE;
}
extern "C" HRESULT WINAPI DllRegisterServer() {
    auto f = RealFn<HRESULT(WINAPI*)()>("DllRegisterServer");
    return f ? f() : E_FAIL;
}
extern "C" HRESULT WINAPI DllUnregisterServer() {
    auto f = RealFn<HRESULT(WINAPI*)()>("DllUnregisterServer");
    return f ? f() : E_FAIL;
}
extern "C" LPCVOID WINAPI GetdfDIJoystick() {
    auto f = RealFn<LPCVOID(WINAPI*)()>("GetdfDIJoystick");
    return f ? f() : nullptr;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        ModInit(false);
    }
    return TRUE;
}
