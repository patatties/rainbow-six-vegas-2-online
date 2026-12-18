// FOV control in the game's own Video menu.
//
// The game's menu pages are native objects with a vtable. The video settings page (P_VideoPC) has
// its vtable at RVA 0x15D069C (6 methods). We put a tiny stub in front of each method that bumps a
// counter and jumps to the original; while any of them runs, the video page is on screen. The mod
// then draws a small panel in the game's menu style over the video page with a FOV slider, and
// takes the keyboard (F7, Left/Right, Up/Down, R, Enter/Esc) and mouse (click/drag the slider).
// The value is the horizontal FOV in degrees at 16:9 (70..130); the vertical FOV follows from it and
// is what the projection hook keeps constant on wider screens (Hor+). It is saved in r6v2mod.ini.
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include "d3dxfont.h"
#include <d3d9.h>
#include <atomic>
#include <string>

// ---------------------------------------------------------------- vtable stubs ----
extern "C" {
volatile LONG g_fovVideoTick = 0;
void* g_fovVt[7] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
void FovUiStub0(); void FovUiStub1(); void FovUiStub2(); void FovUiStub3(); void FovUiStub4(); void FovUiStub5(); void FovUiStub6();
}
#define FOV_STUB(n) \
    __declspec(naked) void FovUiStub##n() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + n*4] } }
// MSVC inline asm cannot do the +n*4 expression; write them out.
__declspec(naked) void FovUiStub0() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt] } }
__declspec(naked) void FovUiStub1() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 4] } }
__declspec(naked) void FovUiStub2() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 8] } }
__declspec(naked) void FovUiStub3() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 12] } }
__declspec(naked) void FovUiStub4() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 16] } }
__declspec(naked) void FovUiStub5() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 20] } }
__declspec(naked) void FovUiStub6() { __asm { inc dword ptr [g_fovVideoTick] __asm jmp dword ptr [g_fovVt + 24] } }

namespace r6v2 {

static const uintptr_t kVideoVtRva = 0x15D069C;
static const uintptr_t kVideoVtExpected[7] = {0x16CFC4C, 0xBC1450, 0xBC0B50, 0xBC1570, 0xBC09E0, 0xBA43D0, 0xBC0920};
static void* const kStubs[7] = {(void*)&FovUiStub0, (void*)&FovUiStub1, (void*)&FovUiStub2, (void*)&FovUiStub3,
                                (void*)&FovUiStub4, (void*)&FovUiStub5, (void*)&FovUiStub6};
static bool g_uiHooked = false;
static LONG g_lastTick = 0;
static DWORD g_activeUntil = 0;
static int g_force = 0; // 0 auto, 1 on, -1 off

void InstallFovUiHooks() {
    if (g_uiHooked) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    void** vt = reinterpret_cast<void**>(base + kVideoVtRva);
    bool ok = true;
    __try {
        for (int i = 0; i < 7; ++i) {
            uintptr_t rva = reinterpret_cast<uintptr_t>(vt[i]) - base;
            if (rva != kVideoVtExpected[i]) {
                Log("fovui: video vtable[%d] = %p (rva %X), expected rva %X: not hooking", i, vt[i], (unsigned)rva,
                    (unsigned)kVideoVtExpected[i]);
                ok = false;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (!ok) return;
    DWORD old;
    if (!VirtualProtect(vt, 7 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return;
    for (int i = 0; i < 7; ++i) {
        g_fovVt[i] = vt[i];
        vt[i] = kStubs[i];
    }
    VirtualProtect(vt, 7 * sizeof(void*), old, &old);
    g_uiHooked = true;
    Log("fovui: video page vtable hooked at %p (7 methods)", vt);
}

void FovUiSetForce(int mode) { g_force = mode; Log("fovui: force %d", mode); }

bool FovUiActive() {
    if (g_force == 1) return true;
    if (g_force == -1) return false;
    LONG t = g_fovVideoTick;
    if (t != g_lastTick) {
        g_lastTick = t;
        g_activeUntil = GetTickCount() + 700;
    }
    return GetTickCount() < g_activeUntil;
}

// ---------------------------------------------------------------- drawing ----
static ID3DXFontMin *g_fTitle = nullptr, *g_fItem = nullptr, *g_fSmall = nullptr;
static int g_fontH = 0;
static bool g_focused = false;
static bool g_dragging = false;

struct V { float x, y, z, rhw; D3DCOLOR c; };
static void Rect(IDirect3DDevice9* d, float x, float y, float w, float h, D3DCOLOR c) {
    V v[4] = {{x, y, 0, 1, c}, {x + w, y, 0, 1, c}, {x, y + h, 0, 1, c}, {x + w, y + h, 0, 1, c}};
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}
static void Frame(IDirect3DDevice9* d, float x, float y, float w, float h, float t, D3DCOLOR c) {
    Rect(d, x, y, w, t, c); Rect(d, x, y + h - t, w, t, c); Rect(d, x, y, t, h, c); Rect(d, x + w - t, y, t, h, c);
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
    g_fTitle = CreateD3DXFont(dev, h * 30 / 1080, FW_BOLD, L"Bahnschrift");
    g_fItem = CreateD3DXFont(dev, h * 26 / 1080, FW_SEMIBOLD, L"Bahnschrift");
    g_fSmall = CreateD3DXFont(dev, h * 20 / 1080, FW_SEMIBOLD, L"Bahnschrift");
    if (!g_fItem) g_fItem = CreateD3DXFont(dev, h * 26 / 1080, FW_BOLD, L"Arial");
    if (!g_fSmall) g_fSmall = CreateD3DXFont(dev, h * 20 / 1080, FW_BOLD, L"Arial");
    if (!g_fTitle) g_fTitle = CreateD3DXFont(dev, h * 30 / 1080, FW_BOLD, L"Arial");
}

void FovUiDevLost() { for (auto* f : {g_fTitle, g_fItem, g_fSmall}) if (f) f->OnLostDevice(); }
void FovUiDevReset() { for (auto* f : {g_fTitle, g_fItem, g_fSmall}) if (f) f->OnResetDevice(); }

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
static const D3DCOLOR kDim = D3DCOLOR_ARGB(255, 130, 130, 126);
static const D3DCOLOR kHead = D3DCOLOR_ARGB(255, 160, 160, 154);
static const D3DCOLOR kAccent = D3DCOLOR_ARGB(255, 190, 40, 32);

// Layout in backbuffer pixels; the input handler uses the client size with the same fractions.
struct Layout { float x, y, w, h, sx, sy, sw, sh; };
static Layout GetLayout(int W, int H) {
    float s = H / 1080.0f;
    Layout L;
    L.w = 620 * s; L.h = 236 * s;
    L.x = W - L.w - 44 * s;
    L.y = H - L.h - 70 * s;
    L.sx = L.x + 36 * s; L.sy = L.y + 126 * s; L.sw = L.w - 72 * s; L.sh = 16 * s;
    return L;
}

void FovUiDraw(void* d3dDevice, int bbW, int bbH) {
    if (!d3dDevice || bbW <= 0 || bbH <= 0) return;
    if (!FovUiActive()) return;
    if (NetUiOpen()) return;
    IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(d3dDevice);
    Fonts(d, bbH);
    SetStates(d, bbW, bbH);
    float s = bbH / 1080.0f;
    Layout L = GetLayout(bbW, bbH);
    int fov = FovCurrent();
    float vdeg = FovVerticalDegrees();
    // panel
    Rect(d, L.x, L.y, L.w, L.h, D3DCOLOR_ARGB(232, 10, 10, 10));
    Rect(d, L.x, L.y, 8 * s, L.h, g_focused ? kAccent : D3DCOLOR_ARGB(255, 110, 110, 106));
    Frame(d, L.x, L.y, L.w, L.h, 2 * s, g_focused ? kAccent : D3DCOLOR_ARGB(255, 60, 60, 58));
    Text(g_fTitle, L"FIELD OF VIEW", (int)(L.x + 30 * s), (int)(L.y + 16 * s), (int)(L.w - 60 * s), (int)(40 * s),
         DT_LEFT | DT_SINGLELINE, kText);
    wchar_t val[64];
    swprintf_s(val, L"%d\u00B0", fov);
    Text(g_fItem, val, (int)(L.x + 30 * s), (int)(L.y + 56 * s), (int)(L.w - 60 * s), (int)(40 * s),
         DT_LEFT | DT_SINGLELINE, kText);
    wchar_t sub[128];
    swprintf_s(sub, L"HORIZONTAL AT 16:9  |  VERTICAL %.1f\u00B0", vdeg);
    Text(g_fSmall, sub, (int)(L.x + 150 * s), (int)(L.y + 66 * s), (int)(L.w - 180 * s), (int)(30 * s),
         DT_LEFT | DT_SINGLELINE, kDim);
    // slider
    Rect(d, L.sx, L.sy, L.sw, L.sh, D3DCOLOR_ARGB(255, 42, 42, 40));
    float t = (fov - 70) / 60.0f;
    if (t < 0) t = 0; if (t > 1) t = 1;
    Rect(d, L.sx, L.sy, L.sw * t, L.sh, kAccent);
    float kx = L.sx + L.sw * t;
    Rect(d, kx - 4 * s, L.sy - 6 * s, 8 * s, L.sh + 12 * s, g_focused ? D3DCOLOR_ARGB(255, 255, 255, 255) : kText);
    Text(g_fSmall, L"70", (int)(L.sx), (int)(L.sy + 22 * s), (int)(60 * s), (int)(26 * s), DT_LEFT | DT_SINGLELINE, kDim);
    Text(g_fSmall, L"130", (int)(L.sx + L.sw - 60 * s), (int)(L.sy + 22 * s), (int)(60 * s), (int)(26 * s),
         DT_RIGHT | DT_SINGLELINE, kDim);
    Text(g_fSmall, g_focused ? L"ADJUSTING: LEFT/RIGHT  |  ENTER: DONE  |  R: RESET 90"
                             : L"F7: ADJUST  |  CLICK OR DRAG THE SLIDER",
         (int)(L.x + 30 * s), (int)(L.y + L.h - 42 * s), (int)(L.w - 60 * s), (int)(30 * s),
         DT_LEFT | DT_SINGLELINE, g_focused ? kText : kHead);
}

// ---------------------------------------------------------------- input ----
// Called by the central window hook (wndhook.cpp) before the game's own procedure. Returns true
// when the message is consumed (the game never sees it).
static void SetFromX(int x, int clientW, int clientH) {
    Layout L = GetLayout(clientW, clientH);
    float t = (x - L.sx) / (L.sw > 0 ? L.sw : 1);
    if (t < 0) t = 0; if (t > 1) t = 1;
    int deg = 70 + (int)(t * 60.0f + 0.5f);
    FovSet(deg, !g.test);
}

bool FovUiWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_force == -1 || NetUiOpen()) return false;
    if (!FovUiActive()) {
        if (g_dragging) {
            g_dragging = false;
            if (GetCapture() == h) ReleaseCapture();
        }
        return false;
    }
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
        int vk = (int)w;
        bool repeat = (l & 0x40000000) != 0;
        if (vk == VK_F7 && !repeat) { g_focused = !g_focused; Log("fovui: %s", g_focused ? "focused" : "unfocused"); return true; }
        if (g_focused) {
            int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 5 : 1;
            if (vk == VK_LEFT) { FovSet(FovCurrent() - step, !g.test); return true; }
            if (vk == VK_RIGHT) { FovSet(FovCurrent() + step, !g.test); return true; }
            if (vk == VK_DOWN) { FovSet(FovCurrent() - 5, !g.test); return true; }
            if (vk == VK_UP) { FovSet(FovCurrent() + 5, !g.test); return true; }
            if (vk == 'R') { FovSet(90, !g.test); return true; }
            if (vk == VK_RETURN || vk == VK_ESCAPE) { g_focused = false; Log("fovui: unfocused (key)"); return true; }
        }
    }
    if (m == WM_CAPTURECHANGED) {
        if (g_dragging) {
            g_dragging = false;
            Log("fovui: slider drag cancelled (capture lost) -> %d deg", FovCurrent());
        }
        return false;
    }
    if (m == WM_LBUTTONDOWN || m == WM_MOUSEMOVE || m == WM_LBUTTONUP) {
        RECT rc; GetClientRect(h, &rc);
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return false;
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        Layout L = GetLayout(cw, ch);
        bool inSlider = x >= L.sx - 12 && x <= L.sx + L.sw + 12 && y >= L.sy - 16 && y <= L.sy + L.sh + 16;
        if (m == WM_LBUTTONDOWN && inSlider) {
            g_dragging = true;
            SetCapture(h); // keep receiving WM_MOUSEMOVE when the cursor leaves the slider/window
            SetFromX(x, cw, ch);
            Log("fovui: slider click x=%d -> %d deg", x, FovCurrent());
            return true;
        }
        if (m == WM_MOUSEMOVE && g_dragging) { SetFromX(x, cw, ch); return true; }
        if (m == WM_LBUTTONUP && g_dragging) {
            g_dragging = false;
            if (GetCapture() == h) ReleaseCapture();
            Log("fovui: slider release -> %d deg", FovCurrent());
            return true;
        }
    }
    return false;
}

// Called from Present (before NetUiDraw) so the subclass is installed as soon as the window exists.
void FovUiFrame() {
    if (g_force == -1) return;
    WndHookAdd(FovUiWndProc);
    WndHookInstall();
    if (g_focused && !FovUiActive()) { g_focused = false; Log("fovui: unfocused (video menu closed)"); }
}

} // namespace r6v2
