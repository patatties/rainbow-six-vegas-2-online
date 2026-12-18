// Shared helpers for the R6 Vegas 2 mod (launcher + proxy DLL).
// Own code, MIT licence. No game code or data in here.
#pragma once
#include <windows.h>
#include <string>

namespace r6v2 {

// Display title used for the My Games folder (AGENTS.md 5.4).
constexpr const wchar_t* kGameTitle = L"Tom Clancy's Rainbow Six Vegas 2";
constexpr const wchar_t* kSettingsFile = L"r6v2mod.ini";

enum class WindowMode { Windowed = 0, Borderless = 1, Fullscreen = 2 };

struct Settings {
    int width = 1920;
    int height = 1080;
    WindowMode mode = WindowMode::Borderless;
    int fpsCap = 120;        // 0 = uncapped
    bool vsync = false;      // forced presentation interval (false = immediate, cap does pacing)
    bool horPlus = true;     // Hor+ FOV correction for aspect ratios wider than 16:9
    int fov = 90;            // horizontal FOV in degrees at 16:9 (70..130); vertical follows from the aspect
    bool hud16x9 = true;     // keep HUD/menus in a 16:9 area
    bool showVersion = true; // small version text overlay
    bool mouseFix = true;    // pass 1-count mouse steps on (the game ignores them; matters at high fps)
};

// Documents\My Games\<title>\  (via SHGetKnownFolderPath, so OneDrive redirection works)
std::wstring MyGamesDir();
// MyGamesDir()\<sub>\ , created on demand
std::wstring MyGamesSubDir(const wchar_t* sub);

std::wstring SettingsPath();
Settings LoadSettings();
bool SaveSettings(const Settings& s);

const wchar_t* ModeName(WindowMode m);
bool ParseMode(const std::wstring& s, WindowMode& out);
bool ParseRes(const std::wstring& s, int& w, int& h);

std::wstring GetEnv(const wchar_t* name);
bool EnvFlag(const wchar_t* name);

std::wstring ModuleDir(HMODULE mod);
bool FileExists(const std::wstring& p);
bool DirExists(const std::wstring& p);
void EnsureDir(const std::wstring& p);

// SHA-256 of a file as upper-case hex, empty string on error.
std::wstring Sha256File(const std::wstring& path);

// One command line argument, quoted for CreateProcess/CommandLineToArgvW (spaces, quotes, trailing backslashes).
std::wstring QuoteArg(const std::wstring& a);
std::string Narrow(const std::wstring& w);
std::wstring Widen(const std::string& s);

} // namespace r6v2
