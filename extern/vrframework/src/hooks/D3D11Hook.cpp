// Ported from praydog/REFramework src/D3D11Hook.cpp (MIT).

#include "hooks/DepthTracker.hpp"
#include "hooks/SceneTwin.hpp"
#include "hooks/FrameLog.hpp"
#include "hooks/ShaderDump.hpp"
#include "hooks/D3D11Hook.hpp"

#include <spdlog/spdlog.h>
#include <safetyhook/easy.hpp>

namespace {
std::string module_of(void* addr) {
    HMODULE mod{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &mod) && mod) {
        char name[MAX_PATH]{};
        GetModuleFileNameA(mod, name, MAX_PATH);
        return fmt::format("{}+0x{:x}", name, (uintptr_t)addr - (uintptr_t)mod);
    }
    return fmt::format("{:p}", addr);
}
} // namespace

PointerHook::PointerHook(void** slot, void* destination) : m_slot{ slot } {
    DWORD old{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        throw std::runtime_error("VirtualProtect failed on vtable slot");
    }
    m_original = *slot;
    *slot = destination;
    VirtualProtect(slot, sizeof(void*), old, &old);
    m_active = true;
}

bool PointerHook::remove() {
    if (!m_active) {
        return true;
    }
    DWORD old{};
    if (!VirtualProtect(m_slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    *m_slot = m_original;
    VirtualProtect(m_slot, sizeof(void*), old, &old);
    m_active = false;
    return true;
}

static D3D11Hook* g_d3d11_hook = nullptr;

D3D11Hook::~D3D11Hook() {
    unhook();
}

bool D3D11Hook::hook() {
    spdlog::info("Hooking D3D11");

    g_d3d11_hook = this;

    IDXGISwapChain* swap_chain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    DXGI_SWAP_CHAIN_DESC swap_chain_desc{};
    swap_chain_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swap_chain_desc.BufferCount = 1;
    swap_chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_chain_desc.OutputWindow = GetDesktopWindow();
    swap_chain_desc.SampleDesc.Count = 1;
    swap_chain_desc.Windowed = TRUE;
    swap_chain_desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_NULL, nullptr, 0, &feature_level, 1, D3D11_SDK_VERSION,
                                             &swap_chain_desc, &swap_chain, &device, nullptr, &context))) {
        spdlog::error("Failed to create dummy D3D11 device");
        return false;
    }

    depthtracker::install(device);
    shaderdump::install(device);
    framelog::install(device);

    auto vtable = *(void***)swap_chain;
    void* present_target = vtable[8];
    void* resize_target = vtable[13];
    spdlog::info("IDXGISwapChain::Present at {}", module_of(present_target));
    spdlog::info("IDXGISwapChain::ResizeBuffers at {}", module_of(resize_target));

    m_present_hook = safetyhook::create_inline(present_target, (void*)&D3D11Hook::present);
    m_resize_buffers_hook = safetyhook::create_inline(resize_target, (void*)&D3D11Hook::resize_buffers);
    m_hooked = static_cast<bool>(m_present_hook) && static_cast<bool>(m_resize_buffers_hook);

    if (!m_hooked) {
        spdlog::error("Failed to inline-hook Present/ResizeBuffers");
        m_present_hook = {};
        m_resize_buffers_hook = {};
    }

    context->Release();
    device->Release();
    swap_chain->Release();
    return m_hooked;
}

bool D3D11Hook::unhook() {
    if (!m_hooked) {
        return true;
    }

    spdlog::info("Unhooking D3D11");

    m_present_hook = {};
    m_resize_buffers_hook = {};
    m_hooked = false;
    return true;
}

static thread_local bool g_inside_present = false;

HRESULT WINAPI D3D11Hook::present(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags) {
    auto d3d11 = g_d3d11_hook;
    auto present_fn = d3d11->m_present_hook.original<decltype(&D3D11Hook::present)>();

    // Re-entrancy guard (overlays that call Present from inside Present).
    if (g_inside_present) {
        return present_fn(swap_chain, sync_interval, flags);
    }

    static bool s_logged_first = false;
    if (!s_logged_first) {
        s_logged_first = true;
        spdlog::info("Present hook called for the first time (swapchain {:p})", (void*)swap_chain);
    }

    // Only track the game's main swapchain: the first one that presents to a visible top-level window.
    if (d3d11->m_swap_chain == nullptr) {
        DXGI_SWAP_CHAIN_DESC desc{};
        swap_chain->GetDesc(&desc);
        if (desc.OutputWindow != nullptr && IsWindowVisible(desc.OutputWindow)) {
            d3d11->m_swap_chain = swap_chain;
            spdlog::info("Tracking swapchain {:p} ({}x{}, format {})", (void*)swap_chain, desc.BufferDesc.Width,
                         desc.BufferDesc.Height, (int)desc.BufferDesc.Format);
        }
    }

    if (swap_chain != d3d11->m_swap_chain) {
        return present_fn(swap_chain, sync_interval, flags);
    }

    d3d11->m_inside_present = true;
    g_inside_present = true;
    scenetwin::where("the mod's own work at present (before the headset's calls)");
    // Everything the mod draws from here on is its own work, not a step of the game's to repeat.
    scenetwin::Guard twin_guard{};

    if (d3d11->m_device == nullptr) {
        swap_chain->GetDevice(IID_PPV_ARGS(&d3d11->m_device));
    }

    if (d3d11->m_on_present) {
        d3d11->m_on_present(*d3d11);
    }

    HRESULT result = S_OK;
    if (!d3d11->m_ignore_next_present) {
        scenetwin::where("the game's own Present (the desktop window's picture)");
        result = present_fn(swap_chain, sync_interval, flags);
    } else {
        d3d11->m_ignore_next_present = false;
    }
    scenetwin::where("the game's drawing of the next frame (between presents)");

    if (d3d11->m_on_post_present) {
        d3d11->m_on_post_present(*d3d11);
    }

    g_inside_present = false;
    d3d11->m_inside_present = false;
    return result;
}

HRESULT WINAPI D3D11Hook::resize_buffers(IDXGISwapChain* swap_chain, UINT buffer_count, UINT width, UINT height,
                                         DXGI_FORMAT new_format, UINT swap_chain_flags) {
    auto d3d11 = g_d3d11_hook;
    auto resize_fn = d3d11->m_resize_buffers_hook.original<decltype(&D3D11Hook::resize_buffers)>();

    if (swap_chain == d3d11->m_swap_chain) {
        spdlog::info("ResizeBuffers {}x{} format {}", width, height, (int)new_format);
        // Mods must drop every backbuffer-derived resource BEFORE the buffers are resized.
        if (d3d11->m_on_resize_buffers) {
            d3d11->m_on_resize_buffers(*d3d11);
        }
    }

    return resize_fn(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
}
