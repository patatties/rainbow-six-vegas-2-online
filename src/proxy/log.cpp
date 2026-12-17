// Small thread-safe file logger: Documents\My Games\<title>\logs\r6v2mod.log
#include "log.h"
#include "../common/common.h"
#include <cstdarg>
#include <cstdio>

namespace r6v2 {

static CRITICAL_SECTION g_cs;
static HANDLE g_file = INVALID_HANDLE_VALUE;
static LARGE_INTEGER g_freq, g_t0;

void LogOpen() {
    InitializeCriticalSection(&g_cs);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
    std::wstring dir = MyGamesSubDir(L"logs");
    // another host exe (test: the dedicated server, see core.cpp) gets its own log, never the game's
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring base = exe;
    base = base.substr(base.find_last_of(L"\\/") + 1);
    base = base.substr(0, base.find_last_of(L'.'));
    std::wstring tag = _wcsicmp(base.c_str(), L"R6Vegas2_Game") == 0 ? L"" : L"-" + base;
    std::wstring path = dir + L"r6v2mod" + tag + L".log";
    std::wstring prev = dir + L"r6v2mod" + tag + L".prev.log";
    MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    g_file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
}

static void WriteLine(const char* msg) {
    if (g_file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double t = double(now.QuadPart - g_t0.QuadPart) / double(g_freq.QuadPart);
    char line[2300];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "[%9.3f] %s\r\n", t, msg);
    if (n < 0) n = (int)strlen(line);
    EnterCriticalSection(&g_cs);
    DWORD w;
    WriteFile(g_file, line, (DWORD)n, &w, nullptr);
    LeaveCriticalSection(&g_cs);
}

void Log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    WriteLine(buf);
}

void LogW(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, 2048, _TRUNCATE, fmt, ap);
    va_end(ap);
    WriteLine(Narrow(buf).c_str());
}

} // namespace r6v2
