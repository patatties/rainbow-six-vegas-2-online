// Field of View as a normal row in the game's own Video menu.
//
// How the game's video menu works (ISO retail 1.00, exe SHA-256 94F62D74...14B86CB4):
//  - The page is the Magma page P_VideoPC (Settings.mgm). Its option list Lst_Options lives at
//    design position (8, 90) in a 640x480 design canvas (scaled by client height and centred
//    horizontally; verified against the main menu: item rows are 33 px apart at 1280x720).
//  - The rows themselves are created by the game's C++ code (R6MagmaSettingsVideo), not by data:
//    it fills exactly 8 rows of the B_Settings item area (620x20 design units, spacing 2):
//    0 SCREEN ASPECT RATIO, 1 RESOLUTION, 2 ANTIALIASING, 3 VERTICAL SYNCHRONIZATION,
//    4 HARDWARE SKINNING, 5 SHADOW QUALITY, 6 MOTION BLUR, 7 BLUR QUALITY.
//    Labels/values are updated through the Magma widget API (0xBE9610 -> 0xC5BE40 with
//    UTF-16 localization keys in .rdata); there is no data hook to append a 9th native item, so
//    the mod draws row 8 (FIELD OF VIEW) in the same item area, right below row 7, with the
//    game's own menu font (KellerGame\Content\Menus\Fonts\R6_TXT.ttf) and the same high-light
//    bar as the native rows.
//  - The page object is created when the Video page opens and destroyed when it closes. We hook
//    the vtable at RVA 0x15D069C (its destructor is slot 1, the event handlers slots 2..6) to
//    know exactly when the page is open.
//
// Input: normal menu navigation. Up/Down walk the native rows and continue onto the FOV row
// below the last one; while the FOV row is selected Left/Right change the value (+-1, Shift +-5)
// and R resets to 90. With the mouse, a click on the row selects it, a click on the slider part
// (the value column) sets the value and dragging keeps adjusting. There is no hover effect and
// no separate focus mode (the old F7 toggle and floating panel are gone): mouse movements that
// are not part of a drag are passed straight to the game untouched.
//
// The value is the horizontal FOV in degrees at 16:9 (70..130, default 90); the vertical FOV
// follows from it and is what the projection hook keeps constant on wider screens (Hor+).
// It is applied live by ProjHook and saved in r6v2mod.ini [display] fov.
#include "state.h"
#include "log.h"
#include "steamnet.h"
#include "d3dxfont.h"
#include "vfs.h"
#include <d3d9.h>
#include <atomic>
#include <string>
#include <vector>

// ---------------------------------------------------------------- vtable stubs ----
// Slot 0 of the hooked range is the MSVC RTTI pointer in front of the real vtable (never
// called); slot 1 is the deleting destructor; slots 2..6 are the Magma event handlers.
// A handler running means the video page is open; the destructor means it just closed.
extern "C" {
volatile LONG g_fovVideoTick = 0;
void* g_fovVt[7] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
}
void FovUiStub0() { __asm { jmp dword ptr [g_fovVt] } }
extern "C" void FovUiEventThunk();
extern "C" void FovUiDestroyThunk();
#define FOV_STUB_CALL(n, fn) \
    __declspec(naked) void FovUiStub##n() { \
        __asm pushad __asm pushfd __asm call fn __asm popfd __asm popad __asm jmp dword ptr [g_fovVt + (n) * 4] \
    }
FOV_STUB_CALL(1, FovUiDestroyThunk)
FOV_STUB_CALL(2, FovUiEventThunk)
FOV_STUB_CALL(3, FovUiEventThunk)
FOV_STUB_CALL(4, FovUiEventThunk)
FOV_STUB_CALL(5, FovUiEventThunk)
FOV_STUB_CALL(6, FovUiEventThunk)

namespace r6v2 {

// Navigation state (declared early: the page event thunks reset it).
static bool g_fovSel = false;   // FOV row is the selected menu item
static int g_sel = 0;           // native selected row 0..7 (mirrored from keys/clicks)
static bool g_dragging = false; // mouse drag on the FOV slider
static bool g_clickHeld = false; // a left-button down on the FOV row was consumed
static bool g_ownRelease = false; // ReleaseCapture() from our own drag end

static const uintptr_t kVideoVtRva = 0x15D069C;
static const uintptr_t kVideoVtExpected[7] = {0x16CFC4C, 0xBC1450, 0xBC0B50, 0xBC1570, 0xBC09E0, 0xBA43D0, 0xBC0920};
static void* const kStubs[7] = {(void*)&FovUiStub0, (void*)&FovUiStub1, (void*)&FovUiStub2, (void*)&FovUiStub3,
                                (void*)&FovUiStub4, (void*)&FovUiStub5, (void*)&FovUiStub6};
static bool g_uiHooked = false;
static int g_force = 0;      // 0 auto (video page open), 1 forced on, -1 forced off
static std::atomic<bool> g_open{false};
static int g_nativeRows = 8; // rows the game builds in Lst_Options (see header comment)

// Called from the page's own event handlers (not the destructor).
void FovUiOnPageEvent() {
    if (!g_open.exchange(true)) {
        g_fovSel = false;
        g_sel = 0;
        g_dragging = false;
        g_clickHeld = false;
        Log("fovui: video menu open (field of view row below option %d)", g_nativeRows - 1);
    }
}
// Called from the page's deleting destructor.
void FovUiOnPageDestroy() {
    if (g_open.exchange(false)) {
        g_fovSel = false;
        g_dragging = false;
        g_clickHeld = false;
        Log("fovui: video menu closed");
    }
}

// The stubs need plain C names; forward to the C++ functions above.
extern "C" void FovUiEventThunk() { FovUiOnPageEvent(); }
extern "C" void FovUiDestroyThunk() { FovUiOnPageDestroy(); }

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
    Log("fovui: video page vtable hooked at %p (7 entries; destructor + 5 event handlers)", vt);
}

void FovUiSetForce(int mode) { g_force = mode; Log("fovui: force %d", mode); }

bool FovUiActive() {
    if (g_force == 1) return true;
    if (g_force == -1) return false;
    return g_open.load();
}

// ---------------------------------------------------------------- layout ----
// The engine draws the Magma page in a 640x480 design space scaled to the client height and
// centred horizontally (measured on the main menu at 1280x720: 1 design unit = 1.5 px,
// x offset 160). The item list starts at (8, 90); every row is 20 high with 2 spacing.
// Row 8 (our FOV row) is therefore at design y = 90 + 8*22 = 266.
struct Geo {
    float s, ox;            // design -> client: x = ox + dx*s, y = dy*s
    float rx, ry, rw, rh;   // FOV row, item area coords (design)
    float tx, tw, ty, th;   // slider track inside the row (design, relative to row x)
    float vx, vw;           // value text rect (design, relative to row x)
};

static Geo MakeGeo(int W, int H) {
    Geo g{};
    g.s = H / 480.0f;
    g.ox = (W - 640.0f * g.s) * 0.5f;
    g.rx = 8;
    g.ry = 90 + g_nativeRows * 22.0f;
    g.rw = 620;
    g.rh = 20;
    // Slider spans the value column of the B_Settings item area (x 317..624) on the bottom
    // of the row; the value text sits in the top part, right aligned.
    g.tx = 317;
    g.tw = 307;
    g.ty = 15.5f;
    g.th = 2.5f;
    g.vx = 430;
    g.vw = 194; // 430..624, right aligned
    return g;
}

// Row under a client point: 0..7 native rows, 8 = FOV row, -1 = none.
int FovUiHitRow(int x, int y, int cw, int ch) {
    if (cw <= 0 || ch <= 0) return -1;
    Geo g = MakeGeo(cw, ch);
    float dx = (x - g.ox) / g.s, dy = y / g.s;
    if (dx < g.rx || dx > g.rx + g.rw) return -1;
    for (int i = 0; i < g_nativeRows; ++i) {
        float ry = 90 + i * 22.0f;
        if (dy >= ry && dy < ry + 20.0f) return i;
    }
    if (dy >= g.ry && dy < g.ry + g.rh) return g_nativeRows;
    return -1;
}

static bool InValueColumn(int x, int cw, int ch) {
    Geo g = MakeGeo(cw, ch);
    float dx = (x - g.ox) / g.s;
    return dx >= g.rx + g.tx - 4 && dx <= g.rx + g.rw;
}

// ---------------------------------------------------------------- drawing ----
static ID3DXFontMin* g_font = nullptr;
static int g_fontH = 0;
static bool g_fontInit = false, g_fontFile = false;

static bool LoadMenuFont() {
    if (g_fontInit) return g_fontFile;
    g_fontInit = true;
    const wchar_t* rel = L"KellerGame\\Content\\Menus\\Fonts\\R6_TXT.ttf";
    std::vector<unsigned char> buf;
    bool ok = false;
    if (VfsActive()) {
        std::wstring full = g.installRoot + rel;
        HANDLE h = nullptr;
        if (VfsTryOpen(full.c_str(), GENERIC_READ, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, &h) && h) {
            uint64_t sz = 0;
            if (VfsSize(h, &sz) && sz > 0 && sz < 4 * 1024 * 1024) {
                buf.resize((size_t)sz);
                DWORD got = 0;
                ok = VfsRead(h, buf.data(), (DWORD)sz, &got) && got == sz;
            }
            VfsClose(h);
        }
    } else if (!g.installRoot.empty()) {
        std::wstring full = g.installRoot + rel;
        HANDLE h = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD sz = GetFileSize(h, nullptr);
            if (sz > 0 && sz < 4 * 1024 * 1024) {
                buf.resize(sz);
                DWORD got = 0;
                ok = ReadFile(h, buf.data(), sz, &got, nullptr) && got == sz;
            }
            CloseHandle(h);
        }
    }
    if (ok) {
        DWORD n = 0;
        HANDLE r = AddFontMemResourceEx(buf.data(), (DWORD)buf.size(), nullptr, &n);
        g_fontFile = r != nullptr && n > 0;
    }
    Log("fovui: menu font R6_TXT %s", g_fontFile ? "loaded (R6_TXT.ttf)" : "not available, using Bahnschrift");
    return g_fontFile;
}

struct V { float x, y, z, rhw; D3DCOLOR c; };
static void Rect(IDirect3DDevice9* d, float x, float y, float w, float h, D3DCOLOR c) {
    V v[4] = {{x, y, 0, 1, c}, {x + w, y, 0, 1, c}, {x, y + h, 0, 1, c}, {x + w, y + h, 0, 1, c}};
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}
static void Text(ID3DXFontMin* f, const std::wstring& s, int x, int y, int w, int h, DWORD fmt, D3DCOLOR c) {
    if (!f) return;
    RECT r{x, y, x + w, y + h};
    f->DrawTextW(nullptr, s.c_str(), -1, &r, fmt | DT_NOCLIP, c);
}
static void Fonts(IDirect3DDevice9* dev, int bbH) {
    int h = bbH > 0 ? bbH : 1080;
    if (g_font && g_fontH == h) return;
    if (g_font) { g_font->Release(); g_font = nullptr; }
    g_fontH = h;
    bool menuFont = LoadMenuFont();
    int px = (int)(h * 26.0 / 1080.0 + 0.5);
    if (px < 10) px = 10;
    if (menuFont) g_font = CreateD3DXFont(dev, px, FW_NORMAL, L"R6_TXT");
    if (!g_font) g_font = CreateD3DXFont(dev, px, FW_SEMIBOLD, L"Bahnschrift");
    if (!g_font) g_font = CreateD3DXFont(dev, px, FW_BOLD, L"Arial");
}

void FovUiDevLost() { if (g_font) g_font->OnLostDevice(); }
void FovUiDevReset() { if (g_font) g_font->OnResetDevice(); }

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
static const D3DCOLOR kSel = D3DCOLOR_ARGB(255, 255, 255, 255);
static const D3DCOLOR kTrack = D3DCOLOR_ARGB(255, 78, 78, 74);
static const D3DCOLOR kAccent = D3DCOLOR_ARGB(255, 190, 40, 32);

void FovUiDraw(void* d3dDevice, int bbW, int bbH) {
    if (!d3dDevice || bbW <= 0 || bbH <= 0) return;
    if (!FovUiActive()) return;
    if (NetUiOpen()) return;
    IDirect3DDevice9* d = static_cast<IDirect3DDevice9*>(d3dDevice);
    Fonts(d, bbH);
    if (!g_font) return;
    IDirect3DStateBlock9* sb = nullptr;
    bool haveSb = SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL, &sb)) && sb;
    IDirect3DSurface9 *rt = nullptr, *bb = nullptr;
    d->GetRenderTarget(0, &rt);
    if (SUCCEEDED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) d->SetRenderTarget(0, bb);
    if (SUCCEEDED(d->BeginScene())) {
        SetStates(d, bbW, bbH);
        Geo g = MakeGeo(bbW, bbH);
        float s = g.s, ox = g.ox;
        auto X = [&](float dx) { return ox + dx * s; };
        auto Y = [&](float dy) { return dy * s; };
        float rx = X(g.rx), ry = Y(g.ry), rw = g.rw * s, rh = g.rh * s;
        bool sel = g_fovSel;
        int fov = FovCurrent();
        float t = (fov - 70) / 60.0f;
        if (t < 0) t = 0;
        if (t > 1) t = 1;
        // Selected: the native rows show the red marker bar at the right edge of the item area
        // (R_HighlightBar: x 623..627, full row height).
        if (sel) Rect(d, rx + 623 * s, ry, 4 * s, rh, kAccent);
        // Label, in the left column of B_Settings (rect x 7..299, y 2..18).
        Text(g_font, L"FIELD OF VIEW", (int)X(g.rx + 7), (int)Y(g.ry + 1), (int)(292 * s), (int)(rh),
             DT_LEFT | DT_VCENTER | DT_SINGLELINE, sel ? kSel : kText);
        // Value text, right aligned in the value column, above the slider track.
        wchar_t val[32];
        swprintf_s(val, L"%d", fov);
        Text(g_font, val, (int)X(g.rx + g.vx), (int)Y(g.ry), (int)(g.vw * s), (int)(rh - 5 * s),
             DT_RIGHT | DT_VCENTER | DT_SINGLELINE, sel ? kSel : kText);
        // Slider track along the bottom of the value column (x 317..624).
        float tx = X(g.rx + g.tx), tw = g.tw * s, ty = Y(g.ry + g.ty), th = g.th * s;
        Rect(d, tx, ty, tw, th, kTrack);
        Rect(d, tx, ty, tw * t, th, kAccent);
        float kx = tx + tw * t;
        float kw = 3.0f * s, kh = 7.0f * s;
        Rect(d, kx - kw * 0.5f, ty + th * 0.5f - kh * 0.5f, kw, kh, sel ? kSel : kText);
        d->EndScene();
    }
    if (rt) { d->SetRenderTarget(0, rt); rt->Release(); }
    if (bb) bb->Release();
    if (haveSb) { sb->Apply(); sb->Release(); }
}

// ---------------------------------------------------------------- input ----
// Called by the central window hook (wndhook.cpp) before the game's own procedure. Returns true
// when the message is consumed (the game never sees it).
static bool g_swallowUp[256] = {false};

static void SetFromX(int x, int cw, int ch, bool save) {
    Geo g = MakeGeo(cw, ch);
    float dx = (x - g.ox) / g.s;
    float t = (dx - (g.rx + g.tx)) / g.tw;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    int deg = 70 + (int)(t * 60.0f + 0.5f);
    FovSet(deg, save);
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
    bool save = !g.test;
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
        int vk = (int)w;
        bool repeat = (l & 0x40000000) != 0;
        if (vk == VK_LEFT || vk == VK_RIGHT) {
            if (g_fovSel) {
                if (!repeat) {
                    int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 5 : 1;
                    FovSet(FovCurrent() + (vk == VK_RIGHT ? step : -step), save);
                    Log("fovui: key %s -> %d deg", vk == VK_RIGHT ? "right" : "left", FovCurrent());
                }
                g_swallowUp[vk & 0xFF] = true;
                return true;
            }
            return false;
        }
        if (vk == VK_UP || vk == VK_DOWN) {
            if (g_fovSel) {
                g_swallowUp[vk & 0xFF] = true;
                if (vk == VK_UP) {
                    g_fovSel = false;
                    g_sel = g_nativeRows - 1; // the row right above the FOV row
                    Log("fovui: row %d selected (above field of view)", g_sel);
                }
                // Down on the last row stays on the FOV row.
                return true;
            }
            if (vk == VK_DOWN && g_sel == g_nativeRows - 1) {
                g_fovSel = true;
                g_swallowUp[vk & 0xFF] = true; // the native list must not wrap to row 0
                Log("fovui: field of view row selected");
                return true;
            }
            if (vk == VK_DOWN) g_sel = (g_sel + 1) % g_nativeRows;
            else g_sel = (g_sel + g_nativeRows - 1) % g_nativeRows;
            return false;
        }
        if (vk == 'R' && g_fovSel) {
            FovSet(90, save);
            Log("fovui: reset -> 90 deg");
            return true;
        }
        return false;
    }
    if (m == WM_KEYUP || m == WM_SYSKEYUP) {
        int vk = (int)w & 0xFF;
        if (g_swallowUp[vk]) {
            g_swallowUp[vk] = false;
            return true;
        }
        return false;
    }
    if (m == WM_CAPTURECHANGED) {
        if (g_ownRelease) {
            g_ownRelease = false;
            return true;
        }
        if (g_dragging) {
            g_dragging = false;
            Log("fovui: slider drag cancelled (capture lost) -> %d deg", FovCurrent());
        }
        return false;
    }
    if (m == WM_LBUTTONDOWN) {
        RECT rc;
        GetClientRect(h, &rc);
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return false;
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        int row = FovUiHitRow(x, y, cw, ch);
        if (row == g_nativeRows) {
            g_fovSel = true;
            g_clickHeld = true;
            if (InValueColumn(x, cw, ch)) {
                g_dragging = true;
                SetCapture(h);
                SetFromX(x, cw, ch, save);
                Log("fovui: slider click x=%d -> %d deg", x, FovCurrent());
            } else {
                Log("fovui: field of view row clicked -> selected");
            }
            return true;
        }
        if (row >= 0) {
            // Click on a native option row: the game selects it, keep our mirror in sync.
            g_sel = row;
            g_fovSel = false;
        }
        return false;
    }
    if (m == WM_MOUSEMOVE) {
        // No hover behaviour at all: only an active drag consumes mouse movement.
        if (!g_dragging) return false;
        RECT rc;
        GetClientRect(h, &rc);
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return true;
        SetFromX((short)LOWORD(l), cw, ch, save);
        return true;
    }
    if (m == WM_LBUTTONUP) {
        if (!g_dragging && !g_clickHeld) return false;
        bool wasDrag = g_dragging;
        g_dragging = false;
        g_clickHeld = false;
        if (wasDrag && GetCapture() == h) {
            g_ownRelease = true;
            ReleaseCapture();
            g_ownRelease = false;
        }
        if (wasDrag) Log("fovui: slider release -> %d deg", FovCurrent());
        return true;
    }
    return false;
}

// Called from Present (before NetUiDraw) so the handler is registered as soon as the window exists.
void FovUiFrame() {
    if (g_force == -1) return;
    WndHookAdd(FovUiWndProc);
    WndHookInstall();
}

} // namespace r6v2
