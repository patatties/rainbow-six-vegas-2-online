// CoD2 Online: minimal JSON reader + dotted version helpers. Shared by the launcher (update.h) and the
// prelauncher (launcher\prelauncher). Header-only, std only.
#pragma once
#include <string>
#include <vector>
#include <algorithm>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ JSON (just enough for the release feed + manifest)
struct Json {
    int t = 0;  // 0 null, 1 bool, 2 number, 3 string, 4 array, 5 object
    std::string s; double n = 0; std::vector<Json> a; std::vector<std::pair<std::string, Json>> o;
    const Json* Get(const char* k) const { if (t != 5) return nullptr; for (auto& kv : o) if (kv.first == k) return &kv.second; return nullptr; }
    std::string Str(const char* k) const { const Json* j = Get(k); return j && j->t == 3 ? j->s : std::string(); }
};
static char JAt(const std::string& s, size_t i) { return i < s.size() ? s[i] : 0; }
static void JWs(const std::string& s, size_t& i) { while (JAt(s, i) == ' ' || JAt(s, i) == '\t' || JAt(s, i) == '\r' || JAt(s, i) == '\n') i++; }
static void JUtf8(std::string& o, unsigned cp) {
    if (cp < 0x80) o += (char)cp;
    else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
    else { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
}
static bool JStr(const std::string& s, size_t& i, std::string& out) {
    if (JAt(s, i) != '"') return false;
    i++;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out += c; continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e) {
        case 'n': out += '\n'; break; case 't': out += '\t'; break; case 'r': out += '\r'; break;
        case 'b': out += '\b'; break; case 'f': out += '\f'; break;
        case 'u': {
            if (i + 4 > s.size()) return false;
            unsigned cp = (unsigned)strtoul(s.substr(i, 4).c_str(), nullptr, 16); i += 4;
            JUtf8(out, (cp >= 0xD800 && cp < 0xE000) ? '?' : cp); break; }
        default: out += e;
        }
    }
    return false;
}
static bool JVal(const std::string& s, size_t& i, Json& j, int depth) {
    if (depth > 16) return false;
    JWs(s, i);
    char c = JAt(s, i);
    if (c == '{') {
        j.t = 5; i++; JWs(s, i);
        if (JAt(s, i) == '}') { i++; return true; }
        for (;;) {
            JWs(s, i); std::string k; if (!JStr(s, i, k)) return false;
            JWs(s, i); if (JAt(s, i) != ':') return false; i++;
            Json v; if (!JVal(s, i, v, depth + 1)) return false;
            j.o.emplace_back(k, std::move(v)); JWs(s, i);
            if (JAt(s, i) == ',') { i++; continue; }
            if (JAt(s, i) == '}') { i++; return true; }
            return false;
        }
    }
    if (c == '[') {
        j.t = 4; i++; JWs(s, i);
        if (JAt(s, i) == ']') { i++; return true; }
        for (;;) {
            Json v; if (!JVal(s, i, v, depth + 1)) return false;
            j.a.push_back(std::move(v)); JWs(s, i);
            if (JAt(s, i) == ',') { i++; continue; }
            if (JAt(s, i) == ']') { i++; return true; }
            return false;
        }
    }
    if (c == '"') { j.t = 3; return JStr(s, i, j.s); }
    if (s.compare(i, 4, "true") == 0) { j.t = 1; j.n = 1; i += 4; return true; }
    if (s.compare(i, 5, "false") == 0) { j.t = 1; j.n = 0; i += 5; return true; }
    if (s.compare(i, 4, "null") == 0) { j.t = 0; i += 4; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) { char* e = nullptr; j.n = strtod(s.c_str() + i, &e); if (e == s.c_str() + i) return false; j.t = 2; i = (size_t)(e - s.c_str()); return true; }
    return false;
}
static bool JParse(const std::string& s, Json& j) { size_t i = 0; if (!JVal(s, i, j, 0)) return false; JWs(s, i); return i == s.size(); }

// ------------------------------------------------------------------ versions
static bool ParseVer(const std::string& v0, std::vector<int>& out) {
    std::string v = v0; if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    out.clear(); size_t i = 0; if (v.empty()) return false;
    for (;;) {
        size_t st = i; while (i < v.size() && v[i] >= '0' && v[i] <= '9') i++;
        if (i == st || i - st > 6) return false;
        out.push_back(atoi(v.substr(st, i - st).c_str()));
        if (i == v.size()) break;
        if (v[i] != '.') return false;
        i++;
    }
    return out.size() <= 4;
}
static int VerCmp(std::vector<int> a, std::vector<int> b) {
    size_t n = std::max(a.size(), b.size()); a.resize(n, 0); b.resize(n, 0);
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
static std::string VerStr(const std::vector<int>& v) { std::string s; for (size_t i = 0; i < v.size(); i++) { if (i) s += '.'; s += std::to_string(v[i]); } return s; }
static bool VerNewer(const std::string& a, const std::string& b) {   // a > b ; unparsable b counts as 0
    std::vector<int> x, y; if (!ParseVer(a, x)) return false; if (!ParseVer(b, y)) y = {0};
    return VerCmp(x, y) > 0;
}
