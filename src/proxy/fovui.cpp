// Field of View as a real native row in the game's Magma Video settings list (v0.2.0).
//
// The video page (P_VideoPC in Settings.mgm) is driven by C++ class R6MagmaSettingsVideo.
// Its option list widget Lst_Options (widget pointer at page+0x70) is filled by the game through
// the Magma list API. We append a 10th item through that same API, so the native list widget draws
// it, highlights it, scrolls it and moves the selection over it exactly like the built-in rows.
// Activating the row (Enter or mouse click) goes through the page's own accept handler; the row
// switch in that handler only covers the 9 built-in rows, so for row 9 we call the same native
// chooser opener the other rows use. The chooser popup itself is the native popup list: our
// populate/chosen hooks only fill it with 70..130 and apply the picked value through FovSet().
// There is no own drawing and no own input handling.
//
// Binary facts (R6Vegas2_Game.exe, base 0x10900000, RVAs):
//   * R6MagmaSettingsVideo main vtable first method at RVA 0x15D0764.
//     slot 5 (0xBC20E0) = page create: appends 9 blank items; slot 8 (0xBC17F0) = update values.
//   * R6MagmaSettingsVideo subobject vtable RVA 0x15D0724, slot 3 (0xBC08F0) = accept/activate the
//     selected row:  cmp row,8 / ja return 0  -> row 9 never reaches the chooser opener
//     (0xBE94E0: builds the row rect and calls the native popup machinery 0xBA5040 -> 0xBA4D10).
//   * Lst_Options widget (page+0x70): item vector at +0x74 (begin) / +0x78 (end) / +0x7c (cap),
//     item size 0x50, item count at +0xa8 (byte), selected row index at +0xac (word).
//   * AddItem  RVA 0xC5E0E0: void* __thiscall(widget, const wchar_t* text, int tag)
//   * SetItem  RVA 0xBE9610: void __cdecl(widget, int index, const wchar_t* label, const wchar_t* value)
//   * List select/refresh: 0xC56430(widget, index, 0, 0), 0xC56E00(widget).
//   * Callback interface subobject at page+0x60 (vtable RVA 0x15D06A0):
//       slot 1 (0xBC0B50) fills the popup chooser for the selected row (row switch 0..8);
//       slot 2 (0xBC1570) applies the chosen value (row 0..8) and refreshes the page.
//     Both are hooked so that row 9 populates its own 70..130 choice list and applies the pick.
#include "state.h"
#include "log.h"
#include <atomic>
#include <string>


namespace r6v2 {
static bool g_uiHooked = false;
static int g_force = 0;
static std::atomic<bool> g_open{false};
static void* g_page = nullptr;
static void* g_list = nullptr;
static int g_fovItem = -1;

static const uintptr_t kMainVtOff = 0x15D0764;
static const uintptr_t kCbVtRva = 0x15D06A0;
static const uintptr_t kCbPopulateRva = 0xBC0B50;
static const uintptr_t kCbChosenRva = 0xBC1570;

using AddItemFn = void*(__thiscall*)(void*, const wchar_t*, int);
using SetItemFn = void(__cdecl*)(void*, int, const wchar_t*, const wchar_t*);
using UpdateFn = int(__fastcall*)(void*, void*);
using PopulateFn = int(__thiscall*)(void*, void*, void*, void*, void*, void*, void*);
using ChosenFn = int(__thiscall*)(void*, void*, void*, int, int, void*);

static int ListCount(void* list) {
    if (!list) return -1;
    __try {
        uintptr_t begin = *reinterpret_cast<uintptr_t*>(static_cast<unsigned char*>(list) + 0x74);
        uintptr_t end = *reinterpret_cast<uintptr_t*>(static_cast<unsigned char*>(list) + 0x78);
        if (!begin || end < begin) return 0;
        return (int)((end - begin) / 0x50);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static int SelectedRow(void* list) {
    if (!list) return -1;
    __try { return (int)*reinterpret_cast<short*>(static_cast<unsigned char*>(list) + 0xAC); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void WriteFovValue() {
    if (!g_list || g_fovItem < 0) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto set = reinterpret_cast<SetItemFn>(base + 0xBE9610);
    wchar_t val[32];
    swprintf_s(val, L"%d", FovCurrent());
    set(g_list, g_fovItem, L"FIELD OF VIEW", val);
}

static void SyncFovItem(bool log) {
    if (!g_list) return;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    int n = ListCount(g_list);
    if (n == 9 && g_fovItem < 0) {
        auto add = reinterpret_cast<AddItemFn>(base + 0xC5E0E0);
        void* item = add(g_list, L"FIELD OF VIEW", 0);
        g_fovItem = 9;
        n = ListCount(g_list);
        if (log) Log("fovui: native AddItem('FIELD OF VIEW') -> item=%p, list count=%d", item, n);
    }
    if (g_fovItem >= 0 && n > g_fovItem) WriteFovValue();
    else if (n < 9 && n >= 0) g_fovItem = -1;
}

static void BindPage(void* page, const char* why, bool log) {
    if (!page) return;
    void* list = nullptr;
    __try { list = *reinterpret_cast<void**>(static_cast<unsigned char*>(page) + 0x70); }
    __except (EXCEPTION_EXECUTE_HANDLER) { list = nullptr; }
    if (list && (page != g_page || list != g_list)) {
        g_page = page;
        g_list = list;
        g_fovItem = -1;
        if (log) Log("fovui: page=%p list=%p count=%d (%s)", page, list, ListCount(list), why);
        g_open.store(true);
    }
    if (list) SyncFovItem(log);
}

static UpdateFn oPageCreate = nullptr;
static int __fastcall hPageCreate(void* self, void*) {
    int r = oPageCreate ? oPageCreate(self, nullptr) : 0;
    BindPage(self, "page create", true);
    return r;
}
static UpdateFn oPageUpdate = nullptr;
static int __fastcall hPageUpdate(void* self, void*) {
    int r = oPageUpdate ? oPageUpdate(self, nullptr) : 0;
    BindPage(self, "page update", true);
    return r;
}

static PopulateFn oPopulate = nullptr;
static ChosenFn oChosen = nullptr;
static const int kFovMin = 70, kFovMax = 130, kFovStep = 10; // 7 choices, same list height as BRIGHTNESS (10 items)

static int PopulateImpl(void* self, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    int r = oPopulate ? oPopulate(self, a1, a2, a3, a4, a5, a6) : 0;
    __try {
        void* page = static_cast<unsigned char*>(self) - 0x60;
        void* list = *reinterpret_cast<void**>(static_cast<unsigned char*>(page) + 0x70);
        if (list && g_fovItem >= 0 && SelectedRow(list) == g_fovItem) {
            void* popup = a2;
            uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            auto add = reinterpret_cast<AddItemFn>(base + 0xC5E0E0);
            using SetSelFn = void(__thiscall*)(void*, int, int, int);
            using RefreshFn = void(__thiscall*)(void*);
            auto setSel = reinterpret_cast<SetSelFn>(base + 0xC56430);
            auto refresh = reinterpret_cast<RefreshFn>(base + 0xC56E00);
            int sel = 0, count = 0, cur = FovCurrent();
            wchar_t buf[16];
            for (int deg = kFovMin; deg <= kFovMax; deg += kFovStep) {
                swprintf_s(buf, L"%d", deg);
                add(popup, buf, g_fovItem); // tag = row id, exactly like the native rows
                if (deg == cur) sel = count;
                ++count;
            }
            setSel(popup, sel, 0, 0); // native arg order: C56430(list, index, 0, 0)
            *reinterpret_cast<unsigned char*>(static_cast<unsigned char*>(popup) + 0xB8) |= 8;
            *reinterpret_cast<unsigned char*>(static_cast<unsigned char*>(popup) + 0x10) = (unsigned char)count;
            refresh(popup);
            Log("fovui: popup filled with %d FOV choices (current %d, preselect %d)", count, cur, sel);
            r = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { Log("fovui: PopulateImpl exception"); }
    return r;
}

static int ChosenImpl(void* self, void* a1, void* a2, int chosen, int rowId, void* a5) {
    if (g_fovItem >= 0 && rowId == g_fovItem) {
        int deg = kFovMin + chosen * kFovStep;
        if (chosen >= 0 && deg >= kFovMin && deg <= kFovMax) {
            FovSet(deg, true);
            Log("fovui: native chooser selected FOV %d", deg);
        }
        __try {
            void* page = static_cast<unsigned char*>(self) - 0x60;
            void*** vtp = reinterpret_cast<void***>(page);
            UpdateFn upd = reinterpret_cast<UpdateFn>((*vtp)[8]);
            if (upd) upd(page, nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return 1;
    }
    return oChosen ? oChosen(self, a1, a2, chosen, rowId, a5) : 0;
}

extern "C" int __cdecl FovPopulateC(void* self, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    return PopulateImpl(self, a1, a2, a3, a4, a5, a6);
}
extern "C" int __cdecl FovChosenC(void* self, void* a1, void* a2, int chosen, int rowId, void* a5) {
    return ChosenImpl(self, a1, a2, chosen, rowId, a5);
}
__declspec(naked) void FovPopulateThunk() {
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push dword ptr[esp + 0x18]
    __asm push ecx
    __asm call FovPopulateC
    __asm add esp, 0x1c
    __asm ret 0x18
}
__declspec(naked) void FovChosenThunk() {
    __asm push dword ptr[esp + 0x14]
    __asm push dword ptr[esp + 0x14]
    __asm push dword ptr[esp + 0x14]
    __asm push dword ptr[esp + 0x14]
    __asm push dword ptr[esp + 0x14]
    __asm push ecx
    __asm call FovChosenC
    __asm add esp, 0x18
    __asm ret 0x14
}


// The page's fast-path "accept/Enter" handler (R6MagmaSettingsVideo, vtable 0x11ED0724 slot 3, RVA 0xBC08F0)
// hard-codes the 9 native rows:  cmp eax,8 / ja return 0  -> row 9 is ignored before it reaches the
// real chooser opener (RVA 0xBE94E0: builds the row rect and goes through the native popup machinery
// 0xBA5040 -> 0xBA4D10 -> our populate/chosen hooks). We let the original run; when it declines row 9
// we call the same native opener ourselves.
static const uintptr_t kAcceptVtRva = 0x15D0724;
static const uintptr_t kAcceptFnRva = 0xBC08F0;
static const uintptr_t kChooserOpenRva = 0xBE94E0;
static int(__thiscall* oAccept)(void*, void*) = nullptr;

extern "C" int __cdecl FovAcceptC(void* self, void* a1) {
    int r = oAccept ? oAccept(self, a1) : 0;
    if (!r) {
        __try {
            void* list = *reinterpret_cast<void**>(static_cast<unsigned char*>(self) + 0x34);
            int sel = list ? (int)*reinterpret_cast<short*>(static_cast<unsigned char*>(list) + 0xAC) : -1;
            if (g_fovItem >= 0 && sel == g_fovItem) {
                uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
                void* page = static_cast<unsigned char*>(self) - 0x3C;
                using OpenFn = void(__thiscall*)(void*);
                reinterpret_cast<OpenFn>(base + kChooserOpenRva)(page);
                Log("fovui: native chooser opened for FIELD OF VIEW (row %d)", sel);
                r = 1;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { Log("fovui: accept hook exception"); }
    }
    return r;
}
__declspec(naked) void FovAcceptThunk() {
    __asm push dword ptr[esp + 4]
    __asm push ecx
    __asm call FovAcceptC
    __asm add esp, 8
    __asm ret 4
}

void InstallFovUiHooks() {
    if (g_uiHooked) return;
    {
        wchar_t b[4] = {0};
        if (GetEnvironmentVariableW(L"R6V2MOD_NOFOVUI", b, 4)) { Log("fovui: disabled by R6V2MOD_NOFOVUI"); return; }
    }
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    bool ok = true;
    void** mvt = reinterpret_cast<void**>(base + kMainVtOff);
    void** cvt = reinterpret_cast<void**>(base + kCbVtRva);
    __try {
        uintptr_t r5 = reinterpret_cast<uintptr_t>(mvt[5]) - base;
        uintptr_t r8 = reinterpret_cast<uintptr_t>(mvt[8]) - base;
        uintptr_t rp = reinterpret_cast<uintptr_t>(cvt[1]) - base;
        uintptr_t rc = reinterpret_cast<uintptr_t>(cvt[2]) - base;
        if (r5 != 0xBC20E0 || r8 != 0xBC17F0 || rp != kCbPopulateRva || rc != kCbChosenRva) ok = false;
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { Log("fovui: unexpected game build, native FOV row not installed"); return; }
    DWORD old;
    if (!VirtualProtect(mvt, 0x30, PAGE_EXECUTE_READWRITE, &old)) return;
    oPageCreate = reinterpret_cast<UpdateFn>(mvt[5]);
    mvt[5] = reinterpret_cast<void*>(&hPageCreate);
    oPageUpdate = reinterpret_cast<UpdateFn>(mvt[8]);
    mvt[8] = reinterpret_cast<void*>(&hPageUpdate);
    VirtualProtect(mvt, 0x30, old, &old);
    if (!VirtualProtect(cvt, 0x20, PAGE_EXECUTE_READWRITE, &old)) return;
    oPopulate = reinterpret_cast<PopulateFn>(cvt[1]);
    cvt[1] = reinterpret_cast<void*>(&FovPopulateThunk);
    oChosen = reinterpret_cast<ChosenFn>(cvt[2]);
    cvt[2] = reinterpret_cast<void*>(&FovChosenThunk);
    VirtualProtect(cvt, 0x20, old, &old);
    {
        void** avt = reinterpret_cast<void**>(base + kAcceptVtRva);
        __try {
            uintptr_t r3 = reinterpret_cast<uintptr_t>(avt[3]) - base;
            if (r3 == kAcceptFnRva) {
                DWORD oa;
                if (VirtualProtect(avt, 0x20, PAGE_EXECUTE_READWRITE, &oa)) {
                    oAccept = reinterpret_cast<int(__thiscall*)(void*, void*)>(avt[3]);
                    avt[3] = reinterpret_cast<void*>(&FovAcceptThunk);
                    VirtualProtect(avt, 0x20, oa, &oa);
                    Log("fovui: accept hook installed (row 9 chooser)");
                }
            } else {
                Log("fovui: accept vtable[3] = %X (expected %X), not hooking", (unsigned)r3, (unsigned)kAcceptFnRva);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { Log("fovui: accept vtable hook exception"); }
    }
    g_uiHooked = true;
    Log("fovui: native FOV row hooks installed (page create/update + chooser populate/chosen)");
}

void FovUiSetForce(int mode) { g_force = mode; Log("fovui: force %d", mode); }
bool FovUiActive() { if (g_force == 1) return true; if (g_force == -1) return false; return g_open.load(); }
void FovUiDraw(void*, int, int) {}
void FovUiDevLost() {}
void FovUiDevReset() {}
bool FovUiWndProc(HWND, UINT, WPARAM, LPARAM) { return false; }
void FovUiFrame() { WndHookInstall(); }

} // namespace r6v2
