// "STEAM ONLINE" menu of the mod (fase 6, milestone B). Own code, MIT licence.
//
// Drawn by the mod in Present, in the style of the game's own menus (dark translucent panels, light
// capitals, grey selection bar). Opened with a hotkey ([steamnet] hotkey, default F8): the game's own
// VERSUS > ONLINE entry only asks for a Ubisoft sign-in that no longer exists and has no hook point.
// While open it takes the keyboard (Up/Down, Enter, Esc/Backspace) from the game; mouse input to the
// game is dropped. All Steam work is done by the helper (steamnet.cpp / r6v2net.exe).
#include <winsock2.h>
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include "d3dxfont.h"
#include <d3d9.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace r6v2 {

static std::atomic<bool> g_open{false};
static int g_hotkey = VK_F8;
static WNDPROC g_oldProc = nullptr;
static HWND g_subclassed = nullptr;
static std::mutex g_keyMx;
static std::vector<int> g_keys;

enum Screen { S_MAIN, S_BROWSER, S_FRIENDS };
static Screen g_screen = S_MAIN;
static int g_sel = 0, g_scroll = 0;
static unsigned g_seenMsg = 0;
static std::wstring g_note;     // message shown in the footer
static DWORD g_noteAt = 0;

static ID3DXFontMin *g_fTitle = nullptr, *g_fItem = nullptr, *g_fSmall = nullptr;
static int g_fontH = 0;

bool NetUiOpen() { return g_open; }

static std::wstring W(const std::string& s) { return Widen(s); }
static std::wstring Upper(std::wstring s) {
    if (!s.empty()) CharUpperBuffW(&s[0], (DWORD)s.size());
    return s;
}

// ------------------------------------------------------------------ input ----
static LRESULT CALLBACK UiWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
        bool repeat = (l & 0x40000000) != 0;
        if ((int)w == g_hotkey) {
            if (!repeat) { std::lock_guard<std::mutex> lk(g_keyMx); g_keys.push_back(-1); }
            return 0;
        }
        if (g_open) {
            std::lock_guard<std::mutex> lk(g_keyMx);
            g_keys.push_back((int)w);
            return 0;
        }
    }
    if (g_open && (m == WM_KEYUP || m == WM_SYSKEYUP || m == WM_CHAR || m == WM_SYSCHAR || m == WM_LBUTTONDOWN ||
                   m == WM_LBUTTONUP || m == WM_RBUTTONDOWN || m == WM_RBUTTONUP || m == WM_MOUSEWHEEL))
        return 0;
    if (g_open == false && (m == WM_KEYUP) && (int)w == g_hotkey) return 0;
    return CallWindowProcW(g_oldProc, h, m, w, l);
}

static void Subclass() {
    HWND h = g.mainWnd;
    if (!h) return;
    WNDPROC cur = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(h, GWLP_WNDPROC));
    if (h == g_subclassed && cur == UiWndProc) return;
    g_oldProc = cur;
    SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(UiWndProc));
    if (h != g_subclassed) Log("netui: keyboard hook on the game window %p (hotkey VK %d)", h, g_hotkey);
    else Log("netui: window procedure had been replaced, hook re-applied");
    g_subclassed = h;
}

void NetUiToggle() { std::lock_guard<std::mutex> lk(g_keyMx); g_keys.push_back(-1); }
void NetUiKey(int vk) { std::lock_guard<std::mutex> lk(g_keyMx); g_keys.push_back(vk); }

// --------------------------------------------------------------- the menu ----
struct Item { std::wstring label, right; bool enabled; std::string cmd; int action; };
enum { A_NONE, A_CLOSE, A_BACK, A_BROWSER, A_FRIENDS, A_REFRESH_LIST, A_REFRESH_FRIENDS };

static void Note(const std::wstring& s) { g_note = s; g_noteAt = GetTickCount(); }

static std::vector<Item> BuildItems(const NetUiState& u) {
    std::vector<Item> it;
    if (g_screen == S_MAIN) {
        bool ok = u.helper && u.steam;
        bool in = !u.lobby.empty();
        it.push_back({L"HOST MATCH  -  PUBLIC", L"", ok, "host public", A_NONE});
        it.push_back({L"HOST MATCH  -  FRIENDS ONLY", L"", ok, "host friends", A_NONE});
        it.push_back({L"FIND MATCHES", L"", ok, "", A_BROWSER});
        it.push_back({L"INVITE FRIENDS", L"", ok && in, "", A_FRIENDS});
        it.push_back({L"LEAVE LOBBY", L"", in, "leave", A_NONE});
        it.push_back({L"CLOSE", L"", true, "", A_CLOSE});
    } else if (g_screen == S_BROWSER) {
        for (auto& l : u.lobbies) {
            bool same = l.proto == u.proto;
            std::wstring right = W(l.players) + L"      " + (same ? L"MOD V" + Upper(W(l.modver)) : L"UPDATE THE MOD");
            std::wstring host = Upper(W(l.name));
            if (host.find_first_not_of(L' ') == std::wstring::npos) host = L"UNKNOWN"; // helper sends a name; never an empty row
            Item i{host, right, same, "join " + l.id, A_NONE};
            if (l.id == u.lobby) i.right = W(l.players) + L"      (YOUR LOBBY)";
            it.push_back(i);
        }
        it.push_back({u.listBusy ? L"SEARCHING..." : L"REFRESH", L"", !u.listBusy, "", A_REFRESH_LIST});
        it.push_back({L"BACK", L"", true, "", A_BACK});
    } else {
        for (auto& f : u.friends)
            it.push_back({Upper(W(f.name)), f.invited ? L"INVITED" : f.inApp ? L"ONLINE (STEAM LAN)" : L"ONLINE", true,
                          "invite " + f.sid, A_NONE});
        it.push_back({L"STEAM INVITE DIALOG", L"", true, "invite-dialog", A_NONE});
        it.push_back({L"REFRESH", L"", true, "", A_REFRESH_FRIENDS});
        it.push_back({L"BACK", L"", true, "", A_BACK});
    }
    return it;
}

static void Go(Screen s) {
    g_screen = s;
    g_sel = 0;
    g_scroll = 0;
    if (s == S_BROWSER) NetCommand("list");
    if (s == S_FRIENDS) NetCommand("friends");
}

static void Activate(const Item& i, const NetUiState& u) {
    if (!i.enabled) {
        if (g_screen == S_BROWSER && !i.cmd.empty()) {
            for (auto& l : u.lobbies)
                if ("join " + l.id == i.cmd)
                    Note(L"THIS MATCH USES MOD V" + Upper(W(l.modver)) + L" (PROTOCOL " + std::to_wstring(l.proto) +
                         L"); YOU HAVE V" + Upper(Widen(MOD_VERSION)) + L" (PROTOCOL " + std::to_wstring(u.proto) + L"). UPDATE THE MOD.");
        } else if (!u.helper) Note(L"THE STEAM HELPER IS NOT RUNNING: START THE GAME WITH THE MOD LAUNCHER.");
        else if (!u.steam) Note(L"STEAM IS NOT AVAILABLE. PLAIN LAN STILL WORKS.");
        return;
    }
    switch (i.action) {
    case A_CLOSE: g_open = false; return;
    case A_BACK: Go(S_MAIN); return;
    case A_BROWSER: Go(S_BROWSER); return;
    case A_FRIENDS: Go(S_FRIENDS); return;
    case A_REFRESH_LIST: NetCommand("list"); return;
    case A_REFRESH_FRIENDS: NetCommand("friends"); return;
    default: break;
    }
    if (!i.cmd.empty()) {
        NetCommand(i.cmd.c_str());
        if (i.cmd.rfind("join ", 0) == 0 || i.cmd.rfind("host", 0) == 0) Go(S_MAIN);
    }
}

static void HandleKeys(const NetUiState& u) {
    std::vector<int> keys;
    {
        std::lock_guard<std::mutex> lk(g_keyMx);
        keys.swap(g_keys);
    }
    for (int k : keys) {
        if (k == -1) {
            g_open = !g_open;
            Log("netui: menu %s", g_open ? "opened" : "closed");
            if (g_open) { Go(S_MAIN); NetCommand("state"); }
            continue;
        }
        if (!g_open) continue;
        auto items = BuildItems(u);
        int n = (int)items.size();
        if (k == VK_UP) g_sel = (g_sel + n - 1) % n;
        else if (k == VK_DOWN) g_sel = (g_sel + 1) % n;
        else if (k == VK_RETURN || k == VK_SPACE) { if (g_sel < n) Activate(items[g_sel], u); }
        else if (k == VK_ESCAPE || k == VK_BACK) {
            if (g_screen == S_MAIN) g_open = false;
            else Go(S_MAIN);
        }
    }
}

// ---------------------------------------------------------------- drawing ----
struct V { float x, y, z, rhw; D3DCOLOR c; };

static void Rect(IDirect3DDevice9* d, float x, float y, float w, float h, D3DCOLOR c) {
    V v[4] = {{x, y, 0, 1, c}, {x + w, y, 0, 1, c}, {x, y + h, 0, 1, c}, {x + w, y + h, 0, 1, c}};
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}
static void Frame(IDirect3DDevice9* d, float x, float y, float w, float h, float t, D3DCOLOR c) {
    Rect(d, x, y, w, t, c);
    Rect(d, x, y + h - t, w, t, c);
    Rect(d, x, y, t, h, c);
    Rect(d, x + w - t, y, t, h, c);
}

static void Text(ID3DXFontMin* f, const std::wstring& s, int x, int y, int w, int h, DWORD fmt, D3DCOLOR c) {
    if (!f) return;
    RECT r{x, y, x + w, y + h};
    f->DrawTextW(nullptr, s.c_str(), -1, &r, fmt | DT_NOCLIP, c);
}

static void Fonts(IDirect3DDevice9* dev, int bbH) {
    int h = bbH > 0 ? bbH : 1080;
    if (g_fTitle && g_fontH == h) return;
    for (auto** f : {&g_fTitle, &g_fItem, &g_fSmall}) if (*f) { (*f)->Release(); *f = nullptr; }
    g_fontH = h;
    g_fTitle = CreateD3DXFont(dev, h * 46 / 1080, FW_BOLD, L"Bahnschrift");
    g_fItem = CreateD3DXFont(dev, h * 30 / 1080, FW_SEMIBOLD, L"Bahnschrift");
    g_fSmall = CreateD3DXFont(dev, h * 22 / 1080, FW_SEMIBOLD, L"Bahnschrift");
    if (!g_fItem) g_fItem = CreateD3DXFont(dev, h * 30 / 1080, FW_BOLD, L"Arial");
    if (!g_fSmall) g_fSmall = CreateD3DXFont(dev, h * 22 / 1080, FW_BOLD, L"Arial");
    if (!g_fTitle) g_fTitle = CreateD3DXFont(dev, h * 46 / 1080, FW_BOLD, L"Arial");
    Log("netui: fonts %s (%d px)", g_fItem ? "ok" : "unavailable", h * 30 / 1080);
}

void NetUiDevLost() {
    for (auto* f : {g_fTitle, g_fItem, g_fSmall}) if (f) f->OnLostDevice();
}
void NetUiDevReset() {
    for (auto* f : {g_fTitle, g_fItem, g_fSmall}) if (f) f->OnResetDevice();
}

static void SetStates(IDirect3DDevice9* d, int bbW, int bbH) {
    D3DVIEWPORT9 vp{0, 0, (DWORD)bbW, (DWORD)bbH, 0, 1};
    d->SetViewport(&vp);
    d->SetPixelShader(nullptr);
    d->SetVertexShader(nullptr);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->SetTexture(0, nullptr);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
}

static const D3DCOLOR kText = D3DCOLOR_ARGB(255, 222, 222, 216);
static const D3DCOLOR kDim = D3DCOLOR_ARGB(255, 120, 120, 118);
static const D3DCOLOR kHead = D3DCOLOR_ARGB(255, 150, 150, 146);
static const D3DCOLOR kAccent = D3DCOLOR_ARGB(255, 190, 40, 32);

static void DrawHint(IDirect3DDevice9* dev, const NetUiState& u, int bbW, int bbH) {
    if (InGameMap()) return;
    std::wstring key = L"F8";
    wchar_t kn[32];
    UINT sc = MapVirtualKeyW(g_hotkey, MAPVK_VK_TO_VSC);
    if (sc && GetKeyNameTextW((LONG)(sc << 16), kn, 32)) key = Upper(kn);
    std::wstring s = key + L"  STEAM ONLINE";
    if (!u.lobby.empty()) s += L"   |   LOBBY " + std::to_wstring(u.members.size()) + L" PLAYER(S), ADDRESS " + W(u.vip);
    float sc1 = bbH / 1080.0f;
    int y = bbH - (int)(27 * sc1);    // on the line of the version text, left of it
    Text(g_fSmall, s, 1, y + 1, bbW - (int)(219 * sc1), (int)(30 * sc1), DT_RIGHT | DT_SINGLELINE, D3DCOLOR_ARGB(160, 0, 0, 0));
    Text(g_fSmall, s, 0, y, bbW - (int)(220 * sc1), (int)(30 * sc1), DT_RIGHT | DT_SINGLELINE, D3DCOLOR_ARGB(190, 255, 255, 255));
}

// Lobby joined from outside this menu (+connect_lobby from TwoFly/Steam, an accepted invite) or from the browser:
// a panel over the free right half of the game's main menus says what to do next, or why joining failed. It goes
// away when a level loads, after a while on the match list (the game searched the LAN), or when F8 is opened (error).
// The game gives no way to read which menu is open, so the mod does not press the menu keys itself.
static std::string g_bannerKey;          // the join result the panel is about
static unsigned g_bannerSearches = 0;    // LAN searches before it
static DWORD g_bannerAt = 0, g_searchAt = 0;

static void DrawJoinPanel(IDirect3DDevice9* d, const NetUiState& u, int bbW, int bbH) {
    bool joined = u.joined && !u.lobby.empty();
    bool joining = u.status == "joining";
    std::string key = joined ? "J" + u.lobby : joining ? "P" : !u.joinErr.empty() ? "E" + u.joinErr : "";
    if (key != g_bannerKey) {
        g_bannerKey = key;
        g_bannerSearches = VnetLanSearches();
        g_bannerAt = g_searchAt = 0;
        if (!key.empty()) Log("netui: join panel: %s", joined ? ("in the lobby of " + u.lobbyName).c_str() : joining ? "joining" : u.joinErr.c_str());
    }
    if (key.empty() || !InFrontEnd()) return;
    DWORD now = GetTickCount();
    if (!g_bannerAt) g_bannerAt = now;
    std::wstring head, l1, l2;
    D3DCOLOR c1 = kText;
    if (joined) {
        bool searched = VnetLanSearches() != g_bannerSearches;
        if (searched && !g_searchAt) g_searchAt = now;
        if (searched && now - g_searchAt > 60000) return;
        head = L"JOINED THE LOBBY OF " + Upper(W(u.lobbyName));
        if (u.vip.empty()) l1 = L"WAITING FOR THE HOST...";
        else if (searched) { l1 = L"NOW PICK THE MATCH IN THE LIST"; l2 = L"LIST EMPTY? THE HOST MUST START THE MATCH FIRST, THEN PRESS REFRESH."; }
        else { l1 = L"GO TO  VERSUS  >  LAN  >  JOIN A MATCH"; l2 = L"THE MATCH OF THE HOST IS IN THAT LIST."; }
    } else if (joining) {
        head = L"JOINING THE STEAM LOBBY...";
    } else {
        if (now - g_bannerAt > 180000) return; // long: the intro movies already count as front end
        head = L"COULD NOT JOIN THE LOBBY";
        if (u.joinErr.rfind("The host has left", 0) == 0) head = L"LOBBY CLOSED";
        l2 = Upper(W(u.joinErr)) + L"  F8: FIND ANOTHER MATCH.";
    }
    float aw = (float)bbW, ah = (float)bbH;
    if (aw / ah > 16.0f / 9.0f) aw = ah * 16.0f / 9.0f;
    else ah = aw * 9.0f / 16.0f;
    float s = ah / 1080.0f, ox = (bbW - aw) / 2, oy = (bbH - ah) / 2;
    float x = ox + 945 * s, y = oy + 14 * s, w = 945 * s, h = 126 * s;
    Rect(d, x, y, w, h, D3DCOLOR_ARGB(225, 10, 10, 10));
    Frame(d, x, y, w, h, 2 * s, D3DCOLOR_ARGB(255, 70, 70, 68));
    Rect(d, x, y, 8 * s, h, kAccent);
    int tx = (int)(x + 28 * s), tw = (int)(w - 48 * s);
    Text(g_fSmall, head, tx, (int)(y + 10 * s), tw, (int)(28 * s), DT_LEFT | DT_SINGLELINE, joined || joining ? kHead : D3DCOLOR_ARGB(255, 235, 190, 90));
    if (!l1.empty()) Text(g_fItem, l1, tx, (int)(y + 40 * s), tw, (int)(40 * s), DT_LEFT | DT_SINGLELINE, c1);
    if (!l2.empty()) Text(g_fSmall, l2, tx, (int)(y + (l1.empty() ? 42 : 84) * s), tw, (int)(80 * s), DT_LEFT | DT_WORDBREAK, l1.empty() ? kText : kDim);
}

static void DrawMenu(IDirect3DDevice9* d, const NetUiState& u, int bbW, int bbH) {
    // 16:9 area in the middle of the back buffer (like the game's HUD/menus)
    float aw = (float)bbW, ah = (float)bbH;
    if (aw / ah > 16.0f / 9.0f) aw = ah * 16.0f / 9.0f;
    else ah = aw * 9.0f / 16.0f;
    float ox = (bbW - aw) / 2, oy = (bbH - ah) / 2, s = ah / 1080.0f;
    auto X = [&](float v) { return ox + v * s; };
    auto Y = [&](float v) { return oy + v * s; };

    Rect(d, 0, 0, (float)bbW, (float)bbH, D3DCOLOR_ARGB(140, 0, 0, 0));
    float px = 250, py = 60, pw = 1420, ph = 900;
    Rect(d, X(px), Y(py), pw * s, ph * s, D3DCOLOR_ARGB(242, 10, 10, 10));
    Frame(d, X(px), Y(py), pw * s, ph * s, 2 * s, D3DCOLOR_ARGB(255, 70, 70, 68));
    Rect(d, X(px + 2), Y(py + 2), 10 * s, 108 * s, kAccent);

    std::wstring sub = g_screen == S_MAIN ? L"VERSUS  -  STEAM" : g_screen == S_BROWSER ? L"MATCH LIST" : L"INVITE FRIENDS";
    Text(g_fTitle, L"STEAM ONLINE", (int)X(px + 40), (int)Y(py + 14), (int)(900 * s), (int)(60 * s), DT_LEFT | DT_SINGLELINE, kText);
    Text(g_fItem, L"↳ " + sub, (int)X(px + 70), (int)Y(py + 68), (int)(900 * s), (int)(40 * s), DT_LEFT | DT_SINGLELINE, kText);
    std::wstring who = !u.helper ? L"STEAM HELPER NOT RUNNING" : !u.steam ? L"STEAM NOT AVAILABLE" : L"SIGNED IN AS " + Upper(W(u.me));
    Text(g_fSmall, who, (int)X(px + 600), (int)Y(py + 24), (int)(780 * s), (int)(30 * s), DT_RIGHT | DT_SINGLELINE, kHead);

    // status block
    float sy = py + 130;
    Rect(d, X(px + 40), Y(sy), (pw - 80) * s, 2 * s, D3DCOLOR_ARGB(255, 60, 60, 58));
    sy += 14;
    std::vector<std::pair<std::wstring, D3DCOLOR>> lines;
    if (!u.helper) {
        lines.push_back({L"THE STEAM HELPER (R6V2NET.EXE) IS NOT RUNNING. PLAIN LAN WORKS AS BEFORE.", kText});
        lines.push_back({L"START THE GAME WITH THE MOD LAUNCHER, WITHOUT --NO-STEAM-NET.", kDim});
    } else if (!u.steam) {
        lines.push_back({L"STEAM IS NOT AVAILABLE: " + Upper(W(u.err)), kText});
        lines.push_back({L"PLAIN LAN WORKS AS BEFORE.", kDim});
    } else if (u.lobby.empty()) {
        lines.push_back({u.status == "creating" ? L"CREATING LOBBY..." : u.status == "joining" ? L"JOINING LOBBY..." : L"NOT IN A LOBBY", kText});
        lines.push_back({L"HOST A MATCH OR FIND ONE. PLAIN LAN KEEPS WORKING.", kDim});
    } else {
        lines.push_back({L"LOBBY: " + Upper(W(u.lobbyName)) + (u.type == "public" ? L"  (PUBLIC)" : L"  (FRIENDS ONLY)") +
                             (u.owner ? L"  -  YOU ARE THE HOST" : L""), kText});
        lines.push_back({L"YOUR ADDRESS ON THE STEAM LAN: " + (u.vip.empty() ? std::wstring(L"WAITING FOR THE HOST...") : W(u.vip)), kText});
        std::wstring m = L"PLAYERS: ";
        for (size_t i = 0; i < u.members.size(); ++i)
            m += (i ? L",  " : L"") + Upper(W(u.members[i].name)) + L" " + W(u.members[i].vip) + (u.members[i].owner ? L" (HOST)" : L"");
        lines.push_back({m, kDim});
        lines.push_back({u.owner ? L"NEXT: VERSUS > LAN > HOST A MATCH." : L"NEXT: VERSUS > LAN > JOIN A MATCH.", kDim});
    }
    for (auto& l : lines) {
        Text(g_fSmall, l.first, (int)X(px + 50), (int)Y(sy), (int)((pw - 100) * s), (int)(30 * s), DT_LEFT | DT_SINGLELINE, l.second);
        sy += 32;
    }
    sy = py + 300;
    Rect(d, X(px + 40), Y(sy - 14), (pw - 80) * s, 2 * s, D3DCOLOR_ARGB(255, 60, 60, 58));

    // column heads
    if (g_screen == S_BROWSER) {
        Text(g_fSmall, L"HOST NAME", (int)X(px + 60), (int)Y(sy), (int)(600 * s), (int)(30 * s), DT_LEFT | DT_SINGLELINE, kHead);
        Text(g_fSmall, L"PLAYERS      MOD", (int)X(px + 700), (int)Y(sy), (int)(650 * s), (int)(30 * s), DT_RIGHT | DT_SINGLELINE, kHead);
        sy += 40;
        if (u.lobbies.empty() && !u.listBusy) {
            Text(g_fSmall, L"NO STEAM MATCHES FOUND. HOST ONE, OR ASK A FRIEND FOR AN INVITE.", (int)X(px + 60), (int)Y(sy + 2), (int)(1200 * s),
                 (int)(30 * s), DT_LEFT | DT_SINGLELINE, kDim);
            sy += 40; // the REFRESH/BACK rows go below this line
        }
    } else if (g_screen == S_FRIENDS) {
        Text(g_fSmall, L"FRIENDS ONLINE", (int)X(px + 60), (int)Y(sy), (int)(600 * s), (int)(30 * s), DT_LEFT | DT_SINGLELINE, kHead);
        sy += 40;
    }

    auto items = BuildItems(u);
    int n = (int)items.size();
    if (g_sel >= n) g_sel = n - 1;
    if (g_sel < 0) g_sel = 0;
    const int rowH = 50, visible = (int)((py + ph - 120 - sy) / rowH);
    if (g_sel < g_scroll) g_scroll = g_sel;
    if (g_sel >= g_scroll + visible) g_scroll = g_sel - visible + 1;
    for (int i = g_scroll; i < n && i < g_scroll + visible; ++i) {
        float ry = sy + (i - g_scroll) * rowH;
        bool sel = i == g_sel;
        if (sel) {
            Rect(d, X(px + 40), Y(ry), (pw - 80) * s, (rowH - 6) * s, D3DCOLOR_ARGB(150, 92, 92, 90));
            Frame(d, X(px + 40), Y(ry), (pw - 80) * s, (rowH - 6) * s, 1.5f * s, D3DCOLOR_ARGB(255, 120, 120, 118));
        }
        D3DCOLOR c = items[i].enabled ? (sel ? D3DCOLOR_ARGB(255, 255, 255, 255) : kText) : kDim;
        Text(g_fItem, items[i].label, (int)X(px + 60), (int)Y(ry + 4), (int)(900 * s), (int)(40 * s), DT_LEFT | DT_SINGLELINE, c);
        if (!items[i].right.empty())
            Text(g_fItem, items[i].right, (int)X(px + 700), (int)Y(ry + 4), (int)(650 * s), (int)(40 * s), DT_RIGHT | DT_SINGLELINE, c);
    }

    // footer: message + keys
    float fy = py + ph - 110;
    Rect(d, X(px + 40), Y(fy), (pw - 80) * s, 2 * s, D3DCOLOR_ARGB(255, 60, 60, 58));
    if (!g_note.empty() && GetTickCount() - g_noteAt < 15000)
        Text(g_fSmall, g_note, (int)X(px + 50), (int)Y(fy + 12), (int)((pw - 100) * s), (int)(60 * s), DT_LEFT | DT_WORDBREAK, D3DCOLOR_ARGB(255, 235, 190, 90));
    Text(g_fSmall, L"ENTER  SELECT        ESC  BACK", (int)X(px + 50), (int)Y(fy + 66), (int)((pw - 100) * s), (int)(30 * s),
         DT_RIGHT | DT_SINGLELINE, kHead);
}

void NetUiDraw(void* d3dDevice, int bbW, int bbH) {
    if (!SteamNetEnabled() || !g.mainWnd || bbW <= 0 || bbH <= 0) return;
    auto* dev = static_cast<IDirect3DDevice9*>(d3dDevice);
    Subclass();
    NetUiState u;
    NetUiSnapshot(u);
    if (u.msgSeq != g_seenMsg) {
        g_seenMsg = u.msgSeq;
        if (!u.msg.empty()) Note(Upper(W(u.msg)));
    }
    HandleKeys(u);
    bool open = g_open;
    if (!open && !u.helper) return;
    Fonts(dev, bbH);
    if (!g_fSmall) return;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &sb))) sb = nullptr;
    IDirect3DSurface9 *rt = nullptr, *bb = nullptr;
    dev->GetRenderTarget(0, &rt);
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) dev->SetRenderTarget(0, bb);
    if (SUCCEEDED(dev->BeginScene())) {
        SetStates(dev, bbW, bbH);
        if (open) DrawMenu(dev, u, bbW, bbH);
        else { DrawHint(dev, u, bbW, bbH); DrawJoinPanel(dev, u, bbW, bbH); }
        dev->EndScene();
    }
    if (rt) { dev->SetRenderTarget(0, rt); rt->Release(); }
    if (bb) bb->Release();
    if (sb) { sb->Apply(); sb->Release(); }
}

void NetUiInit() {
    wchar_t buf[32];
    GetPrivateProfileStringW(L"steamnet", L"hotkey", L"F8", buf, 32, SettingsPath().c_str());
    std::wstring k = Upper(buf);
    if (k.size() >= 2 && k[0] == L'F') { int n = _wtoi(k.c_str() + 1); if (n >= 1 && n <= 12) g_hotkey = VK_F1 + n - 1; }
    else if (k == L"HOME") g_hotkey = VK_HOME;
    else if (k == L"INSERT") g_hotkey = VK_INSERT;
    else if (k.size() > 2 && k[0] == L'0' && k[1] == L'X') g_hotkey = (int)wcstol(k.c_str(), nullptr, 16);
}

} // namespace r6v2
