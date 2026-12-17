// Import Address Table patching of an already loaded module (in memory only).
#include "state.h"
#include "log.h"
#include <mutex>
#include <vector>

namespace r6v2 {

struct IatHook { HMODULE mod; std::string dll, func; void* hook; };
static std::vector<IatHook> g_hooks;
static std::mutex g_hooksMx;

// Finds the IAT slot of dll!func in mod, or nullptr.
static ULONG_PTR* FindSlot(HMODULE mod, const char* dll, const char* func) {
    auto base = reinterpret_cast<BYTE*>(mod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    HMODULE target = GetModuleHandleA(dll);
    void* real = target ? reinterpret_cast<void*>(GetProcAddress(target, func)) : nullptr;

    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll) != 0) continue;
        auto thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        auto orig = imp->OriginalFirstThunk ? reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk) : nullptr;
        for (; thunk->u1.Function; ++thunk, orig = orig ? orig + 1 : nullptr) {
            bool match = false;
            if (orig && !(orig->u1.Ordinal & IMAGE_ORDINAL_FLAG)) {
                auto ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig->u1.AddressOfData);
                match = strcmp(reinterpret_cast<char*>(ibn->Name), func) == 0;
            } else if (real) {
                match = reinterpret_cast<void*>(thunk->u1.Function) == real;
            }
            if (match) return reinterpret_cast<ULONG_PTR*>(&thunk->u1.Function);
        }
    }
    return nullptr;
}

static bool WriteSlot(ULONG_PTR* slot, void* v) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *slot = reinterpret_cast<ULONG_PTR>(v);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

void* PatchIat(HMODULE mod, const char* dll, const char* func, void* hook) {
    ULONG_PTR* slot = FindSlot(mod, dll, func);
    if (!slot) {
        if (mod == GetModuleHandleW(nullptr)) Log("IAT: %s!%s not imported", dll, func);
        return nullptr;
    }
    void* prev = reinterpret_cast<void*>(*slot);
    if (prev == hook) return nullptr; // already ours: never chain to ourselves
    if (!WriteSlot(slot, hook)) return nullptr;
    std::lock_guard<std::mutex> lk(g_hooksMx);
    g_hooks.push_back({mod, dll, func, hook});
    return prev;
}

int ReapplyIatHooks() {
    std::lock_guard<std::mutex> lk(g_hooksMx);
    int n = 0;
    for (auto& h : g_hooks) {
        ULONG_PTR* slot = FindSlot(h.mod, h.dll.c_str(), h.func.c_str());
        if (slot && reinterpret_cast<void*>(*slot) != h.hook && WriteSlot(slot, h.hook)) {
            Log("IAT: %s!%s had been reset, hook re-applied", h.dll.c_str(), h.func.c_str());
            ++n;
        }
    }
    return n;
}

} // namespace r6v2
