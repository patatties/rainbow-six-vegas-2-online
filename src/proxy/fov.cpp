// Hor+ field of view, a user-set FOV and aspect-correct HUD/menus for any screen shape.
//
// Found by analysing the game (ISO retail 1.00, exe SHA-256 94F62D74...14B86CB4):
//  - Everything that needs an aspect ratio (the scene projection, the UI layout) asks one getter,
//    which returns kAspectTable[setting] (setting 0/1/2 = 4:3 / 16:9 / 16:10, table at RVA 0x184BA70).
//    The profile default is 4:3. FovUpdate() puts the real back buffer ratio in all three entries, so
//    the UI is laid out for the real screen and the horizontal FOV grows with the screen (Hor+).
//  - The perspective projection is built in one function (RVA 0x1E6580) called from two sites
//    (RVA 0x1F5A65 and 0x2119C3). Its first argument is the half FOV in radians. ProjHook() calls the
//    original and then scales M00/M11 so the vertical FOV matches the FOV chosen in the video menu
//    (stored as horizontal degrees at 16:9; the vertical FOV is derived from that and kept on wider
//    screens, so 21:9 is Hor+ with the same vertical FOV). The convention (vertical or horizontal
//    half-FOV) is detected from the matrix itself, so the hook does not depend on a guess.
#include "state.h"
#include "log.h"
#include <cmath>

namespace r6v2 {

static bool FovDisabled() {
    static int d = -1;
    if (d < 0) { wchar_t b[4] = {0}; d = GetEnvironmentVariableW(L"R6V2MOD_NOFOV", b, 4) ? 1 : 0; }
    return d != 0;
}

static const uintptr_t kAspectTableRva = 0x184BA70;
static float* AspectTable() {
    return reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kAspectTableRva);
}
static const float kVanilla[3] = {4.0f / 3.0f, 16.0f / 9.0f, 1.6f};
static bool g_checked = false, g_ok = false;
static float g_applied = 0;

static bool CheckTable() {
    if (g_checked) return g_ok;
    g_checked = true;
    __try {
        g_ok = true;
        for (int i = 0; i < 3; ++i)
            if (std::fabs(AspectTable()[i] - kVanilla[i]) > 1e-5f) g_ok = false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_ok = false;
    }
    Log("fov: aspect table at %p %s", AspectTable(), g_ok ? "found (4:3, 16:9, 16:10)" : "NOT as expected: Hor+ disabled");
    return g_ok;
}

void FovUpdate(int w, int h) {
    if (FovDisabled()) return;
    if (!g.patchesEnabled || w <= 0 || h <= 0) return;
    float a = g.cfg.horPlus ? float(w) / float(h) : -1.0f;
    if (a == g_applied) return;
    g_applied = a;
    if (!CheckTable()) return;
    DWORD old;
    VirtualProtect(AspectTable(), sizeof(float) * 3, PAGE_READWRITE, &old);
    for (int i = 0; i < 3; ++i) AspectTable()[i] = a > 0 ? a : kVanilla[i];
    VirtualProtect(AspectTable(), sizeof(float) * 3, old, &old);
    if (a > 0)
        Log("fov: Hor+ on: aspect %.4f (%dx%d) for projection and UI layout; horizontal FOV x%.3f vs 16:9", a, w, h,
            a / (16.0f / 9.0f));
    else
        Log("fov: hor_plus=0: vanilla aspect table (the game's own 4:3/16:9/16:10 setting)");
}

// ------------------------------------------------------------ FOV setting ----
static const float kPi = 3.14159265358979323846f;
static const float kRefAspect = 16.0f / 9.0f;

static volatile int g_projLogCount = 0;
int FovCurrent() { return g.cfg.fov; }

// The setting is the horizontal FOV in degrees at 16:9. The vertical FOV that goes with it is what
// the engine keeps constant on other aspect ratios (Hor+).
float FovVerticalDegrees() {
    float h = g.cfg.fov * kPi / 180.0f;
    float v = 2.0f * std::atan(std::tan(h * 0.5f) / kRefAspect);
    return v * 180.0f / kPi;
}

void FovSet(int deg, bool save) {
    if (deg < 70) deg = 70;
    if (deg > 130) deg = 130;
    if (deg == g.cfg.fov) return;
    g.cfg.fov = deg;
    bool doSave = save && (!g.test || OptFlag(L"R6V2MOD_TESTSAVE")); // TESTSAVE: QA only, writes the real ini
    if (doSave) SaveSettings(g.cfg);
    Log("fov: setting %d deg horizontal at 16:9 (vertical %.1f deg)%s", deg, FovVerticalDegrees(),
        doSave ? " saved" : "");
}


// ------------------------------------------------------------ projection hook ----
// The engine's perspective-matrix builder (RVA 0x1E6580) takes the output matrix in ECX and five
// floats on the stack (half-FOV, engine constants, aspect, far plane), and returns the matrix.
// The two call sites in the renderer are patched to call ProjHook, a naked thunk that forwards the
// caller's ECX explicitly to ProjHookImpl.
using ProjFn = void*(__thiscall*)(void* self, float, float, float, float, float);
static const uintptr_t kProjFnRva = 0x1E6580;
static const uintptr_t kProjCallSites[] = {0x1F5A65, 0x2119C3};
static ProjFn g_projOrig = nullptr;
static bool g_projHooked = false;
static int g_convention = 0; // 0 unknown, 1 vertical half-FOV, 2 horizontal half-FOV

extern "C" void* __stdcall ProjHookImpl(float fovHalf, float a2, float a3, float a4, float a5, void* mat) {
    void* m = g_projOrig(mat, fovHalf, a2, a3, a4, a5);
    if (!m || fovHalf <= 0.01f || fovHalf > 1.55f) return m;
    float* f = static_cast<float*>(m);
    float m00 = f[0], m11 = f[5];
    float inv = 1.0f / std::tan(fovHalf);
    if (g_convention == 0) {
        g_convention = (std::fabs(m11 - inv) <= std::fabs(m00 - inv)) ? 1 : 2;
        Log("fov: projection convention: %s half-FOV (M00=%.5f M11=%.5f, 1/tan=%.5f, aspect=%.4f)",
            g_convention == 1 ? "vertical" : "horizontal", m00, m11, inv, m11 / m00);
    }
    float aspect = (m00 != 0.0f) ? m11 / m00 : kRefAspect;
    if (aspect <= 0.1f || aspect > 10.0f) aspect = kRefAspect;
    float vHalf = (g_convention == 1) ? fovHalf : std::atan(std::tan(fovHalf) / aspect);
    float hSet = g.cfg.fov * kPi / 180.0f;
    float vHalfDesired = std::atan(std::tan(hSet * 0.5f) / kRefAspect);
    float scale = std::tan(vHalf) / std::tan(vHalfDesired);
    if (scale < 0.2f || scale > 5.0f) scale = 1.0f;
    if (std::fabs(scale - 1.0f) > 1e-4f) {
        f[0] = m00 * scale;
        f[5] = m11 * scale;
    }
    if (g_projLogCount < 12) {
        ++g_projLogCount;
        float vDeg = vHalf * 2.0f * 180.0f / kPi;
        float hDeg = 2.0f * std::atan(std::tan(vHalf) * aspect) * 180.0f / kPi;
        Log("fov: proj %s: engine half=%.4f rad (v %.2f deg, h %.2f deg, aspect %.4f) -> setting %d deg h@16:9 (v %.2f deg), scale %.4f, M00 %.5f->%.5f M11 %.5f->%.5f",
            g_convention == 1 ? "vertical" : "horizontal", fovHalf, vDeg, hDeg, aspect, g.cfg.fov,
            FovVerticalDegrees(), scale, m00, f[0], m11, f[5]);
    }
    return m;
}

extern "C" __declspec(naked) void* __stdcall ProjHook() {
    // entry: [esp]=ret, [esp+4]=fovHalf, +8..+20=a2..a5, ECX=output matrix
    __asm push ecx
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm call ProjHookImpl
    __asm ret 0x14
}

// QA/test helper (devtool "projtest"): call the engine's own perspective-matrix builder through the
// mod's projection hook with representative arguments, so the effect of the FOV setting on the
// projection matrix is visible in the log even when the QA menu can't reach a 3D level.
void FovSelfTest() {
    if (!g_projHooked || !g_projOrig) { Log("fov: selftest: projection hook not installed"); return; }
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    float gnear = *reinterpret_cast<float*>(base + 0xF842F0); // near-plane constant used at both call sites
    float aspect = 16.0f / 9.0f;
    float mat[40] = {0};
    void* m = ProjHookImpl(0.9f, gnear, gnear, aspect, 10000.0f, mat);
    if (m) {
        float* f = static_cast<float*>(m);
        Log("fov: selftest: engine projection builder via hook: half=0.9 rad aspect=%.4f setting=%d -> M00=%.5f M11=%.5f (M11/M00=%.4f)",
            aspect, g.cfg.fov, f[0], f[5], f[5] / f[0]);
    } else {
        Log("fov: selftest: projection builder returned null");
    }
}

void InstallFovHooks() {
    if (FovDisabled()) { Log("fov: disabled by R6V2MOD_NOFOV"); return; }
    if (g_projHooked) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    g_projOrig = reinterpret_cast<ProjFn>(base + kProjFnRva);
    int patched = 0;
    for (uintptr_t rva : kProjCallSites) {
        unsigned char* p = reinterpret_cast<unsigned char*>(base + rva);
        __try {
            if (p[0] != 0xE8) { Log("fov: call site %p is not a call (byte %02X)", p, p[0]); continue; }
            int32_t rel = *reinterpret_cast<int32_t*>(p + 1);
            uintptr_t target = reinterpret_cast<uintptr_t>(p) + 5 + rel;
            if (target != base + kProjFnRva) {
                Log("fov: call site %p targets %p, expected %p", p, reinterpret_cast<void*>(target),
                    reinterpret_cast<void*>(base + kProjFnRva));
                continue;
            }
            DWORD old;
            if (!VirtualProtect(p + 1, 4, PAGE_EXECUTE_READWRITE, &old)) continue;
            int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&ProjHook) - (reinterpret_cast<uintptr_t>(p) + 5));
            *reinterpret_cast<int32_t*>(p + 1) = newRel;
            VirtualProtect(p + 1, 4, old, &old);
            ++patched;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("fov: exception patching call site %p", p);
        }
    }
    g_projHooked = patched > 0;
    Log("fov: projection hook installed at %d call site(s) (fn %p), setting %d deg h@16:9 (v %.1f deg)",
        patched, reinterpret_cast<void*>(g_projOrig), g.cfg.fov, FovVerticalDegrees());
}

} // namespace r6v2
