#pragma once

// Derived from praydog/REFramework src/D3D11Hook.{hpp,cpp} (MIT). Creates a throwaway NULL-driver
// device + swapchain to find IDXGISwapChain::Present (vtable slot 8) and ResizeBuffers (slot 13),
// then INLINE-hooks those functions with safetyhook. We deliberately don't patch the vtable slots:
// overlays (e.g. Ubisoft Connect's overlay64.dll) also patch/re-patch them, and two vtable hooks
// that each treat the other as "original" recurse until the stack overflows.

#include <functional>
#include <memory>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <safetyhook/inline_hook.hpp>

// Minimal vtable-slot hook (REFramework's PointerHook, reduced to what we need).
class PointerHook {
public:
    PointerHook(void** slot, void* destination);
    ~PointerHook() { remove(); }

    bool remove();

    template <typename T> T get_original() const { return reinterpret_cast<T>(m_original); }

private:
    void** m_slot{ nullptr };
    void*  m_original{ nullptr };
    bool   m_active{ false };
};

class D3D11Hook {
public:
    typedef std::function<void(D3D11Hook&)> OnPresentFn;
    typedef std::function<void(D3D11Hook&)> OnResizeBuffersFn;

    D3D11Hook() = default;
    virtual ~D3D11Hook();

    bool is_hooked() const { return m_hooked; }
    bool is_inside_present() const { return m_inside_present; }
    void ignore_next_present() { m_ignore_next_present = true; }

    bool hook();
    bool unhook();

    void on_present(OnPresentFn fn) { m_on_present = fn; }
    void on_post_present(OnPresentFn fn) { m_on_post_present = fn; }
    void on_resize_buffers(OnResizeBuffersFn fn) { m_on_resize_buffers = fn; }

    ID3D11Device* get_device() { return m_device.Get(); }
    IDXGISwapChain* get_swap_chain() { return m_swap_chain; }

protected:
    Microsoft::WRL::ComPtr<ID3D11Device> m_device{};
    IDXGISwapChain* m_swap_chain{ nullptr };
    bool m_hooked{ false };
    bool m_inside_present{ false };
    bool m_ignore_next_present{ false };

    safetyhook::InlineHook m_present_hook{};
    safetyhook::InlineHook m_resize_buffers_hook{};
    OnPresentFn m_on_present{ nullptr };
    OnPresentFn m_on_post_present{ nullptr };
    OnResizeBuffersFn m_on_resize_buffers{ nullptr };

    static HRESULT WINAPI present(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags);
    static HRESULT WINAPI resize_buffers(IDXGISwapChain* swap_chain, UINT buffer_count, UINT width, UINT height,
                                         DXGI_FORMAT new_format, UINT swap_chain_flags);
};
