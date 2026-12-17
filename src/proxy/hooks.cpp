// Win32 hooks on the game exe's IAT: window style/placement, focus & cursor
// behaviour (test mode), display mode changes (borderless) and redirection of
// the game's writable files (ini files, User, logs, profiles) to Documents\My Games.
#include "state.h"
#include "log.h"
#include "vfs.h"
#include <tlhelp32.h>
#include <mutex>
#include <set>
#include <cwctype>

namespace r6v2 {

// ---------------------------------------------------------------- files ----
static std::wstring g_cfgPrefix, g_logPrefix, g_cfgDir, g_logDir;
static std::wstring g_userFile;                 // <install>\Binaries\User (relative "User", player settings)
static std::wstring g_ubiPrefix, g_savesDir;     // Documents\My Games\Ubisoft\R6Vegas2 -> My Games\<title>\saves
static std::mutex g_fileMx;
static std::set<std::wstring> g_seenWrites;

static bool StartsWithI(const std::wstring& s, const std::wstring& p) {
    return s.size() >= p.size() && _wcsnicmp(s.c_str(), p.c_str(), p.size()) == 0;
}

static void Seed(const std::wstring& src, const std::wstring& dst, const wchar_t* what) {
    if (!FileExists(dst) && FileExists(src)) {
        BOOL ok = CopyFileW(src.c_str(), dst.c_str(), TRUE);
        LogW(L"%s: seeded %s -> %s (%s)", what, src.c_str(), dst.c_str(), ok ? L"ok" : L"FAILED");
    }
}

// Returns redirected path or empty if not redirected. Everything the game writes goes to
// Documents\My Games\<title>\{config,saves,logs} (AGENTS.md 5.4); nothing into the Steam folder.
static std::wstring Redirect(const wchar_t* in) {
    if (!in || !*in) return {};
    wchar_t full[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(in, MAX_PATH * 2, full, nullptr);
    if (!n || n >= MAX_PATH * 2) return {};
    std::wstring p(full, n);
    if (StartsWithI(p, g_cfgPrefix)) {
        // the game's writable ini files: PCKeller*.ini, Keller*.ini and KellerPecConfig.ini
        // (the read-only Default*.ini stay in the vanilla folder)
        std::wstring name = p.substr(g_cfgPrefix.size());
        if (name.find(L'\\') != std::wstring::npos) return {};
        if (_wcsnicmp(name.c_str(), L"PCKeller", 8) != 0 && _wcsnicmp(name.c_str(), L"Keller", 6) != 0) return {};
        std::wstring dst = g_cfgDir + name;
        Seed(p, dst, L"config");
        return dst;
    }
    if (StartsWithI(p, g_logPrefix)) {
        std::wstring name = p.substr(g_logPrefix.size());
        if (name.find(L'\\') != std::wstring::npos) return {};
        return g_logDir + name;
    }
    if (!g_userFile.empty() && _wcsicmp(p.c_str(), g_userFile.c_str()) == 0) {
        std::wstring dst = g_cfgDir + L"User";
        Seed(p, dst, L"config");
        return dst;
    }
    if (!g_ubiPrefix.empty()) {
        if (StartsWithI(p, g_ubiPrefix)) return g_savesDir + p.substr(g_ubiPrefix.size());
        // the folder itself (CreateDirectory / attributes without trailing backslash)
        if (p.size() + 1 == g_ubiPrefix.size() && StartsWithI(g_ubiPrefix, p)) return g_savesDir.substr(0, g_savesDir.size() - 1);
    }
    return {};
}

// One time: copy (never move) existing profiles from the game's own folder into saves\.
static void ImportUbisoftSaves() {
    std::wstring marker = g_savesDir + L"imported-from-ubisoft-folder.txt";
    if (FileExists(marker)) return;
    std::wstring src = g_ubiPrefix;
    int copied = 0, kept = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) { LogW(L"saves: nothing to import from %s", src.c_str()); }
    else {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring d = g_savesDir + fd.cFileName;
            if (FileExists(d)) { ++kept; continue; }
            if (CopyFileW((src + fd.cFileName).c_str(), d.c_str(), TRUE)) ++copied;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        LogW(L"saves: imported %d file(s) from %s (copied, originals untouched; %d already present)", copied, src.c_str(), kept);
    }
    HANDLE f = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const char txt[] = "Profiles were copied once from Documents\\My Games\\Ubisoft\\R6Vegas2\\ (originals untouched).\r\n"
                           "Delete this file to import again (existing files here are never overwritten).\r\n";
        DWORD w;
        WriteFile(f, txt, sizeof txt - 1, &w, nullptr);
        CloseHandle(f);
    }
}

static void NoteWrite(const wchar_t* path, const wchar_t* redirected) {
    std::lock_guard<std::mutex> lk(g_fileMx);
    std::wstring key = path ? path : L"";
    if (g_seenWrites.size() > 2000 || !g_seenWrites.insert(key).second) return;
    LogW(L"write-open: %s%s%s", key.c_str(), redirected ? L" => " : L"", redirected ? redirected : L"");
}

// ----------------------------------------------------------- map state ----
// The game loads levels as <name>.rmpc packages. The front end (main menu) is the PEC HQ map
// ([URL] LocalMap=PEC_HQ_Map.rmpc); any other .rmpc that gets opened means a mission/hunt/MP level.
static volatile LONG g_inGameMap = 0;
static wchar_t g_mapName[128] = L"";

static volatile LONG g_frontEnd = 0;
bool InGameMap() { return g_inGameMap != 0; }
bool InFrontEnd() { return g_frontEnd != 0; }

static void NoteMapOpen(const wchar_t* path) {
    if (!path) return;
    size_t n = wcslen(path);
    if (n < 6 || _wcsicmp(path + n - 5, L".rmpc") != 0) return;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    bool front = _wcsnicmp(name, L"PEC_HQ_Map", 10) == 0;
    std::lock_guard<std::mutex> lk(g_fileMx);
    if (_wcsicmp(name, g_mapName) == 0) return;
    wcsncpy_s(g_mapName, name, _TRUNCATE);
    InterlockedExchange(&g_inGameMap, front ? 0 : 1);
    InterlockedExchange(&g_frontEnd, front ? 1 : 0);
    LogW(L"map: %s opened -> %s", name, front ? L"front end (main menu)" : L"in-game level");
}

using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using GetFileAttributesW_t = DWORD(WINAPI*)(LPCWSTR);
using GetFileAttributesExW_t = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using DeleteFileW_t = BOOL(WINAPI*)(LPCWSTR);
using MoveFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR);
using FindFirstFileW_t = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using GetFileAttributesA_t = DWORD(WINAPI*)(LPCSTR);
using GetFileAttributesExA_t = BOOL(WINAPI*)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FindFirstFileA_t = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using ReadFile_t = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using SetFilePointer_t = DWORD(WINAPI*)(HANDLE, LONG, PLONG, DWORD);
using SetFilePointerEx_t = BOOL(WINAPI*)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
using GetFileSize_t = DWORD(WINAPI*)(HANDLE, LPDWORD);
using GetFileSizeEx_t = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using GetFileInfoBH_t = BOOL(WINAPI*)(HANDLE, LPBY_HANDLE_FILE_INFORMATION);
using CloseHandle_t = BOOL(WINAPI*)(HANDLE);
using CreateFileMapping_t = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCWSTR);
using CreateFileMappingA_t = HANDLE(WINAPI*)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCSTR);
using MapViewOfFile_t = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
using MapViewOfFileEx_t = LPVOID(WINAPI*)(HANDLE, DWORD, DWORD, DWORD, SIZE_T, LPVOID);
using UnmapViewOfFile_t = BOOL(WINAPI*)(LPCVOID);
using FindClose_t = BOOL(WINAPI*)(HANDLE);
using FindNextFileW_t = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FindNextFileA_t = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
static CreateFileW_t oCreateFileW = CreateFileW;
static CreateFileA_t oCreateFileA = CreateFileA;
static GetFileAttributesW_t oGetFileAttributesW = GetFileAttributesW;
static GetFileAttributesA_t oGetFileAttributesA = GetFileAttributesA;
static GetFileAttributesExW_t oGetFileAttributesExW = GetFileAttributesExW;
static GetFileAttributesExA_t oGetFileAttributesExA = GetFileAttributesExA;
static DeleteFileW_t oDeleteFileW = DeleteFileW;
static MoveFileW_t oMoveFileW = MoveFileW;
static FindFirstFileW_t oFindFirstFileW = FindFirstFileW;
static FindFirstFileA_t oFindFirstFileA = FindFirstFileA;
static ReadFile_t oReadFile = ReadFile;
static SetFilePointer_t oSetFilePointer = SetFilePointer;
static SetFilePointerEx_t oSetFilePointerEx = SetFilePointerEx;
static GetFileSize_t oGetFileSize = GetFileSize;
static GetFileSizeEx_t oGetFileSizeEx = GetFileSizeEx;
static GetFileInfoBH_t oGetFileInformationByHandle = GetFileInformationByHandle;
static CloseHandle_t oCloseHandle = CloseHandle;
static CreateFileMapping_t oCreateFileMappingW = CreateFileMappingW;
static CreateFileMappingA_t oCreateFileMappingA = CreateFileMappingA;
static MapViewOfFile_t oMapViewOfFile = MapViewOfFile;
static MapViewOfFileEx_t oMapViewOfFileEx = MapViewOfFileEx;
static UnmapViewOfFile_t oUnmapViewOfFile = UnmapViewOfFile;
static FindClose_t oFindClose = FindClose;
static FindNextFileW_t oFindNextFileW = FindNextFileW;
static FindNextFileA_t oFindNextFileA = FindNextFileA;

static bool IsWrite(DWORD access, DWORD disp) {
    return (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_ALL)) ||
           disp == CREATE_ALWAYS || disp == CREATE_NEW || disp == TRUNCATE_EXISTING;
}

static HANDLE WINAPI hCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                  DWORD flags, HANDLE tmpl) {
    std::wstring r = Redirect(name);
    NoteMapOpen(name);
    bool write = IsWrite(access, disp);
    if (write) NoteWrite(name, r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateFileW(r.c_str(), access, share, sa, disp, flags, tmpl);
    if (VfsActive()) {
        if (write) { VfsPrepareWrite(name); return oCreateFileW(name, access, share, sa, disp, flags, tmpl); }
        HANDLE vh = nullptr;
        if (VfsTryOpen(name, access, disp, flags, &vh)) return vh;
    }
    return oCreateFileW(name, access, share, sa, disp, flags, tmpl);
}
static HANDLE WINAPI hCreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                  DWORD flags, HANDLE tmpl) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    NoteMapOpen(w.c_str());
    bool write = IsWrite(access, disp);
    if (write) NoteWrite(w.c_str(), r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateFileW(r.c_str(), access, share, sa, disp, flags, tmpl);
    if (VfsActive()) {
        if (write) { VfsPrepareWrite(w.c_str()); return oCreateFileA(name, access, share, sa, disp, flags, tmpl); }
        HANDLE vh = nullptr;
        if (VfsTryOpen(w.c_str(), access, disp, flags, &vh)) return vh;
    }
    return oCreateFileA(name, access, share, sa, disp, flags, tmpl);
}
static DWORD WINAPI hGetFileAttributesW(LPCWSTR name) {
    std::wstring r = Redirect(name);
    if (!r.empty()) return oGetFileAttributesW(r.c_str());
    DWORD a = 0; uint64_t sz = 0;
    if (VfsActive() && VfsGetAttributes(name, &a, &sz)) return a;
    return oGetFileAttributesW(name);
}
static DWORD WINAPI hGetFileAttributesA(LPCSTR name) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    if (!r.empty()) return oGetFileAttributesW(r.c_str());
    DWORD a = 0; uint64_t sz = 0;
    if (VfsActive() && VfsGetAttributes(w.c_str(), &a, &sz)) return a;
    return oGetFileAttributesA(name);
}
static BOOL WINAPI hGetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS lvl, LPVOID info) {
    std::wstring r = Redirect(name);
    if (!r.empty()) return oGetFileAttributesExW(r.c_str(), lvl, info);
    DWORD a = 0; uint64_t sz = 0;
    if (VfsActive() && lvl == GetFileExInfoStandard && VfsGetAttributes(name, &a, &sz)) {
        auto* d = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(info);
        memset(d, 0, sizeof *d);
        d->dwFileAttributes = a;
        d->nFileSizeHigh = (DWORD)(sz >> 32);
        d->nFileSizeLow = (DWORD)sz;
        return TRUE;
    }
    return oGetFileAttributesExW(name, lvl, info);
}
static BOOL WINAPI hGetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS lvl, LPVOID info) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    if (!r.empty()) return oGetFileAttributesExW(r.c_str(), lvl, info);
    DWORD a = 0; uint64_t sz = 0;
    if (VfsActive() && lvl == GetFileExInfoStandard && VfsGetAttributes(w.c_str(), &a, &sz)) {
        auto* d = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(info);
        memset(d, 0, sizeof *d);
        d->dwFileAttributes = a;
        d->nFileSizeHigh = (DWORD)(sz >> 32);
        d->nFileSizeLow = (DWORD)sz;
        return TRUE;
    }
    return oGetFileAttributesExA(name, lvl, info);
}
static BOOL WINAPI hDeleteFileW(LPCWSTR name) {
    std::wstring r = Redirect(name);
    NoteWrite(name, r.empty() ? nullptr : r.c_str());
    return oDeleteFileW(r.empty() ? name : r.c_str());
}
static BOOL WINAPI hMoveFileW(LPCWSTR a, LPCWSTR b) {
    std::wstring ra = Redirect(a), rb = Redirect(b);
    NoteWrite(b, rb.empty() ? nullptr : rb.c_str());
    return oMoveFileW(ra.empty() ? a : ra.c_str(), rb.empty() ? b : rb.c_str());
}
using CreateDirectoryW_t = BOOL(WINAPI*)(LPCWSTR, LPSECURITY_ATTRIBUTES);
using CreateDirectoryA_t = BOOL(WINAPI*)(LPCSTR, LPSECURITY_ATTRIBUTES);
static CreateDirectoryW_t oCreateDirectoryW = CreateDirectoryW;
static CreateDirectoryA_t oCreateDirectoryA = CreateDirectoryA;
static BOOL WINAPI hCreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa) {
    std::wstring r = Redirect(name);
    NoteWrite(name, r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateDirectoryW(r.c_str(), sa);
    if (VfsActive()) {
        DWORD a = 0; uint64_t sz = 0;
        if (VfsGetAttributes(name, &a, &sz) && (a & FILE_ATTRIBUTE_DIRECTORY)) return TRUE;
        VfsEnsureParents(name);
    }
    return oCreateDirectoryW(name, sa);
}
static BOOL WINAPI hCreateDirectoryA(LPCSTR name, LPSECURITY_ATTRIBUTES sa) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    NoteWrite(w.c_str(), r.empty() ? nullptr : r.c_str());
    if (!r.empty()) return oCreateDirectoryW(r.c_str(), sa);
    if (VfsActive()) {
        DWORD a = 0; uint64_t sz = 0;
        if (VfsGetAttributes(w.c_str(), &a, &sz) && (a & FILE_ATTRIBUTE_DIRECTORY)) return TRUE;
        VfsEnsureParents(w.c_str());
    }
    return oCreateDirectoryA(name, sa);
}
static HANDLE WINAPI hFindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW fd) {
    std::wstring r = Redirect(name);
    if (!r.empty()) return oFindFirstFileW(r.c_str(), fd);
    HANDLE vh = nullptr;
    if (VfsActive() && VfsFindFirst(name, fd, &vh)) return vh;
    return oFindFirstFileW(name, fd);
}
static void ConvFind(const WIN32_FIND_DATAW& w, WIN32_FIND_DATAA& a) {
    memset(&a, 0, sizeof a);
    a.dwFileAttributes = w.dwFileAttributes;
    a.ftCreationTime = w.ftCreationTime;
    a.ftLastAccessTime = w.ftLastAccessTime;
    a.ftLastWriteTime = w.ftLastWriteTime;
    a.nFileSizeHigh = w.nFileSizeHigh;
    a.nFileSizeLow = w.nFileSizeLow;
    WideCharToMultiByte(CP_ACP, 0, w.cFileName, -1, a.cFileName, MAX_PATH, nullptr, nullptr);
    WideCharToMultiByte(CP_ACP, 0, w.cAlternateFileName, -1, a.cAlternateFileName, 14, nullptr, nullptr);
}
static HANDLE WINAPI hFindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA fd) {
    std::wstring w = name ? Widen(name) : L"";
    std::wstring r = Redirect(w.c_str());
    if (!r.empty()) return oFindFirstFileW(r.c_str(), reinterpret_cast<LPWIN32_FIND_DATAW>(fd)); // rare: A call on redirected path
    if (VfsActive()) {
        WIN32_FIND_DATAW wd{};
        HANDLE vh = nullptr;
        if (VfsFindFirst(w.c_str(), &wd, &vh)) { ConvFind(wd, *fd); return vh; }
    }
    return oFindFirstFileA(name, fd);
}
static BOOL WINAPI hFindNextFileW(HANDLE h, LPWIN32_FIND_DATAW fd) {
    if (VfsIsFindHandle(h)) return VfsFindNext(h, fd) ? TRUE : FALSE;
    return oFindNextFileW(h, fd);
}
static BOOL WINAPI hFindNextFileA(HANDLE h, LPWIN32_FIND_DATAA fd) {
    if (VfsIsFindHandle(h)) {
        WIN32_FIND_DATAW wd{};
        if (!VfsFindNext(h, &wd)) return FALSE;
        ConvFind(wd, *fd);
        return TRUE;
    }
    return oFindNextFileA(h, fd);
}
static BOOL WINAPI hFindClose(HANDLE h) {
    if (VfsFindClose(h)) return TRUE;
    return oFindClose(h);
}
static BOOL WINAPI hCloseHandle(HANDLE h) {
    if (VfsIsHandle(h) && VfsClose(h)) return TRUE;
    return oCloseHandle(h);
}
static BOOL WINAPI hReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
    if (VfsIsHandle(h)) {
        if (ov) Log("vfs: ReadFile with OVERLAPPED on a virtual file (served synchronously)");
        DWORD g = 0;
        BOOL ok = VfsRead(h, buf, n, &g) ? TRUE : FALSE;
        if (got) *got = g;
        return ok;
    }
    return oReadFile(h, buf, n, got, ov);
}
static DWORD WINAPI hSetFilePointer(HANDLE h, LONG dist, PLONG high, DWORD method) {
    if (VfsIsHandle(h)) {
        int64_t d = (int64_t)dist;
        if (high) d |= ((int64_t)*high << 32);
        int64_t np = 0;
        if (!VfsSeek(h, d, method, &np)) return INVALID_SET_FILE_POINTER;
        if (high) *high = (LONG)((uint64_t)np >> 32);
        return (DWORD)((uint64_t)np & 0xFFFFFFFFu);
    }
    return oSetFilePointer(h, dist, high, method);
}
static BOOL WINAPI hSetFilePointerEx(HANDLE h, LARGE_INTEGER dist, PLARGE_INTEGER newPos, DWORD method) {
    if (VfsIsHandle(h)) {
        int64_t np = 0;
        if (!VfsSeek(h, dist.QuadPart, method, &np)) return FALSE;
        if (newPos) newPos->QuadPart = np;
        return TRUE;
    }
    return oSetFilePointerEx(h, dist, newPos, method);
}
static DWORD WINAPI hGetFileSize(HANDLE h, LPDWORD high) {
    if (VfsIsHandle(h)) {
        uint64_t sz = 0;
        if (!VfsSize(h, &sz)) return INVALID_FILE_SIZE;
        if (high) *high = (DWORD)(sz >> 32);
        return (DWORD)(sz & 0xFFFFFFFFu);
    }
    return oGetFileSize(h, high);
}
static BOOL WINAPI hGetFileSizeEx(HANDLE h, PLARGE_INTEGER sz) {
    if (VfsIsHandle(h)) {
        uint64_t s = 0;
        if (!VfsSize(h, &s)) return FALSE;
        sz->QuadPart = (LONGLONG)s;
        return TRUE;
    }
    return oGetFileSizeEx(h, sz);
}
static BOOL WINAPI hGetFileInformationByHandle(HANDLE h, LPBY_HANDLE_FILE_INFORMATION info) {
    if (VfsIsHandle(h)) return VfsInfo(h, info) ? TRUE : FALSE;
    return oGetFileInformationByHandle(h, info);
}
static HANDLE WINAPI hCreateFileMappingW(HANDLE h, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCWSTR name) {
    if (VfsIsHandle(h)) {
        HANDLE m = nullptr;
        if (VfsCreateMapping(h, &m)) return m;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return oCreateFileMappingW(h, sa, prot, hi, lo, name);
}
static HANDLE WINAPI hCreateFileMappingA(HANDLE h, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name) {
    if (VfsIsHandle(h)) {
        HANDLE m = nullptr;
        if (VfsCreateMapping(h, &m)) return m;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return oCreateFileMappingA(h, sa, prot, hi, lo, name);
}
static LPVOID WINAPI hMapViewOfFile(HANDLE hMap, DWORD access, DWORD hi, DWORD lo, SIZE_T bytes) {
    if (VfsIsMapHandle(hMap)) {
        uint64_t off = ((uint64_t)hi << 32) | lo;
        void* p = nullptr;
        if (VfsMapView(hMap, off, bytes, &p)) return p;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return oMapViewOfFile(hMap, access, hi, lo, bytes);
}
static LPVOID WINAPI hMapViewOfFileEx(HANDLE hMap, DWORD access, DWORD hi, DWORD lo, SIZE_T bytes, LPVOID base) {
    if (VfsIsMapHandle(hMap)) {
        uint64_t off = ((uint64_t)hi << 32) | lo;
        void* p = nullptr;
        if (VfsMapView(hMap, off, bytes, &p)) return p;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return oMapViewOfFileEx(hMap, access, hi, lo, bytes, base);
}
static BOOL WINAPI hUnmapViewOfFile(LPCVOID p) {
    if (VfsUnmapView(const_cast<void*>(p))) return TRUE;
    return oUnmapViewOfFile(p);
}

// --------------------------------------------------------------- window ----
using CreateWindowExW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using CreateWindowExA_t = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using ShowWindow_t = BOOL(WINAPI*)(HWND, int);
using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindow_t = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
using HwndFn_t = HWND(WINAPI*)(HWND);
using BoolHwnd_t = BOOL(WINAPI*)(HWND);
using GetHwnd_t = HWND(WINAPI*)();
using ClipCursor_t = BOOL(WINAPI*)(const RECT*);
using SetCursorPos_t = BOOL(WINAPI*)(int, int);
using ChangeDisplaySettingsW_t = LONG(WINAPI*)(DEVMODEW*, DWORD);
using ChangeDisplaySettingsA_t = LONG(WINAPI*)(DEVMODEA*, DWORD);
using ChangeDisplaySettingsExW_t = LONG(WINAPI*)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
using SetWindowLongW_t = LONG(WINAPI*)(HWND, int, LONG);

static CreateWindowExW_t oCreateWindowExW = CreateWindowExW;
static CreateWindowExA_t oCreateWindowExA = CreateWindowExA;
static ShowWindow_t oShowWindow = ShowWindow;
static SetWindowPos_t oSetWindowPos = SetWindowPos;
static MoveWindow_t oMoveWindow = MoveWindow;
static BoolHwnd_t oSetForegroundWindow = SetForegroundWindow;
static HwndFn_t oSetActiveWindow = SetActiveWindow;
static HwndFn_t oSetFocus = SetFocus;
static BoolHwnd_t oBringWindowToTop = BringWindowToTop;
static GetHwnd_t oGetForegroundWindow = GetForegroundWindow;
static GetHwnd_t oGetActiveWindow = GetActiveWindow;
static GetHwnd_t oGetFocus = GetFocus;
static ClipCursor_t oClipCursor = ClipCursor;
static SetCursorPos_t oSetCursorPos = SetCursorPos;
static ChangeDisplaySettingsW_t oChangeDisplaySettingsW = ChangeDisplaySettingsW;
static ChangeDisplaySettingsA_t oChangeDisplaySettingsA = ChangeDisplaySettingsA;
static ChangeDisplaySettingsExW_t oChangeDisplaySettingsExW = ChangeDisplaySettingsExW;
static SetWindowLongW_t oSetWindowLongW = SetWindowLongW;

static bool IsMain(HWND h) { return h && h == g.mainWnd; }

// QA fake desktop (R6V2MOD_FAKEDESK): the game believes the screen is WxH while the real desktop is smaller.
using GetSysMetrics_t = int(WINAPI*)(int);
using GetDevCaps_t = int(WINAPI*)(HDC, int);
static GetSysMetrics_t oGetSystemMetrics = GetSystemMetrics;
static GetDevCaps_t oGetDeviceCaps = GetDeviceCaps;
static int WINAPI hGetSystemMetrics(int idx) {
    if (idx == SM_CXSCREEN && g.fakeDeskW > 0) return g.fakeDeskW;
    if (idx == SM_CYSCREEN && g.fakeDeskH > 0) return g.fakeDeskH;
    if (idx == SM_CXVIRTUALSCREEN && g.fakeDeskW > 0) return g.fakeDeskW;
    if (idx == SM_CYVIRTUALSCREEN && g.fakeDeskH > 0) return g.fakeDeskH;
    return oGetSystemMetrics(idx);
}
static int WINAPI hGetDeviceCaps(HDC dc, int idx) {
    if (idx == HORZRES && g.fakeDeskW > 0) return g.fakeDeskW;
    if (idx == VERTRES && g.fakeDeskH > 0) return g.fakeDeskH;
    if (idx == 118 /*DESKTOPHORZRES*/ && g.fakeDeskW > 0) return g.fakeDeskW;
    if (idx == 117 /*DESKTOPVERTRES*/ && g.fakeDeskH > 0) return g.fakeDeskH;
    return oGetDeviceCaps(dc, idx);
}

// Test mode, or the QA park hook (normal mode, windows offscreen): never show a window on the desktop.
static bool HideWnds() { return g.test || g.park; }

// Test mode / park hook: park every top-level window of the game beyond the right edge of all monitors.
static void TestOffscreen(HWND h, int w, int hgt) {
    if (!HideWnds() || !h) return;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    RECT r{0, 0, w, hgt};
    if (w <= 0 || hgt <= 0) { GetWindowRect(h, &r); }
    oSetWindowPos(h, HWND_BOTTOM, vx + vw + 64, vy + 32, r.right - r.left, r.bottom - r.top,
                  SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER);
}
static BOOL TestOffscreenAt(HWND h, int cx, int cy, UINT flags) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    if (cx <= 0 || cy <= 0) { RECT r; GetWindowRect(h, &r); cx = r.right - r.left; cy = r.bottom - r.top; }
    return oSetWindowPos(h, HWND_BOTTOM, vx + vw + 64, vy + 32, cx, cy,
                         (flags & ~SWP_NOZORDER) | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static DWORD StyleFor(DWORD style) {
    DWORD keepVis = style & WS_VISIBLE;
    if (g.cfg.mode == WindowMode::Windowed) return WS_OVERLAPPEDWINDOW | keepVis;
    return WS_POPUP | keepVis; // borderless & fullscreen
}

static RECT MonitorRectFor(HWND h) {
    HMONITOR mon = h ? MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(mon, &mi);
    return mi.rcMonitor;
}

// Size and place the main window. Windowed: client area = render size (may exceed the screen).
// Borderless: covers the monitor; D3D scales the back buffer into it.
void PlaceMainWindow(HWND hwnd, int clientW, int clientH) {
    if (!hwnd) return;
    UINT flags = SWP_NOACTIVATE | SWP_FRAMECHANGED;
    HWND after = g.test ? HWND_BOTTOM : HWND_TOP;
    if (g.test) flags |= SWP_NOOWNERZORDER;
    if (g.test) {
        // Tests never show anything on the user's screen (AGENTS.md 8): place the window beyond the
        // right edge of all monitors. The offscreen window still gets a real D3D9 device (an inactive
        // desktop cannot create one), and back-buffer screenshots work as usual.
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        RECT rc{0, 0, clientW, clientH};
        DWORD st = (DWORD)GetWindowLongW(hwnd, GWL_STYLE), ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
        AdjustWindowRectEx(&rc, st, FALSE, ex);
        int x = vx + vw + 64, y = vy + 32;
        oSetWindowPos(hwnd, after, x, y, rc.right - rc.left, rc.bottom - rc.top, flags);
        Log("test: main window offscreen at %d,%d (%dx%d)", x, y, (int)(rc.right - rc.left), (int)(rc.bottom - rc.top));
        return;
    }
    int x = 0, y = 0, w = 0, h = 0;
    if (g.cfg.mode == WindowMode::Windowed) {
        RECT rc{0, 0, clientW, clientH};
        DWORD st = (DWORD)GetWindowLongW(hwnd, GWL_STYLE), ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
        AdjustWindowRectEx(&rc, st, FALSE, ex);
        RECT mon = MonitorRectFor(hwnd);
        x = mon.left + 32; y = mon.top + 32; w = rc.right - rc.left; h = rc.bottom - rc.top;
    } else {
        RECT mon = MonitorRectFor(hwnd);
        x = mon.left; y = mon.top; w = mon.right - mon.left; h = mon.bottom - mon.top;
    }
    if (g.park) {
        // QA park hook: exact normal-mode size/geometry, but beyond every monitor and never activated.
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        if (g.fakeDeskW > 0) { w = g.fakeDeskW; h = g.fakeDeskH; }
        oSetWindowPos(hwnd, HWND_BOTTOM, vx + vw + 64, vy + 32, w, h, flags | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        Log("park: main window offscreen at %d,%d (%dx%d)", vx + vw + 64, vy + 32, w, h);
        return;
    }
    oSetWindowPos(hwnd, after, x, y, w, h, flags);
}

// The game's viewport becomes the main window; a splash screen (UE3 shows one while loading) does not.
static bool IsSplash(const wchar_t* cls, DWORD ex) {
    if (ex & WS_EX_TOOLWINDOW) return true;
    if (!cls) return false;
    std::wstring c = cls;
    for (auto& ch : c) ch = (wchar_t)towlower(ch);
    return c.find(L"splash") != std::wstring::npos;
}

static HWND WINAPI hCreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int w, int h,
                                    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    wchar_t clsBuf[64] = L"#atom";
    if (cls && HIWORD(cls)) wcsncpy_s(clsBuf, cls, _TRUNCATE);
    bool top = !parent && !(style & WS_CHILD);
    bool candidate = top && w > 0 && h > 0 && !g.mainWnd && !IsSplash(cls && HIWORD(cls) ? clsBuf : nullptr, ex);
    DWORD origStyle = style, origEx = ex;
    if (candidate) {
        style = StyleFor(style);
        ex &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    }
    // Test mode / park hook: no top-level window of the game may take focus, show on the screen or sit on top (splash included).
    if (HideWnds() && top) { ex &= ~WS_EX_TOPMOST; ex |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW; style &= ~WS_VISIBLE; }
    HWND r = oCreateWindowExW(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    LogW(L"CreateWindowExW cls=%s title=%s style=%08X->%08X ex=%08X->%08X %dx%d at %d,%d parent=%p -> %p%s",
         clsBuf, title ? title : L"", origStyle, style, origEx, ex, w, h, x, y, parent, r, candidate ? L" [main]" : L"");
    if (candidate && r) {
        g.mainWnd = r;
        PlaceMainWindow(r, g.cfg.width, g.cfg.height);
    } else if (HideWnds() && top && r) {
        TestOffscreen(r, w, h); // splash and other top-level windows: also off the screen
    }
    if (HideWnds() && top && r && (origStyle & WS_VISIBLE)) {
        oShowWindow(r, SW_SHOWNOACTIVATE);
        if (!candidate) TestOffscreen(r, 0, 0);
        else oSetWindowPos(r, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return r;
}

static HWND WINAPI hCreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                                    HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    // The game uses the W variant for its viewport; A windows are only logged (and kept in the background in test mode).
    bool top = !parent && !(style & WS_CHILD);
    DWORD origStyle = style;
    if (HideWnds() && top) { ex &= ~WS_EX_TOPMOST; ex |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW; style &= ~WS_VISIBLE; }
    HWND r = oCreateWindowExA(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    Log("CreateWindowExA cls=%s title=%s style=%08X %dx%d -> %p", (cls && HIWORD(cls)) ? cls : "#atom",
        title ? title : "", origStyle, w, h, r);
    if (HideWnds() && top && r) TestOffscreen(r, w, h);
    if (HideWnds() && top && r && (origStyle & WS_VISIBLE)) {
        oShowWindow(r, SW_SHOWNOACTIVATE);
        TestOffscreen(r, 0, 0);
    }
    return r;
}

// Make hwnd the main window after the fact: when the D3D device turns out to render into another
// window than the one picked at creation, or when the DLL was injected after the window existed.
void AdoptMainWindow(HWND hwnd) {
    if (!hwnd) return;
    if (g.mainWnd != hwnd) Log("main window: %p (was %p)", hwnd, g.mainWnd);
    g.mainWnd = hwnd;
    DWORD st = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
    DWORD ns = StyleFor(st);
    DWORD ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
    DWORD nex = ex & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    if (HideWnds()) nex = (nex & ~WS_EX_TOPMOST) | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    if (ns != st) oSetWindowLongW(hwnd, GWL_STYLE, (LONG)ns);
    if (nex != ex) oSetWindowLongW(hwnd, GWL_EXSTYLE, (LONG)nex);
    Log("main window style %08X->%08X ex %08X->%08X", st, ns, ex, nex);
    PlaceMainWindow(hwnd, g.cfg.width, g.cfg.height);
}

static bool IsTopWindow(HWND h) {
    return h && IsWindow(h) && !(GetWindowLongW(h, GWL_STYLE) & WS_CHILD);
}

static BOOL WINAPI hShowWindow(HWND h, int cmd) {
    if (HideWnds() && IsMain(h)) {
        if (cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT || cmd == SW_SHOWMAXIMIZED)
            cmd = SW_SHOWNOACTIVATE;
        BOOL r = oShowWindow(h, cmd);
        oSetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return r;
    }
    if (HideWnds() && IsTopWindow(h)) {
        if (cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT || cmd == SW_SHOWMAXIMIZED)
            cmd = SW_SHOWNOACTIVATE;
        BOOL r = oShowWindow(h, cmd);
        TestOffscreen(h, 0, 0);
        return r;
    }
    if (IsMain(h) && cmd == SW_SHOWMAXIMIZED) cmd = SW_SHOWNORMAL;
    return oShowWindow(h, cmd);
}

static BOOL WINAPI hSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (IsMain(h)) {
        // Keep our own placement: the game sizes the window for its own (16:9-era) idea of the screen.
        Log("SetWindowPos(main) after=%p %d,%d %dx%d flags=%X (overridden)", after, x, y, cx, cy, flags);
        if (HideWnds()) { flags |= SWP_NOACTIVATE; after = HWND_BOTTOM; flags &= ~SWP_NOZORDER; }
        else if (after == HWND_TOPMOST) after = HWND_TOP;
        flags |= SWP_NOMOVE | SWP_NOSIZE;
        return oSetWindowPos(h, after, x, y, cx, cy, flags);
    }
    if (HideWnds() && IsTopWindow(h)) {
        flags &= ~SWP_NOMOVE;
        return TestOffscreenAt(h, cx, cy, flags);
    }
    return oSetWindowPos(h, after, x, y, cx, cy, flags);
}

static BOOL WINAPI hMoveWindow(HWND h, int x, int y, int w, int hh, BOOL repaint) {
    if (IsMain(h)) {
        Log("MoveWindow(main) %d,%d %dx%d (ignored)", x, y, w, hh);
        return TRUE;
    }
    if (HideWnds() && IsTopWindow(h)) {
        TestOffscreen(h, w, hh);
        return TRUE;
    }
    return oMoveWindow(h, x, y, w, hh, repaint);
}

static LONG WINAPI hSetWindowLongW(HWND h, int idx, LONG v) {
    if (IsMain(h) && idx == GWL_STYLE) {
        LONG nv = (LONG)StyleFor((DWORD)v);
        Log("SetWindowLongW(main, GWL_STYLE, %08X -> %08X)", v, nv);
        v = nv;
    } else if (IsMain(h) && idx == GWL_EXSTYLE && HideWnds()) {
        v = (v & ~WS_EX_TOPMOST) | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    }
    return oSetWindowLongW(h, idx, v);
}

static BOOL WINAPI hSetForegroundWindow(HWND h) {
    if (g.test) { Log("SetForegroundWindow blocked (test mode)"); return TRUE; }
    return oSetForegroundWindow(h);
}
static HWND WINAPI hSetActiveWindow(HWND h) {
    if (g.test) return g.mainWnd;
    return oSetActiveWindow(h);
}
static HWND WINAPI hSetFocus(HWND h) {
    if (g.test) return g.mainWnd;
    return oSetFocus(h);
}
static BOOL WINAPI hBringWindowToTop(HWND h) {
    if (g.test) return TRUE;
    return oBringWindowToTop(h);
}
static HWND WINAPI hGetForegroundWindow() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetForegroundWindow();
}
static HWND WINAPI hGetActiveWindow() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetActiveWindow();
}
static HWND WINAPI hGetFocus() {
    if (g.fakeFocus && g.mainWnd) return g.mainWnd;
    return oGetFocus();
}

using KeyState_t = SHORT(WINAPI*)(int);
static KeyState_t oGetAsyncKeyState = GetAsyncKeyState;
static KeyState_t oGetKeyState = GetKeyState;
// Test mode: the game sees only scripted keys (devtools.cpp), never what the user types elsewhere.
static SHORT WINAPI hGetAsyncKeyState(int vk) {
    if (g.test) return DevKeyState(vk);
    return oGetAsyncKeyState(vk);
}
static SHORT WINAPI hGetKeyState(int vk) {
    if (g.test) return DevKeyState(vk);
    return oGetKeyState(vk);
}

using GetCursorPos_t = BOOL(WINAPI*)(LPPOINT);
static GetCursorPos_t oGetCursorPos = GetCursorPos;
static BOOL WINAPI hGetCursorPos(LPPOINT p) {
    if (p && DevCursor(*p)) return TRUE;
    return oGetCursorPos(p);
}

// Test mode: the viewport's CaptureMouseInput calls SetCapture + ShowCursor(FALSE) (until the count is
// negative). Neither may affect the real desktop cursor, so they are answered without doing anything.
using SetCapture_t = HWND(WINAPI*)(HWND);
using ReleaseCapture_t = BOOL(WINAPI*)();
using ShowCursor_t = int(WINAPI*)(BOOL);
static SetCapture_t oSetCapture = SetCapture;
static ReleaseCapture_t oReleaseCapture = ReleaseCapture;
static ShowCursor_t oShowCursor = ShowCursor;
static HWND g_fakeCapture = nullptr;
static int g_fakeCursorCount = 0;
static HWND WINAPI hSetCapture(HWND h) {
    if (!g.noInputCapture) return oSetCapture(h);
    HWND prev = g_fakeCapture;
    g_fakeCapture = h;
    if (prev != h) Log("SetCapture(%p): the game captures the mouse (test mode: not applied to the desktop)", h);
    return prev;
}
static BOOL WINAPI hReleaseCapture() {
    if (!g.noInputCapture) return oReleaseCapture();
    g_fakeCapture = nullptr;
    return TRUE;
}
static int WINAPI hShowCursor(BOOL show) {
    if (!g.noInputCapture) return oShowCursor(show);
    g_fakeCursorCount += show ? 1 : -1;
    return g_fakeCursorCount;
}

// Test hook ("focus" command): tell the game's viewport it was activated and got the keyboard focus,
// by sending the activation messages to its own window procedure. Nothing changes on the desktop:
// the window stays WS_EX_NOACTIVATE at the bottom of the z-order, the real focus stays where it is.
// Together with the GetFocus/GetForegroundWindow answers this makes the viewport capture "the mouse"
// (bCapturingMouseInput), so it reads the scripted DirectInput mouse data.
void FakeActivate() {
    HWND w = g.mainWnd;
    if (!w || !g.fakeFocus) { Log("focus: no main window or fake focus off"); return; }
    PostMessageW(w, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageW(w, WM_NCACTIVATE, TRUE, 0);
    PostMessageW(w, WM_ACTIVATE, MAKEWPARAM(WA_ACTIVE, 0), 0);
    PostMessageW(w, WM_SETFOCUS, 0, 0);
    Log("focus: posted WM_ACTIVATEAPP/WM_NCACTIVATE/WM_ACTIVATE/WM_SETFOCUS to %p (no real focus change; capture %p)", w,
        g_fakeCapture);
}

static BOOL WINAPI hClipCursor(const RECT* r) {
    if (g.noInputCapture) return TRUE;
    return oClipCursor(r);
}
static BOOL WINAPI hSetCursorPos(int x, int y) {
    if (g.noInputCapture) return TRUE;
    return oSetCursorPos(x, y);
}

static bool BlockDisplayChange() { return g.test || g.cfg.mode != WindowMode::Fullscreen; }
static LONG WINAPI hChangeDisplaySettingsW(DEVMODEW* dm, DWORD fl) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsW blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsW(dm, fl);
}
static LONG WINAPI hChangeDisplaySettingsA(DEVMODEA* dm, DWORD fl) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsA blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsA(dm, fl);
}
static LONG WINAPI hChangeDisplaySettingsExW(LPCWSTR dev, DEVMODEW* dm, HWND w, DWORD fl, LPVOID p) {
    if (BlockDisplayChange()) { Log("ChangeDisplaySettingsExW blocked"); return DISP_CHANGE_SUCCESSFUL; }
    return oChangeDisplaySettingsExW(dev, dm, w, fl, p);
}

static void PatchEverywhere(const char* dll, const char* fn, void* hook) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W me{sizeof me};
    HMODULE mainMod = GetModuleHandleW(nullptr);
    for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
        if (me.hModule == mainMod) continue;
        PatchIat(me.hModule, dll, fn, hook);
    }
    CloseHandle(snap);
}
static HMODULE g_extraHookMod = nullptr; // when set, Hook() patches this module instead of the main exe
template <typename T>
static void Hook(const char* dll, const char* fn, T hook, T& orig) {
    HMODULE target = g_extraHookMod ? g_extraHookMod : GetModuleHandleW(nullptr);
    void* prev = PatchIat(target, dll, fn, reinterpret_cast<void*>(hook));
    if (prev) orig = reinterpret_cast<T>(prev);
    else if (!orig) orig = reinterpret_cast<T>(GetProcAddress(GetModuleHandleA(dll), fn));
    // PatchEverywhere(dll, fn, reinterpret_cast<void*>(hook));
}

void InstallWin32Hooks() {
    g_cfgPrefix = g.installRoot + L"KellerGame\\Config\\";
    g_logPrefix = g.installRoot + L"KellerGame\\Logs\\";
    g_cfgDir = MyGamesSubDir(L"config");
    g_logDir = MyGamesSubDir(L"logs");
    g_userFile = g.installRoot + L"Binaries\\User";
    g_savesDir = MyGamesSubDir(L"saves");
    {   // MyGamesDir() = <Documents>\My Games\<title>\  ->  <Documents>\My Games\Ubisoft\R6Vegas2\ (where the game keeps profiles)
        std::wstring mg = MyGamesDir();
        std::wstring parent = mg.substr(0, mg.size() - 1);
        parent = parent.substr(0, parent.find_last_of(L'\\') + 1);
        g_ubiPrefix = parent + L"Ubisoft\\R6Vegas2\\";
    }
    LogW(L"saves: %s => %s", g_ubiPrefix.c_str(), g_savesDir.c_str());
    ImportUbisoftSaves();

    Hook("KERNEL32.dll", "CreateFileW", hCreateFileW, oCreateFileW);
    Hook("KERNEL32.dll", "CreateFileA", hCreateFileA, oCreateFileA);
    Hook("KERNEL32.dll", "GetFileAttributesW", hGetFileAttributesW, oGetFileAttributesW);
    Hook("KERNEL32.dll", "GetFileAttributesA", hGetFileAttributesA, oGetFileAttributesA);
    Hook("KERNEL32.dll", "GetFileAttributesExW", hGetFileAttributesExW, oGetFileAttributesExW);
    Hook("KERNEL32.dll", "GetFileAttributesExA", hGetFileAttributesExA, oGetFileAttributesExA);
    Hook("KERNEL32.dll", "DeleteFileW", hDeleteFileW, oDeleteFileW);
    Hook("KERNEL32.dll", "MoveFileW", hMoveFileW, oMoveFileW);
    Hook("KERNEL32.dll", "FindFirstFileW", hFindFirstFileW, oFindFirstFileW);
    Hook("KERNEL32.dll", "FindFirstFileA", hFindFirstFileA, oFindFirstFileA);
    Hook("KERNEL32.dll", "FindNextFileW", hFindNextFileW, oFindNextFileW);
    Hook("KERNEL32.dll", "FindNextFileA", hFindNextFileA, oFindNextFileA);
    Hook("KERNEL32.dll", "FindClose", hFindClose, oFindClose);
    Hook("KERNEL32.dll", "CreateDirectoryW", hCreateDirectoryW, oCreateDirectoryW);
    Hook("KERNEL32.dll", "CreateDirectoryA", hCreateDirectoryA, oCreateDirectoryA);
    Hook("KERNEL32.dll", "ReadFile", hReadFile, oReadFile);
    Hook("KERNEL32.dll", "SetFilePointer", hSetFilePointer, oSetFilePointer);
    Hook("KERNEL32.dll", "SetFilePointerEx", hSetFilePointerEx, oSetFilePointerEx);
    Hook("KERNEL32.dll", "GetFileSize", hGetFileSize, oGetFileSize);
    Hook("KERNEL32.dll", "GetFileSizeEx", hGetFileSizeEx, oGetFileSizeEx);
    Hook("KERNEL32.dll", "GetFileInformationByHandle", hGetFileInformationByHandle, oGetFileInformationByHandle);
    Hook("KERNEL32.dll", "CloseHandle", hCloseHandle, oCloseHandle);
    Hook("KERNEL32.dll", "CreateFileMappingW", hCreateFileMappingW, oCreateFileMappingW);
    Hook("KERNEL32.dll", "CreateFileMappingA", hCreateFileMappingA, oCreateFileMappingA);
    Hook("KERNEL32.dll", "MapViewOfFile", hMapViewOfFile, oMapViewOfFile);
    Hook("KERNEL32.dll", "MapViewOfFileEx", hMapViewOfFileEx, oMapViewOfFileEx);
    Hook("KERNEL32.dll", "UnmapViewOfFile", hUnmapViewOfFile, oUnmapViewOfFile);

    // The game loads Splash.bmp and other menu images through wxWidgets (wxmsw262u.dll), which has
    // its own IAT and opens files through the VC80 CRT (MSVCR80.dll: _wopen/_read/_wstat64). Only
    // hooking the main exe made it look for the virtual file on disk and fail with
    // "Can't load image from file '..\\KellerGame\\Splash\\Splash.bmp': file does not exist".
    // Explicitly hook those two named DLLs' file APIs (AGENTS.md 7.1: only named DLLs, never every module).
    for (const wchar_t* extraName : {L"wxmsw262u.dll", L"wxmsw262ud.dll", L"MSVCR80.dll", L"msvcr80.dll", L"msvcr80d.dll"}) {
        HMODULE wx = GetModuleHandleW(extraName);
        if (!wx) continue;
        g_extraHookMod = wx;
        Hook("KERNEL32.dll", "CreateFileW", hCreateFileW, oCreateFileW);
        Hook("KERNEL32.dll", "CreateFileA", hCreateFileA, oCreateFileA);
        Hook("KERNEL32.dll", "GetFileAttributesW", hGetFileAttributesW, oGetFileAttributesW);
        Hook("KERNEL32.dll", "GetFileAttributesA", hGetFileAttributesA, oGetFileAttributesA);
        Hook("KERNEL32.dll", "GetFileAttributesExW", hGetFileAttributesExW, oGetFileAttributesExW);
        Hook("KERNEL32.dll", "GetFileAttributesExA", hGetFileAttributesExA, oGetFileAttributesExA);
        Hook("KERNEL32.dll", "FindFirstFileW", hFindFirstFileW, oFindFirstFileW);
        Hook("KERNEL32.dll", "FindFirstFileA", hFindFirstFileA, oFindFirstFileA);
        Hook("KERNEL32.dll", "FindNextFileW", hFindNextFileW, oFindNextFileW);
        Hook("KERNEL32.dll", "FindNextFileA", hFindNextFileA, oFindNextFileA);
        Hook("KERNEL32.dll", "FindClose", hFindClose, oFindClose);
        Hook("KERNEL32.dll", "ReadFile", hReadFile, oReadFile);
        Hook("KERNEL32.dll", "SetFilePointer", hSetFilePointer, oSetFilePointer);
        Hook("KERNEL32.dll", "SetFilePointerEx", hSetFilePointerEx, oSetFilePointerEx);
        Hook("KERNEL32.dll", "GetFileSize", hGetFileSize, oGetFileSize);
        Hook("KERNEL32.dll", "GetFileSizeEx", hGetFileSizeEx, oGetFileSizeEx);
        Hook("KERNEL32.dll", "GetFileInformationByHandle", hGetFileInformationByHandle, oGetFileInformationByHandle);
        Hook("KERNEL32.dll", "CloseHandle", hCloseHandle, oCloseHandle);
        Hook("KERNEL32.dll", "CreateFileMappingW", hCreateFileMappingW, oCreateFileMappingW);
        Hook("KERNEL32.dll", "CreateFileMappingA", hCreateFileMappingA, oCreateFileMappingA);
        Hook("KERNEL32.dll", "MapViewOfFile", hMapViewOfFile, oMapViewOfFile);
        Hook("KERNEL32.dll", "MapViewOfFileEx", hMapViewOfFileEx, oMapViewOfFileEx);
        Hook("KERNEL32.dll", "UnmapViewOfFile", hUnmapViewOfFile, oUnmapViewOfFile);
        g_extraHookMod = nullptr;
        LogW(L"IAT: %ls hooked for virtual files", extraName);
    }

    Hook("USER32.dll", "CreateWindowExW", hCreateWindowExW, oCreateWindowExW);
    Hook("USER32.dll", "CreateWindowExA", hCreateWindowExA, oCreateWindowExA);
    Hook("USER32.dll", "ShowWindow", hShowWindow, oShowWindow);
    Hook("USER32.dll", "SetWindowPos", hSetWindowPos, oSetWindowPos);
    Hook("USER32.dll", "MoveWindow", hMoveWindow, oMoveWindow);
    Hook("USER32.dll", "SetWindowLongW", hSetWindowLongW, oSetWindowLongW);
    Hook("USER32.dll", "SetForegroundWindow", hSetForegroundWindow, oSetForegroundWindow);
    Hook("USER32.dll", "SetActiveWindow", hSetActiveWindow, oSetActiveWindow);
    Hook("USER32.dll", "SetFocus", hSetFocus, oSetFocus);
    Hook("USER32.dll", "BringWindowToTop", hBringWindowToTop, oBringWindowToTop);
    Hook("USER32.dll", "GetForegroundWindow", hGetForegroundWindow, oGetForegroundWindow);
    Hook("USER32.dll", "GetActiveWindow", hGetActiveWindow, oGetActiveWindow);
    Hook("USER32.dll", "GetFocus", hGetFocus, oGetFocus);
    Hook("USER32.dll", "ClipCursor", hClipCursor, oClipCursor);
    Hook("USER32.dll", "GetCursorPos", hGetCursorPos, oGetCursorPos);
    Hook("USER32.dll", "GetAsyncKeyState", hGetAsyncKeyState, oGetAsyncKeyState);
    Hook("USER32.dll", "GetKeyState", hGetKeyState, oGetKeyState);
    Hook("USER32.dll", "SetCursorPos", hSetCursorPos, oSetCursorPos);
    Hook("USER32.dll", "SetCapture", hSetCapture, oSetCapture);
    Hook("USER32.dll", "ReleaseCapture", hReleaseCapture, oReleaseCapture);
    Hook("USER32.dll", "ShowCursor", hShowCursor, oShowCursor);
    Hook("USER32.dll", "ChangeDisplaySettingsW", hChangeDisplaySettingsW, oChangeDisplaySettingsW);
    Hook("USER32.dll", "ChangeDisplaySettingsA", hChangeDisplaySettingsA, oChangeDisplaySettingsA);
    Hook("USER32.dll", "ChangeDisplaySettingsExW", hChangeDisplaySettingsExW, oChangeDisplaySettingsExW);
    if (g.fakeDeskW > 0) {
        Hook("USER32.dll", "GetSystemMetrics", hGetSystemMetrics, oGetSystemMetrics);
        Hook("GDI32.dll", "GetDeviceCaps", hGetDeviceCaps, oGetDeviceCaps);
        Log("fake desktop: %dx%d (QA)", g.fakeDeskW, g.fakeDeskH);
    }

    // The splash screen is a wxWidgets window (wxmsw262u.dll), created through its own IAT. In test
    // mode it must stay off the screen too, so hook the window placement APIs of that named DLL.
    for (const wchar_t* wn : {L"wxmsw262u.dll", L"wxmsw262ud.dll"}) {
        HMODULE wx = GetModuleHandleW(wn);
        if (!wx) continue;
        g_extraHookMod = wx;
        Hook("USER32.dll", "CreateWindowExW", hCreateWindowExW, oCreateWindowExW);
        Hook("USER32.dll", "CreateWindowExA", hCreateWindowExA, oCreateWindowExA);
        Hook("USER32.dll", "ShowWindow", hShowWindow, oShowWindow);
        Hook("USER32.dll", "SetWindowPos", hSetWindowPos, oSetWindowPos);
        Hook("USER32.dll", "MoveWindow", hMoveWindow, oMoveWindow);
        Hook("USER32.dll", "SetWindowLongW", hSetWindowLongW, oSetWindowLongW);
        g_extraHookMod = nullptr;
        LogW(L"IAT: %ls hooked for window placement", wn);
    }
}

} // namespace r6v2
