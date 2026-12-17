// r6v2mod.dll: the injectable build of the mod. R6V2Launcher asks Steam to start the game
// (steam.exe -applaunch 15120), waits for R6Vegas2_Game.exe, checks it and loads this DLL into
// the running process (CreateRemoteThread + LoadLibraryW). Nothing on disk is changed: no files
// in the Steam folder, no patched exe; the Steam wrapper runs as Steam intended.
#include "state.h"

using namespace r6v2;

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // Stay loaded for the life of the process (hooks point into this module).
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &self);
        ModInit(true);
    }
    return TRUE;
}

// Lets the launcher confirm which build got loaded (GetProcAddress on the remote module is not needed:
// the version is also in the log).
extern "C" __declspec(dllexport) const char* R6V2ModVersion() { return MOD_VERSION; }
