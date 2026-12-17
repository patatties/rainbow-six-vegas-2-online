// In-process emulation of the registry keys that Steam's installscript.vdf writes on install
// (HKLM\SOFTWARE\UbiSoft\Tom Clancy's Rainbow Six Vegas 2 and its \GameUpdate subkey).
// Nothing is written to the real registry: the game exe's ADVAPI32 imports are hooked (IAT, in
// memory) and calls on these keys are answered from a small in-memory table. Writes by the game
// to these keys stay in memory for this run and are logged (stateless, AGENTS.md 5.4).
#include "state.h"
#include "log.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

namespace r6v2 {

namespace {

struct Value {
    DWORD type = REG_SZ;
    std::vector<BYTE> data; // REG_SZ/REG_EXPAND_SZ: UTF-16 incl. terminator; other types: raw bytes
};
struct VKey {
    std::wstring path;                    // upper-case, e.g. HKLM\SOFTWARE\UBISOFT\...
    std::map<std::wstring, Value> values; // key: upper-case value name
    std::vector<std::wstring> valueOrder; // original-case names, enumeration order
    std::vector<std::wstring> subkeys;    // original-case child names
};

constexpr ULONG_PTR kFakeBase = 0x7E5A0000; // far above real (kernel) handle values, not a predefined HKEY
std::vector<VKey> g_keys;                    // index = fake handle id
std::recursive_mutex g_mx;

const wchar_t* kMain = L"HKLM\\SOFTWARE\\UBISOFT\\TOM CLANCY'S RAINBOW SIX VEGAS 2";
const wchar_t* kUpd = L"HKLM\\SOFTWARE\\UBISOFT\\TOM CLANCY'S RAINBOW SIX VEGAS 2\\GAMEUPDATE";
const wchar_t* kUbi = L"HKLM\\SOFTWARE\\UBISOFT";

std::wstring Upper(std::wstring s) {
    if (!s.empty()) CharUpperBuffW(&s[0], (DWORD)s.size());
    return s;
}

void SetStr(VKey& k, const wchar_t* name, const std::wstring& v) {
    Value val;
    val.type = REG_SZ;
    auto p = reinterpret_cast<const BYTE*>(v.c_str());
    val.data.assign(p, p + (v.size() + 1) * sizeof(wchar_t));
    std::wstring u = Upper(name);
    if (!k.values.count(u)) k.valueOrder.push_back(name);
    k.values[u] = val;
}

void InitKeys() {
    // %INSTALLDIR% as Steam writes it: the game root without trailing backslash.
    std::wstring root = g.installRoot;
    if (!root.empty() && root.back() == L'\\') root.pop_back();
    g_keys.resize(4);
    g_keys[0].path = L"";                     // id 0 unused (a zero handle is never valid)
    VKey& ubi = g_keys[1];
    ubi.path = kUbi;
    ubi.subkeys = {L"Tom Clancy's Rainbow Six Vegas 2"};
    VKey& m = g_keys[2];
    m.path = kMain;
    m.subkeys = {L"GameUpdate"};
    SetStr(m, L"InstallDir", root);
    SetStr(m, L"MasterComcast", L"FALSE");
    SetStr(m, L"MasterLang", L"EFIGS");
    SetStr(m, L"MasterType", L"DVD");
    SetStr(m, L"Language", L"English");
    VKey& u = g_keys[3];
    u.path = kUpd;
    SetStr(u, L"execPath", root + L"\\Binaries\\R6Vegas2_Game.exe");
    SetStr(u, L"info", L"ee82fb3e9af84832397fe29c7d5381a8");
    SetStr(u, L"installdir", root);
    SetStr(u, L"Language", L"us");
}

HKEY FakeHandle(size_t id) { return reinterpret_cast<HKEY>(kFakeBase + id * 4); }
VKey* FromHandle(HKEY h) {
    ULONG_PTR v = reinterpret_cast<ULONG_PTR>(h);
    if (v < kFakeBase + 4 || (v - kFakeBase) % 4) return nullptr;
    size_t id = (v - kFakeBase) / 4;
    return id < g_keys.size() ? &g_keys[id] : nullptr;
}

// Full upper-case path for (parent, subkey), or empty if the parent is not one we know.
std::wstring FullPath(HKEY parent, const std::wstring& sub) {
    std::wstring base;
    if (parent == HKEY_LOCAL_MACHINE) base = L"HKLM";
    else if (VKey* k = FromHandle(parent)) base = k->path;
    else return L"";
    std::wstring s = Upper(sub);
    while (!s.empty() && s.front() == L'\\') s.erase(0, 1);
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    // A 32-bit process may spell the WOW64 view out explicitly.
    const std::wstring wow = L"SOFTWARE\\WOW6432NODE\\";
    if (base == L"HKLM" && s.compare(0, wow.size(), wow) == 0) s = L"SOFTWARE\\" + s.substr(wow.size());
    return s.empty() ? base : base + L"\\" + s;
}

size_t Lookup(const std::wstring& full) {
    for (size_t i = 1; i < g_keys.size(); ++i)
        if (g_keys[i].path == full) return i;
    return 0;
}

std::wstring W(LPCSTR a) {
    if (!a) return L"";
    int n = MultiByteToWideChar(CP_ACP, 0, a, -1, nullptr, 0);
    std::wstring w(n ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_ACP, 0, a, -1, &w[0], n);
    return w;
}

// Copies a value out with RegQueryValueEx semantics. ansi: convert strings to the ANSI code page.
LSTATUS CopyOut(const Value& v, bool ansi, LPDWORD type, LPBYTE data, LPDWORD cb) {
    std::vector<BYTE> out;
    bool isStr = v.type == REG_SZ || v.type == REG_EXPAND_SZ || v.type == REG_MULTI_SZ;
    if (isStr && ansi) {
        auto w = reinterpret_cast<const wchar_t*>(v.data.data());
        int wn = (int)(v.data.size() / sizeof(wchar_t));
        int n = WideCharToMultiByte(CP_ACP, 0, w, wn, nullptr, 0, nullptr, nullptr);
        out.resize(n);
        if (n) WideCharToMultiByte(CP_ACP, 0, w, wn, reinterpret_cast<char*>(out.data()), n, nullptr, nullptr);
    } else {
        out = v.data;
    }
    if (type) *type = v.type;
    if (!cb) return data ? ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
    DWORD need = (DWORD)out.size();
    if (!data) { *cb = need; return ERROR_SUCCESS; }
    if (*cb < need) { *cb = need; return ERROR_MORE_DATA; }
    memcpy(data, out.data(), need);
    *cb = need;
    return ERROR_SUCCESS;
}

void Store(VKey& k, const std::wstring& name, DWORD type, const BYTE* data, DWORD cb, bool ansi) {
    Value v;
    v.type = type;
    bool isStr = type == REG_SZ || type == REG_EXPAND_SZ || type == REG_MULTI_SZ;
    if (isStr && ansi) {
        std::string a(reinterpret_cast<const char*>(data), cb);
        if (a.empty() || a.back() != '\0') a.push_back('\0');
        std::wstring w = W(a.c_str());
        auto p = reinterpret_cast<const BYTE*>(w.c_str());
        v.data.assign(p, p + (w.size() + 1) * sizeof(wchar_t));
    } else if (data) {
        v.data.assign(data, data + cb);
    }
    std::wstring u = Upper(name);
    if (!k.values.count(u)) k.valueOrder.push_back(name);
    k.values[u] = v;
    LogW(L"registry (emulated, in memory only): set %s\\%s type %lu", k.path.c_str(), name.c_str(), type);
}

using RegOpenKeyExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
using RegCreateKeyExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, LPSTR, DWORD, REGSAM, const LPSECURITY_ATTRIBUTES, PHKEY, LPDWORD);
using RegCloseKey_t = LSTATUS(WINAPI*)(HKEY);
using RegQueryValueExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegQueryValueExW_t = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegSetValueExA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR, DWORD, DWORD, const BYTE*, DWORD);
using RegSetValueExW_t = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD);
using RegDeleteValueA_t = LSTATUS(WINAPI*)(HKEY, LPCSTR);
using RegQueryInfoKeyA_t = LSTATUS(WINAPI*)(HKEY, LPSTR, LPDWORD, LPDWORD, LPDWORD, LPDWORD, LPDWORD, LPDWORD, LPDWORD,
                                            LPDWORD, LPDWORD, PFILETIME);
using RegEnumValueA_t = LSTATUS(WINAPI*)(HKEY, DWORD, LPSTR, LPDWORD, LPDWORD, LPDWORD, LPBYTE, LPDWORD);

RegOpenKeyExA_t oRegOpenKeyExA = RegOpenKeyExA;
RegCreateKeyExA_t oRegCreateKeyExA = RegCreateKeyExA;
RegCloseKey_t oRegCloseKey = RegCloseKey;
RegQueryValueExA_t oRegQueryValueExA = RegQueryValueExA;
RegQueryValueExW_t oRegQueryValueExW = RegQueryValueExW;
RegSetValueExA_t oRegSetValueExA = RegSetValueExA;
RegSetValueExW_t oRegSetValueExW = RegSetValueExW;
RegDeleteValueA_t oRegDeleteValueA = RegDeleteValueA;
RegQueryInfoKeyA_t oRegQueryInfoKeyA = RegQueryInfoKeyA;
RegEnumValueA_t oRegEnumValueA = RegEnumValueA;

// Returns true (and sets *res) when the key is one of ours.
bool OpenVirtual(HKEY parent, LPCSTR sub, PHKEY out, LSTATUS* res, const char* fn) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    std::wstring full = FullPath(parent, W(sub));
    if (full.empty()) return false;
    size_t id = Lookup(full);
    if (!id) {
        if (FromHandle(parent)) { *res = ERROR_FILE_NOT_FOUND; return true; } // unknown child of a virtual key
        return false;
    }
    // The bare HKLM\SOFTWARE\UbiSoft key is only virtual when the real one does not exist.
    if (full == kUbi && parent == HKEY_LOCAL_MACHINE) {
        HKEY real = nullptr;
        if (oRegOpenKeyExA(parent, sub, 0, KEY_READ, &real) == ERROR_SUCCESS) { oRegCloseKey(real); return false; }
    }
    if (out) *out = FakeHandle(id);
    *res = ERROR_SUCCESS;
    LogW(L"registry: %S %s -> emulated", fn, full.c_str());
    return true;
}

LSTATUS WINAPI hRegOpenKeyExA(HKEY k, LPCSTR sub, DWORD opt, REGSAM sam, PHKEY out) {
    LSTATUS r;
    if (OpenVirtual(k, sub, out, &r, "RegOpenKeyExA")) return r;
    return oRegOpenKeyExA(k, sub, opt, sam, out);
}
LSTATUS WINAPI hRegCreateKeyExA(HKEY k, LPCSTR sub, DWORD res, LPSTR cls, DWORD opt, REGSAM sam,
                                const LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD disp) {
    LSTATUS r;
    if (OpenVirtual(k, sub, out, &r, "RegCreateKeyExA")) {
        if (r == ERROR_SUCCESS && disp) *disp = REG_OPENED_EXISTING_KEY;
        if (r == ERROR_FILE_NOT_FOUND) LogW(L"registry: RegCreateKeyExA under an emulated key refused: %S", sub ? sub : "");
        return r == ERROR_FILE_NOT_FOUND ? ERROR_ACCESS_DENIED : r;
    }
    if (k == HKEY_LOCAL_MACHINE || k == HKEY_CURRENT_USER)
        Log("registry: RegCreateKeyExA %s\\%s (real registry)", k == HKEY_LOCAL_MACHINE ? "HKLM" : "HKCU", sub ? sub : "");
    return oRegCreateKeyExA(k, sub, res, cls, opt, sam, sa, out, disp);
}
LSTATUS WINAPI hRegCloseKey(HKEY k) {
    if (FromHandle(k)) return ERROR_SUCCESS;
    return oRegCloseKey(k);
}
LSTATUS WINAPI hRegQueryValueExA(HKEY k, LPCSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) {
        auto it = v->values.find(Upper(W(name)));
        if (it == v->values.end()) return ERROR_FILE_NOT_FOUND;
        return CopyOut(it->second, true, type, data, cb);
    }
    return oRegQueryValueExA(k, name, res, type, data, cb);
}
LSTATUS WINAPI hRegQueryValueExW(HKEY k, LPCWSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD cb) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) {
        auto it = v->values.find(Upper(name ? name : L""));
        if (it == v->values.end()) return ERROR_FILE_NOT_FOUND;
        return CopyOut(it->second, false, type, data, cb);
    }
    return oRegQueryValueExW(k, name, res, type, data, cb);
}
LSTATUS WINAPI hRegSetValueExA(HKEY k, LPCSTR name, DWORD res, DWORD type, const BYTE* data, DWORD cb) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) { Store(*v, W(name), type, data, cb, true); return ERROR_SUCCESS; }
    return oRegSetValueExA(k, name, res, type, data, cb);
}
LSTATUS WINAPI hRegSetValueExW(HKEY k, LPCWSTR name, DWORD res, DWORD type, const BYTE* data, DWORD cb) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) { Store(*v, name ? name : L"", type, data, cb, false); return ERROR_SUCCESS; }
    return oRegSetValueExW(k, name, res, type, data, cb);
}
LSTATUS WINAPI hRegDeleteValueA(HKEY k, LPCSTR name) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) {
        std::wstring u = Upper(W(name));
        if (!v->values.erase(u)) return ERROR_FILE_NOT_FOUND;
        for (auto it = v->valueOrder.begin(); it != v->valueOrder.end(); ++it)
            if (Upper(*it) == u) { v->valueOrder.erase(it); break; }
        LogW(L"registry (emulated, in memory only): delete %s\\%s", v->path.c_str(), W(name).c_str());
        return ERROR_SUCCESS;
    }
    return oRegDeleteValueA(k, name);
}
LSTATUS WINAPI hRegQueryInfoKeyA(HKEY k, LPSTR cls, LPDWORD ccls, LPDWORD res, LPDWORD nSub, LPDWORD maxSub,
                                 LPDWORD maxCls, LPDWORD nVal, LPDWORD maxValName, LPDWORD maxVal, LPDWORD sd,
                                 PFILETIME ft) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) {
        if (cls && ccls && *ccls) cls[0] = 0;
        if (ccls) *ccls = 0;
        if (nSub) *nSub = (DWORD)v->subkeys.size();
        DWORD ms = 0, mn = 0, mv = 0;
        for (auto& s : v->subkeys) ms = std::max(ms, (DWORD)s.size());
        for (auto& n : v->valueOrder) mn = std::max(mn, (DWORD)n.size());
        for (auto& kv : v->values) mv = std::max(mv, (DWORD)kv.second.data.size());
        if (maxSub) *maxSub = ms;
        if (maxCls) *maxCls = 0;
        if (nVal) *nVal = (DWORD)v->valueOrder.size();
        if (maxValName) *maxValName = mn;
        if (maxVal) *maxVal = mv;
        if (sd) *sd = 0;
        if (ft) GetSystemTimeAsFileTime(ft);
        return ERROR_SUCCESS;
    }
    return oRegQueryInfoKeyA(k, cls, ccls, res, nSub, maxSub, maxCls, nVal, maxValName, maxVal, sd, ft);
}
LSTATUS WINAPI hRegEnumValueA(HKEY k, DWORD idx, LPSTR name, LPDWORD cname, LPDWORD res, LPDWORD type, LPBYTE data,
                              LPDWORD cb) {
    std::lock_guard<std::recursive_mutex> l(g_mx);
    if (VKey* v = FromHandle(k)) {
        if (idx >= v->valueOrder.size()) return ERROR_NO_MORE_ITEMS;
        const std::wstring& n = v->valueOrder[idx];
        std::string a = Narrow(n);
        if (!name || !cname || *cname <= a.size()) { if (cname) *cname = (DWORD)a.size(); return ERROR_MORE_DATA; }
        memcpy(name, a.c_str(), a.size() + 1);
        *cname = (DWORD)a.size();
        return CopyOut(v->values[Upper(n)], true, type, data, cb);
    }
    return oRegEnumValueA(k, idx, name, cname, res, type, data, cb);
}

template <typename T>
void Hook(const char* fn, T hook, T& orig) {
    void* prev = PatchIat(GetModuleHandleW(nullptr), "ADVAPI32.dll", fn, reinterpret_cast<void*>(hook));
    if (prev) orig = reinterpret_cast<T>(prev);
}

} // namespace

void InstallRegistryHooks() {
    InitKeys();
    Hook("RegOpenKeyExA", hRegOpenKeyExA, oRegOpenKeyExA);
    Hook("RegCreateKeyExA", hRegCreateKeyExA, oRegCreateKeyExA);
    Hook("RegCloseKey", hRegCloseKey, oRegCloseKey);
    Hook("RegQueryValueExA", hRegQueryValueExA, oRegQueryValueExA);
    Hook("RegQueryValueExW", hRegQueryValueExW, oRegQueryValueExW);
    Hook("RegSetValueExA", hRegSetValueExA, oRegSetValueExA);
    Hook("RegSetValueExW", hRegSetValueExW, oRegSetValueExW);
    Hook("RegDeleteValueA", hRegDeleteValueA, oRegDeleteValueA);
    Hook("RegQueryInfoKeyA", hRegQueryInfoKeyA, oRegQueryInfoKeyA);
    Hook("RegEnumValueA", hRegEnumValueA, oRegEnumValueA);
    LogW(L"registry: emulating %s (+\\GameUpdate), InstallDir=%s", kMain, g.installRoot.c_str());
}

// Self-test hook for the test harness: R6V2MOD_REGTEST=1 makes the proxy query its own emulated
// keys through the hooked entry points and log the results (no game code needed).
void RegistrySelfTest() {
    HKEY k = nullptr;
    LSTATUS r = hRegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Ubisoft\\Tom Clancy's Rainbow Six Vegas 2", 0, KEY_READ, &k);
    char buf[512];
    DWORD cb = sizeof buf, type = 0;
    LSTATUS q = r == ERROR_SUCCESS ? hRegQueryValueExA(k, "InstallDir", nullptr, &type, (LPBYTE)buf, &cb) : r;
    Log("regtest: open=%ld query InstallDir=%ld type=%lu value=%s", r, q, type, q == ERROR_SUCCESS ? buf : "");
    HKEY u = nullptr;
    r = hRegOpenKeyExA(k, "GameUpdate", 0, KEY_READ, &u);
    cb = sizeof buf;
    q = r == ERROR_SUCCESS ? hRegQueryValueExA(u, "execPath", nullptr, &type, (LPBYTE)buf, &cb) : r;
    Log("regtest: open GameUpdate=%ld execPath=%ld value=%s", r, q, q == ERROR_SUCCESS ? buf : "");
    DWORD n = 0;
    hRegQueryInfoKeyA(u, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &n, nullptr, nullptr, nullptr, nullptr);
    Log("regtest: GameUpdate has %lu values", n);
    hRegCloseKey(u);
    hRegCloseKey(k);
}

} // namespace r6v2
