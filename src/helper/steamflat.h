// Minimal declarations for Valve's steam_api.dll flat API (32-bit redistributable, loaded at run time).
// Written for this mod (no SDK headers used); names and interface versions checked against the export
// table of the shipped steam_api.dll (SteamUser_v023, SteamFriends_v017, SteamMatchmaking_v009,
// SteamNetworkingMessages_SteamAPI_v002, SteamUtils_v010). Own code, MIT licence.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>

namespace steam {

#define SAPI __cdecl
using u64 = uint64_t;

// callback ids (k_iCallback)
enum : int {
    CB_GameLobbyJoinRequested = 333,       // GameLobbyJoinRequested_t { CSteamID lobby; CSteamID friend; }
    CB_GameRichPresenceJoinRequested = 337, // { CSteamID friend; char connect[256]; }
    CB_LobbyEnter = 504,                   // LobbyEnter_t { u64 lobby; u32 perms; bool locked; u32 response; }
    CB_LobbyDataUpdate = 505,              // { u64 lobby; u64 member; u8 success; }
    CB_LobbyChatUpdate = 506,              // { u64 lobby; u64 changed; u64 by; u32 state; }
    CB_LobbyMatchList = 510,               // { u32 count; }
    CB_LobbyKicked = 512,
    CB_LobbyCreated = 513,                 // { EResult result; u64 lobby; }
    CB_SteamAPICallCompleted = 703,        // { u64 call; int callback; u32 param; }
    CB_SessionRequest = 1251,              // SteamNetworkingMessagesSessionRequest_t { identity }
    CB_SessionFailed = 1252,               // SteamNetworkingMessagesSessionFailed_t { SteamNetConnectionInfo_t }
};

struct CallbackMsg { int32_t user; int32_t id; uint8_t* param; int32_t size; };

// SteamNetworkingIdentity (136 bytes; type 16 = SteamID)
struct Identity { int32_t type; int32_t size; union { u64 sid; uint8_t raw[128]; } u; };
static_assert(sizeof(Identity) == 136, "SteamNetworkingIdentity size");
constexpr int32_t kIdentitySteamID = 16;

// SteamNetworkingMessage_t, start only. The 32-bit steam_api lays it out with 4-byte packing:
// the peer identity is at offset 12.
#pragma pack(push, 4)
struct NetMessage { void* data; int32_t size; uint32_t conn; Identity peer; };
#pragma pack(pop)
static_assert(offsetof(NetMessage, peer) == 12, "SteamNetworkingMessage_t layout (32-bit)");

struct FriendGameInfo { u64 game; uint32_t ip; uint16_t port, qport; u64 lobby; };
static_assert(offsetof(FriendGameInfo, lobby) == 16, "FriendGameInfo_t layout");

// send flags
constexpr int kSendUnreliable = 0, kSendNoNagle = 1, kSendReliable = 8, kSendAutoRestart = 32;
// lobby types
constexpr int kLobbyFriendsOnly = 1, kLobbyPublic = 2;

struct Api {
    HMODULE dll = nullptr;
    int (SAPI* InitFlat)(char* err1024) = nullptr;
    void (SAPI* Shutdown)() = nullptr;
    bool (SAPI* IsSteamRunning)() = nullptr;
    int32_t (SAPI* GetHSteamPipe)() = nullptr;
    void (SAPI* MDInit)() = nullptr;
    void (SAPI* MDRunFrame)(int32_t) = nullptr;
    bool (SAPI* MDNext)(int32_t, CallbackMsg*) = nullptr;
    void (SAPI* MDFree)(int32_t) = nullptr;
    bool (SAPI* MDCallResult)(int32_t, u64, void*, int, int, bool*) = nullptr;

    void* (SAPI* User)() = nullptr;
    u64 (SAPI* GetSteamID)(void*) = nullptr;
    void* (SAPI* Friends)() = nullptr;
    const char* (SAPI* PersonaName)(void*) = nullptr;
    int (SAPI* FriendCount)(void*, int) = nullptr;
    u64 (SAPI* FriendByIndex)(void*, int, int) = nullptr;
    int (SAPI* FriendState)(void*, u64) = nullptr;
    const char* (SAPI* FriendName)(void*, u64) = nullptr;
    bool (SAPI* FriendGamePlayed)(void*, u64, FriendGameInfo*) = nullptr;
    bool (SAPI* SetRichPresence)(void*, const char*, const char*) = nullptr;
    void (SAPI* ClearRichPresence)(void*) = nullptr;
    void (SAPI* InviteDialog)(void*, u64) = nullptr;

    void* (SAPI* MM)() = nullptr;
    u64 (SAPI* CreateLobby)(void*, int, int) = nullptr;
    u64 (SAPI* JoinLobby)(void*, u64) = nullptr;
    void (SAPI* LeaveLobby)(void*, u64) = nullptr;
    bool (SAPI* InviteUserToLobby)(void*, u64, u64) = nullptr;
    bool (SAPI* SetLobbyData)(void*, u64, const char*, const char*) = nullptr;
    const char* (SAPI* GetLobbyData)(void*, u64, const char*) = nullptr;
    bool (SAPI* DeleteLobbyData)(void*, u64, const char*) = nullptr;
    bool (SAPI* RequestLobbyData)(void*, u64) = nullptr;
    int (SAPI* NumMembers)(void*, u64) = nullptr;
    u64 (SAPI* MemberByIndex)(void*, u64, int) = nullptr;
    int (SAPI* MemberLimit)(void*, u64) = nullptr;
    u64 (SAPI* LobbyOwner)(void*, u64) = nullptr;
    void (SAPI* AddStringFilter)(void*, const char*, const char*, int) = nullptr;
    void (SAPI* AddDistanceFilter)(void*, int) = nullptr;
    void (SAPI* AddResultCountFilter)(void*, int) = nullptr;
    u64 (SAPI* RequestLobbyList)(void*) = nullptr;
    u64 (SAPI* LobbyByIndex)(void*, int) = nullptr;

    void* (SAPI* NM)() = nullptr;
    int (SAPI* SendMessageToUser)(void*, const Identity*, const void*, uint32_t, int, int) = nullptr;
    int (SAPI* ReceiveMessages)(void*, int, NetMessage**, int) = nullptr;
    bool (SAPI* AcceptSession)(void*, const Identity*) = nullptr;
    bool (SAPI* CloseSession)(void*, const Identity*) = nullptr;
    void (SAPI* Release)(NetMessage*) = nullptr;

    void* (SAPI* Utils)() = nullptr;
    uint32_t (SAPI* GetAppID)(void*) = nullptr;
    void* (SAPI* NU)() = nullptr;
    void (SAPI* InitRelay)(void*) = nullptr;
    void (SAPI* SetDebugOutput)(void*, int, void(__cdecl*)(int, const char*)) = nullptr;
};

// Loads steam_api.dll and resolves every function; `missing` gets the first missing export.
inline bool Load(Api& a, const wchar_t* path, const char*& missing) {
    a.dll = LoadLibraryW(path);
    if (!a.dll) { missing = "steam_api.dll"; return false; }
    missing = nullptr;
#define R(f, n) if (!(*reinterpret_cast<FARPROC*>(&a.f) = GetProcAddress(a.dll, n)) && !missing) missing = n;
    R(InitFlat, "SteamAPI_InitFlat") R(Shutdown, "SteamAPI_Shutdown") R(IsSteamRunning, "SteamAPI_IsSteamRunning")
    R(GetHSteamPipe, "SteamAPI_GetHSteamPipe") R(MDInit, "SteamAPI_ManualDispatch_Init")
    R(MDRunFrame, "SteamAPI_ManualDispatch_RunFrame") R(MDNext, "SteamAPI_ManualDispatch_GetNextCallback")
    R(MDFree, "SteamAPI_ManualDispatch_FreeLastCallback") R(MDCallResult, "SteamAPI_ManualDispatch_GetAPICallResult")
    R(User, "SteamAPI_SteamUser_v023") R(GetSteamID, "SteamAPI_ISteamUser_GetSteamID")
    R(Friends, "SteamAPI_SteamFriends_v017") R(PersonaName, "SteamAPI_ISteamFriends_GetPersonaName")
    R(FriendCount, "SteamAPI_ISteamFriends_GetFriendCount") R(FriendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex")
    R(FriendState, "SteamAPI_ISteamFriends_GetFriendPersonaState") R(FriendName, "SteamAPI_ISteamFriends_GetFriendPersonaName")
    R(FriendGamePlayed, "SteamAPI_ISteamFriends_GetFriendGamePlayed")
    R(SetRichPresence, "SteamAPI_ISteamFriends_SetRichPresence") R(ClearRichPresence, "SteamAPI_ISteamFriends_ClearRichPresence")
    R(InviteDialog, "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog")
    R(MM, "SteamAPI_SteamMatchmaking_v009") R(CreateLobby, "SteamAPI_ISteamMatchmaking_CreateLobby")
    R(JoinLobby, "SteamAPI_ISteamMatchmaking_JoinLobby") R(LeaveLobby, "SteamAPI_ISteamMatchmaking_LeaveLobby")
    R(InviteUserToLobby, "SteamAPI_ISteamMatchmaking_InviteUserToLobby")
    R(SetLobbyData, "SteamAPI_ISteamMatchmaking_SetLobbyData") R(GetLobbyData, "SteamAPI_ISteamMatchmaking_GetLobbyData")
    R(DeleteLobbyData, "SteamAPI_ISteamMatchmaking_DeleteLobbyData") R(RequestLobbyData, "SteamAPI_ISteamMatchmaking_RequestLobbyData")
    R(NumMembers, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers") R(MemberByIndex, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex")
    R(MemberLimit, "SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit") R(LobbyOwner, "SteamAPI_ISteamMatchmaking_GetLobbyOwner")
    R(AddStringFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter")
    R(AddDistanceFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter")
    R(AddResultCountFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter")
    R(RequestLobbyList, "SteamAPI_ISteamMatchmaking_RequestLobbyList") R(LobbyByIndex, "SteamAPI_ISteamMatchmaking_GetLobbyByIndex")
    R(NM, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002")
    R(SendMessageToUser, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser")
    R(ReceiveMessages, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel")
    R(AcceptSession, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser")
    R(CloseSession, "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser")
    R(Release, "SteamAPI_SteamNetworkingMessage_t_Release")
    R(Utils, "SteamAPI_SteamUtils_v010") R(GetAppID, "SteamAPI_ISteamUtils_GetAppID")
    R(NU, "SteamAPI_SteamNetworkingUtils_SteamAPI_v004") R(InitRelay, "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess")
    R(SetDebugOutput, "SteamAPI_ISteamNetworkingUtils_SetDebugOutputFunction")
#undef R
    return missing == nullptr;
}

inline Identity IdOf(u64 sid) {
    Identity id{};
    id.type = kIdentitySteamID;
    id.size = 8;
    id.u.sid = sid;
    return id;
}

} // namespace steam
