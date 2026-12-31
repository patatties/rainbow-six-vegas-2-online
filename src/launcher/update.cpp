// Self-updater of the mod (AGENTS.md section 6). Own code, MIT licence.
//
// At start: the signed update list (common/updatelist.h), else GET <api>/repos/patatties/rainbow-six-vegas-2-online/releases/latest;
// the files come from the same place. Silent or slow servers cost a start about 9 s at most, in all (common/webget.h).
// Newer release -> download checksums.txt and the mod package (rainbow-six-vegas-2-online-*.zip) to
// Documents\My Games\<title>\cache\update\, check the SHA-256 against checksums.txt (mismatch: nothing
// is installed), unpack it next to the download, then replace the files in the launcher's own folder
// in place (file in use -> renamed to <name>.old, new file moved in; the .old files are removed at the
// next start) and run the new launcher with the same options. Offline, 404, HTTP errors, a missing or
// bad asset or a read-only folder: the current version starts, the reason is in logs\launcher.log.
//
// Where the mod lives:
//   - TwoFly (vanilla + mod): wherever TwoFly unpacked the mod package; this updater keeps that folder
//     up to date.
//   - Repack: the repack stub unpacks its mod part into cache\mod\ and updates itself from the same
//     release (modpart.r6v2). A launcher in cache\mod\ with the stub's marker cache\state\mod.txt is
//     therefore left alone here (the stub owns that folder).
#include "../common/common.h"
#include "update.h"
#include "../common/webget.h"
#include <cstdarg>
#include <map>
#include <vector>

namespace r6v2 {

void Out(const wchar_t* fmt, ...);

static const wchar_t* kReleasePath = L"/repos/patatties/rainbow-six-vegas-2-online/releases/latest";
static const char* kZipPrefix = "rainbow-six-vegas-2-online";

static const wchar_t* kAgent = L"r6v2-launcher/" _CRT_WIDE(MOD_VERSION);
static void ListLog(const char* fmt, ...) {
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    Out(L"update: %S", b);
}

static std::string JsonString(const std::string& j, size_t& pos, const char* key) {
    std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k, pos);
    if (p == std::string::npos) return "";
    p = j.find(':', p + k.size());
    if (p == std::string::npos) return "";
    p = j.find('"', p);
    if (p == std::string::npos) return "";
    std::string v;
    for (++p; p < j.size() && j[p] != '"'; ++p) {
        if (j[p] == '\\' && p + 1 < j.size()) ++p;
        v += j[p];
    }
    pos = p;
    return v;
}

// "v1.2.3" / "1.2.3-dev+abc" -> {1,2,3}; false if there is no MAJOR.MINOR.PATCH.
static bool CoreVersion(std::string s, int v[3]) {
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s = s.substr(1);
    return sscanf_s(s.c_str(), "%d.%d.%d", &v[0], &v[1], &v[2]) == 3;
}
// >0 if a is newer than b (only MAJOR.MINOR.PATCH count: a dev build of 0.1.0 is not replaced by 0.1.0)
static int CompareCore(const int a[3], const int b[3]) {
    for (int i = 0; i < 3; ++i) if (a[i] != b[i]) return a[i] > b[i] ? 1 : -1;
    return 0;
}

static bool WriteFileAll(const std::wstring& p, const std::string& data) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &w, nullptr) && w == data.size();
    CloseHandle(f);
    return ok;
}

static void RemoveTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring p = dir + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(p + L"\\");
            else { SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.substr(0, dir.size() - 1).c_str());
}

// Unpacks a zip with the tar.exe that ships with Windows 10 1803+ (bsdtar: refuses absolute paths and "..").
static bool Unzip(const std::wstring& zip, const std::wstring& dir) {
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe";
    if (!FileExists(tar)) { Out(L"update: %s not found, cannot unpack", tar.c_str()); return false; }
    std::wstring d = dir.substr(0, dir.size() - 1);
    std::wstring cmd = L"\"" + tar + L"\" -xf \"" + zip + L"\" -C \"" + d + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cl(cmd.begin(), cmd.end());
    cl.push_back(0);
    if (!CreateProcessW(tar.c_str(), cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, d.c_str(), &si, &pi)) {
        Out(L"update: cannot run tar.exe (%lu)", GetLastError());
        return false;
    }
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (code) Out(L"update: unpacking failed (tar exit %lu)", code);
    return code == 0;
}

// Removes <name>.old files a previous update left next to the launcher.
void CleanupOldFiles() {
    std::wstring dir = ModuleDir(nullptr);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"*.old").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring p = dir + fd.cFileName;
        if (DeleteFileW(p.c_str())) Out(L"update: removed %s", p.c_str());
        else Out(L"update: %s still in use, removed at a later start", p.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::wstring UpdateIni() { return SettingsPath(); }
bool UpdatesPostponed() { return GetPrivateProfileIntW(L"update", L"postpone", 0, UpdateIni().c_str()) != 0; }
void SetUpdatesPostponed(bool on) {
    WritePrivateProfileStringW(L"update", L"postpone", on ? L"1" : L"0", UpdateIni().c_str());
}

// Replaces the files in `dir` by the ones in `staged` (top level only). Rolls back on failure.
static bool ReplaceInPlace(const std::wstring& staged, const std::wstring& dir) {
    struct Done { std::wstring target, old; bool hadOld; };
    std::vector<Done> done;
    bool ok = true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((staged + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName, src = staged + name, target = dir + name, old = target + L".old";
        bool exists = FileExists(target);
        if (exists) {
            if (FileExists(old) && !DeleteFileW(old.c_str())) old = target + L"." + std::to_wstring(GetTickCount()) + L".old";
            if (!MoveFileExW(target.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                Out(L"update: cannot rename %s (%lu)", target.c_str(), GetLastError());
                ok = false;
                break;
            }
        }
        if (!MoveFileExW(src.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            Out(L"update: cannot move %s into place (%lu)", name.c_str(), GetLastError());
            if (exists) MoveFileExW(old.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
            ok = false;
            break;
        }
        done.push_back({target, old, exists});
        Out(L"update: replaced %s", target.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!ok) {
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            DeleteFileW(it->target.c_str());
            if (it->hadOld) MoveFileExW(it->old.c_str(), it->target.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        Out(L"update: rolled back %zu file(s); the current version starts", done.size());
    }
    return ok;
}

UpdateResult RunUpdater(const UpdateOptions& o, const std::vector<std::wstring>& args, int& exitCode) {
    CleanupOldFiles();
    if (!o.enabled) { Out(L"update: skipped (%s)", o.why.c_str()); return UpdateResult::Continue; }
    std::wstring self = ModuleDir(nullptr);
    std::wstring repackMod = MyGamesDir() + L"cache\\mod\\";
    if (_wcsicmp(self.c_str(), repackMod.c_str()) == 0 && FileExists(MyGamesDir() + L"cache\\state\\mod.txt")) {
        Out(L"update: this copy belongs to the repack (cache\\mod\\); the repack updates it itself");
        return UpdateResult::Continue;
    }
    if (UpdatesPostponed()) {
        Out(L"update: postponed (%s [update] postpone=1; --postpone-updates off to turn it back on)", UpdateIni().c_str());
        return UpdateResult::Continue;
    }
    int cur[3];
    if (!CoreVersion(MOD_VERSION, cur)) { Out(L"update: own version %S not understood", MOD_VERSION); return UpdateResult::Continue; }

    std::wstring url = o.api + kReleasePath;
    webget::Answer a;
    DWORD t0 = GetTickCount();
    if (!webget::Latest(MyGamesDir() + L"cache", url, o.api != UpdateOptions().api, kAgent, ListLog, a)) {
        if (a.status == 404) Out(L"update: no release published yet (404); starting the current version");
        else if (a.ok) Out(L"update: HTTP %lu; starting the current version", a.status);
        else Out(L"update: no answer (error %lu after %lu ms); starting the current version", a.error, GetTickCount() - t0);
        return UpdateResult::Continue;
    }
    const std::string body = a.body;
    size_t pos = 0;
    std::string tag = JsonString(body, pos, "tag_name");
    int rel[3];
    if (tag.empty() || !CoreVersion(tag, rel)) { Out(L"update: no usable tag_name in the response"); return UpdateResult::Continue; }
    if (CompareCore(rel, cur) <= 0) {
        Out(L"update: latest release %S, this is mod %S: up to date", tag.c_str(), MOD_VERSION);
        return UpdateResult::Continue;
    }
    Out(L"update: release %S is newer than mod %S", tag.c_str(), MOD_VERSION);

    std::map<std::string, std::string> assets; // file name -> url
    pos = 0;
    for (;;) {
        std::string u = JsonString(body, pos, "browser_download_url");
        if (u.empty()) break;
        assets[u.substr(u.find_last_of('/') + 1)] = u;
    }
    std::string zipName;
    for (auto& a : assets)
        if (a.first.rfind(kZipPrefix, 0) == 0 && a.first.size() > 4 && _stricmp(a.first.c_str() + a.first.size() - 4, ".zip") == 0)
            zipName = a.first;
    if (zipName.empty()) { Out(L"update: release %S has no %S-*.zip; nothing to install", tag.c_str(), kZipPrefix); return UpdateResult::Continue; }
    if (!assets.count("checksums.txt")) { Out(L"update: release %S has no checksums.txt; not installing", tag.c_str()); return UpdateResult::Continue; }

    auto get = [&](const std::string& name, std::string& out) {
        webget::Answer f;
        if (!webget::File(Widen(assets[name]), 128u << 20, name == "checksums.txt", kAgent, ListLog, f)) {
            Out(L"update: download of %S failed (error %lu, HTTP %lu); starting the current version", name.c_str(), f.error, f.status);
            return false;
        }
        out = std::move(f.body);
        return true;
    };
    std::string sums, zip;
    if (!get("checksums.txt", sums) || !get(zipName, zip)) return UpdateResult::Continue;
    std::string want;
    for (size_t p = 0; p < sums.size();) {
        size_t e = sums.find('\n', p);
        std::string l = sums.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? sums.size() : e + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t sp = l.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        size_t ns = l.find_first_not_of(" \t*", sp);
        if (ns == std::string::npos || l.substr(ns) != zipName) continue;
        want = l.substr(0, sp);
        for (auto& c : want) c = (char)toupper((unsigned char)c);
    }
    std::wstring updDir = MyGamesSubDir(L"cache\\update");
    std::wstring zipPath = updDir + Widen(zipName);
    if (!WriteFileAll(zipPath, zip)) { Out(L"update: cannot write %s", zipPath.c_str()); return UpdateResult::Continue; }
    std::wstring got = Sha256File(zipPath);
    if (want.empty() || _wcsicmp(got.c_str(), Widen(want).c_str()) != 0) {
        Out(L"update: %S sha256 %s DOES NOT MATCH checksums.txt (%S): REJECTED, nothing installed", zipName.c_str(), got.c_str(),
            want.empty() ? "no entry" : want.c_str());
        DeleteFileW(zipPath.c_str());
        return UpdateResult::Continue;
    }
    Out(L"update: %S sha256 %s matches checksums.txt", zipName.c_str(), got.c_str());

    std::wstring staged = updDir + Widen(tag) + L"\\";
    RemoveTree(staged);
    EnsureDir(staged);
    bool unpacked = Unzip(zipPath, staged);
    DeleteFileW(zipPath.c_str());
    if (!unpacked || !FileExists(staged + L"R6V2Launcher.exe") || !FileExists(staged + L"r6v2mod.dll")) {
        if (unpacked) Out(L"update: package has no R6V2Launcher.exe + r6v2mod.dll at the top level; not installing");
        RemoveTree(staged);
        return UpdateResult::Continue;
    }
    bool replaced = ReplaceInPlace(staged, self);
    RemoveTree(staged);
    if (!replaced) return UpdateResult::Continue;

    // run the new launcher with the same options; this process only waits and passes its exit code on
    std::wstring exe = self + L"R6V2Launcher.exe";
    std::wstring cmd = L"\"" + exe + L"\"";
    for (auto& a : args) cmd += L" " + QuoteArg(a);
    cmd += L" --after-update";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cl(cmd.begin(), cmd.end());
    cl.push_back(0);
    Out(L"update: mod %S installed in place; starting the new launcher", tag.c_str());
    if (!CreateProcessW(exe.c_str(), cl.data(), nullptr, nullptr, FALSE, 0, nullptr, self.c_str(), &si, &pi)) {
        Out(L"update: could not start the new launcher (%lu); it is used from the next start", GetLastError());
        return UpdateResult::Continue;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    exitCode = (int)code;
    return UpdateResult::Relaunched;
}

} // namespace r6v2
