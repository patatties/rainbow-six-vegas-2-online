// LAN network layer (fase 6, milestone A).
//
// The game imports WSOCK32 by ordinal (socket, bind, sendto, recvfrom, select, connect, ...) and
// IPHLPAPI!GetAdaptersInfo. LAN games are found with a UDP broadcast to 255.255.255.255. Windows
// sends such a "limited" broadcast on ONE interface only (the one with the best route), so with a
// VPN/virtual adapter (Hyper-V, VirtualBox, ZeroTier, ...) the query often leaves on the wrong one.
//
// What this file does (only in the game process, only with a matching exe hash):
//  - net log ([net] log=1, or always in --test): sockets, binds, broadcasts, peers (rate limited);
//  - LAN broadcast fix ([net] broadcast_fix=1, default): a sendto to 255.255.255.255 is sent as the
//    game asked AND to the directed broadcast address of every other IPv4 adapter that is up;
//  - optional loopback copy ([net] broadcast_loopback=1, default off): also to 127.0.0.1, for a
//    dedicated server on the same PC when the OS does not loop the broadcast back.
// Without the fix the game behaves exactly as vanilla.
//
// Steam virtual LAN (milestone B, steamnet.cpp): while in a Steam lobby the same hooks get a "virtual"
// path: UDP to 10.73.x.y / 10.73.255.255 and LAN broadcasts go to the lobby members over Steam,
// recvfrom shows packets from members with their virtual source address, GetAdaptersInfo and
// gethostbyname(<own host>) put the virtual address first. UDP connect() to a virtual address is
// emulated (send() goes the virtual way); TCP to a virtual address is not tunnelled (logged, refused).
// Optional: [net] block_dead_servers=1 refuses connects to the shut-down Ubisoft/DemonWare servers
// (216.98.50.0/24) at once instead of waiting for the timeout (logged).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include "../common/vnet.h"
#include <map>
#include <mutex>
#include <vector>

namespace r6v2 {

using socket_t = SOCKET(WINAPI*)(int, int, int);
using bind_t = int(WINAPI*)(SOCKET, const sockaddr*, int);
using sendto_t = int(WINAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using recvfrom_t = int(WINAPI*)(SOCKET, char*, int, int, sockaddr*, int*);
using connect_t = int(WINAPI*)(SOCKET, const sockaddr*, int);
using listen_t = int(WINAPI*)(SOCKET, int);
using accept_t = SOCKET(WINAPI*)(SOCKET, sockaddr*, int*);
using closesocket_t = int(WINAPI*)(SOCKET);
using setsockopt_t = int(WINAPI*)(SOCKET, int, int, const char*, int);
using GetAdaptersInfo_t = ULONG(WINAPI*)(PIP_ADAPTER_INFO, PULONG);
using gethostbyname_t = hostent*(WINAPI*)(const char*);
using gethostname_t = int(WINAPI*)(char*, int);
using send_t = int(WINAPI*)(SOCKET, const char*, int, int);

static socket_t o_socket;
static bind_t o_bind;
static sendto_t o_sendto;
static recvfrom_t o_recvfrom;
static connect_t o_connect;
static listen_t o_listen;
static accept_t o_accept;
static closesocket_t o_closesocket;
static setsockopt_t o_setsockopt;
static GetAdaptersInfo_t o_GetAdaptersInfo;
static gethostbyname_t o_gethostbyname;
static gethostname_t o_gethostname;
static send_t o_send;

static bool g_blockDead = false;
static bool g_hostRealToo = false;   // [steamnet] host_real_addresses: also the real addresses after the virtual one
static std::map<SOCKET, sockaddr_in> g_vconn; // UDP sockets "connected" to a virtual address

static bool g_netLog = false, g_bcastFix = true, g_bcastLoop = false;
static std::mutex g_mx;
static std::map<unsigned long long, unsigned> g_sendCount, g_recvCount; // (ip<<16|port) -> packets

static void Addr(const sockaddr* sa, char* out, size_t n) {
    if (!sa || sa->sa_family != AF_INET) { strncpy_s(out, n, "?", _TRUNCATE); return; }
    auto in = reinterpret_cast<const sockaddr_in*>(sa);
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&in->sin_addr.s_addr);
    _snprintf_s(out, n, _TRUNCATE, "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], ntohs(in->sin_port));
}

static unsigned LocalPort(SOCKET s) {
    sockaddr_in a{};
    int l = sizeof a;
    return getsockname(s, reinterpret_cast<sockaddr*>(&a), &l) == 0 ? ntohs(a.sin_port) : 0;
}

// Log the 1st, 2nd, 3rd, 10th, 100th, ... packet per peer.
static bool Count(std::map<unsigned long long, unsigned>& m, const sockaddr* sa, unsigned& n) {
    if (!sa || sa->sa_family != AF_INET) return false;
    auto in = reinterpret_cast<const sockaddr_in*>(sa);
    unsigned long long k = (unsigned long long)in->sin_addr.s_addr << 16 | in->sin_port;
    std::lock_guard<std::mutex> lk(g_mx);
    n = ++m[k];
    return n <= 3 || n == 10 || n == 100 || n == 1000 || n % 10000 == 0;
}

// ------------------------------------------------------ broadcast targets ----
struct Bcast { ULONG addr; DWORD ifIndex; };
static std::vector<Bcast> g_targets;
static DWORD g_targetsAt = 0;

static void RefreshTargets() {
    DWORD now = GetTickCount();
    if (g_targetsAt && now - g_targetsAt < 30000) return;
    g_targetsAt = now;
    std::vector<Bcast> t;
    DWORD best = 0;
    GetBestInterface(INADDR_BROADCAST, &best); // the interface Windows uses for 255.255.255.255
    ULONG size = 0;
    GetIpAddrTable(nullptr, &size, FALSE);
    std::vector<BYTE> buf(size ? size : 1);
    auto tab = reinterpret_cast<MIB_IPADDRTABLE*>(buf.data());
    if (size && GetIpAddrTable(tab, &size, FALSE) == NO_ERROR) {
        for (DWORD i = 0; i < tab->dwNumEntries; ++i) {
            const auto& r = tab->table[i];
            ULONG ip = r.dwAddr, mask = r.dwMask;
            if (!ip || (ntohl(ip) >> 24) == 127 || mask == 0xFFFFFFFF || (r.wType & MIB_IPADDR_DISCONNECTED)) continue;
            ULONG bc = (ip & mask) | ~mask;
            char a[32];
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = bc;
            Addr(reinterpret_cast<sockaddr*>(&sa), a, sizeof a);
            bool primary = r.dwIndex == best;
            if (g_targets.empty() && g_netLog)
                Log("net: adapter if %lu: broadcast %s%s", r.dwIndex, a, primary ? " (Windows' broadcast interface: already reached)" : "");
            if (!primary) t.push_back({bc, r.dwIndex});
        }
    }
    g_targets.swap(t);
}

// ------------------------------------------------------------------ hooks ----
static SOCKET WINAPI h_socket(int af, int type, int proto) {
    SOCKET s = o_socket(af, type, proto);
    if (g_netLog) Log("net: socket %u af %d %s proto %d", (unsigned)s, af, type == SOCK_DGRAM ? "UDP" : type == SOCK_STREAM ? "TCP" : "?", proto);
    return s;
}

static int WINAPI h_bind(SOCKET s, const sockaddr* sa, int len) {
    int r = o_bind(s, sa, len);
    if (g_netLog) {
        char a[32];
        Addr(sa, a, sizeof a);
        Log("net: bind %u %s -> %d (err %d), local port %u", (unsigned)s, a, r, r ? WSAGetLastError() : 0, LocalPort(s));
    }
    return r;
}

static int WINAPI h_setsockopt(SOCKET s, int level, int name, const char* v, int len) {
    int r = o_setsockopt(s, level, name, v, len);
    if (g_netLog && level == SOL_SOCKET && name == SO_BROADCAST)
        Log("net: socket %u SO_BROADCAST=%d -> %d", (unsigned)s, v && len >= 1 ? *v : -1, r);
    return r;
}

static int WINAPI h_sendto(SOCKET s, const char* buf, int len, int fl, const sockaddr* to, int tolen) {
    int vr = 0;
    if (VnetActive() && VnetSendto(s, buf, len, to, vr)) return vr; // to lobby members only
    if (to && to->sa_family == AF_INET && vnet::IsVirtual(ntohl(reinterpret_cast<const sockaddr_in*>(to)->sin_addr.s_addr))) {
        static int logged;   // virtual address while not in a lobby: never onto the real network
        if (logged++ < 5) Log("net: sendto to a virtual address without a Steam lobby: dropped");
        return len;
    }
    int r = o_sendto(s, buf, len, fl, to, tolen);
    bool bcast = to && to->sa_family == AF_INET &&
                 reinterpret_cast<const sockaddr_in*>(to)->sin_addr.s_addr == INADDR_BROADCAST;
    unsigned n;
    if (g_netLog && Count(g_sendCount, to, n)) {
        char a[32];
        Addr(to, a, sizeof a);
        Log("net: sendto #%u %s %d bytes from port %u -> %d%s", n, a, len, LocalPort(s), r, bcast ? " (broadcast)" : "");
    }
    if (bcast && r >= 0 && (g_bcastFix || g_bcastLoop)) {
        sockaddr_in t = *reinterpret_cast<const sockaddr_in*>(to);
        std::vector<Bcast> targets;
        if (g_bcastFix) {
            std::lock_guard<std::mutex> lk(g_mx);
            RefreshTargets();
            targets = g_targets;
        }
        if (g_bcastLoop) targets.push_back({htonl(INADDR_LOOPBACK), 0});
        for (auto& b : targets) {
            t.sin_addr.s_addr = b.addr;
            int r2 = o_sendto(s, buf, len, fl, reinterpret_cast<sockaddr*>(&t), sizeof t);
            if (g_netLog && n <= 3) {
                char a[32];
                Addr(reinterpret_cast<sockaddr*>(&t), a, sizeof a);
                Log("net:   broadcast copy -> %s: %d", a, r2);
            }
        }
    }
    return r;
}

static int WINAPI h_recvfrom(SOCKET s, char* buf, int len, int fl, sockaddr* from, int* fromlen) {
    int r = o_recvfrom(s, buf, len, fl, from, fromlen);
    if (r >= 0) VnetRewriteFrom(from, fromlen); // relay 127.0.0.1:<port> -> member vIP:port
    unsigned n;
    if (g_netLog && r > 0 && Count(g_recvCount, from, n)) {
        char a[32];
        Addr(from, a, sizeof a);
        Log("net: recvfrom #%u %s %d bytes on port %u", n, a, r, LocalPort(s));
    }
    return r;
}

static int WINAPI h_connect(SOCKET s, const sockaddr* sa, int len) {
    if (sa && sa->sa_family == AF_INET && len >= (int)sizeof(sockaddr_in)) {
        auto in = reinterpret_cast<const sockaddr_in*>(sa);
        uint32_t ip = ntohl(in->sin_addr.s_addr);
        char a[32];
        Addr(sa, a, sizeof a);
        if (vnet::IsVirtual(ip)) {
            int type = 0, tl = sizeof type;
            getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &tl);
            if (type == SOCK_DGRAM && VnetActive()) {
                std::lock_guard<std::mutex> lk(g_mx);
                g_vconn[s] = *in;
                Log("net: UDP socket %u connected to virtual %s (emulated)", (unsigned)s, a);
                return 0;
            }
            Log("net: TCP connect %u to virtual %s: not tunnelled over Steam (refused)", (unsigned)s, a);
            WSASetLastError(WSAECONNREFUSED);
            return SOCKET_ERROR;
        }
        if (g_blockDead && (ip >> 8) == 0xD86232 /*216.98.50.x*/) {
            Log("net: connect %u %s: shut-down Ubisoft/DemonWare server, refused at once ([net] block_dead_servers=1)", (unsigned)s, a);
            WSASetLastError(WSAECONNREFUSED);
            return SOCKET_ERROR;
        }
    }
    int r = o_connect(s, sa, len);
    if (g_netLog) {
        char a[32];
        Addr(sa, a, sizeof a);
        Log("net: connect %u %s -> %d (err %d)", (unsigned)s, a, r, r ? WSAGetLastError() : 0);
    }
    return r;
}

static int WINAPI h_listen(SOCKET s, int backlog) {
    int r = o_listen(s, backlog);
    if (g_netLog) Log("net: listen %u port %u -> %d", (unsigned)s, LocalPort(s), r);
    return r;
}

static SOCKET WINAPI h_accept(SOCKET s, sockaddr* sa, int* len) {
    SOCKET r = o_accept(s, sa, len);
    if (g_netLog && r != INVALID_SOCKET) {
        char a[32];
        Addr(sa, a, sizeof a);
        Log("net: accept %u from %s -> %u", (unsigned)s, a, (unsigned)r);
    }
    return r;
}

static int WINAPI h_send(SOCKET s, const char* buf, int len, int fl) {
    sockaddr_in to{};
    bool v = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_vconn.find(s);
        if (it != g_vconn.end()) { to = it->second; v = true; }
    }
    int vr = 0;
    if (v && VnetSendto(s, buf, len, reinterpret_cast<sockaddr*>(&to), vr)) return vr;
    if (v) return len;
    return o_send(s, buf, len, fl);
}

static int WINAPI h_closesocket(SOCKET s) {
    if (g_netLog) Log("net: closesocket %u (port %u)", (unsigned)s, LocalPort(s));
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_vconn.erase(s);
    }
    return o_closesocket(s);
}

static ULONG WINAPI h_GetAdaptersInfo(PIP_ADAPTER_INFO info, PULONG size) {
    if (VnetIdentityIp() && size) {
        // virtual adapter only (like gethostbyname, see there); with [steamnet] host_real_addresses=1 the real
        // ones behind it (written straight after it in the caller's buffer)
        const ULONG one = sizeof(IP_ADAPTER_INFO);
        ULONG rest = *size > one ? *size - one : 0;
        if (!g_hostRealToo) {
            if (!info || *size < one) { *size = one; return ERROR_BUFFER_OVERFLOW; }
            VnetFillAdapter(info, nullptr);
            if (g_netLog) { static int lg; if (lg++ < 5) Log("net: GetAdaptersInfo (Steam LAN): only %s ip %s", info->Description, info->IpAddressList.IpAddress.String); }
            return ERROR_SUCCESS;
        }
        ULONG r = o_GetAdaptersInfo(info && rest ? reinterpret_cast<PIP_ADAPTER_INFO>(reinterpret_cast<BYTE*>(info) + one) : nullptr, &rest);
        if (r == ERROR_BUFFER_OVERFLOW || (r == ERROR_SUCCESS && (!info || *size < one))) {
            *size = rest + one;
            return ERROR_BUFFER_OVERFLOW;
        }
        if (r != ERROR_SUCCESS && r != ERROR_NO_DATA) return r;
        if (!info || *size < one) { *size = (r == ERROR_SUCCESS ? rest : 0) + one; return ERROR_BUFFER_OVERFLOW; }
        VnetFillAdapter(info, r == ERROR_SUCCESS ? reinterpret_cast<PIP_ADAPTER_INFO>(reinterpret_cast<BYTE*>(info) + one) : nullptr);
        if (g_netLog) {
            static int logged;
            if (logged++ < 10)
                for (auto a = info; a; a = a->Next)
                    Log("net: GetAdaptersInfo (Steam LAN): %s ip %s mask %s", a->Description, a->IpAddressList.IpAddress.String,
                        a->IpAddressList.IpMask.String);
        }
        return ERROR_SUCCESS;
    }
    ULONG r = o_GetAdaptersInfo(info, size);
    if (g_netLog && r == ERROR_SUCCESS && info) {
        for (auto a = info; a; a = a->Next)
            Log("net: GetAdaptersInfo: %s ip %s mask %s gw %s", a->Description, a->IpAddressList.IpAddress.String,
                a->IpAddressList.IpMask.String, a->GatewayList.IpAddress.String);
    }
    return r;
}

static hostent* WINAPI h_gethostbyname(const char* name) {
    hostent* r = o_gethostbyname(name);
    char own[256] = "";
    if (VnetIdentityIp() && r && r->h_addrtype == AF_INET && name && ::gethostname(own, sizeof own) == 0 && _stricmp(name, own) == 0) {
        // own host name: only the virtual address (per thread, like Winsock's own hostent). The game puts the
        // addresses of this list into its LAN answers and clients try all of them; a real LAN address there
        // could reach a wrong PC on the other side, and on one PC it bypasses the virtual LAN.
        thread_local hostent h;
        thread_local char* list[17];
        thread_local uint32_t addrs[17];
        thread_local char hname[256];
        strcpy_s(hname, name);
        int n = 0;
        addrs[n] = VnetIdentityIp();
        list[n] = reinterpret_cast<char*>(&addrs[n]);
        ++n;
        for (int i = 0; g_hostRealToo && r->h_addr_list[i] && n < 16; ++i, ++n) {
            memcpy(&addrs[n], r->h_addr_list[i], 4);
            list[n] = reinterpret_cast<char*>(&addrs[n]);
        }
        list[n] = nullptr;
        h.h_name = hname;
        h.h_aliases = r->h_aliases;
        h.h_addrtype = AF_INET;
        h.h_length = 4;
        h.h_addr_list = list;
        static int logged;
        if (logged++ < 5) Log("net: gethostbyname(%s): %s", name, g_hostRealToo ? "virtual address first" : "virtual address only");
        return &h;
    }
    if (g_netLog) {
        char a[32] = "-";
        if (r && r->h_addr_list && r->h_addr_list[0]) {
            const unsigned char* b = reinterpret_cast<const unsigned char*>(r->h_addr_list[0]);
            _snprintf_s(a, sizeof a, _TRUNCATE, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        }
        Log("net: gethostbyname(%s) -> %s%s", name ? name : "(null)", a, r ? "" : " (failed)");
    }
    return r;
}

static int WINAPI h_gethostname(char* name, int len) {
    int r = o_gethostname(name, len);
    if (g_netLog) Log("net: gethostname -> %d %s", r, r == 0 && name ? name : "");
    return r;
}

template <typename T>
static bool NetHook(const char* dll, const char* fn, T hook, T& orig) {
    void* prev = PatchIat(GetModuleHandleW(nullptr), dll, fn, reinterpret_cast<void*>(hook));
    if (prev) orig = reinterpret_cast<T>(prev);
    return prev != nullptr;
}

static int IniInt(const wchar_t* key, int def) {
    return GetPrivateProfileIntW(L"net", key, def, SettingsPath().c_str());
}

void InstallNetHooks(bool game) {
    // ws2_32 must be loaded for the by-address match of the ordinal imports (wsock32 forwards to it).
    LoadLibraryW(L"ws2_32.dll");
    LoadLibraryW(L"wsock32.dll");
    g_netLog = IniInt(L"log", 0) != 0 || g.test;
    g_bcastFix = IniInt(L"broadcast_fix", 1) != 0;
    g_bcastLoop = IniInt(L"broadcast_loopback", 0) != 0;
    std::wstring v = Opt(L"R6V2MOD_NETLOG");
    if (!v.empty()) g_netLog = v != L"0";
    v = Opt(L"R6V2MOD_BCASTFIX");
    if (!v.empty()) g_bcastFix = v != L"0";
    v = Opt(L"R6V2MOD_BCASTLOOP");
    if (!v.empty()) g_bcastLoop = v != L"0";
    g_hostRealToo = GetPrivateProfileIntW(L"steamnet", L"host_real_addresses", 0, SettingsPath().c_str()) != 0;
    g_blockDead = IniInt(L"block_dead_servers", 0) != 0;
    v = Opt(L"R6V2MOD_BLOCKDEAD");
    if (!v.empty()) g_blockDead = v != L"0";

    int n = 0;
    n += NetHook("WSOCK32.dll", "socket", h_socket, o_socket);
    n += NetHook("WSOCK32.dll", "bind", h_bind, o_bind);
    n += NetHook("WSOCK32.dll", "sendto", h_sendto, o_sendto);
    n += NetHook("WSOCK32.dll", "recvfrom", h_recvfrom, o_recvfrom);
    n += NetHook("WSOCK32.dll", "connect", h_connect, o_connect);
    n += NetHook("WSOCK32.dll", "listen", h_listen, o_listen);
    n += NetHook("WSOCK32.dll", "accept", h_accept, o_accept);
    n += NetHook("WSOCK32.dll", "closesocket", h_closesocket, o_closesocket);
    n += NetHook("WSOCK32.dll", "setsockopt", h_setsockopt, o_setsockopt);
    n += NetHook("WSOCK32.dll", "gethostbyname", h_gethostbyname, o_gethostbyname);
    n += NetHook("WSOCK32.dll", "gethostname", h_gethostname, o_gethostname);
    n += NetHook("WSOCK32.dll", "send", h_send, o_send);
    n += NetHook("IPHLPAPI.DLL", "GetAdaptersInfo", h_GetAdaptersInfo, o_GetAdaptersInfo);
    Log("net: %d/13 hooks installed; log=%d broadcast_fix=%d broadcast_loopback=%d block_dead_servers=%d", n, g_netLog, g_bcastFix,
        g_bcastLoop, g_blockDead);
    if (!game) return; // dedicated server test identity (core.cpp): no Steam helper, no menu
    SteamNetStart();
    NetUiInit();
}

} // namespace r6v2
