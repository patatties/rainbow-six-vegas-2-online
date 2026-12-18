// Shared helpers for the R6 Vegas 2 mod. Own code, MIT licence.
#include "common.h"
#include <shlobj.h>
#include <knownfolders.h>
#include <cstdint>
#include <cstdio>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace r6v2 {

std::wstring MyGamesDir() {
    PWSTR docs = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_CREATE, nullptr, &docs)) && docs) {
        out = docs;
        CoTaskMemFree(docs);
    } else {
        // Should not happen; fall back to the user profile rather than the game folder.
        wchar_t buf[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
        out = (n && n < MAX_PATH) ? std::wstring(buf) + L"\\Documents" : L"C:\\";
    }
    out += L"\\My Games\\";
    out += kGameTitle;
    out += L"\\";
    EnsureDir(out);
    return out;
}

std::wstring MyGamesSubDir(const wchar_t* sub) {
    std::wstring d = MyGamesDir() + sub + L"\\";
    EnsureDir(d);
    return d;
}

std::wstring SettingsPath() { return MyGamesSubDir(L"config") + kSettingsFile; }

static int ReadInt(const std::wstring& f, const wchar_t* sec, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(sec, key, def, f.c_str());
}
static std::wstring ReadStr(const std::wstring& f, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[256];
    GetPrivateProfileStringW(sec, key, def, buf, 256, f.c_str());
    return buf;
}

Settings LoadSettings() {
    Settings s;
    std::wstring f = SettingsPath();
    if (!FileExists(f)) return s;
    s.width = ReadInt(f, L"display", L"width", s.width);
    s.height = ReadInt(f, L"display", L"height", s.height);
    WindowMode m;
    if (ParseMode(ReadStr(f, L"display", L"mode", ModeName(s.mode)), m)) s.mode = m;
    s.fpsCap = ReadInt(f, L"display", L"fps_cap", s.fpsCap);
    s.vsync = ReadInt(f, L"display", L"vsync", s.vsync) != 0;
    s.horPlus = ReadInt(f, L"display", L"hor_plus", s.horPlus) != 0;
    s.fov = ReadInt(f, L"display", L"fov", s.fov);
    s.hud16x9 = ReadInt(f, L"display", L"hud_16x9", s.hud16x9) != 0;
    s.showVersion = ReadInt(f, L"display", L"show_version", s.showVersion) != 0;
    s.mouseFix = ReadInt(f, L"input", L"mouse_fix", s.mouseFix) != 0;
    if (s.width < 640) s.width = 640;
    if (s.height < 360) s.height = 360;
    if (s.fpsCap < 0) s.fpsCap = 0;
    if (s.fov < 70) s.fov = 70;
    if (s.fov > 130) s.fov = 130;
    return s;
}

bool SaveSettings(const Settings& s) {
    std::wstring f = SettingsPath();
    auto wi = [&](const wchar_t* k, int v) {
        return WritePrivateProfileStringW(L"display", k, std::to_wstring(v).c_str(), f.c_str()) != 0;
    };
    bool ok = true;
    ok &= wi(L"width", s.width);
    ok &= wi(L"height", s.height);
    ok &= WritePrivateProfileStringW(L"display", L"mode", ModeName(s.mode), f.c_str()) != 0;
    ok &= wi(L"fps_cap", s.fpsCap);
    ok &= wi(L"vsync", s.vsync);
    ok &= wi(L"hor_plus", s.horPlus);
    ok &= wi(L"fov", s.fov);
    ok &= wi(L"hud_16x9", s.hud16x9);
    ok &= wi(L"show_version", s.showVersion);
    ok &= WritePrivateProfileStringW(L"input", L"mouse_fix", s.mouseFix ? L"1" : L"0", f.c_str()) != 0;
    return ok;
}

const wchar_t* ModeName(WindowMode m) {
    switch (m) {
    case WindowMode::Windowed: return L"windowed";
    case WindowMode::Fullscreen: return L"fullscreen";
    default: return L"borderless";
    }
}

bool ParseMode(const std::wstring& s, WindowMode& out) {
    if (_wcsicmp(s.c_str(), L"windowed") == 0) { out = WindowMode::Windowed; return true; }
    if (_wcsicmp(s.c_str(), L"borderless") == 0) { out = WindowMode::Borderless; return true; }
    if (_wcsicmp(s.c_str(), L"fullscreen") == 0) { out = WindowMode::Fullscreen; return true; }
    return false;
}

bool ParseRes(const std::wstring& s, int& w, int& h) {
    int a = 0, b = 0;
    if (swscanf_s(s.c_str(), L"%dx%d", &a, &b) == 2 && a >= 640 && b >= 360 && a <= 16384 && b <= 16384) {
        w = a; h = b;
        return true;
    }
    return false;
}

std::wstring GetEnv(const wchar_t* name) {
    wchar_t buf[1024];
    DWORD n = GetEnvironmentVariableW(name, buf, 1024);
    if (n == 0 || n >= 1024) return L"";
    return buf;
}

bool EnvFlag(const wchar_t* name) {
    std::wstring v = GetEnv(name);
    return !v.empty() && v != L"0";
}

std::wstring ModuleDir(HMODULE mod) {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(mod, buf, MAX_PATH * 2);
    std::wstring p(buf, n);
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? L".\\" : p.substr(0, k + 1);
}

bool FileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool DirExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
void EnsureDir(const std::wstring& p) {
    if (p.empty() || DirExists(p)) return;
    SHCreateDirectoryExW(nullptr, p.c_str(), nullptr);
}

// ---- SHA-256 (FIPS 180-4), small self-contained implementation ----
namespace {
struct Sha256 {
    uint32_t h[8];
    uint8_t buf[64];
    uint64_t len = 0;
    size_t used = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    Sha256() {
        static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        memcpy(h, init, sizeof h);
    }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const uint8_t* p, size_t n) {
        len += n;
        if (used) {
            size_t take = 64 - used < n ? 64 - used : n;
            memcpy(buf + used, p, take);
            used += take; p += take; n -= take;
            if (used == 64) { block(buf); used = 0; }
        }
        while (n >= 64) { block(p); p += 64; n -= 64; }
        if (n) { memcpy(buf, p, n); used = n; }
    }
    void final(uint8_t out[32]) {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t z = 0;
        while (used != 56) update(&z, 1);
        uint8_t lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(lb, 8);
        for (int i = 0; i < 8; i++) {
            out[i * 4] = (uint8_t)(h[i] >> 24); out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8); out[i * 4 + 3] = (uint8_t)h[i];
        }
    }
};
} // namespace

std::wstring Sha256File(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"";
    Sha256 s;
    std::vector<uint8_t> buf(1 << 20);
    DWORD got = 0;
    while (ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) s.update(buf.data(), got);
    CloseHandle(f);
    uint8_t d[32];
    s.final(d);
    wchar_t hex[65];
    for (int i = 0; i < 32; i++) swprintf_s(hex + i * 2, 3, L"%02X", d[i]);
    return hex;
}

std::wstring QuoteArg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring r = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++slashes; continue; }
        // backslashes count double only in front of a quote
        r.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        r += c;
    }
    r.append(slashes * 2, L'\\');
    return r + L"\"";
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

} // namespace r6v2
