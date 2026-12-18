// Direct3D 9 hooks: presentation parameters (resolution, window mode, vsync),
// frame limiter + fps measurement, version overlay and (test mode) back
// buffer screenshots. d3d9.dll itself is untouched so DXVK can still be used.
#include "state.h"
#include "log.h"
#include <d3d9.h>
#include <mmsystem.h>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "d3dxfont.h"
#include "steamnet.h"

#pragma comment(lib, "winmm.lib")

#ifndef MOD_VERSION
#define MOD_VERSION "0.0.0-dev"
#endif

namespace r6v2 {


using Direct3DCreate9_t = IDirect3D9*(WINAPI*)(UINT);
using CreateDevice_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                     IDirect3DDevice9**);
using Reset_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using SCPresent_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);

static Direct3DCreate9_t oDirect3DCreate9 = nullptr;
static CreateDevice_t oCreateDevice = nullptr;
static Reset_t oReset = nullptr;
static Present_t oPresent = nullptr;
static SCPresent_t oSCPresent = nullptr;
static bool g_exFallback = false; // device/D3D came from the Direct3D9Ex fallback (QA / no legacy D3D)
static void ReapplyDeviceHooks(void** vt);

static ID3DXFontMin* g_font = nullptr;
static bool g_fontTried = false;
static int g_bbW = 0, g_bbH = 0;
static bool g_deviceSeen = false;
static unsigned g_presentCalls = 0;

static void PatchVtbl(void** vtbl, int idx, void* hook, void** orig) {
    if (vtbl[idx] == hook) return;
    DWORD old;
    VirtualProtect(&vtbl[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *orig = vtbl[idx];
    vtbl[idx] = hook;
    VirtualProtect(&vtbl[idx], sizeof(void*), old, &old);
}

// ------------------------------------------------------------ limiter ----
static LARGE_INTEGER g_qpf;
static HANDLE g_timer = nullptr;
static LONGLONG g_next = 0;

static void Limit() {
    int cap = g.cfg.fpsCap;
    if (cap <= 0) return;
    LONGLONG period = g_qpf.QuadPart / cap;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_next == 0 || now.QuadPart - g_next > period * 4) g_next = now.QuadPart; // resync after hitches
    LONGLONG target = g_next + period;
    LONGLONG remain = target - now.QuadPart;
    if (remain > 0) {
        LONGLONG us = remain * 1000000 / g_qpf.QuadPart;
        if (us > 1500 && g_timer) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(us - 1000) * 10; // 100 ns units, relative
            SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(g_timer, INFINITE);
        } else if (us > 2500) {
            Sleep((DWORD)(us / 1000 - 1));
        }
        do { QueryPerformanceCounter(&now); } while (now.QuadPart < target);
        g_next = target;
    } else {
        g_next = now.QuadPart;
    }
}

// -------------------------------------------------------------- stats ----
static LONGLONG g_statStart = 0, g_lastFrame = 0, g_firstFrame = 0;
static int g_statFrames = 0;
static double g_minMs = 1e9, g_maxMs = 0;
static unsigned g_totalFrames = 0;

static void Stats() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_firstFrame) { g_firstFrame = now.QuadPart; g_statStart = now.QuadPart; g_lastFrame = now.QuadPart; return; }
    double ms = double(now.QuadPart - g_lastFrame) * 1000.0 / g_qpf.QuadPart;
    if (ms > 100.0 && g.park) Log("hitch: frame %.0f ms at %.3f s", ms, double(now.QuadPart - g_firstFrame) / g_qpf.QuadPart);
    g_lastFrame = now.QuadPart;
    if (ms < g_minMs) g_minMs = ms;
    if (ms > g_maxMs) g_maxMs = ms;
    ++g_statFrames;
    ++g_totalFrames;
    double el = double(now.QuadPart - g_statStart) / g_qpf.QuadPart;
    if (el >= 5.0) {
        Log("fps: %.1f avg over %.1fs (frametime min %.2f ms, max %.2f ms, cap %d, backbuffer %dx%d, frames %u)",
            g_statFrames / el, el, g_minMs, g_maxMs, g.cfg.fpsCap, g_bbW, g_bbH, g_totalFrames);
        g_statStart = now.QuadPart;
        g_statFrames = 0;
        g_minMs = 1e9;
        g_maxMs = 0;
    }
}

static double SecondsSinceFirstFrame() {
    if (!g_firstFrame) return 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - g_firstFrame) / g_qpf.QuadPart;
}

// ------------------------------------------------------------ overlay ----
static void DrawOverlay(IDirect3DDevice9* dev) {
    if (!g.cfg.showVersion || InGameMap()) return;
    if (!g_font && !g_fontTried) {
        g_fontTried = true;
        HMODULE dx = GetModuleHandleW(L"d3dx9_36.dll");
        auto create = dx ? reinterpret_cast<D3DXCreateFontW_t>(GetProcAddress(dx, "D3DXCreateFontW")) : nullptr;
        int px = g_bbH > 0 ? (g_bbH / 72 < 12 ? 12 : g_bbH / 72) : 14;
        HRESULT hr = create ? create(dev, px, 0, FW_NORMAL, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Arial", &g_font)
              : E_FAIL;
        Log("overlay font: %s (hr=%08X, %dpx)", SUCCEEDED(hr) ? "ok" : "unavailable", hr, px);
    }
    if (!g_font) return;
    if (FAILED(dev->BeginScene())) return;
    RECT rc{0, 0, g_bbW - 8, g_bbH - 6};
    const wchar_t* txt = L"mod v" _CRT_WIDE(MOD_VERSION);
    RECT sh = rc;
    OffsetRect(&sh, 1, 1);
    g_font->DrawTextW(nullptr, txt, -1, &sh, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE, D3DCOLOR_ARGB(160, 0, 0, 0));
    g_font->DrawTextW(nullptr, txt, -1, &rc, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE, D3DCOLOR_ARGB(170, 255, 255, 255));
    dev->EndScene();
}

// --------------------------------------------------------- screenshot ----
static std::vector<double> g_shotTimes;
static size_t g_shotNext = 0;

static bool SaveBmp(const std::wstring& path, const D3DLOCKED_RECT& lr, int w, int h) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    int stride = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + stride * h;
    ih.biSize = sizeof ih;
    ih.biWidth = w;
    ih.biHeight = h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    DWORD wr;
    WriteFile(f, &fh, sizeof fh, &wr, nullptr);
    WriteFile(f, &ih, sizeof ih, &wr, nullptr);
    std::vector<BYTE> row(stride);
    for (int y = h - 1; y >= 0; --y) {
        const BYTE* src = static_cast<const BYTE*>(lr.pBits) + y * lr.Pitch;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        WriteFile(f, row.data(), stride, &wr, nullptr);
    }
    CloseHandle(f);
    return true;
}

static void Screenshot(IDirect3DDevice9* dev, const wchar_t* tag) {
    if (g.shotDir.empty()) { Log("screenshot skipped: no screenshot dir (--screenshot-dir)"); return; }
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    IDirect3DSurface9* src = bb;
    IDirect3DSurface9* resolved = nullptr;
    if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
        if (SUCCEEDED(dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr)) &&
            SUCCEEDED(dev->StretchRect(bb, nullptr, resolved, nullptr, D3DTEXF_NONE)))
            src = resolved;
    }
    IDirect3DSurface9* sys = nullptr;
    bool ok = false;
    if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(src, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            wchar_t name[128];
            swprintf_s(name, L"shot_%s_%ux%u.bmp", tag, d.Width, d.Height);
            std::wstring path = g.shotDir + name;
            ok = (d.Format == D3DFMT_X8R8G8B8 || d.Format == D3DFMT_A8R8G8B8) && SaveBmp(path, lr, d.Width, d.Height);
            sys->UnlockRect();
            LogW(L"screenshot %s: %s (format %d)", ok ? L"saved" : L"FAILED", path.c_str(), (int)d.Format);
        }
    }
    if (sys) sys->Release();
    if (resolved) resolved->Release();
    bb->Release();
}

static void MaybeScreenshot(IDirect3DDevice9* dev) {
    if (g_shotNext >= g_shotTimes.size()) return;
    double t = SecondsSinceFirstFrame();
    if (t < g_shotTimes[g_shotNext]) return;
    wchar_t tag[32];
    swprintf_s(tag, L"t%03d", (int)g_shotTimes[g_shotNext]);
    ++g_shotNext;
    Screenshot(dev, tag);
}

// --------------------------------------------------------- frame trace ----
// Test mode only: on request (devtools "trace") one frame of draw-related device calls is logged,
// to see how the game renders (scene vs. HUD/menus).
using SetRT_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetVP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using Clear_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using DP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DIP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DPUP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DIPUP_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT,
                                            const void*, UINT);
using SetDecl_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
using SetFVF_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD);
using SetVS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetVSC_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
using SetPS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using StretchRect_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                                  const RECT*, D3DTEXTUREFILTERTYPE);
using SetSS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);

static SetRT_t oSetRT; static SetVP_t oSetVP; static Clear_t oClear; static DP_t oDP; static DIP_t oDIP;
static DPUP_t oDPUP; static DIPUP_t oDIPUP; static SetDecl_t oSetDecl; static SetFVF_t oSetFVF; static SetVS_t oSetVS;
static SetVSC_t oSetVSC; static SetPS_t oSetPS; static StretchRect_t oStretchRect; static SetSS_t oSetSS;

static void SurfDesc(IDirect3DSurface9* s, char* out, size_t n) {
    if (!s) { strcpy_s(out, n, "null"); return; }
    D3DSURFACE_DESC d;
    if (FAILED(s->GetDesc(&d))) { strcpy_s(out, n, "?"); return; }
    sprintf_s(out, n, "%p %ux%u fmt=%d", s, d.Width, d.Height, (int)d.Format);
}
static HRESULT STDMETHODCALLTYPE tSetRT(IDirect3DDevice9* d, DWORD i, IDirect3DSurface9* s) {
    if (g_tracing) { char b[96]; SurfDesc(s, b, sizeof b); DevTrace("SetRenderTarget(%u, %s)", i, b); }
    return oSetRT(d, i, s);
}
static HRESULT STDMETHODCALLTYPE tSetVP(IDirect3DDevice9* d, const D3DVIEWPORT9* v) {
    if (g_tracing && v) DevTrace("SetViewport(%u,%u %ux%u z %.2f-%.2f)", v->X, v->Y, v->Width, v->Height, v->MinZ, v->MaxZ);
    return oSetVP(d, v);
}
static HRESULT STDMETHODCALLTYPE tClear(IDirect3DDevice9* d, DWORD c, const D3DRECT* r, DWORD f, D3DCOLOR col, float z, DWORD s) {
    if (g_tracing) DevTrace("Clear(count=%u flags=%X color=%08X)", c, f, col);
    return oClear(d, c, r, f, col, z, s);
}
static HRESULT STDMETHODCALLTYPE tDP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT sv, UINT n) {
    if (g_tracing) DevTrace("DrawPrimitive(type=%d start=%u prims=%u)", t, sv, n);
    return oDP(d, t, sv, n);
}
static HRESULT STDMETHODCALLTYPE tDIP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT bv, UINT mi, UINT nv, UINT si, UINT pc) {
    if (g_tracing) DevTrace("DrawIndexedPrimitive(type=%d base=%d verts=%u prims=%u)", t, bv, nv, pc);
    return oDIP(d, t, bv, mi, nv, si, pc);
}
static HRESULT STDMETHODCALLTYPE tDPUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT n, const void* v, UINT stride) {
    if (g_tracing) {
        const float* f = static_cast<const float*>(v);
        DevTrace("DrawPrimitiveUP(type=%d prims=%u stride=%u v0=%.1f %.1f %.3f %.3f v1=%.1f %.1f)", t, n, stride, f[0], f[1],
                 f[2], f[3], f[stride / 4], f[stride / 4 + 1]);
    }
    return oDPUP(d, t, n, v, stride);
}
static HRESULT STDMETHODCALLTYPE tDIPUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT mi, UINT nv, UINT pc, const void* idx,
                                        D3DFORMAT fmt, const void* v, UINT stride) {
    if (g_tracing) {
        const float* f = static_cast<const float*>(v);
        DevTrace("DrawIndexedPrimitiveUP(type=%d verts=%u prims=%u stride=%u v0=%.1f %.1f %.3f %.3f)", t, nv, pc, stride, f[0],
                 f[1], f[2], f[3]);
    }
    return oDIPUP(d, t, mi, nv, pc, idx, fmt, v, stride);
}
static HRESULT STDMETHODCALLTYPE tSetDecl(IDirect3DDevice9* d, IDirect3DVertexDeclaration9* decl) {
    if (g_tracing && decl) {
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
        UINT n = MAXD3DDECLLENGTH + 1;
        char b[512] = "";
        size_t o = 0;
        if (SUCCEEDED(decl->GetDeclaration(el, &n)))
            for (UINT i = 0; i < n && el[i].Stream != 0xFF && o < 480; ++i)
                o += sprintf_s(b + o, sizeof b - o, " [s%u o%u t%u u%u i%u]", el[i].Stream, el[i].Offset, el[i].Type,
                               el[i].Usage, el[i].UsageIndex);
        DevTrace("SetVertexDeclaration(%p:%s)", decl, b);
    }
    return oSetDecl(d, decl);
}
static HRESULT STDMETHODCALLTYPE tSetFVF(IDirect3DDevice9* d, DWORD fvf) {
    if (g_tracing) DevTrace("SetFVF(%X)", fvf);
    return oSetFVF(d, fvf);
}
static HRESULT STDMETHODCALLTYPE tSetVS(IDirect3DDevice9* d, IDirect3DVertexShader9* s) {
    if (g_tracing) DevTrace("SetVertexShader(%p)", s);
    return oSetVS(d, s);
}
static HRESULT STDMETHODCALLTYPE tSetVSC(IDirect3DDevice9* d, UINT r, const float* f, UINT n) {
    if (g_tracing && f) {
        char b[700] = "";
        size_t o = 0;
        for (UINT i = 0; i < n && i < 8 && o < 640; ++i)
            o += sprintf_s(b + o, sizeof b - o, " c%u(%.4g %.4g %.4g %.4g)", r + i, f[i * 4], f[i * 4 + 1], f[i * 4 + 2], f[i * 4 + 3]);
        DevTrace("SetVSConstF(start=%u count=%u)%s", r, n, b);
    }
    return oSetVSC(d, r, f, n);
}
static HRESULT STDMETHODCALLTYPE tSetPS(IDirect3DDevice9* d, IDirect3DPixelShader9* s) {
    if (g_tracing) DevTrace("SetPixelShader(%p)", s);
    return oSetPS(d, s);
}
static HRESULT STDMETHODCALLTYPE tStretchRect(IDirect3DDevice9* d, IDirect3DSurface9* a, const RECT* ra, IDirect3DSurface9* b,
                                              const RECT* rb, D3DTEXTUREFILTERTYPE f) {
    if (g_tracing) { char x[96], y[96]; SurfDesc(a, x, sizeof x); SurfDesc(b, y, sizeof y); DevTrace("StretchRect(%s -> %s)", x, y); }
    return oStretchRect(d, a, ra, b, rb, f);
}
static HRESULT STDMETHODCALLTYPE tSetSS(IDirect3DDevice9* d, UINT s, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) {
    if (g_tracing) DevTrace("SetStreamSource(%u, %p, off=%u stride=%u)", s, vb, off, stride);
    return oSetSS(d, s, vb, off, stride);
}

static void InstallTraceHooks(void** vt) {
    PatchVtbl(vt, 34, reinterpret_cast<void*>(tStretchRect), reinterpret_cast<void**>(&oStretchRect));
    PatchVtbl(vt, 37, reinterpret_cast<void*>(tSetRT), reinterpret_cast<void**>(&oSetRT));
    PatchVtbl(vt, 43, reinterpret_cast<void*>(tClear), reinterpret_cast<void**>(&oClear));
    PatchVtbl(vt, 47, reinterpret_cast<void*>(tSetVP), reinterpret_cast<void**>(&oSetVP));
    PatchVtbl(vt, 81, reinterpret_cast<void*>(tDP), reinterpret_cast<void**>(&oDP));
    PatchVtbl(vt, 82, reinterpret_cast<void*>(tDIP), reinterpret_cast<void**>(&oDIP));
    PatchVtbl(vt, 83, reinterpret_cast<void*>(tDPUP), reinterpret_cast<void**>(&oDPUP));
    PatchVtbl(vt, 84, reinterpret_cast<void*>(tDIPUP), reinterpret_cast<void**>(&oDIPUP));
    PatchVtbl(vt, 87, reinterpret_cast<void*>(tSetDecl), reinterpret_cast<void**>(&oSetDecl));
    PatchVtbl(vt, 89, reinterpret_cast<void*>(tSetFVF), reinterpret_cast<void**>(&oSetFVF));
    PatchVtbl(vt, 92, reinterpret_cast<void*>(tSetVS), reinterpret_cast<void**>(&oSetVS));
    PatchVtbl(vt, 94, reinterpret_cast<void*>(tSetVSC), reinterpret_cast<void**>(&oSetVSC));
    PatchVtbl(vt, 100, reinterpret_cast<void*>(tSetSS), reinterpret_cast<void**>(&oSetSS));
    PatchVtbl(vt, 107, reinterpret_cast<void*>(tSetPS), reinterpret_cast<void**>(&oSetPS));
    Log("D3D trace hooks installed (test mode)");
}

void BurstOnPresent(IDirect3DDevice9* dev);
// -------------------------------------------------------------- hooks ----
static void BeforePresent(IDirect3DDevice9* dev) {
    ++g_presentCalls;
    if (g_exFallback) { void** vt = *reinterpret_cast<void***>(dev); ReapplyDeviceHooks(vt); }
    if (!g_bbW) { // late attach: we did not see CreateDevice/Reset
        IDirect3DSurface9* bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            D3DSURFACE_DESC d;
            bb->GetDesc(&d);
            g_bbW = d.Width;
            g_bbH = d.Height;
            bb->Release();
            Log("first Present seen without CreateDevice/Reset: back buffer %dx%d", g_bbW, g_bbH);
        }
    }
    FovUpdate(g_bbW, g_bbH);
    BurstOnPresent(dev);
    DrawOverlay(dev);
    NetUiDraw(dev, g_bbW, g_bbH);
    FovUiFrame();
    FovUiDraw(dev, g_bbW, g_bbH);
    MaybeScreenshot(dev);
    char tag[64];
    if (DevTakeShotRequest(tag, sizeof tag)) {
        wchar_t wt[64];
        swprintf_s(wt, L"%hs", tag);
        Screenshot(dev, wt);
    }
    Limit();
    Stats();
}

static thread_local bool t_inPresent = false;
// First function found in each slot (never one of ours): used on re-entry, so a hook that was put
// in front of ours and calls our function again can never loop.
static Present_t fPresent = nullptr;
static SCPresent_t fSCPresent = nullptr;
static Reset_t fReset = nullptr;

static HRESULT STDMETHODCALLTYPE hPresent(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
    if (t_inPresent) return fPresent(dev, a, b, w, r);
    t_inPresent = true;
    BeforePresent(dev);
    HRESULT hr = oPresent(dev, a, b, w, r);
    DevFrameBegin();
    t_inPresent = false;
    return hr;
}

static HRESULT STDMETHODCALLTYPE hSCPresent(IDirect3DSwapChain9* sc, const RECT* a, const RECT* b, HWND w,
                              const RGNDATA* r, DWORD fl) {
    if (t_inPresent) return fSCPresent(sc, a, b, w, r, fl);
    t_inPresent = true;
    IDirect3DDevice9* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(&dev)) && dev) {
        BeforePresent(dev);
        dev->Release();
    }
    HRESULT hr = oSCPresent(sc, a, b, w, r, fl);
    DevFrameBegin();
    t_inPresent = false;
    return hr;
}

static void LogPP(const char* what, const D3DPRESENT_PARAMETERS* pp) {
    Log("%s: %ux%u fmt=%d count=%u ms=%d swap=%d hwnd=%p windowed=%d ds=%d dsfmt=%d flags=%X refresh=%u interval=%X",
        what, pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->BackBufferCount,
        pp->MultiSampleType, pp->SwapEffect, pp->hDeviceWindow, pp->Windowed, pp->EnableAutoDepthStencil,
        pp->AutoDepthStencilFormat, pp->Flags, pp->FullScreen_RefreshRateInHz, pp->PresentationInterval);
}

static void FixPP(D3DPRESENT_PARAMETERS* pp, bool allowAdopt = false) {
    bool fullscreen = g.cfg.mode == WindowMode::Fullscreen && !g.test;
    if (g.forceSize) {
        UINT rw = pp->BackBufferWidth, rh = pp->BackBufferHeight;
        // A resolution chosen in the game's video menu arrives as a new Reset (or a new device) with
        // the game's own size. Adopt it, remember it in r6v2mod.ini and let the launcher write it
        // into the game's ini on the next start. At startup the launcher already wrote our size, so
        // a different request there is ignored.
        if (allowAdopt && rw >= 640 && rh >= 360 && rw <= 8192 && rh <= 8192 &&
            (rw != (UINT)g.cfg.width || rh != (UINT)g.cfg.height)) {
            Log("resolution: game requested %ux%u (was %dx%d): adopting%s", rw, rh, g.cfg.width, g.cfg.height,
                g.test ? " (test mode, not saved)" : " and saving");
            g.cfg.width = (int)rw;
            g.cfg.height = (int)rh;
            if (!g.test) SaveSettings(g.cfg);
        }
        pp->BackBufferWidth = g.cfg.width;
        pp->BackBufferHeight = g.cfg.height;
    }
    if (fullscreen) {
        pp->Windowed = FALSE;
        if (pp->BackBufferFormat == D3DFMT_UNKNOWN) pp->BackBufferFormat = D3DFMT_X8R8G8B8;
    } else {
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
    }
    pp->PresentationInterval = (g.cfg.vsync && !g.test) ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;
    g_bbW = pp->BackBufferWidth;
    g_bbH = pp->BackBufferHeight;
}

static thread_local bool t_inReset = false;
static HRESULT STDMETHODCALLTYPE hReset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp) {
    if (t_inReset) return fReset(d, pp);
    struct G { G() { t_inReset = true; } ~G() { t_inReset = false; } } guard;
    LogPP("Reset(game)", pp);
    FixPP(pp, true);
    LogPP("Reset(mod)", pp);
    if (g_font) g_font->OnLostDevice();
    NetUiDevLost();
    FovUiDevLost();
    void** vtBefore = *reinterpret_cast<void***>(d);
    HRESULT hr = oReset(d, pp);
    void** vtAfter = *reinterpret_cast<void***>(d);
    Log("hReset vtable before=%p after=%p", vtBefore, vtAfter);
    if (hr == D3D_OK) { // a Reset may hand out a fresh device vtable: put our pool hooks back at once
        ReapplyDeviceHooks(vtAfter);
    }
    if (g_font) g_font->OnResetDevice();
    NetUiDevReset();
    FovUiDevReset();
    Log("Reset -> %08X", hr);
    if (SUCCEEDED(hr)) PlaceMainWindow(g.mainWnd, pp->BackBufferWidth, pp->BackBufferHeight);
    return hr;
}

static IDirect3DDevice9* g_dev = nullptr;   // the game's device (one reference held, see HookDevice)
static IDirect3DSwapChain9* g_sc = nullptr;


using CreateTexture_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                    IDirect3DTexture9**, HANDLE*);
using CreateVolTex_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                   IDirect3DVolumeTexture9**, HANDLE*);
using CreateCubeTex_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                    IDirect3DCubeTexture9**, HANDLE*);
using CreateVB_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*);
using CreateIB_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**,
                                               HANDLE*);
static CreateTexture_t oCreateTexture = nullptr;
static CreateVolTex_t oCreateVolTex = nullptr;
static CreateCubeTex_t oCreateCubeTex = nullptr;
static CreateVB_t oCreateVB = nullptr;
static CreateIB_t oCreateIB = nullptr;

// D3D9Ex devices reject D3DPOOL_MANAGED (D3DERR_INVALIDCALL). The game was written for plain
// D3D9 and creates most menu textures / vertex buffers as managed. Only on the Ex fallback path
// these hooks turn managed resources into dynamic default-pool ones, which behave the same for
// the game (created empty, filled with Lock, drawn) and let the real game run on desktops where
// legacy D3D9 cannot create a device (QA). Never installed when legacy D3D9 works.
static DWORD ExUsage(DWORD usage) {
    if (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL | D3DUSAGE_QUERY_LEGACYBUMPMAP)) return usage;
    return usage | D3DUSAGE_DYNAMIC;
}
static HRESULT STDMETHODCALLTYPE hCreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD usage, D3DFORMAT fmt,
                                                D3DPOOL pool, IDirect3DTexture9** out, HANDLE* sh) {
    if (pool == D3DPOOL_MANAGED) { pool = D3DPOOL_DEFAULT; usage = ExUsage(usage); }
    HRESULT hr = oCreateTexture(d, w, h, lv, usage, fmt, pool, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExTex FAIL %08X %ux%u lv=%u usage=%X fmt=%d pool=%d", hr, w, h, lv, usage, (int)fmt, (int)pool);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateVolTex(IDirect3DDevice9* d, UINT w, UINT h, UINT dp, UINT lv, DWORD usage,
                                               D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9** out, HANDLE* sh) {
    if (pool == D3DPOOL_MANAGED) { pool = D3DPOOL_DEFAULT; usage = ExUsage(usage); }
    HRESULT hr = oCreateVolTex(d, w, h, dp, lv, usage, fmt, pool, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExVolTex FAIL %08X %ux%ux%u usage=%X fmt=%d pool=%d", hr, w, h, dp, usage, (int)fmt, (int)pool);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateCubeTex(IDirect3DDevice9* d, UINT edge, UINT lv, DWORD usage, D3DFORMAT fmt,
                                                D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE* sh) {
    if (pool == D3DPOOL_MANAGED) { pool = D3DPOOL_DEFAULT; usage = ExUsage(usage); }
    HRESULT hr = oCreateCubeTex(d, edge, lv, usage, fmt, pool, out, sh);
    if (g_exFallback) Log("ExCube %08X edge=%u lv=%u usage=%X fmt=%d pool=%d out=%p", hr, edge, lv, usage, (int)fmt, (int)pool, out ? *out : nullptr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateVB(IDirect3DDevice9* d, UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
                                           IDirect3DVertexBuffer9** out, HANDLE* sh) {
    if (pool == D3DPOOL_MANAGED) { pool = D3DPOOL_DEFAULT; usage = ExUsage(usage); }
    HRESULT hr = oCreateVB(d, len, usage, fvf, pool, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExVB FAIL %08X len=%u usage=%X fvf=%X pool=%d", hr, len, usage, fvf, (int)pool);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateIB(IDirect3DDevice9* d, UINT len, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                           IDirect3DIndexBuffer9** out, HANDLE* sh) {
    if (pool == D3DPOOL_MANAGED) { pool = D3DPOOL_DEFAULT; usage = ExUsage(usage); }
    HRESULT hr = oCreateIB(d, len, usage, fmt, pool, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExIB FAIL %08X len=%u usage=%X fmt=%d pool=%d", hr, len, usage, (int)fmt, (int)pool);
    return hr;
}

using CreateRT_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                               IDirect3DSurface9**, HANDLE*);
using CreateDS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                               IDirect3DSurface9**, HANDLE*);
using CreateOff_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DPOOL, IDirect3DSurface9**, HANDLE*);
static CreateRT_t oCreateRT = nullptr;
static CreateDS_t oCreateDS = nullptr;
static CreateOff_t oCreateOff = nullptr;
static HRESULT STDMETHODCALLTYPE hCreateRT(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
                                           DWORD msq, BOOL lockable, IDirect3DSurface9** out, HANDLE* sh) {
    HRESULT hr = oCreateRT(d, w, h, fmt, ms, msq, lockable, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExRT FAIL %08X %ux%u fmt=%d ms=%d lock=%d", hr, w, h, (int)fmt, (int)ms, (int)lockable);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateDS(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
                                           DWORD msq, BOOL discard, IDirect3DSurface9** out, HANDLE* sh) {
    HRESULT hr = oCreateDS(d, w, h, fmt, ms, msq, discard, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExDS FAIL %08X %ux%u fmt=%d ms=%d", hr, w, h, (int)fmt, (int)ms);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreateOff(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool,
                                            IDirect3DSurface9** out, HANDLE* sh) {
    HRESULT hr = oCreateOff(d, w, h, fmt, pool, out, sh);
    if (FAILED(hr) && g_exFallback) Log("ExOff FAIL %08X %ux%u fmt=%d pool=%d", hr, w, h, (int)fmt, (int)pool);
    return hr;
}

using CreateVS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
using CreatePS_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
static CreateVS_t oCreateVS = nullptr;
static CreatePS_t oCreatePS = nullptr;
static HRESULT STDMETHODCALLTYPE hCreateVS(IDirect3DDevice9* d, const DWORD* code, IDirect3DVertexShader9** out) {
    if (!oCreateVS) { Log("hCreateVS: oCreateVS NULL!"); return E_FAIL; }
    HRESULT hr = oCreateVS(d, code, out);
    if (g_exFallback) Log("ExVS %08X out=%p", hr, out ? *out : nullptr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE hCreatePS(IDirect3DDevice9* d, const DWORD* code, IDirect3DPixelShader9** out) {
    if (!oCreatePS) { Log("hCreatePS: oCreatePS NULL!"); return E_FAIL; }
    HRESULT hr = oCreatePS(d, code, out);
    if (g_exFallback) Log("ExPS %08X out=%p", hr, out ? *out : nullptr);
    return hr;
}
static void HookExPoolEmulation(void** vt) {
    if (!g_exFallback) return;
    PatchVtbl(vt, 91, reinterpret_cast<void*>(hCreateVS), reinterpret_cast<void**>(&oCreateVS));
    PatchVtbl(vt, 106, reinterpret_cast<void*>(hCreatePS), reinterpret_cast<void**>(&oCreatePS));
    PatchVtbl(vt, 28, reinterpret_cast<void*>(hCreateRT), reinterpret_cast<void**>(&oCreateRT));
    PatchVtbl(vt, 29, reinterpret_cast<void*>(hCreateDS), reinterpret_cast<void**>(&oCreateDS));
    PatchVtbl(vt, 36, reinterpret_cast<void*>(hCreateOff), reinterpret_cast<void**>(&oCreateOff));
    PatchVtbl(vt, 23, reinterpret_cast<void*>(hCreateTexture), reinterpret_cast<void**>(&oCreateTexture));
    PatchVtbl(vt, 24, reinterpret_cast<void*>(hCreateVolTex), reinterpret_cast<void**>(&oCreateVolTex));
    PatchVtbl(vt, 25, reinterpret_cast<void*>(hCreateCubeTex), reinterpret_cast<void**>(&oCreateCubeTex));
    PatchVtbl(vt, 26, reinterpret_cast<void*>(hCreateVB), reinterpret_cast<void**>(&oCreateVB));
    PatchVtbl(vt, 27, reinterpret_cast<void*>(hCreateIB), reinterpret_cast<void**>(&oCreateIB));
    Log("D3D9Ex fallback: managed pool mapped to dynamic default (textures/VB/IB)");
}

static DWORD WINAPI ExReapplyThread(LPVOID) {
    // On the D3D9Ex fallback the runtime restores the device vtable entries to its own functions
    // shortly after CreateDevice/Reset (observed ~70 ms after Reset), which would drop the managed
    // pool mapping right when the game creates resources. Keep putting our hooks back in front.
    for (;;) {
        if (g_dev) {
            __try {
                void** vt = *reinterpret_cast<void***>(g_dev);
                ReapplyDeviceHooks(vt);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        Sleep(1);
    }
    return 0;
}

static void HookDevice(IDirect3DDevice9* dev) {
    void** vt = *reinterpret_cast<void***>(dev);
    PatchVtbl(vt, 16, reinterpret_cast<void*>(hReset), reinterpret_cast<void**>(&oReset));
    PatchVtbl(vt, 17, reinterpret_cast<void*>(hPresent), reinterpret_cast<void**>(&oPresent));
    HookExPoolEmulation(vt);
    if (g.test && !oSetRT) InstallTraceHooks(vt);
    if (g_exFallback) {
        static bool started = false;
        if (!started) { started = true; HANDLE t = CreateThread(nullptr, 0, ExReapplyThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    }
    if (!fReset) fReset = oReset;
    if (!fPresent) fPresent = oPresent;
    IDirect3DSwapChain9* sc = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &sc)) && sc) {
        void** svt = *reinterpret_cast<void***>(sc);
        PatchVtbl(svt, 3, reinterpret_cast<void*>(hSCPresent), reinterpret_cast<void**>(&oSCPresent));
        if (!fSCPresent) fSCPresent = oSCPresent;
        sc->Release();
    }
}

// Something else (e.g. the Steam overlay once it attaches, ~10 s after the start) may write its own
// hook over our vtable slot, or give the object another vtable. Put ours back in front and chain to
// whatever is there now. Called from the injected DLL's worker thread.
static int Rechain(void** vt, int idx, void* ours, void** orig, const char* name) {
    void* cur = vt[idx];
    if (cur == ours) return 0;
    Log("D3D: %s slot was replaced (%p, ours %p): our hook re-applied in front of it", name, cur, ours);
    DWORD old;
    VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *orig = cur;
    vt[idx] = ours;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return 1;
}

static void ReapplyDeviceHooks(void** vt) {
    Rechain(vt, 16, reinterpret_cast<void*>(hReset), reinterpret_cast<void**>(&oReset), "Reset");
    Rechain(vt, 17, reinterpret_cast<void*>(hPresent), reinterpret_cast<void**>(&oPresent), "Present");
    if (!g_exFallback) return;
    Rechain(vt, 23, reinterpret_cast<void*>(hCreateTexture), reinterpret_cast<void**>(&oCreateTexture), "CreateTexture");
    Rechain(vt, 24, reinterpret_cast<void*>(hCreateVolTex), reinterpret_cast<void**>(&oCreateVolTex), "CreateVolumeTexture");
    Rechain(vt, 25, reinterpret_cast<void*>(hCreateCubeTex), reinterpret_cast<void**>(&oCreateCubeTex), "CreateCubeTexture");
    Rechain(vt, 26, reinterpret_cast<void*>(hCreateVB), reinterpret_cast<void**>(&oCreateVB), "CreateVertexBuffer");
    Rechain(vt, 27, reinterpret_cast<void*>(hCreateIB), reinterpret_cast<void**>(&oCreateIB), "CreateIndexBuffer");
    Rechain(vt, 28, reinterpret_cast<void*>(hCreateRT), reinterpret_cast<void**>(&oCreateRT), "CreateRenderTarget");
    Rechain(vt, 29, reinterpret_cast<void*>(hCreateDS), reinterpret_cast<void**>(&oCreateDS), "CreateDepthStencilSurface");
    Rechain(vt, 36, reinterpret_cast<void*>(hCreateOff), reinterpret_cast<void**>(&oCreateOff), "CreateOffscreenPlainSurface");
    Rechain(vt, 91, reinterpret_cast<void*>(hCreateVS), reinterpret_cast<void**>(&oCreateVS), "CreateVertexShader");
    Rechain(vt, 106, reinterpret_cast<void*>(hCreatePS), reinterpret_cast<void**>(&oCreatePS), "CreatePixelShader");
}

int D3DWatchdog() {
    if (!g_dev) return 0;
    int n = 0;
    __try {
        void** vt = *reinterpret_cast<void***>(g_dev);
        n += (int)0;
        ReapplyDeviceHooks(vt);
        if (g_sc) {
            void** svt = *reinterpret_cast<void***>(g_sc);
            n += Rechain(svt, 3, reinterpret_cast<void*>(hSCPresent), reinterpret_cast<void**>(&oSCPresent), "SwapChain::Present");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_dev = nullptr;
        g_sc = nullptr;
    }
    return n;
}

unsigned D3DPresentCount() { return g_presentCalls; }

static HRESULT STDMETHODCALLTYPE hCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                 D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    if (g.fakeDeskW > 0 && g.park) { // QA: emulate the user's 3440x1440 fullscreen request on a smaller desktop
        pp->BackBufferWidth = (UINT)g.fakeDeskW;
        pp->BackBufferHeight = (UINT)g.fakeDeskH;
        pp->Windowed = FALSE;
    }
    LogPP("CreateDevice(game)", pp);
    FixPP(pp, g_deviceSeen);
    LogPP("CreateDevice(mod)", pp);
    HRESULT hr = oCreateDevice(d3d, adapter, type, focus, flags, pp, out);
    Log("CreateDevice adapter=%u type=%d focus=%p flags=%X -> %08X", adapter, type, focus, flags, hr);
    if (FAILED(hr) && !pp->Windowed) {
        Log("exclusive fullscreen failed, falling back to borderless");
        g.cfg.mode = WindowMode::Borderless;
        FixPP(pp);
        hr = oCreateDevice(d3d, adapter, type, focus, flags, pp, out);
        Log("CreateDevice (borderless) -> %08X", hr);
    }
    if (SUCCEEDED(hr) && out && *out) {
        HookDevice(*out);
        g_deviceSeen = true;
        if (!g_dev) {   // keep it for the watchdog (the extra reference only matters at process exit)
            g_dev = *out;
            g_dev->AddRef();
            if (FAILED(g_dev->GetSwapChain(0, &g_sc))) g_sc = nullptr;
        }
        // The window the device renders into is the main window, whatever was guessed at creation.
        HWND dw = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
        if (dw && dw != g.mainWnd) AdoptMainWindow(dw);
        PlaceMainWindow(g.mainWnd, pp->BackBufferWidth, pp->BackBufferHeight);
    }
    return hr;
}

using GetAdapterDisplayMode_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDISPLAYMODE*);
static GetAdapterDisplayMode_t oGetAdapterDisplayMode = nullptr;
static HRESULT STDMETHODCALLTYPE hGetAdapterDisplayMode(IDirect3D9* d3d, UINT adapter, D3DDISPLAYMODE* mode) {
    HRESULT hr = oGetAdapterDisplayMode(d3d, adapter, mode);
    if (SUCCEEDED(hr) && mode && g.fakeDeskW > 0) {
        mode->Width = (UINT)g.fakeDeskW;
        mode->Height = (UINT)g.fakeDeskH;
    }
    return hr;
}

// ------------------------------------------------------------ display modes ----
// The video menu builds its resolution list from Direct3D's adapter modes. Monitors often do not
// report ultrawide modes (or the game filters them out), so we add the common 21:9/32:9 modes and
// the current desktop mode to the list. The game only uses width/height; refresh is 60.
using GetAdapterModeCount_t = UINT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DFORMAT);
using EnumAdapterModes_t = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE*);
static GetAdapterModeCount_t oGetAdapterModeCount = nullptr;
static EnumAdapterModes_t oEnumAdapterModes = nullptr;
static UINT g_modeAdapter = 0xFFFFFFFF;
static D3DFORMAT g_modeFormat = D3DFMT_UNKNOWN;
static std::vector<D3DDISPLAYMODE> g_modes;

static void BuildModes(IDirect3D9* d3d, UINT adapter, D3DFORMAT format) {
    g_modes.clear();
    UINT real = 0;
    if (oGetAdapterModeCount) real = oGetAdapterModeCount(d3d, adapter, format);
    for (UINT i = 0; i < real; ++i) {
        D3DDISPLAYMODE m{};
        if (oEnumAdapterModes && SUCCEEDED(oEnumAdapterModes(d3d, adapter, format, i, &m))) g_modes.push_back(m);
    }
    auto add = [&](UINT w, UINT h) {
        if (w < 640 || h < 360 || w > 8192 || h > 8192) return;
        for (const auto& m : g_modes) if (m.Width == w && m.Height == h) return;
        D3DDISPLAYMODE m{};
        m.Width = w; m.Height = h; m.RefreshRate = 60; m.Format = format;
        g_modes.push_back(m);
    };
    add(2560, 1080); add(3440, 1440); add(3840, 1080); add(5120, 1440); add(2560, 1440);
    D3DDISPLAYMODE desk{};
    if (oGetAdapterDisplayMode && SUCCEEDED(oGetAdapterDisplayMode(d3d, adapter, &desk))) add(desk.Width, desk.Height);
    if (g.fakeDeskW > 0) add((UINT)g.fakeDeskW, (UINT)g.fakeDeskH);
    g_modeAdapter = adapter;
    g_modeFormat = format;
    Log("modes: adapter %u format %d: %u real modes + ultrawide/desktop extras -> %u total", adapter, (int)format, real,
        (unsigned)g_modes.size());
}

static UINT STDMETHODCALLTYPE hGetAdapterModeCount(IDirect3D9* d3d, UINT adapter, D3DFORMAT format) {
    if (!oGetAdapterModeCount || adapter != 0) return oGetAdapterModeCount ? oGetAdapterModeCount(d3d, adapter, format) : 0;
    if (g_modeAdapter != adapter || g_modeFormat != format) BuildModes(d3d, adapter, format);
    return (UINT)g_modes.size();
}

static HRESULT STDMETHODCALLTYPE hEnumAdapterModes(IDirect3D9* d3d, UINT adapter, D3DFORMAT format, UINT mode,
                                                   D3DDISPLAYMODE* out) {
    if (!oEnumAdapterModes) return D3DERR_INVALIDCALL;
    if (adapter != 0 || !out) return oEnumAdapterModes(d3d, adapter, format, mode, out);
    if (g_modeAdapter != adapter || g_modeFormat != format) BuildModes(d3d, adapter, format);
    if (mode >= g_modes.size()) return D3DERR_INVALIDCALL;
    *out = g_modes[mode];
    return D3D_OK;
}

static IDirect3D9* CreateWithEx(UINT sdk, bool force) {
    // QA / fallback path: Direct3D9Ex works on desktops where the legacy Direct3DCreate9 /
    // CreateDevice fails with D3DERR_NOTAVAILABLE (headless / inactive input desktop). The
    // returned pointer is an IDirect3D9Ex whose base IDirect3D9 vtable has the same slots, so
    // every hook in this file keeps working. Never used when legacy Direct3DCreate9 succeeds,
    // unless R6V2MOD_D3D9EX=1 is set explicitly.
    wchar_t env[8] = {0};
    if (!force && GetEnvironmentVariableW(L"R6V2MOD_D3D9EX", env, 8) == 0) return nullptr;
    HMODULE mod = GetModuleHandleW(L"d3d9.dll");
    using Create9Ex_t = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
    auto createEx = mod ? reinterpret_cast<Create9Ex_t>(GetProcAddress(mod, "Direct3DCreate9Ex")) : nullptr;
    if (!createEx) { Log("Direct3DCreate9Ex not available in d3d9.dll"); return nullptr; }
    IDirect3D9Ex* ex = nullptr;
    HRESULT hr = createEx(sdk, &ex);
    Log("Direct3DCreate9Ex(%u) -> hr=%08X ptr=%p", sdk, hr, ex);
    if (ex) g_exFallback = true; // stays for the process: all devices come from this path
    return ex ? static_cast<IDirect3D9*>(ex) : nullptr;
}

static IDirect3D9* WINAPI hDirect3DCreate9(UINT sdk) {
    IDirect3D9* d3d = oDirect3DCreate9(sdk);
    if (!d3d) {
        d3d = CreateWithEx(sdk, true);
        if (d3d) Log("Direct3DCreate9 failed; using Direct3D9Ex fallback");
    } else {
        IDirect3D9* ex = CreateWithEx(sdk, false); // only if R6V2MOD_D3D9EX=1
        if (ex) { d3d->Release(); d3d = ex; Log("R6V2MOD_D3D9EX=1: using Direct3D9Ex"); }
    }
    Log("Direct3DCreate9(%u) -> %p", sdk, d3d);
    if (d3d) {
        void** vt = *reinterpret_cast<void***>(d3d);
        PatchVtbl(vt, 16, reinterpret_cast<void*>(hCreateDevice), reinterpret_cast<void**>(&oCreateDevice));
        PatchVtbl(vt, 6, reinterpret_cast<void*>(hGetAdapterModeCount), reinterpret_cast<void**>(&oGetAdapterModeCount));
        PatchVtbl(vt, 7, reinterpret_cast<void*>(hEnumAdapterModes), reinterpret_cast<void**>(&oEnumAdapterModes));
        if (g.fakeDeskW > 0) PatchVtbl(vt, 8, reinterpret_cast<void*>(hGetAdapterDisplayMode), reinterpret_cast<void**>(&oGetAdapterDisplayMode));
    }
    return d3d;
}

// Late injection (the game already created its D3D9 device before the DLL was loaded): all devices
// of d3d9.dll share one vtable, so a throw-away device gives us the slots to hook. Present (overlay,
// fps cap, screenshots) then works at once; the resolution is applied at the game's next Reset,
// which a resize of the window normally triggers.
void D3DLateAttach() {
    if (g_deviceSeen) return;
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    auto create = d3d9 ? reinterpret_cast<Direct3DCreate9_t>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
    if (!create) { Log("late attach: d3d9.dll not loaded"); return; }
    IDirect3D9* d3d = create(D3D_SDK_VERSION);
    if (!d3d) d3d = CreateWithEx(D3D_SDK_VERSION, false);
    if (!d3d) { Log("late attach: Direct3DCreate9 failed"); return; }
    void** vt = *reinterpret_cast<void***>(d3d);
    if (!oCreateDevice) PatchVtbl(vt, 16, reinterpret_cast<void*>(hCreateDevice), reinterpret_cast<void**>(&oCreateDevice));
    if (!oGetAdapterModeCount) PatchVtbl(vt, 6, reinterpret_cast<void*>(hGetAdapterModeCount), reinterpret_cast<void**>(&oGetAdapterModeCount));
    if (!oEnumAdapterModes) PatchVtbl(vt, 7, reinterpret_cast<void*>(hEnumAdapterModes), reinterpret_cast<void**>(&oEnumAdapterModes));
    if (g.fakeDeskW > 0 && !oGetAdapterDisplayMode) PatchVtbl(vt, 8, reinterpret_cast<void*>(hGetAdapterDisplayMode), reinterpret_cast<void**>(&oGetAdapterDisplayMode));
    HWND w = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"r6v2mod-probe", WS_POPUP, 0, 0, 8, 8,
                             nullptr, nullptr, nullptr, nullptr);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.BackBufferWidth = 8;
    pp.BackBufferHeight = 8;
    pp.hDeviceWindow = w;
    IDirect3DDevice9* dev = nullptr;
    // Straight to the original CreateDevice: the probe must not go through our own hook.
    HRESULT hr = oCreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w,
                               D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &dev);
    Log("late attach: probe device -> %08X", hr);
    if (SUCCEEDED(hr) && dev) {
        HookDevice(dev);
        dev->Release();
        Log("late attach: Present/Reset hooked; resolution follows at the game's next Reset");
    }
    d3d->Release();
    if (w) DestroyWindow(w);
}

static bool SafeDword(uintptr_t a, uint32_t& out) {
    __try { out = *reinterpret_cast<volatile uint32_t*>(a); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static LONG CALLBACK CrashVeh(EXCEPTION_POINTERS* ep) {
    static thread_local bool inVeh = false;
    if (inVeh) return EXCEPTION_CONTINUE_SEARCH;
    inVeh = true;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != 0xC0000005 && code != 0xC000001D && code != 0xC0000094 && code != 0xC00000FD && code != 0x80000003) {
        inVeh = false;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    __try {
        auto* c = ep->ContextRecord;
        uintptr_t eip = (uintptr_t)c->Eip, esp = (uintptr_t)c->Esp;
        HMODULE m = nullptr;
        wchar_t mod[MAX_PATH] = L"?";
        uintptr_t off = eip;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(eip), &m)) {
            GetModuleFileNameW(m, mod, MAX_PATH);
            off = eip - reinterpret_cast<uintptr_t>(m);
        }
        const wchar_t* mn = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
        Log("EXCEPTION code=%08X eip=%p (%ls+%X) esp=%p eax=%p ebx=%p ecx=%p edx=%p esi=%p edi=%p ebp=%p",
            (unsigned)code, (void*)eip, mn, (unsigned)off, (void*)esp,
            (void*)c->Eax, (void*)c->Ebx, (void*)c->Ecx, (void*)c->Edx, (void*)c->Esi, (void*)c->Edi, (void*)c->Ebp);
        {
            uint32_t dev = 0, vt = 0, s25 = 0, s23 = 0, s91 = 0;
            if (SafeDword(0x123e3fd4, dev) && dev && SafeDword(dev, vt) && vt) {
                SafeDword(vt + 25 * 4, s25); SafeDword(vt + 23 * 4, s23); SafeDword(vt + 91 * 4, s91);
                Log("EXCEPTION dev=%08X vt=%08X slot23=%08X slot25=%08X slot91=%08X (ours cube=%p tex=%p vs=%p)", dev, vt, s23, s25, s91, (void*)hCreateCubeTex, (void*)hCreateTexture, (void*)hCreateVS);
            }
        }
        char line[1024]; int n = 0;
        n += sprintf_s(line + n, sizeof line - n, "EXCEPTION stack:");
        for (int i = 0; i < 64 && n < (int)sizeof line - 12; ++i) {
            uint32_t v = 0;
            if (!SafeDword(esp + i * 4, v)) break;
            n += sprintf_s(line + n, sizeof line - n, " %08X", v);
        }
        Log("%s", line);
        uint32_t ebp = c->Ebp;
        for (int f = 0; f < 12 && ebp > 0x10000; ++f) {
            uint32_t next = 0, ret = 0;
            if (!SafeDword(ebp, next) || !SafeDword(ebp + 4, ret)) break;
            HMODULE hm = nullptr; wchar_t mm[MAX_PATH] = L"?";
            uintptr_t ro = ret;
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(ret), &hm)) {
                GetModuleFileNameW(hm, mm, MAX_PATH);
                ro = ret - reinterpret_cast<uintptr_t>(hm);
            }
            const wchar_t* mn2 = wcsrchr(mm, L'\\') ? wcsrchr(mm, L'\\') + 1 : mm;
            Log("EXCEPTION frame %d ebp=%08X ret=%08X (%ls+%X)", f, ebp, ret, mn2, (unsigned)ro);
            if (next <= ebp) break;
            ebp = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    inVeh = false;
    return EXCEPTION_CONTINUE_SEARCH;
}

using D3dxTexMem_t = HRESULT(WINAPI*)(IDirect3DDevice9*, LPCVOID, UINT, IDirect3DTexture9**);
static D3dxTexMem_t oD3dxTexMem = nullptr;
static HRESULT WINAPI hD3dxTexMem(IDirect3DDevice9* d, LPCVOID src, UINT size, IDirect3DTexture9** out) {
    HRESULT hr = oD3dxTexMem ? oD3dxTexMem(d, src, size, out) : E_FAIL;
    if (g_exFallback) Log("D3DXCreateTextureFromFileInMemory %08X size=%u dev=%p out=%p", hr, size, d, out ? *out : nullptr);
    return hr;
}
using D3dxEffect_t = HRESULT(WINAPI*)(IDirect3DDevice9*, LPCVOID, UINT, const void*, void*, DWORD, void*,
                                     void**, void**);
static D3dxEffect_t oD3dxEffect = nullptr;
static HRESULT WINAPI hD3dxEffect(IDirect3DDevice9* d, LPCVOID src, UINT size, const void* macros, void* inc,
                                  DWORD flags, void* pool, void** out, void** err) {
    HRESULT hr = oD3dxEffect ? oD3dxEffect(d, src, size, macros, inc, flags, pool, out, err) : E_FAIL;
    if (FAILED(hr) && g_exFallback) Log("D3DXCreateEffect FAIL %08X size=%u flags=%X", hr, size, flags);
    return hr;
}

using D3dxCompile_t = HRESULT(WINAPI*)(LPCVOID, UINT, const void*, void*, LPCSTR, LPCSTR, DWORD, void**, void**, void**);
static D3dxCompile_t oD3dxCompile = nullptr;
static HRESULT WINAPI hD3dxCompile(LPCVOID src, UINT size, const void* defines, void* inc, LPCSTR entry, LPCSTR target,
                                   DWORD flags, void** shader, void** err, void** ctab) {
    HRESULT hr = oD3dxCompile ? oD3dxCompile(src, size, defines, inc, entry, target, flags, shader, err, ctab) : E_FAIL;
    if (g_exFallback) Log("D3DXCompileShader %08X target=%s entry=%s", hr, target ? target : "?", entry ? entry : "?");
    return hr;
}

void InstallD3DHooks() {
    QueryPerformanceFrequency(&g_qpf);
    timeBeginPeriod(1);
    g_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/,
                       TIMER_ALL_ACCESS);
    if (!g_timer) g_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    // test hook: screenshot schedule "5,10,20"
    if (!g.shotDir.empty()) {
        const wchar_t* p = g.shotAt.c_str();
        while (*p) {
            wchar_t* end;
            double v = wcstod(p, &end);
            if (end == p) break;
            g_shotTimes.push_back(v);
            p = end;
            while (*p == L',' || *p == L' ') ++p;
        }
        EnsureDir(g.shotDir);
    }

    if (g.test) AddVectoredExceptionHandler(1, CrashVeh);
    {
        void* p1 = PatchIat(GetModuleHandleW(nullptr), "d3dx9_36.dll", "D3DXCreateTextureFromFileInMemory",
                            reinterpret_cast<void*>(hD3dxTexMem));
        if (p1) oD3dxTexMem = reinterpret_cast<D3dxTexMem_t>(p1);
        void* p2 = PatchIat(GetModuleHandleW(nullptr), "d3dx9_36.dll", "D3DXCreateEffect", reinterpret_cast<void*>(hD3dxEffect));
        if (p2) oD3dxEffect = reinterpret_cast<D3dxEffect_t>(p2);
        void* p3 = PatchIat(GetModuleHandleW(nullptr), "d3dx9_36.dll", "D3DXCompileShader", reinterpret_cast<void*>(hD3dxCompile));
        if (p3) oD3dxCompile = reinterpret_cast<D3dxCompile_t>(p3);
        Log("d3dx hooks: texMem=%d effect=%d", p1 ? 1 : 0, p2 ? 1 : 0);
    }
    void* prev = PatchIat(GetModuleHandleW(nullptr), "d3d9.dll", "Direct3DCreate9", reinterpret_cast<void*>(hDirect3DCreate9));
    if (prev) {
        oDirect3DCreate9 = reinterpret_cast<Direct3DCreate9_t>(prev);
        Log("d3d9 hook installed");
    } else {
        Log("d3d9 hook NOT installed");
    }
}

} // namespace r6v2

namespace r6v2 {
// devtools "vt": shows which functions are in the device vtable slots right now.
void D3DDebugVtbl() {
    if (!g_dev) { Log("vt: no device"); return; }
    void** vt = *reinterpret_cast<void***>(g_dev);
    int slots[] = {16, 17, 34, 37, 43, 47, 81, 82, 83, 84, 87, 89, 92, 94, 100, 107};
    for (int s : slots) {
        HMODULE m = nullptr;
        wchar_t name[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(vt[s]), &m))
            GetModuleFileNameW(m, name, MAX_PATH);
        LogW(L"vt: dev %p vtbl %p slot %d = %p (%s)", g_dev, vt, s, vt[s], wcsrchr(name, L'\\') ? wcsrchr(name, L'\\') + 1 : name);
    }
}
} // namespace r6v2

namespace r6v2 {
// d3d9.dll rewrites its per-device vtable during the run; put the trace hooks back before a trace.
void D3DReapplyTraceHooks() {
    if (!g_dev || !oSetRT) return;
    InstallTraceHooks(*reinterpret_cast<void***>(g_dev));
}
} // namespace r6v2

namespace r6v2 {
// devtools "burst": copies a region of N consecutive frames on the GPU (no stall per frame, so the
// frame rate under test is not disturbed) and saves them afterwards, with the frame times.
static volatile LONG g_burstReq = 0;
static int g_bN, g_bX, g_bY, g_bW, g_bH, g_bI = -1;
static char g_bTag[32];
static IDirect3DSurface9* g_bSurf[64];
static double g_bT[64];

void D3DBurst(int frames, int x, int y, int w, int h, const char* tag) {
    if (g_bI >= 0) return;
    g_bN = frames < 1 ? 1 : frames > 64 ? 64 : frames;
    g_bX = x; g_bY = y; g_bW = w; g_bH = h;
    strncpy_s(g_bTag, tag, _TRUNCATE);
    InterlockedExchange(&g_burstReq, 1);
}

void BurstOnPresent(IDirect3DDevice9* dev) {
    if (InterlockedExchange(&g_burstReq, 0)) {
        IDirect3DSurface9* bb = nullptr;
        if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
        D3DSURFACE_DESC d;
        bb->GetDesc(&d);
        bb->Release();
        int ok = 0;
        for (int i = 0; i < g_bN; ++i)
            if (SUCCEEDED(dev->CreateRenderTarget(g_bW, g_bH, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_bSurf[i], nullptr))) ++ok;
            else g_bSurf[i] = nullptr;
        Log("burst: %d frames %dx%d at %d,%d (%d targets)", g_bN, g_bW, g_bH, g_bX, g_bY, ok);
        g_bI = 0;
    }
    if (g_bI < 0) return;
    if (g_bI < g_bN) {
        IDirect3DSurface9* bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            RECT r{g_bX, g_bY, g_bX + g_bW, g_bY + g_bH};
            if (g_bSurf[g_bI]) dev->StretchRect(bb, &r, g_bSurf[g_bI], nullptr, D3DTEXF_NONE);
            bb->Release();
        }
        g_bT[g_bI] = SecondsSinceFirstFrame();
        ++g_bI;
        return;
    }
    // all frames copied: read back and save
    for (int i = 0; i < g_bN; ++i) {
        if (!g_bSurf[i]) continue;
        IDirect3DSurface9* sys = nullptr;
        D3DSURFACE_DESC d;
        g_bSurf[i]->GetDesc(&d);
        if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
            SUCCEEDED(dev->GetRenderTargetData(g_bSurf[i], sys))) {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
                wchar_t name[96];
                swprintf_s(name, L"%hs_%02d.bmp", g_bTag, i);
                if (!g.shotDir.empty()) SaveBmp(g.shotDir + name, lr, d.Width, d.Height);
                sys->UnlockRect();
            }
        }
        if (sys) sys->Release();
        g_bSurf[i]->Release();
        g_bSurf[i] = nullptr;
        Log("burst: frame %d at %.4f s (dt %.2f ms)", i, g_bT[i], i ? (g_bT[i] - g_bT[i - 1]) * 1000.0 : 0.0);
    }
    g_bI = -1;
}
} // namespace r6v2
