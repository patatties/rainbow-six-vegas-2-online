// Steam virtual LAN, game side (fase 6, milestone B). Own code, MIT licence.
//
// The helper r6v2net.exe (Steam app 480, started by the launcher) does the Steam work. This file is the
// game's end of the pipe \\.\pipe\r6v2net-<pid> (see src/common/vnet.h) and the virtual network:
//  - while in a Steam lobby the game has a virtual address 10.73.0.n (handed out by the lobby owner);
//  - net.cpp sends game UDP to 10.73.x.y, to 10.73.255.255 and LAN broadcasts here; they go to the helper
//    and from there to the lobby members over Steam;
//  - UDP from members arrives from the helper and is replayed to the game's own socket as a real UDP
//    packet over loopback, from a relay socket per (member address, member port); recvfrom rewrites
//    the source 127.0.0.1:<relay port> to <member vIP>:<member port>. The game's sockets, select(),
//    non-blocking behaviour etc. stay exactly as in vanilla.
// Without the helper (no Steam, --no-steam-net) or outside a lobby nothing changes: plain LAN.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET 0x9800000C
#endif
#include <iphlpapi.h>
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include "../common/vnet.h"
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifndef MOD_VERSION
#define MOD_VERSION "0.0.0-dev"
#endif

namespace r6v2 {

static bool g_enabled = false;
static bool g_lanToo = true;   // LAN broadcasts also go to the real LAN while in a lobby
static std::atomic<uint32_t> g_vip{0};   // own virtual address, network order; 0 = virtual LAN off
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static std::mutex g_writeMx;
static OVERLAPPED g_ovW{};
static std::atomic<bool> g_connected{false};

// ---- relays: one loopback socket per (member vIP, member port)
struct Relay { SOCKET s; uint32_t vip; uint16_t port; };
static SRWLOCK g_relayLock = SRWLOCK_INIT;
static std::map<uint64_t, Relay> g_relays;       // (vip << 16 | port) -> relay
static std::map<uint16_t, uint64_t> g_byLocal;   // relay's local port -> key

static std::atomic<long> g_out{0}, g_in{0};
static std::atomic<unsigned> g_lanSearches{0};

// ---- UI state (parsed F_STATE)
static std::mutex g_uiMx;
static NetUiState g_ui;

static std::string IpStr(uint32_t netIp) {
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&netIp);
    char s[20];
    sprintf_s(s, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return s;
}

// Diagnostics: does a payload carry an IPv4 address of ours (real or virtual)? (the game may put its own
// address into LAN answers; then the virtual adapter must be what it sees)
static void ScanIps(const char* tag, const char* d, int n, uint32_t extraNetIp) {
    static int budget = 40;
    if (budget <= 0) return;
    std::vector<uint32_t> ips;
    if (extraNetIp) ips.push_back(extraNetIp);
    if (uint32_t v = g_vip.load()) ips.push_back(v);
    ULONG size = 0;
    GetIpAddrTable(nullptr, &size, FALSE);
    std::vector<BYTE> buf(size ? size : 1);
    auto tab = reinterpret_cast<MIB_IPADDRTABLE*>(buf.data());
    if (size && GetIpAddrTable(tab, &size, FALSE) == NO_ERROR)
        for (DWORD i = 0; i < tab->dwNumEntries; ++i)
            if (tab->table[i].dwAddr && (ntohl(tab->table[i].dwAddr) >> 24) != 127) ips.push_back(tab->table[i].dwAddr);
    for (uint32_t ip : ips) {
        uint32_t be = ip, le = _byteswap_ulong(ip);
        for (int o = 0; o + 4 <= n; ++o) {
            if (memcmp(d + o, &be, 4) == 0 || memcmp(d + o, &le, 4) == 0) {
                Log("vlan: %s: payload (%d bytes) contains %s at offset %d (%s byte order)", tag, n, IpStr(ip).c_str(), o,
                    memcmp(d + o, &be, 4) == 0 ? "network" : "little-endian");
                --budget;
            }
        }
        char txt[20];
        strcpy_s(txt, IpStr(ip).c_str());
        size_t tl = strlen(txt);
        for (int o = 0; o + (int)tl <= n; ++o)
            if (memcmp(d + o, txt, tl) == 0) { Log("vlan: %s: payload contains the text %s at offset %d", tag, txt, o); --budget; }
    }
}

static void HexDump(const char* tag, const char* d, int n) {
    std::string s;
    char b[4];
    for (int i = 0; i < n && i < 320; ++i) { sprintf_s(b, "%02X", (unsigned char)d[i]); s += b; if (i % 32 == 31) s += ' '; }
    Log("vlan: %s (%d bytes): %s", tag, n, s.c_str());
}

// ------------------------------------------------------------------ pipe ----
static bool PipeSend(uint8_t type, const void* a, size_t an, const void* b = nullptr, size_t bn = 0) {
    if (!g_connected) return false;
    if (1 + an + bn > (size_t)vnet::kMaxFrame) return false;
    char buf[vnet::kMaxFrame];
    buf[0] = (char)type;
    memcpy(buf + 1, a, an);
    if (bn) memcpy(buf + 1 + an, b, bn);
    std::lock_guard<std::mutex> lk(g_writeMx);
    DWORD w = 0;
    ResetEvent(g_ovW.hEvent);
    if (!WriteFile(g_pipe, buf, (DWORD)(1 + an + bn), &w, &g_ovW)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(g_ovW.hEvent, 200) != WAIT_OBJECT_0) { // helper stuck: never block the game
            CancelIoEx(g_pipe, &g_ovW);
            GetOverlappedResult(g_pipe, &g_ovW, &w, TRUE);
            return false;
        }
        if (!GetOverlappedResult(g_pipe, &g_ovW, &w, FALSE)) return false;
    }
    return true;
}

void NetCommand(const char* cmd) {
    if (!PipeSend(vnet::F_CMD, cmd, strlen(cmd))) Log("steamnet: command '%s' not sent (no helper)", cmd);
}

static std::vector<std::string> Split(const std::string& s, char c) {
    std::vector<std::string> out;
    size_t p = 0;
    for (;;) {
        size_t q = s.find(c, p);
        out.push_back(s.substr(p, q == std::string::npos ? std::string::npos : q - p));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return out;
}

static void OnState(const std::string& text) {
    NetUiState u;
    u.helper = true;
    for (auto& line : Split(text, '\n')) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto f = Split(v, '\t');
        if (k == "steam") u.steam = v == "1";
        else if (k == "err") u.err = v;
        else if (k == "me") u.me = v;
        else if (k == "proto") u.proto = atoi(v.c_str());
        else if (k == "status") u.status = v;
        else if (k == "lobby") u.lobby = v;
        else if (k == "owner") u.owner = v == "1";
        else if (k == "type") u.type = v;
        else if (k == "lobbyname") u.lobbyName = v;
        else if (k == "vip") u.vip = v;
        else if (k == "joined") u.joined = v == "1";
        else if (k == "joinerr") u.joinErr = v;
        else if (k == "listbusy") u.listBusy = true;
        else if (k == "msg") u.msg = v;
        else if (k == "member" && f.size() >= 3) u.members.push_back({f[0], f[1], f[2] == "1"});
        else if (k == "lobbyitem" && f.size() >= 7) u.lobbies.push_back({f[0], f[1], f[2], f[3], atoi(f[4].c_str()), f[5], f[6]});
        else if (k == "friend" && f.size() >= 4) u.friends.push_back({f[0], f[1], f[2] == "1", f[3] == "1"});
    }
    IN_ADDR a{};
    uint32_t vip = !u.vip.empty() && inet_pton(AF_INET, u.vip.c_str(), &a) == 1 ? a.s_addr : 0;
    if (vip != g_vip.load()) {
        g_vip = vip;
        Log("vlan: %s", vip ? ("virtual LAN ON, own address " + u.vip + "/16").c_str() : "virtual LAN off (plain LAN)");
    }
    std::lock_guard<std::mutex> lk(g_uiMx);
    unsigned seq = g_ui.msgSeq;
    std::string keepMsg = g_ui.msg;
    g_ui = u;
    if (!u.msg.empty()) { g_ui.msgSeq = seq + 1; Log("steamnet: message: %s", u.msg.c_str()); }
    else { g_ui.msgSeq = seq; g_ui.msg = keepMsg; }
}

void NetUiSnapshot(NetUiState& out) {
    std::lock_guard<std::mutex> lk(g_uiMx);
    out = g_ui;
    out.helper = g_connected;
}

// ---------------------------------------------------------------- relays ----
static SOCKET RelayFor(uint32_t vip, uint16_t port) {
    uint64_t key = (uint64_t)vip << 16 | port;
    AcquireSRWLockShared(&g_relayLock);
    auto it = g_relays.find(key);
    SOCKET s = it != g_relays.end() ? it->second.s : INVALID_SOCKET;
    ReleaseSRWLockShared(&g_relayLock);
    if (s != INVALID_SOCKET) return s;
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int al = sizeof a;
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) || getsockname(s, reinterpret_cast<sockaddr*>(&a), &al)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    BOOL no = FALSE;
    DWORD q;
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, nullptr, 0, &q, nullptr, nullptr);
    AcquireSRWLockExclusive(&g_relayLock);
    g_relays[key] = {s, vip, port};
    g_byLocal[ntohs(a.sin_port)] = key;
    ReleaseSRWLockExclusive(&g_relayLock);
    Log("vlan: relay 127.0.0.1:%u stands for %s:%u", ntohs(a.sin_port), IpStr(vip).c_str(), port);
    return s;
}

// A packet from a member (or our own vIP) to the game's port dstPort.
static void Deliver(uint32_t srcVip, uint16_t srcPort, uint16_t dstPort, const char* d, int n) {
    SOCKET s = RelayFor(srcVip, srcPort);
    if (s == INVALID_SOCKET) return;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(dstPort);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(s, d, n, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    long k = ++g_in;
    if (k <= 8 || k == 100 || k == 1000 || k % 20000 == 0)
        Log("vlan: in #%ld %s:%u -> game port %u, %d bytes", k, IpStr(srcVip).c_str(), srcPort, dstPort, n);
    if (k <= 6) ScanIps("in", d, n, srcVip);
    if (srcPort == 45000 && k <= 40) {
        static int dumps;
        if (dumps++ < 2) HexDump("LAN answer via Steam", d, n);
    }
}

// ------------------------------------------------------------ net hooks ----
unsigned VnetLanSearches() { return g_lanSearches; }
bool VnetActive() { return g_vip.load() != 0; }
static std::atomic<uint32_t> g_identity{0};
void VnetSetIdentity(uint32_t netIp) { g_identity = netIp; }
uint32_t VnetIdentityIp() { uint32_t v = g_vip.load(); return v ? v : g_identity.load(); }
uint32_t VnetOwnIp() { return g_vip.load(); }

bool VnetSendto(SOCKET s, const char* buf, int len, const sockaddr* to, int& result) {
    uint32_t me = g_vip.load();
    if (!me || !to || to->sa_family != AF_INET || len < 0) return false;
    auto in = reinterpret_cast<const sockaddr_in*>(to);
    uint32_t dst = in->sin_addr.s_addr;
    bool lanBcast = dst == INADDR_BROADCAST;
    bool virt = vnet::IsVirtual(ntohl(dst));
    if (!lanBcast && !virt) return false;
    sockaddr_in local{};
    int ll = sizeof local;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &ll) != 0 || local.sin_port == 0) {
        // never sent on and not bound: Windows would bind it to a free port on the first real sendto;
        // do the same, so the answers of the members have a port to go to
        sockaddr_in any{};
        any.sin_family = AF_INET;
        ::bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any);
        ll = sizeof local;
        getsockname(s, reinterpret_cast<sockaddr*>(&local), &ll);
        Log("vlan: socket %u was not bound yet: bound to port %u (as Windows does on the first send)", (unsigned)s, ntohs(local.sin_port));
    }
    uint16_t srcPort = ntohs(local.sin_port), dstPort = ntohs(in->sin_port);
    if (dst == me) { // to ourselves
        Deliver(me, srcPort, dstPort, buf, len);
        result = len;
        return true;
    }
    if (lanBcast && dstPort == 45000) ++g_lanSearches;
    vnet::UdpHdr h{srcPort, dstPort, dst, 0};
    bool ok = PipeSend(vnet::F_UDP_OUT, &h, sizeof h, buf, len);
    long k = ++g_out;
    if (k <= 8 || k == 100 || k == 1000 || k % 20000 == 0)
        Log("vlan: out #%ld port %u -> %s:%u, %d bytes%s", k, srcPort, IpStr(dst).c_str(), dstPort, len, ok ? "" : " (helper gone)");
    if (k <= 6) ScanIps("out", buf, len, 0);
    if (lanBcast && g_lanToo) return false; // the real LAN gets it as well (net.cpp sends it)
    result = len;
    return true;
}

bool VnetRewriteFrom(sockaddr* from, int* fromlen) {
    if (!from || !fromlen || *fromlen < (int)sizeof(sockaddr_in) || from->sa_family != AF_INET) return false;
    auto in = reinterpret_cast<sockaddr_in*>(from);
    if (in->sin_addr.s_addr != htonl(INADDR_LOOPBACK)) return false;
    AcquireSRWLockShared(&g_relayLock);
    auto it = g_byLocal.find(ntohs(in->sin_port));
    auto r = it != g_byLocal.end() ? g_relays.find(it->second) : g_relays.end();
    bool hit = r != g_relays.end();
    if (hit) {
        in->sin_addr.s_addr = r->second.vip;
        in->sin_port = htons(r->second.port);
    }
    ReleaseSRWLockShared(&g_relayLock);
    return hit;
}

// The virtual adapter in front of the real ones (GetAdaptersInfo).
void VnetFillAdapter(IP_ADAPTER_INFO* a, IP_ADAPTER_INFO* next) {
    memset(a, 0, sizeof *a);
    a->Next = next;
    a->ComboIndex = 0x7F73;
    strcpy_s(a->AdapterName, "{52365632-5354-4541-4D4C-414E00000001}");
    strcpy_s(a->Description, "Steam virtual LAN (Rainbow Six Vegas 2 mod)");
    a->AddressLength = 6;
    uint32_t v = VnetIdentityIp();
    BYTE mac[6] = {0x02, 0x52, 0x36, 0x56, (BYTE)(ntohl(v) >> 8), (BYTE)ntohl(v)};
    memcpy(a->Address, mac, 6);
    a->Index = 0x7F73;
    a->Type = MIB_IF_TYPE_ETHERNET;
    strcpy_s(a->IpAddressList.IpAddress.String, IpStr(v).c_str());
    strcpy_s(a->IpAddressList.IpMask.String, "255.255.0.0");
    a->CurrentIpAddress = &a->IpAddressList;
    strcpy_s(a->GatewayList.IpAddress.String, "0.0.0.0");
    strcpy_s(a->GatewayList.IpMask.String, "0.0.0.0");
}

// ---------------------------------------------------------------- thread ----
static DWORD WINAPI PipeThread(LPVOID) {
    std::wstring name = L"\\\\.\\pipe\\r6v2net-" + std::to_wstring(GetCurrentProcessId());
    g_ovW.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    OVERLAPPED ovR{};
    ovR.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<char> buf(vnet::kMaxFrame + 64);
    DWORD t0 = GetTickCount();
    bool waitedLogged = false;
    for (;;) {
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (!waitedLogged && GetTickCount() - t0 > 30000) {
                waitedLogged = true;
                Log("steamnet: no helper (r6v2net.exe) after 30 s: Steam online off, plain LAN only (still waiting)");
            }
            Sleep(1000);
            continue;
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
        g_pipe = h;
        g_connected = true;
        Log("steamnet: connected to the helper (%ls)", name.c_str());
        std::string hello = "proto=" + std::to_string(vnet::kProto) + "\nmodver=" MOD_VERSION "\npid=" + std::to_string(GetCurrentProcessId());
        PipeSend(vnet::F_HELLO, hello.data(), hello.size());
        for (;;) {
            DWORD got = 0;
            ResetEvent(ovR.hEvent);
            BOOL ok = ReadFile(h, buf.data(), (DWORD)buf.size(), &got, &ovR);
            if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(h, &ovR, &got, TRUE);
            if (!ok) { Log("steamnet: helper gone (%lu): virtual LAN off, plain LAN only", GetLastError()); break; }
            if (got < 1) continue;
            uint8_t t = (uint8_t)buf[0];
            if (t == vnet::F_UDP_IN && got >= 1 + sizeof(vnet::UdpHdr)) {
                vnet::UdpHdr uh;
                memcpy(&uh, buf.data() + 1, sizeof uh);
                Deliver(uh.ip, uh.srcPort, uh.dstPort, buf.data() + 1 + sizeof uh, (int)(got - 1 - sizeof uh));
            } else if (t == vnet::F_STATE) {
                OnState(std::string(buf.data() + 1, got - 1));
            }
        }
        g_connected = false;
        g_vip = 0;
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            g_ui = NetUiState{};
        }
        std::lock_guard<std::mutex> lk(g_writeMx);
        CloseHandle(h);
        g_pipe = INVALID_HANDLE_VALUE;
        Sleep(1000);
    }
}

static int IniInt(const wchar_t* key, int def) {
    return GetPrivateProfileIntW(L"steamnet", key, def, SettingsPath().c_str());
}

void SteamNetStart() {
    g_enabled = IniInt(L"enabled", 1) != 0;
    g_lanToo = IniInt(L"lan_broadcast_in_lobby", 1) != 0;
    std::wstring v = Opt(L"R6V2MOD_STEAMNET");
    if (!v.empty()) g_enabled = v != L"0";
    v = Opt(L"R6V2MOD_STEAMNET_LANTOO");
    if (!v.empty()) g_lanToo = v != L"0";
    Log("steamnet: %s (virtual LAN protocol %u, LAN broadcasts in a lobby also to the real LAN: %d)",
        g_enabled ? "on, waiting for r6v2net.exe" : "off ([steamnet] enabled=0 / --no-steam-net)", vnet::kProto, g_lanToo);
    if (!g_enabled) return;
    HANDLE t = CreateThread(nullptr, 0, PipeThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

bool SteamNetEnabled() { return g_enabled; }

} // namespace r6v2
