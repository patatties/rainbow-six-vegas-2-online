// Steam virtual LAN, game side (steamnet.cpp) and its overlay menu (netui.cpp).
#pragma once
#include <winsock2.h>
#include <iphlpapi.h>
#include <string>
#include <vector>
#include <cstdint>

namespace r6v2 {

struct NetUiState {
    bool helper = false, steam = false, owner = false, listBusy = false;
    bool joined = false;       // in a lobby that somebody else made
    std::string joinErr;       // why the last join failed
    int proto = 0;
    std::string err, me, status, lobby, type, lobbyName, vip, msg;
    unsigned msgSeq = 0;
    struct Member { std::string vip, name; bool owner; };
    struct Lobby { std::string id, name, players, modver; int proto; std::string map, mode; };
    struct Friend { std::string sid, name; bool inApp, invited; };
    std::vector<Member> members;
    std::vector<Lobby> lobbies;
    std::vector<Friend> friends;
};

// steamnet.cpp
void SteamNetStart();
bool SteamNetEnabled();
void NetCommand(const char* cmd);
void NetUiSnapshot(NetUiState& out);
bool VnetActive();
unsigned VnetLanSearches(); // LAN searches of the game (VERSUS > LAN > JOIN A MATCH) sent into the lobby so far
uint32_t VnetOwnIp();   // network byte order, 0 = none
// sendto of the game: true = handled here (result set), false = send it for real as well/instead
bool VnetSendto(SOCKET s, const char* buf, int len, const sockaddr* to, int& result);
// recvfrom of the game: 127.0.0.1:<relay port> -> <member vIP>:<member port>
bool VnetRewriteFrom(sockaddr* from, int* fromlen);
void VnetFillAdapter(IP_ADAPTER_INFO* a, IP_ADAPTER_INFO* next);
// test hook (dedicated server on this PC, see core.cpp): an own address shown without a lobby
void VnetSetIdentity(uint32_t netIp);
uint32_t VnetIdentityIp();   // own vIP, else the test identity, else 0

// netui.cpp
void NetUiInit();
void NetUiDraw(void* d3dDevice, int bbW, int bbH);   // from Present
bool NetUiOpen();
void NetUiDevLost();
void NetUiDevReset();
void NetUiToggle();     // test hook (devtools "netui")
void NetUiKey(int vk);  // test hook (devtools "netkey")

} // namespace r6v2
