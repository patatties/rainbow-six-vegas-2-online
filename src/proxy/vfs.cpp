// Virtual filesystem reading vanilla game files straight from the repack .exe/.bins.
// Format copied from repack/src/rpk.h (kFormat 2: raw stored data, no chunk headers, files
// wholly inside one .bin part, so reads and memory mappings need no unpacking or decompression).
#include "vfs.h"
#include "log.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace r6v2 {

namespace {

constexpr uint32_t kVfsFormat = 2;
constexpr uint32_t kMaxBins = 16;

#pragma pack(push, 1)
struct Trailer {
    char magic[8];
    uint32_t format;
    uint32_t trailerSize;
    uint64_t overlaySize;
    uint64_t modOff, modSize;
    uint8_t modSha[32];
    uint64_t vanIdxOff, vanIdxSize;
    uint8_t vanIdxSha[32];
    uint8_t buildId[16];
    uint32_t binCount;
    uint64_t binSize[kMaxBins];
    uint8_t binSha[kMaxBins][32];
    uint64_t vanRawBytes;
    char repackVersion[24];
    char modVersion[48];
    wchar_t binBase[64];
    uint8_t sha[32];
};
struct BinHeader {
    char magic[8];
    uint32_t format;
    uint32_t index, count;
    uint32_t headerSize;
    uint8_t buildId[16];
    uint64_t dataSize;
    uint64_t streamOffset;
    uint8_t reserved[8];
};
#pragma pack(pop)

struct Entry {
    std::wstring path;   // original case, relative
    std::wstring lower;  // lowercase key
    uint64_t size = 0, off = 0;
};

struct Bin {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t start = 0, dataSize = 0;
    uint64_t curPos = ~0ull; // last file position of h (only used under g_mx)
};

struct VFile {
    const Entry* e = nullptr;
    uint64_t pos = 0;
    std::vector<uint8_t> cache; // read-ahead block (lazy, see VfsRead)
    uint64_t cacheOff = 0;
    DWORD cacheLen = 0;
};
struct VMap {
    const Entry* e = nullptr;
    uint64_t size = 0;
};
struct VView {
    void* ptr = nullptr;
    size_t size = 0;
};
struct VFind {
    std::vector<WIN32_FIND_DATAW> items;
    size_t idx = 0;
};

// Real kernel32 entry points (resolved once, used internally to avoid recursion into our hooks).
HANDLE(WINAPI* pCreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) = nullptr;
BOOL(WINAPI* pReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
BOOL(WINAPI* pWriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
BOOL(WINAPI* pSetFilePointerEx)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD) = nullptr;
BOOL(WINAPI* pCloseHandle)(HANDLE) = nullptr;
DWORD(WINAPI* pGetFileAttributesW)(LPCWSTR) = nullptr;
BOOL(WINAPI* pCreateDirectoryW)(LPCWSTR, LPSECURITY_ATTRIBUTES) = nullptr;
HANDLE(WINAPI* pCreateEventW)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR) = nullptr;
HANDLE(WINAPI* pFindFirstFileW)(LPCWSTR, LPWIN32_FIND_DATAW) = nullptr;
BOOL(WINAPI* pFindNextFileW)(HANDLE, LPWIN32_FIND_DATAW) = nullptr;
BOOL(WINAPI* pFindClose)(HANDLE) = nullptr;

bool g_active = false;
std::wstring g_selfPath; // repack exe: opened to get a genuine disk handle for virtual files
std::wstring g_root;      // full path without trailing slash, lowercase
size_t g_rootLen = 0;
std::vector<Entry> g_entries;
std::unordered_map<std::wstring, size_t> g_fileMap;
std::unordered_set<std::wstring> g_dirs;
std::unordered_map<std::wstring, std::vector<std::wstring>> g_children; // lower dir -> original child names
std::vector<Bin> g_bins;
std::recursive_mutex g_mx;
std::unordered_map<HANDLE, VFile> g_files;
std::unordered_map<HANDLE, VMap> g_maps;
std::unordered_map<void*, VView> g_views;
std::unordered_map<HANDLE, VFind> g_finds;
std::unordered_set<std::wstring> g_logged;
long g_opens = 0, g_misses = 0, g_findsN = 0;

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = towlower(c);
    return s;
}
bool StartsWithI(const std::wstring& s, const std::wstring& p) {
    return s.size() >= p.size() && _wcsnicmp(s.c_str(), p.c_str(), p.size()) == 0;
}
std::wstring FullPath(const wchar_t* p) {
    if (!p || !*p) return L"";
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(p, MAX_PATH * 2, buf, nullptr);
    if (!n || n >= MAX_PATH * 2) return p;
    std::wstring s(buf, n);
    if (s.rfind(L"\\\\?\\", 0) == 0) s = s.substr(4);
    return s;
}
std::wstring StripTrail(std::wstring s) {
    while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}
std::wstring ParentOf(const std::wstring& p) {
    size_t i = p.find_last_of(L'\\');
    return i == std::wstring::npos ? L"" : p.substr(0, i);
}

void LoadRealFns() {
    if (pCreateFileW) return;
    HMODULE k = GetModuleHandleW(L"kernel32.dll");
    pCreateFileW = reinterpret_cast<decltype(pCreateFileW)>(GetProcAddress(k, "CreateFileW"));
    pReadFile = reinterpret_cast<decltype(pReadFile)>(GetProcAddress(k, "ReadFile"));
    pWriteFile = reinterpret_cast<decltype(pWriteFile)>(GetProcAddress(k, "WriteFile"));
    pSetFilePointerEx = reinterpret_cast<decltype(pSetFilePointerEx)>(GetProcAddress(k, "SetFilePointerEx"));
    pCloseHandle = reinterpret_cast<decltype(pCloseHandle)>(GetProcAddress(k, "CloseHandle"));
    pGetFileAttributesW = reinterpret_cast<decltype(pGetFileAttributesW)>(GetProcAddress(k, "GetFileAttributesW"));
    pCreateDirectoryW = reinterpret_cast<decltype(pCreateDirectoryW)>(GetProcAddress(k, "CreateDirectoryW"));
    pCreateEventW = reinterpret_cast<decltype(pCreateEventW)>(GetProcAddress(k, "CreateEventW"));
    pFindFirstFileW = reinterpret_cast<decltype(pFindFirstFileW)>(GetProcAddress(k, "FindFirstFileW"));
    pFindNextFileW = reinterpret_cast<decltype(pFindNextFileW)>(GetProcAddress(k, "FindNextFileW"));
    pFindClose = reinterpret_cast<decltype(pFindClose)>(GetProcAddress(k, "FindClose"));
}

HANDLE MakeFakeHandle() {
    // A real disk handle (to our own exe) so CRT/wxWidgets validation (GetFileType etc.) sees a file,
    // while every read/seek/size/mapping call on it is served from the archive by our hooks.
    HANDLE h = pCreateFileW(g_selfPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) h = pCreateEventW(nullptr, FALSE, FALSE, nullptr);
    return h;
}
bool ReadAtBin(int bi, uint64_t off, void* buf, size_t n) {
    if (bi < 0 || (size_t)bi >= g_bins.size()) return false;
    Bin& b = g_bins[bi];
    if (off + n > b.dataSize) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    LARGE_INTEGER li{};
    li.QuadPart = (LONGLONG)(sizeof(BinHeader) + off);
    if (b.curPos != (uint64_t)li.QuadPart) {
        if (!pSetFilePointerEx(b.h, li, nullptr, FILE_BEGIN)) { b.curPos = ~0ull; return false; }
        b.curPos = (uint64_t)li.QuadPart;
    }
    size_t done = 0;
    auto p = static_cast<uint8_t*>(buf);
    while (done < n) {
        DWORD got = 0;
        if (!pReadFile(b.h, p + done, (DWORD)(n - done), &got, nullptr) || !got) { b.curPos = ~0ull; return false; }
        done += got;
        b.curPos += got;
    }
    return true;
}
bool RealReadAt(HANDLE h, uint64_t off, void* buf, size_t n) {
    LARGE_INTEGER li{};
    li.QuadPart = (LONGLONG)off;
    if (!pSetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    auto* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < n) {
        DWORD got = 0;
        if (!pReadFile(h, p + done, (DWORD)(n - done), &got, nullptr) || !got) return false;
        done += got;
    }
    return true;
}
bool RealWriteAll(HANDLE h, const void* buf, size_t n) {
    auto* p = static_cast<const uint8_t*>(buf);
    size_t done = 0;
    while (done < n) {
        DWORD w = 0;
        if (!pWriteFile(h, p + done, (DWORD)(n - done), &w, nullptr) || !w) return false;
        done += w;
    }
    return true;
}
int FindBin(const Entry* e) {
    for (size_t i = 0; i < g_bins.size(); ++i)
        if (e->off >= g_bins[i].start && e->off + e->size <= g_bins[i].start + g_bins[i].dataSize) return (int)i;
    return -1;
}
bool ReadEntryAt(const Entry* e, uint64_t off, void* buf, size_t n) {
    if (off + n > e->size) return false;
    int bi = FindBin(e);
    if (bi < 0) return false;
    return ReadAtBin(bi, e->off - g_bins[bi].start + off, buf, n);
}
const Entry* FindEntry(const std::wstring& lowerRel) {
    auto it = g_fileMap.find(lowerRel);
    return it == g_fileMap.end() ? nullptr : &g_entries[it->second];
}
// Returns the relative path (original case loosely = lower) if full path is inside root; sets dirExists.
bool UnderRoot(const wchar_t* path, std::wstring& relLower, bool* dirExists, bool* fileExists) {
    std::wstring full = FullPath(path);
    if (full.size() <= g_rootLen) {
        // root itself?
        if (dirExists && _wcsicmp(StripTrail(full).c_str(), g_root.c_str()) == 0) *dirExists = true;
        if (fileExists) *fileExists = false;
        return full.size() == g_rootLen && StartsWithI(Lower(full), g_root);
    }
    std::wstring low = Lower(full);
    if (!StartsWithI(low, g_root) || low[g_rootLen] != L'\\') return false;
    relLower = low.substr(g_rootLen + 1);
    bool isFile = FindEntry(relLower) != nullptr;
    bool isDir = g_dirs.count(relLower) != 0;
    if (fileExists) *fileExists = isFile;
    if (dirExists) *dirExists = isDir;
    return true;
}
bool PhysExists(const std::wstring& full) {
    DWORD a = pGetFileAttributesW(full.c_str());
    return a != INVALID_FILE_ATTRIBUTES;
}
bool PhysFileExists(const wchar_t* path) {
    DWORD a = pGetFileAttributesW(FullPath(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool EnsureDirChain(const std::wstring& dir) {
    if (dir.empty()) return true;
    DWORD a = pGetFileAttributesW(dir.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    std::wstring parent = ParentOf(dir);
    if (!parent.empty()) EnsureDirChain(parent);
    pCreateDirectoryW(dir.c_str(), nullptr);
    return true;
}
bool Materialize(const Entry* e, const std::wstring& full) {
    EnsureDirChain(ParentOf(full));
    HANDLE o = pCreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (o == INVALID_HANDLE_VALUE) return false;
    std::vector<uint8_t> buf(4u << 20);
    uint64_t off = 0;
    bool ok = true;
    while (off < e->size) {
        DWORD k = (DWORD)std::min<uint64_t>(e->size - off, buf.size());
        if (!ReadEntryAt(e, off, buf.data(), k) || !RealWriteAll(o, buf.data(), k)) { ok = false; break; }
        off += k;
    }
    pCloseHandle(o);
    return ok;
}
bool g_verboseLog = false;
void NoteOpen(const std::wstring& rel, uint64_t size) {
    if (g_verboseLog) { LogW(L"vfs open %s (%llu bytes)", rel.c_str(), size); return; }
    if (g_logged.size() < 400 && g_logged.insert(rel).second) LogW(L"vfs open %s (%llu bytes)", rel.c_str(), size);
}
bool WildMatch(const wchar_t* pat, const wchar_t* name, bool* matched) {
    // returns true and sets *matched; supports * and ?, case-insensitive
    if (!*pat) { *matched = (*name == 0); return true; }
    if (*pat == L'*') {
        for (const wchar_t* n = name;; ++n) {
            bool sub = false;
            WildMatch(pat + 1, n, &sub);
            if (sub) { *matched = true; return true; }
            if (!*n) break;
        }
        *matched = false;
        return true;
    }
    if (!*name) { *matched = false; return true; }
    if (*pat == L'?' || towlower(*pat) == towlower(*name)) return WildMatch(pat + 1, name + 1, matched);
    *matched = false;
    return true;
}
bool IsDirVirtual(const std::wstring& lowerRel) { return lowerRel.empty() || g_dirs.count(lowerRel) != 0; }

} // namespace

bool VfsActive() { return g_active; }

bool VfsInit(const std::wstring& installRoot, const std::wstring& repackExe) {
    if (repackExe.empty()) return false;
    LoadRealFns();
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    g_verboseLog = GetEnv(L"R6V2MOD_VFSLOG") == L"1";
    g_selfPath = FullPath(repackExe.c_str());
    g_root = Lower(StripTrail(FullPath(installRoot.c_str())));
    g_rootLen = g_root.size();
    // Read trailer + index from the repack exe.
    HANDLE f = pCreateFileW(repackExe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { LogW(L"vfs: cannot open repack exe %s", repackExe.c_str()); return false; }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    Trailer t{};
    bool ok = sz.QuadPart >= (LONGLONG)sizeof(Trailer) &&
              RealReadAt(f, (uint64_t)sz.QuadPart - sizeof(Trailer), &t, sizeof t) && memcmp(t.magic, "R6V2RPK", 8) == 0 &&
              t.format == kVfsFormat && t.trailerSize == sizeof(Trailer) && t.binCount <= kMaxBins;
    if (!ok) { pCloseHandle(f); LogW(L"vfs: no compatible repack trailer in exe"); return false; }
    uint64_t stubSize = (uint64_t)sz.QuadPart - t.overlaySize;
    std::vector<uint8_t> idx((size_t)t.vanIdxSize);
    ok = RealReadAt(f, stubSize + t.vanIdxOff, idx.data(), idx.size());
    pCloseHandle(f);
    if (!ok || idx.size() < 16 || memcmp(idx.data(), "R6V2IDX", 8) != 0) { LogW(L"vfs: bad index"); return false; }
    uint32_t fmt = 0, cnt = 0;
    memcpy(&fmt, idx.data() + 8, 4);
    memcpy(&cnt, idx.data() + 12, 4);
    if (fmt != kVfsFormat) { LogW(L"vfs: index format mismatch"); return false; }
    size_t o = 16;
    g_entries.clear();
    g_entries.reserve(cnt);
    for (uint32_t i = 0; i < cnt; ++i) {
        if (o + 2 > idx.size()) { LogW(L"vfs: index truncated"); return false; }
        uint16_t len = 0;
        memcpy(&len, idx.data() + o, 2);
        o += 2;
        if (o + (size_t)len * 2 + 8 + 32 + 16 > idx.size()) { LogW(L"vfs: index truncated 2"); return false; }
        Entry e;
        e.path.assign(reinterpret_cast<const wchar_t*>(idx.data() + o), len);
        o += (size_t)len * 2;
        memcpy(&e.size, idx.data() + o, 8); o += 8;
        o += 32;
        memcpy(&e.off, idx.data() + o, 8); o += 8;
        uint64_t stored = 0;
        memcpy(&stored, idx.data() + o, 8); o += 8;
        if (stored != e.size || e.off + e.size > t.vanRawBytes) { LogW(L"vfs: bad entry"); return false; }
        e.lower = Lower(e.path);
        g_entries.push_back(std::move(e));
    }
    if (g_entries.empty()) { LogW(L"vfs: empty index"); return false; }
    // Open the .bin parts.
    std::wstring exeDir = ParentOf(repackExe);
    g_bins.clear();
    for (uint32_t i = 0; i < t.binCount; ++i) {
        wchar_t suf[16] = L"";
        if (i) swprintf_s(suf, L".%03u", i);
        std::wstring p = exeDir + L"\\" + t.binBase + L".bin" + suf;
        HANDLE h = pCreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { LogW(L"vfs: missing %s", p.c_str()); return false; }
        LARGE_INTEGER fsz{};
        GetFileSizeEx(h, &fsz);
        BinHeader bh{};
        LARGE_INTEGER z{};
        bool bok = RealReadAt(h, 0, &bh, sizeof bh) &&
                   memcmp(bh.magic, "R6V2BIN", 8) == 0 && bh.format == kVfsFormat && bh.index == i &&
                   bh.count == t.binCount && (uint64_t)fsz.QuadPart == t.binSize[i] &&
                   bh.dataSize == (uint64_t)fsz.QuadPart - sizeof(BinHeader);
        if (!bok) { pCloseHandle(h); LogW(L"vfs: %s does not match the exe", p.c_str()); return false; }
        g_bins.push_back({h, bh.streamOffset, bh.dataSize});
    }
    // Lookup structures.
    g_fileMap.clear();
    g_dirs.clear();
    g_children.clear();
    std::unordered_set<std::wstring> childSeen;
    g_dirs.insert(L"");
    for (size_t i = 0; i < g_entries.size(); ++i) {
        Entry& e = g_entries[i];
        g_fileMap[e.lower] = i;
        std::wstring cur;
        size_t pos = 0;
        while (true) {
            size_t bs = e.path.find(L'\\', pos);
            if (bs == std::wstring::npos) break;
            std::wstring comp = e.path.substr(pos, bs - pos);
            std::wstring parent = Lower(cur);
            if (childSeen.insert(parent + L"|" + Lower(comp)).second) g_children[parent].push_back(comp);
            if (!cur.empty()) cur += L'\\';
            cur += comp;
            g_dirs.insert(Lower(cur));
            pos = bs + 1;
        }
        std::wstring parent = Lower(cur);
        std::wstring name = e.path.substr(pos);
        if (childSeen.insert(parent + L"|" + e.lower.substr(e.lower.find_last_of(L'\\') == std::wstring::npos ? 0 : e.lower.find_last_of(L'\\') + 1)).second)
            g_children[parent].push_back(name);
    }
    g_active = true;
    LogW(L"vfs active: root %s, %zu files, %u bins, repack %S", g_root.c_str(), g_entries.size(), t.binCount,
         t.repackVersion);
    return true;
}

bool VfsTryOpen(const wchar_t* path, DWORD access, DWORD disposition, DWORD flags, HANDLE* out) {
    if (!g_active) return false;
    std::wstring rel;
    bool isDir = false, isFile = false;
    if (!UnderRoot(path, rel, &isDir, &isFile)) return false;
    if (PhysFileExists(path)) return false; // extracted loader file: real disk wins
    const Entry* e = isFile ? FindEntry(rel) : nullptr;
    if (!e) {
        bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA | GENERIC_ALL)) || disposition == CREATE_ALWAYS ||
                     disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING || disposition == OPEN_ALWAYS;
        if (!write && g_misses++ < 200 && g_logged.insert(L"M:" + rel).second) LogW(L"vfs MISS %s (dir=%d)", rel.c_str(), isDir);
        return false;
    }
    bool write = (access & (GENERIC_WRITE | FILE_WRITE_DATA | GENERIC_ALL)) || disposition == CREATE_ALWAYS ||
                 disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING || disposition == OPEN_ALWAYS;
    if (write) return false; // VfsPrepareWrite materialized it; let the real open handle the write
    if (disposition != OPEN_EXISTING && disposition != OPEN_ALWAYS) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    HANDLE h = MakeFakeHandle();
    if (h == INVALID_HANDLE_VALUE) return false;
    g_files[h] = VFile{e, 0};
    NoteOpen(rel, e->size);
    if (++g_opens % 500 == 0) LogW(L"vfs: %ld virtual opens", g_opens);
    *out = h;
    return true;
}

bool VfsPrepareWrite(const wchar_t* path) {
    if (!g_active) return false;
    std::wstring rel;
    bool isDir = false, isFile = false;
    if (!UnderRoot(path, rel, &isDir, &isFile)) return false;
    std::wstring full = FullPath(path);
    if (PhysExists(full)) return true;
    const Entry* e = isFile ? FindEntry(rel) : nullptr;
    if (e) {
        if (!Materialize(e, full)) { LogW(L"vfs: materialize failed %s", rel.c_str()); return false; }
        LogW(L"vfs: materialized %s for write (%llu bytes)", rel.c_str(), e->size);
        return true;
    }
    EnsureDirChain(ParentOf(full));
    if (g_logged.size() < 400 && g_logged.insert(L"W:" + rel).second) LogW(L"vfs write to new file %s", rel.c_str());
    return true;
}

bool VfsEnsureParents(const wchar_t* path) {
    if (!g_active) return false;
    std::wstring rel;
    bool d = false, f = false;
    if (!UnderRoot(path, rel, &d, &f)) return false;
    EnsureDirChain(ParentOf(FullPath(path)));
    return true;
}

bool VfsGetAttributes(const wchar_t* path, DWORD* attrs, uint64_t* size) {
    if (!g_active) return false;
    std::wstring rel;
    bool isDir = false, isFile = false;
    if (!UnderRoot(path, rel, &isDir, &isFile)) return false;
    if (PhysExists(FullPath(path))) return false;
    if (isFile) {
        const Entry* e = FindEntry(rel);
        if (!e) return false;
        if (attrs) *attrs = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE;
        if (size) *size = e->size;
        return true;
    }
    if (isDir) {
        if (attrs) *attrs = FILE_ATTRIBUTE_DIRECTORY;
        if (size) *size = 0;
        return true;
    }
    return false;
}

bool VfsIsHandle(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_files.count(h) != 0;
}
// Read-ahead cache for small sequential reads. The game streams its .usdx packages in 1 KB
// ReadFile calls (tens of thousands in a row); serving every one of them with its own
// SetFilePointer+ReadFile on the .bin is very slow on OneDrive/HDD storage and can stall the
// main thread for seconds (Windows: "not responding"). Small reads are now served from a
// per-file block read ahead from the .bin.
static const DWORD kCacheBlock = 64 * 1024;
static const size_t kCacheBudget = 32 * 1024 * 1024;
static size_t g_cacheBytes = 0;
static LONGLONG Qpf() {
    static LONGLONG f = 0;
    if (!f) { LARGE_INTEGER li; QueryPerformanceFrequency(&li); f = li.QuadPart ? li.QuadPart : 1; }
    return f;
}

bool VfsRead(HANDLE h, void* buf, DWORD n, DWORD* got) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    VFile& f = it->second;
    if (g_verboseLog && (n >= (1u << 22) || (f.e->path.size() > 4 && (_wcsicmp(f.e->path.c_str() + f.e->path.size() - 4, L".bik") == 0 || _wcsicmp(f.e->path.c_str() + f.e->path.size() - 5, L".usdx") == 0))))
        LogW(L"vfs read %s pos=%llu n=%lu tid=%lu", f.e->path.c_str(), f.pos, n, GetCurrentThreadId());
    uint64_t avail = f.pos < f.e->size ? f.e->size - f.pos : 0;
    DWORD k = (DWORD)std::min<uint64_t>(n, avail);
    if (k == 0) {
        if (got) *got = 0;
        return true;
    }
    bool ok;
    if (f.cacheLen && f.pos >= f.cacheOff && f.pos + k <= f.cacheOff + f.cacheLen) {
        memcpy(buf, f.cache.data() + (f.pos - f.cacheOff), k);
        ok = true;
    } else if (k < kCacheBlock / 2) {
        if (f.cache.empty() && g_cacheBytes + kCacheBlock <= kCacheBudget) {
            f.cache.resize(kCacheBlock);
            g_cacheBytes += kCacheBlock;
        }
        if (!f.cache.empty()) {
            DWORD block = (DWORD)std::min<uint64_t>(kCacheBlock, f.e->size - f.pos);
            LARGE_INTEGER t0, t1;
            QueryPerformanceCounter(&t0);
            ok = ReadEntryAt(f.e, f.pos, f.cache.data(), block);
            QueryPerformanceCounter(&t1);
            if (ok) {
                f.cacheOff = f.pos;
                f.cacheLen = block;
                memcpy(buf, f.cache.data(), k);
            } else {
                f.cacheOff = 0;
                f.cacheLen = 0;
            }
            double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(Qpf());
            if (ms > 200.0) LogW(L"vfs slow read %s pos=%llu n=%lu took %.0f ms", f.e->path.c_str(), f.pos, block, ms);
        } else {
            ok = ReadEntryAt(f.e, f.pos, buf, k);
        }
    } else {
        ok = ReadEntryAt(f.e, f.pos, buf, k);
    }
    if (ok) f.pos += k;
    if (got) *got = ok ? k : 0;
    if (!ok) SetLastError(ERROR_READ_FAULT);
    return ok;
}
bool VfsSeek(HANDLE h, int64_t dist, DWORD method, int64_t* newPos) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    VFile& f = it->second;
    int64_t base = method == FILE_BEGIN ? 0 : method == FILE_CURRENT ? (int64_t)f.pos : (int64_t)f.e->size;
    int64_t np = base + dist;
    if (np < 0) { SetLastError(ERROR_NEGATIVE_SEEK); return false; }
    f.pos = (uint64_t)np;
    if (newPos) *newPos = np;
    return true;
}
bool VfsSize(HANDLE h, uint64_t* size) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    *size = it->second.e->size;
    return true;
}
bool VfsInfo(HANDLE h, BY_HANDLE_FILE_INFORMATION* info) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    memset(info, 0, sizeof *info);
    info->dwFileAttributes = FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE;
    info->nFileSizeHigh = (DWORD)(it->second.e->size >> 32);
    info->nFileSizeLow = (DWORD)it->second.e->size;
    info->nNumberOfLinks = 1;
    info->nFileIndexHigh = 0x5256;
    info->nFileIndexLow = (DWORD)(uintptr_t)it->second.e;
    return true;
}
bool VfsClose(HANDLE h) {
    if (!g_active) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    if (g_files.erase(h)) { pCloseHandle(h); return true; }
    if (g_finds.erase(h)) { pCloseHandle(h); return true; }
    if (g_maps.erase(h)) { pCloseHandle(h); return true; }
    return false;
}
bool VfsCreateMapping(HANDLE hFile, HANDLE* outMap) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_files.find(hFile);
    if (it == g_files.end()) return false;
    HANDLE m = MakeFakeHandle();
    if (m == INVALID_HANDLE_VALUE) return false;
    g_maps[m] = VMap{it->second.e, it->second.e->size};
    *outMap = m;
    return true;
}
bool VfsMapView(HANDLE hMap, uint64_t off, uint64_t bytes, void** outPtr) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_maps.find(hMap);
    if (it == g_maps.end()) return false;
    VMap& m = it->second;
    if (off > m.size) return false;
    uint64_t avail = m.size - off;
    uint64_t n = (bytes == 0 || bytes > avail) ? avail : bytes;
    if (g_verboseLog) LogW(L"vfs mapview %s off=%llu size=%llu", m.e->path.c_str(), off, n);
    void* p = VirtualAlloc(nullptr, (size_t)n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) { LogW(L"vfs: VirtualAlloc %llu failed", n); return false; }
    if (n && !ReadEntryAt(m.e, off, p, (size_t)n)) { VirtualFree(p, 0, MEM_RELEASE); return false; }
    g_views[p] = VView{p, (size_t)n};
    *outPtr = p;
    return true;
}
bool VfsUnmapView(void* ptr) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_views.find(ptr);
    if (it == g_views.end()) return false;
    VirtualFree(it->second.ptr, 0, MEM_RELEASE);
    g_views.erase(it);
    return true;
}

bool VfsFindFirst(const wchar_t* pattern, WIN32_FIND_DATAW* out, HANDLE* outHandle) {
    if (!g_active) return false;
    std::wstring full = FullPath(pattern);
    std::wstring low = Lower(full);
    if (!StartsWithI(low, g_root) || low.size() <= g_rootLen + 1) return false;
    if (low[g_rootLen] != L'\\') return false;
    size_t sl = full.find_last_of(L'\\');
    std::wstring dirFull = full.substr(0, sl);
    std::wstring pat = full.substr(sl + 1);
    std::wstring relDirLow;
    bool d = false, f = false;
    if (!UnderRoot(dirFull.c_str(), relDirLow, &d, &f)) return false;
    if (!IsDirVirtual(relDirLow)) return false;
    if (PhysExists(dirFull) && d == false) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    std::vector<WIN32_FIND_DATAW> items;
    WIN32_FIND_DATAW fd{};
    if (!IsDirVirtual(relDirLow)) return false;
    auto addEntry = [&](const std::wstring& name, bool isDir, uint64_t size) {
        WIN32_FIND_DATAW f2{};
        f2.dwFileAttributes = isDir ? FILE_ATTRIBUTE_DIRECTORY : (FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE);
        f2.nFileSizeHigh = (DWORD)(size >> 32);
        f2.nFileSizeLow = (DWORD)size;
        wcsncpy_s(f2.cFileName, name.c_str(), _TRUNCATE);
        items.push_back(f2);
    };
    std::unordered_set<std::wstring> seen;
    // virtual dirs children (directories)
    std::wstring prefix = relDirLow.empty() ? L"" : relDirLow + L"\\";
    for (const auto& d2 : g_dirs) {
        if (d2.size() <= prefix.size() || !StartsWithI(d2, prefix)) continue;
        std::wstring rest = d2.substr(prefix.size());
        if (rest.find(L'\\') != std::wstring::npos) continue;
        bool matched = false;
        WildMatch(pat.c_str(), rest.c_str(), &matched);
        if (matched && seen.insert(rest).second) addEntry(rest, true, 0);
    }
    for (const auto& kv : g_fileMap) {
        const Entry& e = g_entries[kv.second];
        if (e.lower.size() <= prefix.size() || !StartsWithI(e.lower, prefix)) continue;
        std::wstring restLow = e.lower.substr(prefix.size());
        if (restLow.find(L'\\') != std::wstring::npos) continue;
        bool matched = false;
        WildMatch(pat.c_str(), restLow.c_str(), &matched);
        if (matched) {
            std::wstring name = e.path.substr(e.path.find_last_of(L'\\') + 1);
            if (seen.insert(Lower(name)).second) addEntry(name, false, e.size);
        }
    }
    if (items.empty()) { SetLastError(ERROR_FILE_NOT_FOUND); return false; }
    HANDLE h = MakeFakeHandle();
    if (h == INVALID_HANDLE_VALUE) return false;
    VFind vf;
    vf.items = std::move(items);
    vf.idx = 0;
    *out = vf.items[0];
    g_finds[h] = std::move(vf);
    *outHandle = h;
    return true;
}
bool VfsFindNext(HANDLE h, WIN32_FIND_DATAW* out) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_finds.find(h);
    if (it == g_finds.end()) return false;
    if (++it->second.idx >= it->second.items.size()) { SetLastError(ERROR_NO_MORE_FILES); return false; }
    *out = it->second.items[it->second.idx];
    return true;
}
bool VfsIsMapHandle(HANDLE h) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_maps.count(h) != 0;
}
bool VfsIsFindHandle(HANDLE h) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    return g_finds.count(h) != 0;
}
bool VfsFindClose(HANDLE h) {
    std::lock_guard<std::recursive_mutex> lk(g_mx);
    auto it = g_finds.find(h);
    if (it == g_finds.end()) return false;
    pCloseHandle(h);
    g_finds.erase(it);
    return true;
}

} // namespace r6v2
