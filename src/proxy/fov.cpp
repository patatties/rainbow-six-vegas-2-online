// Hor+ field of view, a user-set FOV and aspect-correct HUD/menus for any screen shape.
//
// Found by analysing the game (ISO retail 1.00, exe SHA-256 94F62D74...14B86CB4):
//  - Everything that needs an aspect ratio (the scene projection, the UI layout) asks one getter,
//    which returns kAspectTable[setting] (setting 0/1/2 = 4:3 / 16:9 / 16:10, table at RVA 0x184BA70).
//    The profile default is 4:3. FovUpdate() puts the real back buffer ratio in all three entries, so
//    the UI is laid out for the real screen and the horizontal FOV grows with the screen (Hor+).
//  - The real gameplay perspective matrix is built by the engine's projection builder at RVA 0x311860
//    (__thiscall, output FMatrix in ECX, four float arguments on the stack, ret 0x10):
//      arg1 = vertical half-FOV in radians (FOV degrees * pi / 360)
//      arg2 = aspect ratio (from the aspect getter above)
//      arg3 = 1.0
//      arg4 = depth-scale input (near/far)
//    Its M11 = 1/tan(arg1), M00 = arg3 / (arg2 * tan(arg1)), M22 = 0.999, M23 = 1.
//    The gameplay scene view (RVA 0x8B1B60) calls it twice (call sites RVA 0x8B1E7A and 0x8B1EB8), with
//    the vertical FOV coming from the camera object's virtual FOV getter (vtable slot +0x67C), stored in
//    the view struct at +0x84 (vertical degrees, vanilla gameplay camera = 45.0). The older 0x1E6580
//    helper hooked in v0.1.7-v0.2.0 is NOT used by the gameplay renderer (it never ran in a level).
//    FovRealProjThunk() replaces the arg1 of both calls: it converts the user's setting (horizontal
//    degrees at 16:9) to the matching vertical half-FOV and scales any engine zoom relative to the
//    vanilla 45 degree vertical gameplay FOV, so aiming/scope zoom keeps working and 21:9 stays Hor+.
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
// Vanilla gameplay camera vertical FOV in degrees (the camera's FOV getter returns 45.0 in a level).
static const float kVanillaVerticalDeg = 45.0f;

static volatile int g_projLogCount = 0;
int FovCurrent() { return g.cfg.fov; }

// The setting is the horizontal FOV in degrees at 16:9. The vertical FOV that goes with it is what
// the engine keeps constant on other aspect ratios (Hor+).
float FovVerticalDegrees() {
    float h = g.cfg.fov * kPi / 180.0f;
    float v = 2.0f * std::atan(std::tan(h * 0.5f) / kRefAspect);
    return v * 180.0f / kPi;
}
static float FovVerticalHalfRad() {
    float h = g.cfg.fov * kPi / 180.0f;
    return std::atan(std::tan(h * 0.5f) / kRefAspect);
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
// Real gameplay perspective builder: RVA 0x311860.
//   void* __thiscall builder(FMatrix* out /*ECX*/, float verticalHalfFovRad, float aspect,
//                            float one, float depthScale)   (ret 0x10)
using RealProjFn = void*(__thiscall*)(void* out, float halfFovRad, float aspect, float one, float depthScale);
static const uintptr_t kRealProjFnRva = 0x311860;
static const uintptr_t kRealProjCallSites[] = {0x8B1E7A}; // main gameplay scene view (RVA 0x8B1B60)
static RealProjFn g_realProjOrig = nullptr;
static bool g_realProjHooked = false;
static volatile int g_zoomLogCount = 0;
static volatile LONG g_lastRawLog = 0; // raw engine vertical FOV (degrees * 100) last logged

extern "C" void* __cdecl FovRealProjC(float a1, float a2, float a3, float a4, void* mat) {
    // a1 = engine vertical half-FOV (radians); normally 45*pi/360 for the vanilla camera.
    // Keep any engine zoom (aim/scope) relative to the vanilla vertical FOV, but rebase it on
    // the user's chosen vertical FOV.
    float baseHalf = kVanillaVerticalDeg * kPi / 360.0f;
    float wantHalf = FovVerticalHalfRad();
    float used = wantHalf;
    if (a1 > 0.01f && a1 < 1.55f) used = wantHalf * (a1 / baseHalf);
    if (used < 0.05f) used = 0.05f;
    if (used > 1.50f) used = 1.50f;
    void* m = g_realProjOrig ? g_realProjOrig(mat, used, a2, a3, a4) : nullptr;
    float rawDeg = a1 * 360.0f / kPi;
    LONG rawKey = (LONG)(rawDeg * 100.0f + 0.5f);
    if (rawKey != g_lastRawLog && g_zoomLogCount < 40) {
        g_lastRawLog = rawKey;
        ++g_zoomLogCount;
        float usedDeg = used * 360.0f / kPi;
        Log("fov: real proj: engine v %.2f deg (zoom x%.3f), setting %d h@16:9 -> v %.2f deg, aspect %.4f, used v %.2f deg",
            rawDeg, baseHalf > 0 ? a1 / baseHalf : 1.0f, g.cfg.fov, FovVerticalDegrees(), a2, usedDeg);
    }
    return m;
}
__declspec(naked) void* FovRealProjThunk() {
    // entry: [esp]=ret, [esp+4]=a1, +8=a2, +0xc=a3, +0x10=a4, ECX=out matrix
    __asm push ecx
    __asm push dword ptr [esp + 0x14]
    __asm push dword ptr [esp + 0x14]
    __asm push dword ptr [esp + 0x14]
    __asm push dword ptr [esp + 0x14]
    __asm call FovRealProjC
    __asm add esp, 0x14
    __asm ret 0x10
}

// QA/test helper (devtool "projtest"): call the real gameplay projection builder through the mod's
// FOV settings with fixed arguments (aspect 16:9, half FOV derived from the setting) and log the
// resulting matrix scale.
void FovSelfTest() {
    if (!g_realProjHooked || !g_realProjOrig) { Log("fov: selftest: real projection hook not installed"); return; }
    float aspect = 16.0f / 9.0f;
    float mat[40] = {0};
    float half = FovVerticalHalfRad();
    void* m = g_realProjOrig(mat, half, aspect, 1.0f, 8000.0f);
    if (m) {
        float* f = static_cast<float*>(m);
        Log("fov: selftest: real builder: vertical half %.4f rad, aspect %.4f, setting %d -> M00=%.5f M11=%.5f (M11/M00=%.4f)",
            half, aspect, g.cfg.fov, f[0], f[5], f[5] / f[0]);
    } else {
        Log("fov: selftest: real builder returned null");
    }
}

void InstallFovHooks() {
    if (FovDisabled()) { Log("fov: disabled by R6V2MOD_NOFOV"); return; }
    if (g_realProjHooked) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    g_realProjOrig = reinterpret_cast<RealProjFn>(base + kRealProjFnRva);
    int patched = 0;
    for (uintptr_t rva : kRealProjCallSites) {
        unsigned char* p = reinterpret_cast<unsigned char*>(base + rva);
        __try {
            if (p[0] != 0xE8) { Log("fov: call site %p is not a call (byte %02X)", p, p[0]); continue; }
            int32_t rel = *reinterpret_cast<int32_t*>(p + 1);
            uintptr_t target = reinterpret_cast<uintptr_t>(p) + 5 + rel;
            if (target != base + kRealProjFnRva) {
                Log("fov: call site %p targets %p, expected %p", p, reinterpret_cast<void*>(target),
                    reinterpret_cast<void*>(base + kRealProjFnRva));
                continue;
            }
            DWORD old;
            if (!VirtualProtect(p + 1, 4, PAGE_EXECUTE_READWRITE, &old)) continue;
            int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&FovRealProjThunk) - (reinterpret_cast<uintptr_t>(p) + 5));
            *reinterpret_cast<int32_t*>(p + 1) = newRel;
            VirtualProtect(p + 1, 4, old, &old);
            ++patched;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("fov: exception patching call site %p", p);
        }
    }
    g_realProjHooked = patched > 0;
    Log("fov: real gameplay projection hook installed at %d call site(s) (builder %p, view setup 0x8B1B60), setting %d deg h@16:9 (v %.1f deg)",
        patched, reinterpret_cast<void*>(g_realProjOrig), g.cfg.fov, FovVerticalDegrees());
}

} // namespace r6v2
