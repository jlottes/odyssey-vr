#pragma once

// dxgi.dll proxy. The mod ships as dxgi.dll in the game folder; Windows loads it instead of
// System32\dxgi.dll, which gets our code into the process. We re-export the entry points that
// d3d11.dll and the game actually import (same set the released anvilengine2vr build exports)
// and forward each to the real system DLL, loaded lazily on first use.
//
// Include this from exactly ONE translation unit (the DLL's Main.cpp).

#ifdef USE_DXGI_HOOK

#include <windows.h>
#include <unknwn.h>

namespace dxgi_proxy {
inline HMODULE real_dxgi() {
    static HMODULE mod = [] {
        wchar_t path[MAX_PATH]{};
        GetSystemDirectoryW(path, MAX_PATH);
        lstrcatW(path, L"\\dxgi.dll");
        return LoadLibraryW(path);
    }();
    return mod;
}

template <typename T> inline T real_fn(const char* name) {
    auto mod = real_dxgi();
    return mod != nullptr ? reinterpret_cast<T>(GetProcAddress(mod, name)) : nullptr;
}
} // namespace dxgi_proxy

extern "C" {
HRESULT WINAPI vrf_CreateDXGIFactory(REFIID riid, void** factory) {
    using fn_t = HRESULT(WINAPI*)(REFIID, void**);
    static auto fn = dxgi_proxy::real_fn<fn_t>("CreateDXGIFactory");
    return fn != nullptr ? fn(riid, factory) : E_FAIL;
}

HRESULT WINAPI vrf_CreateDXGIFactory1(REFIID riid, void** factory) {
    using fn_t = HRESULT(WINAPI*)(REFIID, void**);
    static auto fn = dxgi_proxy::real_fn<fn_t>("CreateDXGIFactory1");
    return fn != nullptr ? fn(riid, factory) : E_FAIL;
}

HRESULT WINAPI vrf_CreateDXGIFactory2(UINT flags, REFIID riid, void** factory) {
    using fn_t = HRESULT(WINAPI*)(UINT, REFIID, void**);
    static auto fn = dxgi_proxy::real_fn<fn_t>("CreateDXGIFactory2");
    return fn != nullptr ? fn(flags, riid, factory) : E_FAIL;
}

HRESULT WINAPI vrf_DXGIGetDebugInterface1(UINT flags, REFIID riid, void** debug) {
    using fn_t = HRESULT(WINAPI*)(UINT, REFIID, void**);
    static auto fn = dxgi_proxy::real_fn<fn_t>("DXGIGetDebugInterface1");
    return fn != nullptr ? fn(flags, riid, debug) : E_FAIL;
}
}

#ifdef _MSC_VER
#pragma comment(linker, "/export:CreateDXGIFactory=vrf_CreateDXGIFactory")
#pragma comment(linker, "/export:CreateDXGIFactory1=vrf_CreateDXGIFactory1")
#pragma comment(linker, "/export:CreateDXGIFactory2=vrf_CreateDXGIFactory2")
#pragma comment(linker, "/export:DXGIGetDebugInterface1=vrf_DXGIGetDebugInterface1")
#endif

#endif // USE_DXGI_HOOK
