// Hor+ field of view and aspect-correct HUD/menus for any screen shape.
//
// Found by analysing the game (ISO retail 1.00, exe SHA-256 94F62D74...14B86CB4): the engine never
// work\notes\fase-1.md): the engine never uses the real window shape. Everything that needs an
// aspect ratio (the scene projection, the UI layout) asks one getter, which returns
//     kAspectTable[setting]      setting 0/1/2 = 4:3 / 16:9 / 16:10   (table in .data at RVA 0x184BA70)
// and the profile default is 4:3. The projection keeps the vertical FOV and derives the horizontal
// one from that ratio (M00 = 1 / (tan(halfFovY) * aspect)), so with a ratio that does not match the
// screen the picture is stretched, and the UI (laid out with the same ratio) is stretched too.
//
// Fix: put the real back buffer ratio in all three table entries. The vertical FOV stays as the
// game designed it and the horizontal FOV grows with the screen (Hor+); the UI is then laid out for
// the real ratio by the game itself, i.e. its 16:9 layout centred on wider screens, not stretched.
#include "state.h"
#include "log.h"
#include <cmath>

namespace r6v2 {

// .data RVA 0x184BA70 in the pinned exe; base-relative so any image base works.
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

// Called from Present with the back buffer size (cheap when nothing changed).
void FovUpdate(int w, int h) {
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

} // namespace r6v2
