// One GET over WinHTTP for the updater, with a limit on what a silent or slow server can cost a start. Header-only, own code.
//
// The request runs on its own thread and the caller stops waiting for it: the time-outs of WinHTTP count per step and per address,
// and a server that sends a byte now and then never meets them. The limits, for one program:
//   kAll       waiting in all: every question, plus the part of a download in which (almost) nothing came. After that nothing is asked any more
//   kWait      no answer yet, or less than kLeast bytes in that time: give up
//   kQuestion  the list, the API, checksums.txt: with the whole answer
// A download that keeps coming in may take its own budget. The same file is in the mod and the repack of a game.
// Latest() and File() are what the updaters call: the signed update list first, GitHub second (updatelist.h).
#pragma once
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include "updatelist.h"
#pragma comment(lib, "winhttp.lib")

namespace webget {
static const DWORD kAll = 9000, kWait = 4000, kQuestion = 5000, kDownload = 300000;
static const size_t kLeast = 64 << 10;

struct Progress {        // of the thread that asks, read by the one that waits
    std::atomic<size_t> have{0};     // bytes so far
    std::atomic<DWORD> first{0};     // GetTickCount of the answer, 0 = none yet
    std::atomic<bool> stop{false};   // nobody waits any more
    std::atomic<bool> ok{false};
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    void Answered() { const DWORD now = GetTickCount(); first = now ? now : 1; }
    ~Progress() { if (done) CloseHandle(done); }
};
inline DWORD& Waited() { static DWORD ms = 0; return ms; }   // of kAll; the updaters ask from one thread

// Runs work on its own thread and waits for it within the limits. True: it is ready and p->ok says how it went. False: given up,
// the thread ends by itself, so work may only touch what it shares ownership of.
inline bool Limited(const std::shared_ptr<Progress>& p, const std::function<bool()>& work, DWORD budgetMs, DWORD& ms) {
    ms = 0;
    if (Waited() + 300 > kAll) return false;
    const bool question = budgetMs <= kQuestion;
    const DWORD left = kAll - Waited(), t0 = GetTickCount();
    if (question && budgetMs > left) budgetMs = left;
    std::thread([p, work] { p->ok = work(); SetEvent(p->done); }).detach();
    DWORD mark = t0, wait = left < kWait ? left : kWait;
    size_t at = 0;
    bool done;
    while (!(done = WaitForSingleObject(p->done, 20) == WAIT_OBJECT_0)) {
        const DWORD now = GetTickCount();
        if (now - t0 >= budgetMs) break;
        if (now - mark < wait) continue;
        const size_t have = p->have;
        if (have < at + kLeast) break;
        mark = now; at = have; wait = kWait;
    }
    const DWORD end = GetTickCount(), first = p->first;
    if (question) Waited() += end - t0;
    else if (done && p->ok) Waited() += first ? first - t0 : 0;           // until the first byte
    else Waited() += (first && mark != t0 ? first - t0 : 0) + end - mark;  // and the last stretch without progress
    if (!done) p->stop = true;
    ms = end - t0;
    return done;
}

struct Answer {
    bool ok = false;     // the server answered and the answer is whole; look at status too
    DWORD status = 0;    // HTTP status, 0 = no answer
    DWORD error = 0;     // Windows error when not ok
    std::string body;    // only with status 200
};
inline bool Ask(const std::wstring& url, size_t maxBytes, const std::wstring& agent, Progress& p, Answer& a) {
    wchar_t host[256], path[2048], extra[2048];
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2048;
    a.error = ERROR_INVALID_PARAMETER;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS, local = std::wstring(host) == L"127.0.0.1";
    if (!https && !local) return false;    // http only for the tests
    HINTERNET ses = WinHttpOpen(agent.c_str(), local ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses && !local) ses = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses) WinHttpSetTimeouts(ses, kWait, kWait, kWait, kWait);
    HINTERNET con = ses ? WinHttpConnect(ses, host, uc.nPort, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", (std::wstring(path) + extra).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = req && WinHttpSendRequest(req, L"Accept: application/vnd.github+json, application/octet-stream, */*\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        p.Answered();
        DWORD sz = sizeof(DWORD), size = 0;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &a.status, &sz, WINHTTP_NO_HEADER_INDEX);
        sz = sizeof size;
        const bool sized = WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &size, &sz, WINHTTP_NO_HEADER_INDEX) != 0;
        char buf[32768];
        while (ok && a.status == 200 && !p.stop) {
            // only what is there: a read of a full buffer waits for all of it
            DWORD there = 0, got = 0;
            ok = WinHttpQueryDataAvailable(req, &there) && (!there || WinHttpReadData(req, buf, there < sizeof buf ? there : (DWORD)sizeof buf, &got));
            if (!ok || !got) break;
            if (a.body.size() + got > maxBytes) { SetLastError(ERROR_FILE_TOO_LARGE); ok = false; break; }
            a.body.append(buf, got);
            p.have = a.body.size();
        }
        if (ok && a.status == 200 && sized && a.body.size() != size) { SetLastError(ERROR_HANDLE_EOF); ok = false; }   // cut off
    }
    a.error = ok ? 0 : GetLastError();
    a.ok = ok;
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    return ok;
}
// budgetMs: kQuestion or kDownload. agent: the User-Agent.
inline Answer Get(const std::wstring& url, size_t maxBytes, DWORD budgetMs, const std::wstring& agent) {
    auto p = std::make_shared<Progress>();
    auto a = std::make_shared<Answer>();
    DWORD ms;
    if (Limited(p, [=] { return Ask(url, maxBytes, agent, *p, *a); }, budgetMs, ms)) return std::move(*a);
    Answer none;
    none.error = ERROR_WINHTTP_TIMEOUT;
    return none;
}

inline updatelist::GetFn Getter(DWORD budgetMs, const wchar_t* agent, Answer& last) {
    return [budgetMs, agent, &last](const std::wstring& url, size_t maxBytes, std::string& body) {
        const size_t b = url.find(L"://"), e = b == std::wstring::npos ? b : url.find_first_of(L":/", b + 3);
        last = Answer();
        last.error = ERROR_WINHTTP_CANNOT_CONNECT;
        if (b != std::wstring::npos && updatelist::Blocked(url.substr(b + 3, e == std::wstring::npos ? e : e - b - 3))) return false;
        last = Get(url, maxBytes, budgetMs, agent);
        body = std::move(last.body);
        return last.ok && last.status == 200;
    };
}
// The latest release in the form of GitHub's API, in a.body. False: a.status and a.error say what GitHub answered.
// dir: the cache folder of the game. testFeed: api is a test address, so without a test list there is no list.
inline bool Latest(std::wstring dir, const std::wstring& api, bool testFeed, const wchar_t* agent, updatelist::LogFn log, Answer& a) {
    while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
    auto get = Getter(kQuestion, agent, a);
    auto github = [&](std::string& body) { return get(api, 1 << 20, body); };
    std::string body;
    const bool ok = testFeed && updatelist::TestAddress().empty() ? github(body) : updatelist::Feed(dir, false, "", get, log, github, body);
    a.body = body;
    return ok;
}
// A file of that release by its address at GitHub, in a.body. question: it is tiny (checksums.txt).
inline bool File(const std::wstring& url, size_t maxBytes, bool question, const wchar_t* agent, updatelist::LogFn log, Answer& a) {
    std::string body;
    const bool ok = updatelist::Get(url, maxBytes, Getter(question ? kQuestion : kDownload, agent, a), log, body);
    a.body = std::move(body);
    return ok;
}
} // namespace webget
