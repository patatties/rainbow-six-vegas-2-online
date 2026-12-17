// Minimal ID3DXFont declaration (d3dx9_36.dll is shipped with and loaded by the game). Own code.
#pragma once
#include <d3d9.h>

namespace r6v2 {

struct ID3DXFontMin : IUnknown {
    virtual HRESULT __stdcall GetDevice(IDirect3DDevice9**) = 0;
    virtual HRESULT __stdcall GetDescA(void*) = 0;
    virtual HRESULT __stdcall GetDescW(void*) = 0;
    virtual BOOL __stdcall GetTextMetricsA(void*) = 0;
    virtual BOOL __stdcall GetTextMetricsW(void*) = 0;
    virtual HDC __stdcall GetDC() = 0;
    virtual HRESULT __stdcall GetGlyphData(UINT, void**, RECT*, POINT*) = 0;
    virtual HRESULT __stdcall PreloadCharacters(UINT, UINT) = 0;
    virtual HRESULT __stdcall PreloadGlyphs(UINT, UINT) = 0;
    virtual HRESULT __stdcall PreloadTextA(LPCSTR, INT) = 0;
    virtual HRESULT __stdcall PreloadTextW(LPCWSTR, INT) = 0;
    virtual INT __stdcall DrawTextA(void*, LPCSTR, INT, LPRECT, DWORD, D3DCOLOR) = 0;
    virtual INT __stdcall DrawTextW(void*, LPCWSTR, INT, LPRECT, DWORD, D3DCOLOR) = 0;
    virtual HRESULT __stdcall OnLostDevice() = 0;
    virtual HRESULT __stdcall OnResetDevice() = 0;
};
using D3DXCreateFontW_t = HRESULT(WINAPI*)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD,
                                           LPCWSTR, ID3DXFontMin**);

inline ID3DXFontMin* CreateD3DXFont(IDirect3DDevice9* dev, int px, UINT weight, const wchar_t* face) {
    HMODULE dx = GetModuleHandleW(L"d3dx9_36.dll");
    auto create = dx ? reinterpret_cast<D3DXCreateFontW_t>(GetProcAddress(dx, "D3DXCreateFontW")) : nullptr;
    ID3DXFontMin* f = nullptr;
    if (!create || FAILED(create(dev, px, 0, weight, 1, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, ANTIALIASED_QUALITY,
                                 DEFAULT_PITCH | FF_DONTCARE, face, &f)))
        return nullptr;
    return f;
}

} // namespace r6v2
