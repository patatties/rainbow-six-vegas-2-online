// r6v2net.exe: Steam virtual LAN helper for the R6 Vegas 2 mod (fase 6, milestone B). Own code, MIT licence.
//
// The game runs as Steam app 15120 (its own Steam wrapper). This helper runs next to it as Steam app 480
// (Spacewar, Valve's shared test app) and does all Steam work: lobbies (create, browse, join, invite),
// rich presence, and the game's LAN traffic between lobby members over ISteamNetworkingMessages.
// The launcher starts it with SteamAppId=480 in its own environment (never the game's 15120 one) and
// a working folder under Documents\My Games\<title>\cache\steamnet\ (steam_appid.txt = 480).
//
// The injected DLL connects to \\.\pipe\r6v2net-<game pid> (message mode, see src/common/vnet.h):
//   DLL -> helper: game UDP to a virtual address (10.73.x.y) or a LAN broadcast, UI commands
//   helper -> DLL: UDP from lobby members (source = their virtual address), UI state
// The lobby owner hands out the virtual addresses (lobby data vip_<steamid> = 10.73.0.n).
// The helper ends when the game process ends.
//
//   r6v2net.exe --pid <game pid> [--connect-lobby <id> | +connect_lobby <id>]
//   r6v2net.exe --standalone [--host public|friends] [--list] [--seconds N] [--proto N] [--name TEXT]
//   test only: --bridge 10.73.0.2=127.0.0.1  (a "member" that is a real address on this PC, e.g. a
//              dedicated server: tests the whole virtual-LAN path of the DLL without a second Steam account)
#include "../common/common.h"
#include "../common/vnet.h"
#include "steamflat.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET 0x9800000C
#endif
#include <mmsystem.h>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>

#ifndef MOD_VERSION
#define MOD_VERSION "0.0.0-dev"
#endif

using namespace r6v2;
using steam::u64;

// ------------------------------------------------------------------ log ----
static HANDLE g_log = INVALID_HANDLE_VALUE;
static void L(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2200];
    int n = _snprintf_s(line, sizeof line, _TRUNCATE, "%02u:%02u:%02u.%03u %s\r\n", st.wHour, st.wMinute, st.wSecond,
                        st.wMilliseconds, buf);
    DWORD w;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) WriteFile(out, line, n, &w, nullptr);
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, line, n, &w, nullptr);
}

static std::string IpStr(uint32_t netIp) {
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&netIp);
    char s[20];
    sprintf_s(s, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return s;
}
static uint32_t ParseIp(const std::string& s) {
    IN_ADDR a{};
    return inet_pton(AF_INET, s.c_str(), &a) == 1 ? a.s_addr : 0;
}
static std::string Clean(const char* s, size_t max = 48) { // one line, no tabs: safe for the state text
    std::string r = s ? s : "";
    for (auto& c : r) if (c == '\n' || c == '\r' || c == '\t' || c == '=') c = ' ';
    if (r.size() > max) r.resize(max);
    return r;
}

// --------------------------------------------------------------- options ----
static DWORD g_gamePid = 0;
static bool g_standalone = false, g_cliList = false;
static int g_cliHost = 0;            // 0 no, steam::kLobbyPublic / kLobbyFriendsOnly
static DWORD g_seconds = 0;
static uint32_t g_proto = vnet::kProto;
static std::string g_cliName;
static bool g_testNoName = false;
static u64 g_connectLobby = 0;
static bool g_connect = false;
struct Bridge { uint32_t vip, real; };   // network byte order
static std::vector<Bridge> g_bridges;

// ----------------------------------------------------------------- steam ----
static steam::Api S;
static bool g_steam = false;
static std::string g_steamErr;
static int32_t g_pipeS = 0;
static void *g_user, *g_friends, *g_mm, *g_nm, *g_utils;
static u64 g_me = 0;
static std::string g_meName;

static u64 g_lobby = 0, g_callCreate = 0, g_callJoin = 0, g_callList = 0;
static int g_lobbyType = steam::kLobbyPublic;
static bool g_joining = false;
static std::string g_msg;           // one-shot message for the UI
static bool g_joined = false;       // we joined this lobby (not created by us): the game shows what to do next
static u64 g_hostSid = 0;           // owner of the lobby at the moment we joined
static std::string g_joinErr;       // why the last join failed; stays in the state until the next lobby action
static DWORD g_joinAt = 0;          // GetTickCount of the pending join
static uint32_t g_myVip = 0;        // network order, 0 = none

struct Member { u64 sid; std::string name; uint32_t vip; bool owner; };
static std::vector<Member> g_members;
static std::map<u64, uint32_t> g_vipOf;  // sid -> vip (members only)
static std::map<uint32_t, u64> g_sidOf;  // vip -> sid

struct Listed { u64 id; std::string name, modver, map, mode; int players, max; uint32_t proto; };
static std::vector<Listed> g_list;
static bool g_listBusy = false;
struct Friend { u64 sid; std::string name; bool inApp; };
static std::vector<Friend> g_friendsList;
static std::set<u64> g_invited;

static long g_toSteam = 0, g_fromSteam = 0, g_toGame = 0, g_dropped = 0;

static void __cdecl SteamDebug(int level, const char* msg) {
    static int count;
    if (count++ < 200) L("steamnet[%d]: %s", level, msg);
}

static bool SteamStart() {
    std::wstring dll = ModuleDir(nullptr) + L"steam_api.dll";
    const char* missing = nullptr;
    if (!steam::Load(S, dll.c_str(), missing)) {
        g_steamErr = std::string("steam_api.dll: ") + (missing ? missing : "?") + " missing";
        L("steam: %s (%s)", g_steamErr.c_str(), Narrow(dll).c_str());
        return false;
    }
    if (!S.IsSteamRunning()) { g_steamErr = "Steam is not running"; L("steam: %s", g_steamErr.c_str()); return false; }
    SetEnvironmentVariableW(L"SteamAppId", L"480");
    SetEnvironmentVariableW(L"SteamGameId", L"480");
    char err[1024] = "";
    int r = S.InitFlat(err);
    if (r != 0) {
        g_steamErr = "Steam init failed (" + std::to_string(r) + ": " + err + ")";
        L("steam: %s", g_steamErr.c_str());
        return false;
    }
    S.MDInit();
    g_pipeS = S.GetHSteamPipe();
    g_user = S.User(); g_friends = S.Friends(); g_mm = S.MM(); g_nm = S.NM(); g_utils = S.Utils();
    if (!g_user || !g_friends || !g_mm || !g_nm) { g_steamErr = "Steam interfaces missing"; return false; }
    g_me = S.GetSteamID(g_user);
    g_meName = Clean(S.PersonaName(g_friends));
    uint32_t app = S.GetAppID(g_utils);
    if (S.SetDebugOutput) S.SetDebugOutput(S.NU(), 4 /*Warning*/, SteamDebug);
    S.InitRelay(S.NU());
    L("steam: ready as '%s' (%llu), app %u", g_meName.c_str(), g_me, app);
    if (app != 480) L("steam: WARNING: running as app %u, expected 480 (Spacewar)", app);
    return true;
}

// --------------------------------------------------------------- the pipe ----
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static OVERLAPPED g_ovRead{}, g_ovWrite{}, g_ovConn{};
static bool g_pipeConnected = false, g_readPending = false, g_connPending = false;
static std::vector<char> g_rbuf(vnet::kMaxFrame + 64);
static std::string g_lastState;

static bool PipeWrite(uint8_t type, const void* body, size_t n) {
    if (!g_pipeConnected || n + 1 > (size_t)vnet::kMaxFrame) return false;
    static std::vector<char> b(vnet::kMaxFrame + 1);
    b[0] = (char)type;
    memcpy(b.data() + 1, body, n);
    DWORD w = 0;
    if (!WriteFile(g_pipe, b.data(), (DWORD)(n + 1), &w, &g_ovWrite)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        if (!GetOverlappedResult(g_pipe, &g_ovWrite, &w, TRUE)) return false;
    }
    return true;
}

static void PipeListen() {
    g_pipeConnected = g_readPending = false;
    g_connPending = false;
    ResetEvent(g_ovConn.hEvent);
    if (ConnectNamedPipe(g_pipe, &g_ovConn)) { g_pipeConnected = true; return; }
    DWORD e = GetLastError();
    if (e == ERROR_PIPE_CONNECTED) { g_pipeConnected = true; SetEvent(g_ovConn.hEvent); }
    else if (e == ERROR_IO_PENDING) g_connPending = true;
    else L("pipe: ConnectNamedPipe failed (%lu)", e);
}

// ---------------------------------------------------------- lobby state ----
static std::string VipKey(u64 sid) { return "vip_" + std::to_string(sid); }

static bool InLobby() { return g_lobby != 0; }
static bool IsOwner() { return g_lobby && S.LobbyOwner(g_mm, g_lobby) == g_me; }

// Owner: every member gets a free 10.73.0.n (n = 1 for the owner itself), gone members lose theirs.
static void AssignVips() {
    if (!IsOwner()) return;
    int n = S.NumMembers(g_mm, g_lobby);
    std::set<u64> present;
    std::set<int> used;
    std::vector<u64> need;
    for (int i = 0; i < n; ++i) {
        u64 m = S.MemberByIndex(g_mm, g_lobby, i);
        present.insert(m);
        const char* v = S.GetLobbyData(g_mm, g_lobby, VipKey(m).c_str());
        uint32_t ip = v && *v ? ParseIp(v) : 0;
        if (ip && vnet::IsVirtual(ntohl(ip)) && !used.count(ntohl(ip) & 0xFFFF)) used.insert(ntohl(ip) & 0xFFFF);
        else need.push_back(m);
    }
    // keys of members that left
    for (auto& kv : g_vipOf)
        if (!present.count(kv.first)) {
            S.DeleteLobbyData(g_mm, g_lobby, VipKey(kv.first).c_str());
            L("lobby: %s left, address %s free again", std::to_string(kv.first).c_str(), IpStr(kv.second).c_str());
        }
    for (u64 m : need) {
        int slot = m == g_me && !used.count(1) ? 1 : 0;
        for (int s = 2; !slot && s < 250; ++s) if (!used.count(s)) slot = s;
        if (!slot) break;
        used.insert(slot);
        uint32_t ip = htonl(vnet::kNet | (uint32_t)slot);
        S.SetLobbyData(g_mm, g_lobby, VipKey(m).c_str(), IpStr(ip).c_str());
        L("lobby: %s (%s) gets %s", S.FriendName(g_friends, m), std::to_string(m).c_str(), IpStr(ip).c_str());
    }
}

// Member table (sid <-> virtual address) from the lobby data.
static void RefreshMembers() {
    g_members.clear();
    g_vipOf.clear();
    g_sidOf.clear();
    uint32_t mine = 0;
    if (g_lobby) {
        u64 owner = S.LobbyOwner(g_mm, g_lobby);
        int n = S.NumMembers(g_mm, g_lobby);
        for (int i = 0; i < n; ++i) {
            u64 m = S.MemberByIndex(g_mm, g_lobby, i);
            const char* v = S.GetLobbyData(g_mm, g_lobby, VipKey(m).c_str());
            uint32_t ip = v && *v ? ParseIp(v) : 0;
            if (ip && !vnet::IsVirtual(ntohl(ip))) ip = 0;
            g_members.push_back({m, Clean(S.FriendName(g_friends, m)), ip, m == owner});
            if (ip) { g_vipOf[m] = ip; g_sidOf[ip] = m; }
            if (m == g_me) mine = ip;
        }
    }
    if (!g_bridges.empty() && !g_lobby) mine = htonl(vnet::kNet | 1); // bridge test without a lobby
    if (mine != g_myVip) {
        L("vlan: own address %s", mine ? IpStr(mine).c_str() : "none (virtual LAN off)");
        g_myVip = mine;
    }
}

static bool Blank(const std::string& s) { return s.find_first_not_of(' ') == std::string::npos; }

// Name shown for a lobby: its "name" data (the host's Steam persona), else the owner's persona name as this
// client's Steam knows it, else "UNKNOWN". Never empty, so the HOST NAME column always has a value.
static std::string LobbyHostName(u64 lobby) {
    std::string n = Clean(S.GetLobbyData(g_mm, lobby, "name"));
    if (!Blank(n)) return n;
    const char* o = S.GetLobbyData(g_mm, lobby, "owner");
    u64 owner = o ? _strtoui64(o, nullptr, 10) : 0;
    if (!owner) owner = S.LobbyOwner(g_mm, lobby); // only known for lobbies we are in
    if (owner) {
        n = Clean(S.FriendName(g_friends, owner));
        if (!Blank(n) && n != "[unknown]") return n;
    }
    return "UNKNOWN";
}

// The host's own persona name for the lobby data (asked again if it was not known at start-up).
static std::string OwnName() {
    if (!g_cliName.empty()) return g_cliName;
    if (Blank(g_meName)) g_meName = Clean(S.PersonaName(g_friends));
    return Blank(g_meName) ? std::string("UNKNOWN") : g_meName;
}

static void PushState(bool force = false) {
    if (!g_pipeConnected) return; // keep g_msg (e.g. the result of +connect_lobby) until the game listens
    std::string s;
    s += "steam=" + std::string(g_steam ? "1" : "0") + "\n";
    if (!g_steamErr.empty()) s += "err=" + Clean(g_steamErr.c_str(), 120) + "\n";
    s += "me=" + g_meName + "\n";
    s += "proto=" + std::to_string(g_proto) + "\n";
    s += "status=" + std::string(g_lobby ? "lobby" : g_callCreate ? "creating" : g_joining ? "joining" : "idle") + "\n";
    if (g_lobby) {
        s += "lobby=" + std::to_string(g_lobby) + "\n";
        s += "owner=" + std::string(IsOwner() ? "1" : "0") + "\n";
        s += "type=" + std::string(g_lobbyType == steam::kLobbyPublic ? "public" : "friends") + "\n";
        s += "lobbyname=" + LobbyHostName(g_lobby) + "\n";
    }
    if (g_lobby && g_joined) s += "joined=1\n";
    if (!g_joinErr.empty()) s += "joinerr=" + g_joinErr + "\n";
    if (g_myVip) s += "vip=" + IpStr(g_myVip) + "\n";
    for (auto& b : g_bridges) s += "member=" + IpStr(b.vip) + "\tbridge " + IpStr(b.real) + "\t0\n";
    for (auto& m : g_members) s += "member=" + (m.vip ? IpStr(m.vip) : std::string("-")) + "\t" + m.name + "\t" + (m.owner ? "1" : "0") + "\n";
    if (g_listBusy) s += "listbusy=1\n";
    for (auto& l : g_list)
        s += "lobbyitem=" + std::to_string(l.id) + "\t" + l.name + "\t" + std::to_string(l.players) + "/" + std::to_string(l.max) +
             "\t" + l.modver + "\t" + std::to_string(l.proto) + "\t" + l.map + "\t" + l.mode + "\n";
    for (auto& f : g_friendsList)
        s += "friend=" + std::to_string(f.sid) + "\t" + f.name + "\t" + (f.inApp ? "1" : "0") + "\t" + (g_invited.count(f.sid) ? "1" : "0") + "\n";
    if (!g_msg.empty()) s += "msg=" + g_msg + "\n";
    if (!force && s == g_lastState) return;
    g_lastState = s;
    PipeWrite(vnet::F_STATE, s.data(), s.size());
    g_msg.clear(); // shown once
}

static void Message(const std::string& m) {
    g_msg = Clean(m.c_str(), 200);
    L("ui: %s", g_msg.c_str());
}

static void JoinFailed(const std::string& m) {
    g_joining = false;
    g_joinErr = Clean(m.c_str(), 200);
    Message(m);
}

// k_EChatRoomEnterResponse*
static std::string EnterResponse(uint32_t r) {
    switch (r) {
    case 2: return "This lobby no longer exists: the host has closed it.";
    case 3: return "You are not allowed to join this lobby (friends only?). Ask the host for an invite.";
    case 4: return "This lobby is full.";
    case 6: return "You are banned from this lobby.";
    case 7: case 9: return "Your Steam account cannot join lobbies (limited or community ban).";
    case 10: return "A member of this lobby has blocked you on Steam.";
    case 11: return "You have blocked a member of this lobby on Steam.";
    case 15: return "Steam: too many join attempts. Wait a moment and try again.";
    default: return "Could not join the lobby (Steam response " + std::to_string(r) + ").";
    }
}

static std::string ProtoText(const std::string& modver, uint32_t proto) {
    return "This match uses mod v" + modver + " (protocol " + std::to_string(proto) + "); you have v" MOD_VERSION " (protocol " +
           std::to_string(g_proto) + "). " + (proto < g_proto ? "The host must update the mod." : "Update the mod.");
}

static void SetLobbyMeta() {
    if (!IsOwner()) return;
    S.SetLobbyData(g_mm, g_lobby, "game", vnet::kGameKey);
    S.SetLobbyData(g_mm, g_lobby, "proto", std::to_string(g_proto).c_str());
    S.SetLobbyData(g_mm, g_lobby, "modver", MOD_VERSION);
    if (!g_testNoName) S.SetLobbyData(g_mm, g_lobby, "name", OwnName().c_str());
    S.SetLobbyData(g_mm, g_lobby, "owner", std::to_string(g_me).c_str());
    S.SetLobbyData(g_mm, g_lobby, "players", std::to_string(S.NumMembers(g_mm, g_lobby)).c_str());
}

static void LeaveCurrent(const char* why) {
    if (!g_lobby) return;
    for (auto& m : g_members)
        if (m.sid != g_me) { auto id = steam::IdOf(m.sid); S.CloseSession(g_nm, &id); }
    S.LeaveLobby(g_mm, g_lobby);
    L("lobby: left %llu (%s)", g_lobby, why);
    g_lobby = 0;
    g_joined = false;
    g_hostSid = 0;
    g_invited.clear();
    S.ClearRichPresence(g_friends);
    RefreshMembers();
}

static void Host(int type) {
    if (!g_steam) { Message("Steam is not available: " + g_steamErr); return; }
    if (g_callCreate) return;
    g_joinErr.clear();
    LeaveCurrent("hosting a new lobby");
    g_lobbyType = type;
    g_callCreate = S.CreateLobby(g_mm, type, 16);
    L("lobby: creating a %s lobby (call %llu)", type == steam::kLobbyPublic ? "public" : "friends-only", g_callCreate);
}

static void Join(u64 id) {
    g_joinErr.clear();
    if (!g_steam) { JoinFailed("Steam is not available: " + g_steamErr); return; }
    if (((id >> 52) & 0xF) != 8 /*k_EAccountTypeChat*/) { JoinFailed("This is not a valid Steam lobby number."); return; }
    if (id == g_lobby) { Message("You are already in this lobby."); return; }
    for (auto& l : g_list)
        if (l.id == id && l.proto != g_proto) {
            JoinFailed(ProtoText(l.modver, l.proto));
            return;
        }
    LeaveCurrent("joining another lobby");
    g_joining = true;
    g_joinAt = GetTickCount();
    g_callJoin = S.JoinLobby(g_mm, id);
    L("lobby: joining %llu (call %llu)", id, g_callJoin);
}

static void RequestList() {
    if (!g_steam || g_callList) return;
    S.AddStringFilter(g_mm, "game", vnet::kGameKey, 0 /*k_ELobbyComparisonEqual*/);
    S.AddDistanceFilter(g_mm, 3 /*k_ELobbyDistanceFilterWorldwide*/);
    S.AddResultCountFilter(g_mm, 50);
    g_callList = S.RequestLobbyList(g_mm);
    g_listBusy = true;
}

static void RefreshFriends() {
    if (!g_steam) return;
    g_friendsList.clear();
    int n = S.FriendCount(g_friends, 4 /*k_EFriendFlagImmediate*/);
    for (int i = 0; i < n && g_friendsList.size() < 100; ++i) {
        u64 f = S.FriendByIndex(g_friends, i, 4);
        if (S.FriendState(g_friends, f) == 0) continue; // offline
        steam::FriendGameInfo gi{};
        bool inApp = S.FriendGamePlayed(g_friends, f, &gi) && (uint32_t)(gi.game & 0xFFFFFF) == 480;
        g_friendsList.push_back({f, Clean(S.FriendName(g_friends, f)), inApp});
    }
    std::stable_sort(g_friendsList.begin(), g_friendsList.end(), [](const Friend& a, const Friend& b) {
        if (a.inApp != b.inApp) return a.inApp;
        return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    L("friends: %zu online", g_friendsList.size());
}

static u64 ParseConnect(const char* s) { // "+connect_lobby <id>"
    if (!s) return 0;
    const char* p = strstr(s, "+connect_lobby");
    if (!p) return 0;
    p += 14;
    while (*p == ' ') ++p;
    return _strtoui64(p, nullptr, 10);
}

// --------------------------------------------------------- traffic ----
// Steam message: 8-byte header + game payload.
#pragma pack(push, 1)
struct WireHdr { uint8_t proto, kind; uint16_t srcPort, dstPort; uint8_t flags, pad; };
#pragma pack(pop)
static_assert(sizeof(WireHdr) == 8, "wire header");
enum { KIND_UDP = 1 };
enum { WF_BCAST = 1 };

struct BridgeSock { SOCKET s; uint16_t gamePort; uint32_t vip; };
static std::vector<BridgeSock> g_bsocks;

static SOCKET BridgeSocket(uint32_t vip, uint16_t gamePort) {
    for (auto& b : g_bsocks) if (b.vip == vip && b.gamePort == gamePort) return b.s;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL no = FALSE;
    DWORD q;
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, nullptr, 0, &q, nullptr, nullptr);
    g_bsocks.push_back({s, gamePort, vip});
    L("bridge: game port %u <-> %s via local socket", gamePort, IpStr(vip).c_str());
    return s;
}

static void SendToGame(uint32_t srcVip, uint16_t srcPort, uint32_t dstIp, uint16_t dstPort, const void* d, int n) {
    std::vector<char> b(sizeof(vnet::UdpHdr) + n);
    vnet::UdpHdr h{srcPort, dstPort, srcVip, dstIp};
    memcpy(b.data(), &h, sizeof h);
    memcpy(b.data() + sizeof h, d, n);
    if (PipeWrite(vnet::F_UDP_IN, b.data(), b.size())) ++g_toGame;
}

static void SteamSend(u64 sid, const vnet::UdpHdr& h, const char* d, int n, bool bcast) {
    char b[vnet::kMaxFrame];
    if (n < 0 || n + (int)sizeof(WireHdr) > (int)sizeof b) return;
    WireHdr w{(uint8_t)g_proto, KIND_UDP, h.srcPort, h.dstPort, (uint8_t)(bcast ? WF_BCAST : 0), 0};
    memcpy(b, &w, sizeof w);
    memcpy(b + sizeof w, d, n);
    auto id = steam::IdOf(sid);
    int r = S.SendMessageToUser(g_nm, &id, b, (uint32_t)(n + sizeof w),
                                steam::kSendUnreliable | steam::kSendNoNagle | steam::kSendAutoRestart, 0);
    if (r == 1) ++g_toSteam;
    else {
        static int logged;
        if (logged++ < 20) L("steam: send of %d bytes to %llu refused (result %d)", n, sid, r);
    }
}

// From the game (DLL): to one member, or a broadcast to all.
static void FromGame(const char* body, int n) {
    if (n < (int)sizeof(vnet::UdpHdr)) return;
    vnet::UdpHdr h;
    memcpy(&h, body, sizeof h);
    const char* d = body + sizeof h;
    int len = n - (int)sizeof h;
    uint32_t dst = h.ip;
    bool bcast = dst == INADDR_BROADCAST || dst == htonl(vnet::kBcast);
    static int logged;
    if (logged < 12) {
        ++logged;
        L("vlan: game %u -> %s:%u, %d bytes%s", h.srcPort, IpStr(dst).c_str(), h.dstPort, len, bcast ? " (broadcast)" : "");
    }
    for (auto& br : g_bridges)
        if (bcast || dst == br.vip) {
            SOCKET s = BridgeSocket(br.vip, h.srcPort);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(h.dstPort);
            a.sin_addr.s_addr = br.real;
            sendto(s, d, len, 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
            ++g_toSteam;
        }
    if (!g_steam || !g_lobby) return;
    if (bcast) {
        for (auto& m : g_members) if (m.sid != g_me) SteamSend(m.sid, h, d, len, true);
    } else {
        auto it = g_sidOf.find(dst);
        if (it != g_sidOf.end() && it->second != g_me) SteamSend(it->second, h, d, len, false);
        else ++g_dropped;
    }
}

static void PollBridges() {
    char b[vnet::kMaxFrame];
    for (auto& bs : g_bsocks) {
        for (int i = 0; i < 64; ++i) {
            sockaddr_in from{};
            int fl = sizeof from;
            int n = recvfrom(bs.s, b, sizeof b, 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) break;
            SendToGame(bs.vip, ntohs(from.sin_port), g_myVip, bs.gamePort, b, n);
            ++g_fromSteam;
        }
    }
}

static bool IsMember(u64 sid) {
    if (!g_lobby) return false;
    int n = S.NumMembers(g_mm, g_lobby);
    for (int i = 0; i < n; ++i) if (S.MemberByIndex(g_mm, g_lobby, i) == sid) return true;
    return false;
}

static void PollSteamMessages() {
    steam::NetMessage* msgs[64];
    for (int round = 0; round < 8; ++round) {
        int n = S.ReceiveMessages(g_nm, 0, msgs, 64);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            steam::NetMessage* m = msgs[i];
            if (m->peer.type == steam::kIdentitySteamID && m->size >= (int)sizeof(WireHdr)) {
                WireHdr w;
                memcpy(&w, m->data, sizeof w);
                u64 sid = m->peer.u.sid;
                auto it = g_vipOf.find(sid);
                if (w.proto != g_proto) {
                    static int bad;
                    if (bad++ < 5) L("steam: message with protocol %u from %llu dropped (ours %u)", w.proto, sid, g_proto);
                } else if (it == g_vipOf.end()) {
                    ++g_dropped;
                } else if (w.kind == KIND_UDP && g_myVip) {
                    uint32_t dst = (w.flags & WF_BCAST) ? INADDR_BROADCAST : g_myVip;
                    SendToGame(it->second, w.srcPort, dst, w.dstPort, static_cast<char*>(m->data) + sizeof w,
                               m->size - (int)sizeof w);
                    ++g_fromSteam;
                }
            }
            S.Release(m);
        }
        if (n < 64) break;
    }
}

// ------------------------------------------------------------ callbacks ----
static void OnLobbyEntered(u64 lobby, uint32_t response) {
    bool create = g_callCreate != 0;
    g_joining = false;
    if (response != 1) {
        L("lobby: join of %llu refused (Steam response %u)", lobby, response);
        JoinFailed(EnterResponse(response));
        return;
    }
    g_lobby = lobby;
    const char* pr = S.GetLobbyData(g_mm, lobby, "proto");
    const char* game = S.GetLobbyData(g_mm, lobby, "game");
    if (!create && (!game || strcmp(game, vnet::kGameKey) != 0)) {
        LeaveCurrent("not a Rainbow Six Vegas 2 lobby");
        JoinFailed("This lobby is not a Rainbow Six Vegas 2 match, or it was just closed.");
        return;
    }
    if (!create && pr && *pr && (uint32_t)atoi(pr) != g_proto) {
        std::string mv = Clean(S.GetLobbyData(g_mm, lobby, "modver"), 32);
        uint32_t proto = (uint32_t)atoi(pr);
        LeaveCurrent("protocol mismatch");
        JoinFailed(ProtoText(mv, proto));
        return;
    }
    g_joined = !create;
    g_hostSid = S.LobbyOwner(g_mm, lobby);
    if (create) SetLobbyMeta();
    std::string conn = "+connect_lobby " + std::to_string(lobby);
    S.SetRichPresence(g_friends, "connect", conn.c_str());
    S.SetRichPresence(g_friends, "status", create ? "Hosting Rainbow Six Vegas 2 (mod)" : "Playing Rainbow Six Vegas 2 (mod)");
    L("lobby: in %llu as %s (%d member(s))", lobby, IsOwner() ? "owner" : "member", S.NumMembers(g_mm, lobby));
    AssignVips();
    RefreshMembers();
    if (create)
        Message("Lobby ready. Now host the match: VERSUS > LAN > HOST A MATCH. Your friends find it under VERSUS > LAN > JOIN A MATCH.");
    else
        Message("Joined. Now open VERSUS > LAN > JOIN A MATCH: the host's match appears in the list.");
}

static void Callbacks() {
    S.MDRunFrame(g_pipeS);
    steam::CallbackMsg cb;
    while (S.MDNext(g_pipeS, &cb)) {
        const uint8_t* p = cb.param;
        switch (cb.id) {
        case steam::CB_SteamAPICallCompleted: {
            u64 call;
            memcpy(&call, p, 8);
            bool failed = true;
            if (call == g_callCreate) {
                uint8_t res[16] = {};
                bool ok = S.MDCallResult(g_pipeS, call, res, sizeof res, steam::CB_LobbyCreated, &failed) && !failed &&
                          *reinterpret_cast<int32_t*>(res) == 1;
                if (!ok) {
                    g_callCreate = 0;
                    Message("Creating the Steam lobby failed (result " + std::to_string(*reinterpret_cast<int32_t*>(res)) + ").");
                } else {
                    u64 lobby;
                    memcpy(&lobby, res + 8, 8);
                    L("lobby: created %llu", lobby);
                    OnLobbyEntered(lobby, 1); // LobbyEnter_t follows as well; handled once (g_lobby set)
                    g_callCreate = 0;
                }
            } else if (call == g_callJoin) {
                uint8_t res[24] = {};
                g_callJoin = 0;
                bool ok = S.MDCallResult(g_pipeS, call, res, sizeof res, steam::CB_LobbyEnter, &failed) && !failed;
                if (!ok) JoinFailed("Joining the lobby failed (no answer from Steam).");
                else {
                    u64 lobby;
                    uint32_t resp;
                    memcpy(&lobby, res, 8);
                    memcpy(&resp, res + 16, 4);
                    if (lobby != g_lobby) OnLobbyEntered(lobby, resp);
                }
            } else if (call == g_callList) {
                uint32_t count = 0;
                g_callList = 0;
                g_listBusy = false;
                g_list.clear();
                if (S.MDCallResult(g_pipeS, call, &count, sizeof count, steam::CB_LobbyMatchList, &failed) && !failed) {
                    for (uint32_t i = 0; i < count && i < 50; ++i) {
                        u64 id = S.LobbyByIndex(g_mm, (int)i);
                        auto get = [&](const char* k) { const char* v = S.GetLobbyData(g_mm, id, k); return std::string(v ? v : ""); };
                        if (get("game") != vnet::kGameKey) continue;
                        Listed l{id, LobbyHostName(id), Clean(get("modver").c_str(), 32), Clean(get("map").c_str()),
                                 Clean(get("mode").c_str()), S.NumMembers(g_mm, id), S.MemberLimit(g_mm, id),
                                 (uint32_t)atoi(get("proto").c_str())};
                        g_list.push_back(l);
                    }
                    L("lobby list: %u lobby(s) of %s (%zu listed)", count, vnet::kGameKey, g_list.size());
                    for (auto& l : g_list)
                        L("  lobby %llu '%s' %d/%d mod %s proto %u%s%s", l.id, l.name.c_str(), l.players, l.max, l.modver.c_str(),
                          l.proto, l.proto != g_proto ? " (OTHER PROTOCOL: shown greyed out)" : "", l.id == g_lobby ? " (ours)" : "");
                } else {
                    L("lobby list: request failed");
                }
            }
            break;
        }
        case steam::CB_LobbyEnter: {
            u64 lobby;
            uint32_t resp;
            memcpy(&lobby, p, 8);
            memcpy(&resp, p + 16, 4);
            if (lobby != g_lobby && !g_callCreate && g_joining) OnLobbyEntered(lobby, resp);
            break;
        }
        case steam::CB_LobbyDataUpdate:
        case steam::CB_LobbyChatUpdate: {
            u64 lobby;
            memcpy(&lobby, p, 8);
            if (lobby == g_lobby) {
                if (cb.id == steam::CB_LobbyChatUpdate) {
                    u64 who;
                    uint32_t change;
                    memcpy(&who, p + 8, 8);
                    memcpy(&change, p + 24, 4);
                    L("lobby: %s %s", S.FriendName(g_friends, who), change & 1 ? "joined" : "left");
                    if (!(change & 1) && g_joined && who == g_hostSid && who != g_me) {
                        g_joined = false;
                        g_joinErr = "The host has left the lobby.";
                        Message(g_joinErr);
                    }
                    if (!(change & 1)) { auto id = steam::IdOf(who); S.CloseSession(g_nm, &id); }
                    if (IsOwner()) S.SetLobbyData(g_mm, g_lobby, "players", std::to_string(S.NumMembers(g_mm, g_lobby)).c_str());
                }
                AssignVips();
                RefreshMembers();
            }
            break;
        }
        case steam::CB_LobbyKicked:
            LeaveCurrent("kicked");
            Message("You were removed from the lobby.");
            break;
        case steam::CB_GameLobbyJoinRequested: {
            u64 lobby, from;
            memcpy(&lobby, p, 8);
            memcpy(&from, p + 8, 8);
            L("invite: accepted invite of %s to lobby %llu", S.FriendName(g_friends, from), lobby);
            Join(lobby);
            break;
        }
        case steam::CB_GameRichPresenceJoinRequested: {
            u64 from;
            memcpy(&from, p, 8);
            char conn[257];
            memcpy(conn, p + 8, 256);
            conn[256] = 0;
            u64 lobby = ParseConnect(conn);
            L("invite: join request via %s: '%s'", S.FriendName(g_friends, from), conn);
            if (lobby) Join(lobby);
            break;
        }
        case steam::CB_SessionRequest: {
            steam::Identity id;
            memcpy(&id, p, sizeof id);
            if (id.type == steam::kIdentitySteamID && IsMember(id.u.sid)) {
                bool ok = S.AcceptSession(g_nm, &id);
                L("steam: connection from %s accepted: %s", S.FriendName(g_friends, id.u.sid), ok ? "yes" : "FAILED");
            } else {
                L("steam: connection request from %llu ignored (not in our lobby)", id.type == steam::kIdentitySteamID ? id.u.sid : 0ULL);
            }
            break;
        }
        case steam::CB_SessionFailed: {
            steam::Identity id;
            memcpy(&id, p, sizeof id);
            int32_t state, reason;
            memcpy(&state, p + 176, 4);
            memcpy(&reason, p + 180, 4);
            char dbg[129];
            memcpy(dbg, p + 184, 128);
            dbg[128] = 0;
            L("steam: connection to %llu failed (state %d, reason %d: %s)", id.u.sid, state, reason, dbg);
            break;
        }
        default:
            break;
        }
        S.MDFree(g_pipeS);
    }
}

// ------------------------------------------------------------- commands ----
static void Command(const std::string& c) {
    L("cmd: %s", c.c_str());
    auto arg = [&](size_t pos) { return pos < c.size() ? c.substr(pos) : std::string(); };
    if (c == "host public") Host(steam::kLobbyPublic);
    else if (c == "host friends") Host(steam::kLobbyFriendsOnly);
    else if (c == "leave") { g_joinErr.clear(); LeaveCurrent("left from the menu"); Message("You left the lobby. Plain LAN works as before."); }
    else if (c == "list") RequestList();
    else if (c.rfind("join ", 0) == 0) Join(_strtoui64(arg(5).c_str(), nullptr, 10));
    else if (c == "friends") RefreshFriends();
    else if (c.rfind("invite ", 0) == 0) {
        u64 f = _strtoui64(arg(7).c_str(), nullptr, 10);
        if (!g_lobby) Message("Host or join a lobby first.");
        else if (S.InviteUserToLobby(g_mm, g_lobby, f)) { g_invited.insert(f); Message(std::string("Invite sent to ") + Clean(S.FriendName(g_friends, f)) + "."); }
        else Message("The invite could not be sent.");
    } else if (c == "invite-dialog") {
        if (!g_lobby) Message("Host or join a lobby first.");
        else { S.InviteDialog(g_friends, g_lobby); Message("Asked Steam to open its invite dialog."); }
    } else if (c == "state") PushState(true);
}

static void OnPipeFrame(const char* b, int n) {
    if (n < 1) return;
    uint8_t t = (uint8_t)b[0];
    if (t == vnet::F_UDP_OUT) FromGame(b + 1, n - 1);
    else if (t == vnet::F_CMD) Command(std::string(b + 1, n - 1));
    else if (t == vnet::F_HELLO) {
        std::string h(b + 1, n - 1);
        for (auto& ch : h) if (ch == '\n') ch = ' ';
        L("pipe: hello from the game: %s", h.c_str());
        PushState(true);
    }
}

// ----------------------------------------------------------------- main ----
int wmain(int argc, wchar_t** argv) {
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--pid") g_gamePid = (DWORD)_wtoi(next().c_str());
        else if (a == L"--standalone") g_standalone = true;
        else if (a == L"--host") { std::wstring v = next(); g_cliHost = v == L"friends" ? steam::kLobbyFriendsOnly : steam::kLobbyPublic; }
        else if (a == L"--list") g_cliList = true;
        else if (a == L"--seconds") g_seconds = (DWORD)_wtoi(next().c_str());
        else if (a == L"--proto") g_proto = (uint32_t)_wtoi(next().c_str());
        else if (a == L"--name") g_cliName = Narrow(next());
        else if (a == L"--test-no-name") g_testNoName = true; // test: lobby without "name" data (reader fallback)
        else if (a == L"--connect-lobby" || a == L"+connect_lobby") {
            g_connect = true;
            g_connectLobby = _wcstoui64(next().c_str(), nullptr, 10);
        }
        else if (a == L"--bridge") {
            std::string v = Narrow(next());
            size_t eq = v.find('=');
            Bridge b{eq != std::string::npos ? ParseIp(v.substr(0, eq)) : 0, eq != std::string::npos ? ParseIp(v.substr(eq + 1)) : 0};
            if (b.vip && b.real && vnet::IsVirtual(ntohl(b.vip))) g_bridges.push_back(b);
        }
    }
    std::wstring logName = g_standalone ? L"r6v2net-standalone.log" : L"r6v2net.log";
    g_log = CreateFileW((MyGamesSubDir(L"logs") + logName).c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, CREATE_ALWAYS, 0, nullptr);
    wchar_t cwd[MAX_PATH] = L"";
    GetCurrentDirectoryW(MAX_PATH, cwd);
    L("r6v2net v%s (virtual LAN protocol %u), pid %lu, game pid %lu%s, working dir %s", MOD_VERSION, g_proto, GetCurrentProcessId(),
      g_gamePid, g_standalone ? " (standalone)" : "", Narrow(cwd).c_str());
    L("env: SteamAppId=%s SteamGameId=%s", Narrow(GetEnv(L"SteamAppId")).c_str(), Narrow(GetEnv(L"SteamGameId")).c_str());
    for (auto& b : g_bridges) L("TEST bridge: %s is the real address %s on this PC", IpStr(b.vip).c_str(), IpStr(b.real).c_str());

    HANDLE game = nullptr;
    if (!g_standalone) {
        game = g_gamePid ? OpenProcess(SYNCHRONIZE, FALSE, g_gamePid) : nullptr;
        if (!game) { L("no game process (pid %lu): exit", g_gamePid); return 2; }
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    timeBeginPeriod(1);

    if (!g_standalone) {
        std::wstring name = L"\\\\.\\pipe\\r6v2net-" + std::to_wstring(g_gamePid);
        g_pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                  PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                  1 << 20, 1 << 20, 0, nullptr);
        if (g_pipe == INVALID_HANDLE_VALUE) { L("pipe: cannot create %s (%lu): exit", Narrow(name).c_str(), GetLastError()); return 3; }
        g_ovRead.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_ovWrite.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_ovConn.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        PipeListen();
        L("pipe: %s waiting for the game", Narrow(name).c_str());
    }

    g_steam = SteamStart();
    if (g_connect) { L("start: +connect_lobby %llu", g_connectLobby); Join(g_connectLobby); } // reports it when Steam is not available
    if (g_steam) {
        if (g_cliHost) Host(g_cliHost);
        if (g_cliList) RequestList();
    }
    RefreshMembers();

    DWORD t0 = GetTickCount(), tSlow = 0, tStats = GetTickCount(), tList = GetTickCount();
    for (;;) {
        DWORD now = GetTickCount();
        if (g_seconds && now - t0 > g_seconds * 1000) { L("--seconds reached"); break; }
        HANDLE waits[3];
        DWORD nw = 0;
        if (game) waits[nw++] = game;
        if (g_pipe != INVALID_HANDLE_VALUE) waits[nw++] = g_pipeConnected ? g_ovRead.hEvent : g_ovConn.hEvent;
        bool busy = g_lobby || !g_bridges.empty();
        DWORD w = nw ? WaitForMultipleObjects(nw, waits, FALSE, busy ? 1 : 15) : (Sleep(busy ? 1 : 15), WAIT_TIMEOUT);
        if (game && w == WAIT_OBJECT_0) { L("game process ended: exit"); break; }

        // pipe
        if (g_pipe != INVALID_HANDLE_VALUE) {
            if (!g_pipeConnected && g_connPending && WaitForSingleObject(g_ovConn.hEvent, 0) == WAIT_OBJECT_0) {
                DWORD x;
                g_connPending = false;
                g_pipeConnected = GetOverlappedResult(g_pipe, &g_ovConn, &x, FALSE) != 0;
                if (g_pipeConnected) L("pipe: game connected");
            }
            for (int k = 0; g_pipeConnected && k < 256; ++k) {
                if (!g_readPending) {
                    ResetEvent(g_ovRead.hEvent);
                    DWORD got = 0;
                    if (ReadFile(g_pipe, g_rbuf.data(), (DWORD)g_rbuf.size(), &got, &g_ovRead)) {
                        OnPipeFrame(g_rbuf.data(), (int)got);
                        continue;
                    }
                    DWORD e = GetLastError();
                    if (e == ERROR_IO_PENDING) { g_readPending = true; break; }
                    L("pipe: read error %lu, game disconnected", e);
                    DisconnectNamedPipe(g_pipe);
                    PipeListen();
                    break;
                }
                if (WaitForSingleObject(g_ovRead.hEvent, 0) != WAIT_OBJECT_0) break;
                DWORD got = 0;
                g_readPending = false;
                if (GetOverlappedResult(g_pipe, &g_ovRead, &got, FALSE)) { OnPipeFrame(g_rbuf.data(), (int)got); continue; }
                L("pipe: read error %lu, game disconnected", GetLastError());
                DisconnectNamedPipe(g_pipe);
                PipeListen();
                break;
            }
        }

        if (g_steam) {
            Callbacks();
            PollSteamMessages();
        }
        PollBridges();

        if (now - tSlow >= 1000) {
            tSlow = now;
            if (g_steam && g_lobby) { AssignVips(); RefreshMembers(); }
            if (g_callJoin && now - g_joinAt > 30000) { g_callJoin = 0; JoinFailed("Joining the lobby failed (no answer from Steam)."); }
            if (g_cliList && now - tList > 5000) { tList = now; RequestList(); }
            PushState();
        }
        if (now - tStats >= 30000) {
            tStats = now;
            if (g_toSteam || g_fromSteam) L("stats: to peers %ld, from peers %ld, to game %ld, dropped %ld", g_toSteam, g_fromSteam, g_toGame, g_dropped);
        }
    }
    if (g_steam) {
        LeaveCurrent("exit");
        S.Shutdown();
    }
    L("bye");
    return 0;
}
