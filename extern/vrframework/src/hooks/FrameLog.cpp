#include "hooks/FrameLog.hpp"
#include "hooks/CloudRecord.hpp"
#include "hooks/SceneGrab.hpp"
#include "hooks/SceneTwin.hpp"
#include "hooks/ShaderDump.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

using Microsoft::WRL::ComPtr;

namespace {
    enum Kind : uint8_t {
        K_DRAW_INDEXED, K_DRAW, K_DRAW_INDEXED_INSTANCED, K_DRAW_INSTANCED, K_DRAW_AUTO, K_DRAW_INDEXED_INDIRECT, K_DRAW_INDIRECT,
        K_DISPATCH, K_DISPATCH_INDIRECT, K_COPY_REGION, K_COPY, K_CLEAR_RT, K_CLEAR_DS, K_RESOLVE, K_EXECUTE, K_FINISH, K_MARK,
        K_OM_SET, K_OM_SET_UAV,
        // Never recorded: hooked so that SceneTwin can repeat (or keep track of) them.
        K_CLEAR_UAV_UINT, K_CLEAR_UAV_FLOAT, K_COPY_COUNT, K_GEN_MIPS, K_CS_SET_UAV, K_CLEAR_STATE, K_UPDATE, K_MAP, K_UNMAP,
        // State the game sets. Hooked only when second lists are wanted (SceneTwin.hpp, "second
        // lists"): every such call is made again on the context of ours that records the other eye's
        // version of the list. Stages in the order vertex, pixel, geometry, hull, domain, compute.
        K_VS_CB, K_PS_CB, K_GS_CB, K_HS_CB, K_DS_CB, K_CS_CB,
        K_VS_SRV, K_PS_SRV, K_GS_SRV, K_HS_SRV, K_DS_SRV, K_CS_SRV,
        K_VS_SAMPLERS, K_PS_SAMPLERS, K_GS_SAMPLERS, K_HS_SAMPLERS, K_DS_SAMPLERS, K_CS_SAMPLERS,
        K_VS_SHADER, K_PS_SHADER, K_GS_SHADER, K_HS_SHADER, K_DS_SHADER, K_CS_SHADER,
        K_VS_CB1, K_PS_CB1, K_GS_CB1, K_HS_CB1, K_DS_CB1, K_CS_CB1,
        K_IA_LAYOUT, K_IA_VB, K_IA_IB, K_IA_TOPOLOGY, K_OM_BLEND, K_OM_DEPTH, K_RS_STATE, K_RS_VIEWPORTS, K_RS_SCISSORS, K_PREDICATION,
        K_COUNT
    };
    const int k_first_state = K_VS_CB;
    const char* k_names[K_COUNT]{ "DRAWIDX", "DRAW", "DRAWIDXINST", "DRAWINST", "DRAWAUTO", "DRAWIDXINDIRECT", "DRAWINDIRECT", "DISPATCH",
                                  "DISPATCHINDIRECT", "COPYREGION", "COPY", "CLEARRT", "CLEARDS", "RESOLVE", "EXECUTE", "FINISH", "MARK", "OMSET", "OMSETUAV",
                                  "CLEARUAVUINT", "CLEARUAVFLOAT", "COPYCOUNT", "GENMIPS", "CSSETUAV", "CLEARSTATE", "UPDATE", "MAP", "UNMAP",
                                  "VSCB", "PSCB", "GSCB", "HSCB", "DSCB", "CSCB", "VSSRV", "PSSRV", "GSSRV", "HSSRV", "DSSRV", "CSSRV",
                                  "VSSAMPLERS", "PSSAMPLERS", "GSSAMPLERS", "HSSAMPLERS", "DSSAMPLERS", "CSSAMPLERS",
                                  "VSSHADER", "PSSHADER", "GSSHADER", "HSSHADER", "DSSHADER", "CSSHADER",
                                  "VSCB1", "PSCB1", "GSCB1", "HSCB1", "DSCB1", "CSCB1",
                                  "IALAYOUT", "IAVB", "IAIB", "IATOPOLOGY", "OMBLEND", "OMDEPTH", "RSSTATE", "RSVIEWPORTS", "RSSCISSORS", "PREDICATION" };
    // Function-table slots of ID3D11DeviceContext, in the order of the hooked kinds (MARK has none).
    const int k_slots[K_COUNT]{ 12, 13, 20, 21, 38, 39, 40, 41, 42, 46, 47, 50, 53, 57, 58, 114, -1, 33, 34, 51, 52, 49, 54, 68, 110, 48, 14, 15,
                                7, 16, 22, 62, 66, 71,        // constant buffers
                                25, 8, 31, 59, 63, 67,        // pictures and tables the shaders read
                                26, 10, 32, 61, 65, 70,       // samplers
                                11, 9, 23, 60, 64, 69,        // shaders
                                119, 123, 122, 120, 121, 124, // constant buffers, the later form (with offsets)
                                17, 18, 19, 24, 35, 36, 43, 44, 45, 30 };

    struct Event {
        uint32_t seq{};
        uint32_t thread{};
        uintptr_t context{};
        uint8_t kind{};
        uint8_t deferred{};
        uint32_t a{}, b{};
        uintptr_t p0{}, p1{};          // copies: destination, source; clears: target; lists: the list
        float f0{};
        // draws and dispatches
        uintptr_t rt[5]{};
        uintptr_t ds{};
        uint32_t ds_flags{};
        uintptr_t ps{}, vs{};
        // Pictures the step reads: (slot, picture) for every slot in use, up to 28 of them.
        uint8_t srv_slot[28]{};
        uintptr_t srv[28]{};
        uint8_t srv_count{};
        uint8_t blend{}, blend_src{}, blend_dst{}, write_mask{};
        uint8_t depth_on{}, depth_write{}, depth_func{}, stencil_on{};
        float vp_w{}, vp_h{};
        int mark{ -1 };
    };

    struct Tex {
        UINT w{}, h{}, mips{}, array{}, samples{}, bind{};
        int format{};
        int dimension{};
    };

    bool s_hooked{ false };      // the drawing functions are hooked
    bool s_hooks_ok{ false };    // ... every one of them
    bool s_installed{ false };   // ... and the recorder is switched on
    std::atomic<bool> s_capturing{ false };
    std::atomic<bool> s_armed{ false };
    int s_quiet_presents{ 0 };
    int s_frames_done{ 0 };
    int s_file_index{ 0 };
    std::atomic<uint32_t> s_seq{ 0 };
    std::mutex s_mtx{};
    std::vector<Event> s_events{};
    std::vector<std::string> s_marks{};
    std::unordered_map<uintptr_t, Tex> s_textures{};
    std::mutex s_status_mtx{};
    std::string s_status{ "not recorded yet" };
    const size_t k_max_events = 400000;

    // One set of hooks per distinct function: the immediate context and the deferred contexts may
    // or may not share theirs.
    safetyhook::InlineHook s_hooks[2][K_COUNT]{};
    // The game's own functions, called directly (the hook objects' own call path takes a lock,
    // which would make the game's drawing threads wait for each other).
    void* s_orig[2][K_COUNT]{};
    template <typename Fn> Fn orig(int v, int kind) { return (Fn)s_orig[v][kind]; }

    void note_resource_locked(ID3D11Resource* r) {
        if (r == nullptr || s_textures.count((uintptr_t)r) != 0) {
            return;
        }
        Tex t{};
        D3D11_RESOURCE_DIMENSION dim{};
        r->GetType(&dim);
        t.dimension = (int)dim;
        ComPtr<ID3D11Texture2D> tex{};
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D && SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(&tex))) && tex != nullptr) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            t.w = d.Width; t.h = d.Height; t.mips = d.MipLevels; t.array = d.ArraySize; t.samples = d.SampleDesc.Count; t.bind = d.BindFlags;
            t.format = (int)d.Format;
        }
        s_textures[(uintptr_t)r] = t;
    }

    uintptr_t resource_of(ID3D11View* view) {
        if (view == nullptr) {
            return 0;
        }
        ComPtr<ID3D11Resource> r{};
        view->GetResource(&r);
        std::scoped_lock _{ s_mtx };
        note_resource_locked(r.Get());
        return (uintptr_t)r.Get();
    }

    void push(Event& e, ID3D11DeviceContext* c) {
        e.seq = ++s_seq;
        e.thread = GetCurrentThreadId();
        e.context = (uintptr_t)c;
        e.deferred = (c != nullptr && c->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED) ? 1 : 0;
        std::scoped_lock _{ s_mtx };
        if (s_events.size() < k_max_events) {
            s_events.push_back(e);
        }
    }

    void note_inputs(Event& e, ID3D11ShaderResourceView** srvs) {
        for (int i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i) {
            if (srvs[i] == nullptr) {
                continue;
            }
            if (e.srv_count < 28) {
                e.srv_slot[e.srv_count] = (uint8_t)i;
                e.srv[e.srv_count] = resource_of(srvs[i]);
                ++e.srv_count;
            }
            srvs[i]->Release();
        }
    }

    void note_draw(ID3D11DeviceContext* c, Kind kind, uint32_t a, uint32_t b) {
        Event e{};
        e.kind = kind;
        e.a = a;
        e.b = b;

        ID3D11RenderTargetView* rtvs[5]{};
        ID3D11DepthStencilView* dsv{};
        c->OMGetRenderTargets(5, rtvs, &dsv);
        for (int i = 0; i < 5; ++i) {
            e.rt[i] = resource_of(rtvs[i]);
            if (rtvs[i] != nullptr) {
                rtvs[i]->Release();
            }
        }
        if (dsv != nullptr) {
            e.ds = resource_of(dsv);
            D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
            dsv->GetDesc(&dd);
            e.ds_flags = dd.Flags;
            dsv->Release();
        }

        ComPtr<ID3D11BlendState> blend{};
        FLOAT factor[4]{};
        UINT sample_mask{};
        c->OMGetBlendState(&blend, factor, &sample_mask);
        e.write_mask = 0xF;
        if (blend != nullptr) {
            D3D11_BLEND_DESC bd{};
            blend->GetDesc(&bd);
            e.blend = bd.RenderTarget[0].BlendEnable ? 1 : 0;
            e.blend_src = (uint8_t)bd.RenderTarget[0].SrcBlend;
            e.blend_dst = (uint8_t)bd.RenderTarget[0].DestBlend;
            e.write_mask = bd.RenderTarget[0].RenderTargetWriteMask;
        }

        ComPtr<ID3D11DepthStencilState> depth{};
        UINT stencil_ref{};
        c->OMGetDepthStencilState(&depth, &stencil_ref);
        e.depth_on = 1; e.depth_write = 1; e.depth_func = (uint8_t)D3D11_COMPARISON_LESS;
        if (depth != nullptr) {
            D3D11_DEPTH_STENCIL_DESC dd{};
            depth->GetDesc(&dd);
            e.depth_on = dd.DepthEnable ? 1 : 0;
            e.depth_write = dd.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? 1 : 0;
            e.depth_func = (uint8_t)dd.DepthFunc;
            e.stencil_on = dd.StencilEnable ? 1 : 0;
        }

        ComPtr<ID3D11PixelShader> ps{};
        ComPtr<ID3D11VertexShader> vs{};
        c->PSGetShader(&ps, nullptr, nullptr);
        c->VSGetShader(&vs, nullptr, nullptr);
        e.ps = (uintptr_t)ps.Get();
        e.vs = (uintptr_t)vs.Get();

        ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        c->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
        note_inputs(e, srvs);

        UINT count = 1;
        D3D11_VIEWPORT vp{};
        c->RSGetViewports(&count, &vp);
        if (count >= 1) {
            e.vp_w = vp.Width;
            e.vp_h = vp.Height;
        }
        push(e, c);
    }

    void note_dispatch(ID3D11DeviceContext* c, Kind kind, uint32_t a, uint32_t b) {
        Event e{};
        e.kind = kind;
        e.a = a;
        e.b = b;
        ComPtr<ID3D11ComputeShader> cs{};
        c->CSGetShader(&cs, nullptr, nullptr);
        e.ps = (uintptr_t)cs.Get();
        ID3D11UnorderedAccessView* uavs[4]{};
        c->CSGetUnorderedAccessViews(0, 4, uavs);
        for (int i = 0; i < 4; ++i) {
            e.rt[i] = resource_of(uavs[i]);
            if (uavs[i] != nullptr) {
                uavs[i]->Release();
            }
        }
        ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]{};
        c->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
        note_inputs(e, srvs);
        push(e, c);
    }

    void note_pair(ID3D11DeviceContext* c, Kind kind, ID3D11Resource* dst, ID3D11Resource* src, uint32_t a = 0, uint32_t b = 0) {
        Event e{};
        e.kind = kind;
        e.a = a;
        e.b = b;
        e.p0 = (uintptr_t)dst;
        e.p1 = (uintptr_t)src;
        {
            std::scoped_lock _{ s_mtx };
            note_resource_locked(dst);
            note_resource_locked(src);
        }
        push(e, c);
    }

    void note_targets(ID3D11DeviceContext* c, Kind kind, UINT n, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
        Event e{};
        e.kind = kind;
        e.a = n;
        if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && targets != nullptr) {
            for (UINT i = 0; i < n && i < 5; ++i) {
                e.rt[i] = resource_of(targets[i]);
            }
        }
        e.ds = resource_of(depth);
        push(e, c);
    }

    // ---- the hooks: note the step while recording, then do what the game asked ----
    // Calls the mod itself makes (scenetwin::inside()) go straight through.

    // Buffers the game has mapped for writing on a context that has a second context recording:
    // when it unmaps one, the same bytes are written into the second list (see h_unmap). Only
    // buffers the game rewrites whole every time (constants for the next steps) are copied; one it
    // adds to bit by bit (WRITE_NO_OVERWRITE) is noted as such and from then on left alone, to be
    // read by the second list as the game's list leaves it.
    struct OpenMap {
        ID3D11DeviceContext* context;
        ID3D11Resource* resource;
        UINT sub;
        const void* data;
        UINT size;
    };
    thread_local OpenMap t_open[8]{};
    thread_local int t_open_count{ 0 };
    std::atomic<uint32_t> s_maps_copied{ 0 }, s_maps_left{ 0 };
    std::atomic<uint64_t> s_map_bytes{ 0 };
    const UINT k_small_buffer = 65536;

    // The size of `resource` if it is a buffer of at most k_small_buffer bytes, else 0.
    UINT small_buffer(ID3D11Resource* resource) {
        D3D11_RESOURCE_DIMENSION dim{};
        resource->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) {
            return 0;
        }
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
        return d.ByteWidth <= k_small_buffer ? d.ByteWidth : 0;
    }

    void note_open_map(ID3D11DeviceContext* c, ID3D11Resource* resource, UINT sub, D3D11_MAP type, const void* data) {
        if (data == nullptr) {
            return;
        }
        if (type == D3D11_MAP_WRITE_NO_OVERWRITE) {
            scenetwin::note_append_buffer(resource);
            ++s_maps_left;
            return;
        }
        if (type != D3D11_MAP_WRITE_DISCARD || scenetwin::append_buffer(resource)) {
            ++s_maps_left;
            return;
        }
        const UINT size = small_buffer(resource);
        if (size == 0 || t_open_count >= 8) {
            ++s_maps_left;
            return;
        }
        t_open[t_open_count++] = { c, resource, sub, data, size };
    }

    // Finding the freeze (scenetwin::set_find_freeze): what the call about to be made is.
    inline void find_note(int kind, UINT a, UINT b) {
        if (scenetwin::finding()) {
            scenetwin::find_call(k_names[kind], a, b);
        }
    }

    inline void find_counts(ID3D11DeviceContext* game, ID3D11DeviceContext* x, ID3D11Buffer* args, ID3D11Buffer* used, UINT offset, UINT count, UINT game_offset) {
        if (scenetwin::finding()) {
            scenetwin::find_indirect(game, x, args, used, offset, count, game_offset);
        }
    }

    // One of the game's drawing calls, then whatever the mod adds to it: the same step again into
    // twin pictures (SceneTwin, `again` being the call to repeat).
    template <typename First, typename Again> void run_draw(ID3D11DeviceContext* c, First&& first, Again&& again) {
        {
            // How much the game draws in a frame (scenetwin::frames_without_drawing): told in lots
            // of 64 from each thread, so that the count costs nothing to speak of.
            thread_local uint32_t t_draws = 0;
            if ((++t_draws & 63u) == 0) {
                scenetwin::note_game_draws(64);
            }
        }
        const bool noting = scenetwin::noting();
        auto* step = scenetwin::before_draw(c);
        const bool squares = scenetwin::squares_begin(c, 0);
        first();
        if (squares) {
            scenetwin::squares_end(c);
        }
        if (scenetwin::finding()) {
            scenetwin::find_game_step(c, false);
        }
        if (step != nullptr) {
            scenetwin::after_first(c);
            // In a command list being recorded the repeat goes onto our second context (which has
            // every setting the game's has), otherwise it follows the game's own call here.
            auto* x = scenetwin::repeat_context(c);
            if (noting) {
                scenetwin::note_step(c, x, 2);
            }
            scenetwin::begin_repeat(x, step);
            const bool squares_again = squares && scenetwin::squares_begin(x, 1);
            again(x);
            if (squares_again) {
                scenetwin::squares_end(x);
            }
            scenetwin::end_repeat(x, step);
            return;
        }
        if (scenetwin::enabled()) {
            if (auto* second = scenetwin::solid_second(c)) {
                const bool flat = scenetwin::flat_begin(c); // a step that works on the screen: no eye's shift
                if (noting) {
                    scenetwin::note_step(c, second, 0);
                }
                again(second); // the solid world, for the other eye, on the second context
                if (scenetwin::finding()) {
                    scenetwin::find_our_step(c, second);
                }
                if (flat) {
                    scenetwin::flat_end(c);
                }
            } else if (scenetwin::solid_begin(c)) {
                if (noting) {
                    scenetwin::note_step(c, c, 1);
                }
                again(c);
                scenetwin::solid_end(c);
            } else if (noting) {
                scenetwin::note_step(c, nullptr, 3);
            }
        }
    }

    template <int V> void STDMETHODCALLTYPE h_draw_indexed(ID3D11DeviceContext* c, UINT n, UINT start, INT base) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT)>(V, K_DRAW_INDEXED);
        if (scenetwin::inside()) {
            fn(c, n, start, base);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_INDEXED, n, 1);
        find_note(K_DRAW_INDEXED, n, 1);
        run_draw(c, [&] { fn(c, n, start, base); }, [&](ID3D11DeviceContext* x) { fn(x, n, start, base); });
    }
    template <int V> void STDMETHODCALLTYPE h_draw(ID3D11DeviceContext* c, UINT n, UINT start) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT)>(V, K_DRAW);
        if (scenetwin::inside()) {
            fn(c, n, start);
            return;
        }
        if (n == 6 && scenetwin::scene_bar(c)) {
            // One of the black bars the game paints over its in-engine scenes: not drawn, in either eye.
            if (s_capturing) {
                framelog::mark("one of the game's black bars over a scene: left out");
            }
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW, n, 1);
        find_note(K_DRAW, n, 1);
        run_draw(c, [&] { fn(c, n, start); }, [&](ID3D11DeviceContext* x) { fn(x, n, start); });
    }
    template <int V> void STDMETHODCALLTYPE h_draw_indexed_instanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT start, INT base, UINT start_inst) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT)>(V, K_DRAW_INDEXED_INSTANCED);
        if (scenetwin::inside()) {
            fn(c, n, inst, start, base, start_inst);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_INDEXED_INSTANCED, n, inst);
        find_note(K_DRAW_INDEXED_INSTANCED, n, inst);
        run_draw(c, [&] { fn(c, n, inst, start, base, start_inst); }, [&](ID3D11DeviceContext* x) { fn(x, n, inst, start, base, start_inst); });
    }
    template <int V> void STDMETHODCALLTYPE h_draw_instanced(ID3D11DeviceContext* c, UINT n, UINT inst, UINT start, UINT start_inst) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT)>(V, K_DRAW_INSTANCED);
        if (scenetwin::inside()) {
            fn(c, n, inst, start, start_inst);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_INSTANCED, n, inst);
        find_note(K_DRAW_INSTANCED, n, inst);
        run_draw(c, [&] { fn(c, n, inst, start, start_inst); }, [&](ID3D11DeviceContext* x) { fn(x, n, inst, start, start_inst); });
    }
    template <int V> void STDMETHODCALLTYPE h_draw_auto(ID3D11DeviceContext* c) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*)>(V, K_DRAW_AUTO);
        if (scenetwin::inside()) {
            fn(c);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_AUTO, 0, 1);
        find_note(K_DRAW_AUTO, 0, 1);
        run_draw(c, [&] { fn(c); }, [&](ID3D11DeviceContext* x) { fn(x); });
    }
    template <int V> void STDMETHODCALLTYPE h_draw_indexed_indirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT)>(V, K_DRAW_INDEXED_INDIRECT);
        if (scenetwin::inside()) {
            fn(c, args, offset);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_INDEXED_INDIRECT, 0, 0);
        find_note(K_DRAW_INDEXED_INDIRECT, offset, 0);
        run_draw(c, [&] { find_counts(c, c, args, args, offset, 5, offset); fn(c, args, offset); }, [&](ID3D11DeviceContext* x) {
            UINT at = offset;
            auto* used = scenetwin::repeat_args(c, x, args, at, 5);
            find_counts(c, x, args, used, at, 5, offset);
            fn(x, used, at);
        });
    }
    template <int V> void STDMETHODCALLTYPE h_draw_indirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT)>(V, K_DRAW_INDIRECT);
        if (scenetwin::inside()) {
            fn(c, args, offset);
            return;
        }
        if (s_capturing) note_draw(c, K_DRAW_INDIRECT, 0, 0);
        find_note(K_DRAW_INDIRECT, offset, 0);
        run_draw(c, [&] { find_counts(c, c, args, args, offset, 4, offset); fn(c, args, offset); }, [&](ID3D11DeviceContext* x) {
            UINT at = offset;
            auto* used = scenetwin::repeat_args(c, x, args, at, 4);
            find_counts(c, x, args, used, at, 4, offset);
            fn(x, used, at);
        });
    }
    template <int V> void STDMETHODCALLTYPE h_dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT)>(V, K_DISPATCH);
        if (scenetwin::inside()) {
            fn(c, x, y, z);
            return;
        }
        if (s_capturing) note_dispatch(c, K_DISPATCH, x, y);
        find_note(K_DISPATCH, x, y);
        auto* step = scenetwin::before_dispatch(c);
        const bool clouds = cloudrecord::active();
        if (clouds) cloudrecord::before(c, x, y, z, nullptr, 0);
        fn(c, x, y, z);
        if (clouds) cloudrecord::after(c);
        scenetwin::after_dispatch(c);
        if (scenetwin::finding()) {
            scenetwin::find_game_step(c, true);
        }
        if (step != nullptr) {
            auto* r = scenetwin::repeat_context(c);
            scenetwin::begin_repeat(r, step);
            fn(r, x, y, z);
            scenetwin::end_repeat(r, step);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_dispatch_indirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT)>(V, K_DISPATCH_INDIRECT);
        if (scenetwin::inside()) {
            fn(c, args, offset);
            return;
        }
        if (s_capturing) note_dispatch(c, K_DISPATCH_INDIRECT, 0, 0);
        find_note(K_DISPATCH_INDIRECT, offset, 0);
        auto* step = scenetwin::before_dispatch(c);
        find_counts(c, c, args, args, offset, 3, offset);
        const bool clouds = cloudrecord::active();
        if (clouds) cloudrecord::before(c, 0, 0, 0, args, offset);
        fn(c, args, offset);
        if (clouds) cloudrecord::after(c);
        scenetwin::after_dispatch(c);
        if (scenetwin::finding()) {
            scenetwin::find_game_step(c, true);
        }
        if (step != nullptr) {
            auto* r = scenetwin::repeat_context(c);
            scenetwin::begin_repeat(r, step);
            UINT at = offset;
            auto* used = scenetwin::repeat_args(c, r, args, at, 3);
            find_counts(c, r, args, used, at, 3, offset);
            fn(r, used, at);
            scenetwin::end_repeat(r, step);
        }
    }
    template <int V>
    void STDMETHODCALLTYPE h_copy_region(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dst_sub, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT src_sub,
                                         const D3D11_BOX* box) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*)>(
            V, K_COPY_REGION);
        if (scenetwin::inside()) {
            fn(c, dst, dst_sub, x, y, z, src, src_sub, box);
            return;
        }
        if (s_capturing) note_pair(c, K_COPY_REGION, dst, src, dst_sub, src_sub);
        ID3D11Resource *twin_dst{}, *twin_src{};
        const bool twice = scenetwin::before_copy(c, dst, src, &twin_dst, &twin_src);
        fn(c, dst, dst_sub, x, y, z, src, src_sub, box);
        if (twice) {
            fn(scenetwin::repeat_context(c), twin_dst, dst_sub, x, y, z, twin_src, src_sub, box);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_copy(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*)>(V, K_COPY);
        if (scenetwin::inside()) {
            fn(c, dst, src);
            return;
        }
        if (s_capturing) note_pair(c, K_COPY, dst, src);
        ID3D11Resource *twin_dst{}, *twin_src{};
        const bool twice = scenetwin::before_copy(c, dst, src, &twin_dst, &twin_src);
        fn(c, dst, src);
        if (twice) {
            fn(scenetwin::repeat_context(c), twin_dst, twin_src);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_clear_rt(ID3D11DeviceContext* c, ID3D11RenderTargetView* view, const FLOAT* colour) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT*)>(V, K_CLEAR_RT);
        if (scenetwin::inside()) {
            fn(c, view, colour);
            return;
        }
        if (s_capturing) {
            Event e{};
            e.kind = K_CLEAR_RT;
            e.p0 = resource_of(view);
            push(e, c);
        }
        auto* twin = scenetwin::twin_view(c, view);
        fn(c, view, colour);
        if (twin != nullptr) {
            fn(scenetwin::repeat_context(c), twin, colour);
            twin->Release();
        }
    }
    template <int V> void STDMETHODCALLTYPE h_clear_ds(ID3D11DeviceContext* c, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8)>(V, K_CLEAR_DS);
        if (scenetwin::inside()) {
            fn(c, view, flags, depth, stencil);
            return;
        }
        if (s_capturing) {
            Event e{};
            e.kind = K_CLEAR_DS;
            e.p0 = resource_of(view);
            e.a = flags;
            e.f0 = depth;
            push(e, c);
        }
        auto* twin = scenetwin::twin_view(c, view);
        fn(c, view, flags, depth, stencil);
        scenetwin::block_corners(c, view, flags, 0);
        if (twin != nullptr) {
            auto* r = scenetwin::repeat_context(c);
            fn(r, twin, flags, depth, stencil);
            scenetwin::block_corners(r, static_cast<ID3D11DepthStencilView*>(twin), flags, 1);
            twin->Release();
        }
    }
    template <int V> void STDMETHODCALLTYPE h_clear_uav_uint(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* view, const UINT* values) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const UINT*)>(V, K_CLEAR_UAV_UINT);
        if (scenetwin::inside()) {
            fn(c, view, values);
            return;
        }
        auto* twin = scenetwin::twin_view(c, view);
        fn(c, view, values);
        if (twin != nullptr) {
            fn(scenetwin::repeat_context(c), twin, values);
            twin->Release();
        }
    }
    template <int V> void STDMETHODCALLTYPE h_clear_uav_float(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* view, const FLOAT* values) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const FLOAT*)>(V, K_CLEAR_UAV_FLOAT);
        if (scenetwin::inside()) {
            fn(c, view, values);
            return;
        }
        auto* twin = scenetwin::twin_view(c, view);
        fn(c, view, values);
        if (twin != nullptr) {
            fn(scenetwin::repeat_context(c), twin, values);
            twin->Release();
        }
    }
    template <int V> void STDMETHODCALLTYPE h_copy_count(ID3D11DeviceContext* c, ID3D11Buffer* dst, UINT offset, ID3D11UnorderedAccessView* src) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT, ID3D11UnorderedAccessView*)>(V, K_COPY_COUNT);
        if (scenetwin::inside()) {
            fn(c, dst, offset, src);
            return;
        }
        ID3D11Buffer* twin_dst{};
        ID3D11UnorderedAccessView* twin_src{};
        const bool twice = scenetwin::before_copy_count(c, dst, src, &twin_dst, &twin_src);
        fn(c, dst, offset, src);
        if (twice) {
            fn(scenetwin::repeat_context(c), twin_dst, offset, twin_src);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_gen_mips(ID3D11DeviceContext* c, ID3D11ShaderResourceView* view) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ShaderResourceView*)>(V, K_GEN_MIPS);
        if (scenetwin::inside()) {
            fn(c, view);
            return;
        }
        auto* twin = scenetwin::twin_view(c, view);
        fn(c, view);
        if (twin != nullptr) {
            fn(scenetwin::repeat_context(c), twin);
            twin->Release();
        }
    }
    template <int V>
    void STDMETHODCALLTYPE h_cs_set_uav(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*)>(V, K_CS_SET_UAV);
        fn(c, start, n, uavs, counts);
        if (!scenetwin::inside()) {
            if (auto* second = scenetwin::second_of(c)) {
                // The same outputs, but their hidden counters are left alone: the second list never
                // writes the game's own outputs (its compute steps select twins), and setting a
                // counter a second time, after the game's list has run, would undo the game's work.
                UINT keep[D3D11_1_UAV_SLOT_COUNT];
                for (auto& k : keep) {
                    k = 0xFFFFFFFF;
                }
                if (n <= D3D11_1_UAV_SLOT_COUNT) {
                    fn(second, start, n, uavs, keep);
                }
            }
            scenetwin::on_compute_uavs(c, start, n, uavs, counts);
        }
    }
    template <int V>
    void STDMETHODCALLTYPE h_update(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data, UINT row_pitch,
                                    UINT depth_pitch) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT)>(V, K_UPDATE);
        fn(c, dst, sub, box, data, row_pitch, depth_pitch);
        if (auto* second = scenetwin::second_of(c)) {
            // A small buffer written inside a list (constants for the steps that follow): the second
            // list needs the same values at the same point. (Pictures and large buffers are left to
            // be read as the game's list leaves them.)
            if (small_buffer(dst) != 0) {
                fn(second, dst, sub, box, data, row_pitch, depth_pitch);
            }
        }
        scenetwin::on_cpu_write(c, dst);
        scenetwin::on_update(c, dst, data);
    }
    template <int V>
    HRESULT STDMETHODCALLTYPE h_map(ID3D11DeviceContext* c, ID3D11Resource* resource, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped) {
        const HRESULT hr = orig<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*)>(
            V, K_MAP)(c, resource, sub, type, flags, mapped);
        if (type != D3D11_MAP_READ && SUCCEEDED(hr)) {
            scenetwin::table_map(c, resource, (unsigned)type, mapped != nullptr ? mapped->pData : nullptr);
            if (mapped != nullptr && scenetwin::second_of(c) != nullptr) {
                note_open_map(c, resource, sub, type, mapped->pData);
            }
            scenetwin::on_cpu_write(c, resource);
            scenetwin::on_map(c, resource, mapped != nullptr ? mapped->pData : nullptr);
        }
        return hr;
    }
    template <int V> void STDMETHODCALLTYPE h_unmap(ID3D11DeviceContext* c, ID3D11Resource* resource, UINT sub) {
        scenetwin::on_unmap(c, resource); // while the game's data is still there to be read
        scenetwin::table_unmap(c, resource, false);
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT)>(V, K_UNMAP);
        if (t_open_count != 0) {
            // What the game wrote into this buffer goes into the second list too, at the same point.
            for (int i = t_open_count; i-- > 0;) {
                auto& o = t_open[i];
                if (o.context != c || o.resource != resource || o.sub != sub) {
                    continue;
                }
                if (auto* second = scenetwin::second_of(c)) {
                    D3D11_MAPPED_SUBRESOURCE m{};
                    // (The second context is a recording one: its own function for mapping, which is
                    // the immediate context's where the two share one.)
                    const auto map = (HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*))(
                        s_orig[1][K_MAP] != nullptr ? s_orig[1][K_MAP] : s_orig[0][K_MAP]);
                    if (SUCCEEDED(map(second, resource, sub, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData != nullptr) {
                        memcpy(m.pData, o.data, o.size);
                        fn(second, resource, sub);
                        ++s_maps_copied;
                        s_map_bytes += o.size;
                    }
                }
                t_open[i] = t_open[--t_open_count];
                break;
            }
        }
        fn(c, resource, sub);
        scenetwin::table_unmap(c, resource, true);
    }
    template <int V> void STDMETHODCALLTYPE h_clear_state(ID3D11DeviceContext* c) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*)>(V, K_CLEAR_STATE);
        fn(c);
        if (!scenetwin::inside()) {
            if (auto* second = scenetwin::second_of(c)) {
                fn(second);
            }
            scenetwin::on_clear_state(c);
        }
    }
    template <int V>
    void STDMETHODCALLTYPE h_resolve(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dst_sub, ID3D11Resource* src, UINT src_sub, DXGI_FORMAT format) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT)>(V, K_RESOLVE);
        if (scenetwin::inside()) {
            fn(c, dst, dst_sub, src, src_sub, format);
            return;
        }
        if (s_capturing) note_pair(c, K_RESOLVE, dst, src, dst_sub, src_sub);
        ID3D11Resource *twin_dst{}, *twin_src{};
        const bool twice = scenetwin::before_copy(c, dst, src, &twin_dst, &twin_src);
        fn(c, dst, dst_sub, src, src_sub, format);
        if (twice) {
            fn(scenetwin::repeat_context(c), twin_dst, dst_sub, twin_src, src_sub, format);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_execute(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL)>(V, K_EXECUTE);
        if (scenetwin::inside()) {
            fn(c, list, restore);
            return;
        }
        if (s_capturing) {
            Event e{};
            e.kind = K_EXECUTE;
            e.p0 = (uintptr_t)list;
            push(e, c);
        }
        scenegrab::before_execute(c);
        scenetwin::before_execute(c, list);
        fn(c, list, restore);
        if (!restore) {
            if (auto* second = scenetwin::second_of(c)) {
                // A list played into a list being recorded leaves that context with nothing
                // selected: the second context has to be left the same way.
                if (void* clear = s_orig[1][K_CLEAR_STATE] != nullptr ? s_orig[1][K_CLEAR_STATE] : s_orig[0][K_CLEAR_STATE]) {
                    ((void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*))clear)(second);
                }
            }
        }
        scenetwin::after_execute(c, list, restore != FALSE);
    }
    template <int V> HRESULT STDMETHODCALLTYPE h_finish(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** list) {
        if (scenetwin::inside()) {
            // The mod finishing a list of its own (the second list that goes with one of the game's).
            return orig<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**)>(V, K_FINISH)(c, restore, list);
        }
        scenegrab::before_finish(c);
        const HRESULT hr = orig<HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**)>(V, K_FINISH)(c, restore, list);
        scenetwin::on_finish(c, (list != nullptr && SUCCEEDED(hr)) ? *list : nullptr, restore != FALSE);
        if (s_capturing) {
            Event e{};
            e.kind = K_FINISH;
            e.a = restore ? 1 : 0;
            e.p0 = (list != nullptr && SUCCEEDED(hr)) ? (uintptr_t)*list : 0;
            push(e, c);
        }
        return hr;
    }

    template <int V> void STDMETHODCALLTYPE h_om_set(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth) {
        orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*)>(V, K_OM_SET)(c, n, targets, depth);
        if (scenetwin::inside()) {
            return;
        }
        if (s_capturing) note_targets(c, K_OM_SET, n, targets, depth);
        scenegrab::on_targets(c, n, targets, depth);
        scenetwin::on_targets(c, n, targets, depth);
        scenetwin::second_targets(c, n, targets, depth, false, 0, 0, nullptr);
        scenetwin::crop_targets(c, n, targets, depth);
    }
    template <int V>
    void STDMETHODCALLTYPE h_om_set_uav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* depth, UINT uav_start,
                                        UINT uav_count, ID3D11UnorderedAccessView* const* uavs, const UINT* initial_counts) {
        orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
                                      ID3D11UnorderedAccessView* const*, const UINT*)>(V, K_OM_SET_UAV)(c, n, targets, depth, uav_start, uav_count, uavs,
                                                                                                    initial_counts);
        if (scenetwin::inside()) {
            return;
        }
        if (s_capturing) note_targets(c, K_OM_SET_UAV, n, targets, depth);
        if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
            scenegrab::on_targets(c, n, targets, depth);
            scenetwin::on_targets(c, n, targets, depth);
        }
        scenetwin::on_output_uavs(c, uav_start, uav_count, uavs, initial_counts);
        scenetwin::second_targets(c, n, targets, depth, true, uav_start, uav_count, uavs);
        scenetwin::crop_targets(c, n, targets, depth);
    }

    // ---- state the game sets, made again on the second context ------------------------------------
    // (These hooks exist only when second lists are wanted. With no second context recording they
    // cost one test each.)
    template <int V, int K, int STAGE> void STDMETHODCALLTYPE h_set_cb(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* buffers) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*)>(V, K);
        fn(c, start, n, buffers);
        if (auto* second = scenetwin::second_of(c)) {
            ID3D11Buffer* room[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
            fn(second, start, n, scenetwin::second_constants(c, STAGE, start, n, buffers, room));
            scenetwin::second_set(c, 1, STAGE, start, n);
        }
    }
    template <int V, int K>
    void STDMETHODCALLTYPE h_set_cb1(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* buffers, const UINT* first, const UINT* counts) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*)>(V, K);
        fn(c, start, n, buffers, first, counts);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, start, n, buffers, first, counts);
            scenetwin::second_keep_eye(c, K - K_VS_CB1, start, n); // (the stages come in SceneTwin's order)
            scenetwin::second_set(c, 1, K - K_VS_CB1, start, n);
        }
    }
    template <int V, int K, int STAGE> void STDMETHODCALLTYPE h_set_srv(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* views) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*)>(V, K);
        fn(c, start, n, views);
        if (start <= 67 && start + n > 68 && views != nullptr) {
            scenetwin::light_inputs(views[67 - start], views[68 - start]);
        }
        if (auto* second = scenetwin::second_of(c)) {
            ID3D11ShaderResourceView* room[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
            fn(second, start, n, scenetwin::second_inputs(c, STAGE, n, views, room));
            scenetwin::second_set(c, 0, STAGE, start, n);
        }
    }
    template <int V, int K> void STDMETHODCALLTYPE h_set_samplers(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11SamplerState* const* samplers) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11SamplerState* const*)>(V, K);
        fn(c, start, n, samplers);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, start, n, samplers);
        }
    }
    template <int V, int K, int STAGE> void STDMETHODCALLTYPE h_set_shader(ID3D11DeviceContext* c, void* shader, ID3D11ClassInstance* const* instances, UINT n) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, void*, ID3D11ClassInstance* const*, UINT)>(V, K);
        fn(c, shader, instances, n);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, shader, instances, n);
            if (STAGE == 3) {
                scenetwin::on_hull_shader(c, shader != nullptr);
            }
        }
    }
    template <int V> void STDMETHODCALLTYPE h_ia_layout(ID3D11DeviceContext* c, ID3D11InputLayout* layout) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11InputLayout*)>(V, K_IA_LAYOUT);
        fn(c, layout);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, layout);
        }
    }
    template <int V>
    void STDMETHODCALLTYPE h_ia_vb(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*, const UINT*, const UINT*)>(V, K_IA_VB);
        fn(c, start, n, buffers, strides, offsets);
        if (auto* second = scenetwin::second_of(c)) {
            ID3D11Buffer* room[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
            fn(second, start, n, scenetwin::second_vertex_buffers(c, n, buffers, room), strides, offsets);
            scenetwin::second_set(c, 2, 0, start, n);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_ia_ib(ID3D11DeviceContext* c, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, DXGI_FORMAT, UINT)>(V, K_IA_IB);
        fn(c, buffer, format, offset);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, scenetwin::second_index_buffer(c, buffer), format, offset);
            scenetwin::second_set(c, 3, 0, 0, 1);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_ia_topology(ID3D11DeviceContext* c, D3D11_PRIMITIVE_TOPOLOGY topology) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, D3D11_PRIMITIVE_TOPOLOGY)>(V, K_IA_TOPOLOGY);
        fn(c, topology);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, topology);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_om_blend(ID3D11DeviceContext* c, ID3D11BlendState* state, const FLOAT* factor, UINT mask) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT*, UINT)>(V, K_OM_BLEND);
        fn(c, state, factor, mask);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, state, factor, mask);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_om_depth(ID3D11DeviceContext* c, ID3D11DepthStencilState* state, UINT ref) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilState*, UINT)>(V, K_OM_DEPTH);
        fn(c, state, ref);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, state, ref);
        }
        scenetwin::on_depth_state(c, state);
    }
    template <int V> void STDMETHODCALLTYPE h_rs_state(ID3D11DeviceContext* c, ID3D11RasterizerState* state) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RasterizerState*)>(V, K_RS_STATE);
        if (scenetwin::crop_state(c, state)) {
            return; // (speed-ups: the same state with the scissor on has been selected, on the second context too)
        }
        fn(c, state);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, state);
        }
    }
    template <int V> void STDMETHODCALLTYPE h_rs_viewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* viewports) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*)>(V, K_RS_VIEWPORTS);
        fn(c, n, viewports);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, n, viewports);
        }
        scenetwin::crop_viewport(c, n, viewports);
    }
    template <int V> void STDMETHODCALLTYPE h_rs_scissors(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* rects) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*)>(V, K_RS_SCISSORS);
        fn(c, n, rects);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, n, rects);
        }
        scenetwin::crop_scissors(c, n, rects);
    }
    template <int V> void STDMETHODCALLTYPE h_predication(ID3D11DeviceContext* c, ID3D11Predicate* predicate, BOOL value) {
        const auto fn = orig<void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Predicate*, BOOL)>(V, K_PREDICATION);
        fn(c, predicate, value);
        if (auto* second = scenetwin::second_of(c)) {
            fn(second, predicate, value);
        }
    }

    template <int V> void* handler(int kind) {
        switch (kind) {
        case K_DRAW_INDEXED: return (void*)&h_draw_indexed<V>;
        case K_DRAW: return (void*)&h_draw<V>;
        case K_DRAW_INDEXED_INSTANCED: return (void*)&h_draw_indexed_instanced<V>;
        case K_DRAW_INSTANCED: return (void*)&h_draw_instanced<V>;
        case K_DRAW_AUTO: return (void*)&h_draw_auto<V>;
        case K_DRAW_INDEXED_INDIRECT: return (void*)&h_draw_indexed_indirect<V>;
        case K_DRAW_INDIRECT: return (void*)&h_draw_indirect<V>;
        case K_DISPATCH: return (void*)&h_dispatch<V>;
        case K_DISPATCH_INDIRECT: return (void*)&h_dispatch_indirect<V>;
        case K_COPY_REGION: return (void*)&h_copy_region<V>;
        case K_COPY: return (void*)&h_copy<V>;
        case K_CLEAR_RT: return (void*)&h_clear_rt<V>;
        case K_CLEAR_DS: return (void*)&h_clear_ds<V>;
        case K_RESOLVE: return (void*)&h_resolve<V>;
        case K_EXECUTE: return (void*)&h_execute<V>;
        case K_FINISH: return (void*)&h_finish<V>;
        case K_OM_SET: return (void*)&h_om_set<V>;
        case K_OM_SET_UAV: return (void*)&h_om_set_uav<V>;
        case K_CLEAR_UAV_UINT: return (void*)&h_clear_uav_uint<V>;
        case K_CLEAR_UAV_FLOAT: return (void*)&h_clear_uav_float<V>;
        case K_COPY_COUNT: return (void*)&h_copy_count<V>;
        case K_GEN_MIPS: return (void*)&h_gen_mips<V>;
        case K_CS_SET_UAV: return (void*)&h_cs_set_uav<V>;
        case K_CLEAR_STATE: return (void*)&h_clear_state<V>;
        case K_UPDATE: return (void*)&h_update<V>;
        case K_MAP: return (void*)&h_map<V>;
        case K_UNMAP: return (void*)&h_unmap<V>;
#define FRAMELOG_STAGES(NAME, FN) \
        case K_VS_##NAME: return (void*)&FN<V, K_VS_##NAME, 0>; \
        case K_PS_##NAME: return (void*)&FN<V, K_PS_##NAME, 1>; \
        case K_GS_##NAME: return (void*)&FN<V, K_GS_##NAME, 2>; \
        case K_HS_##NAME: return (void*)&FN<V, K_HS_##NAME, 3>; \
        case K_DS_##NAME: return (void*)&FN<V, K_DS_##NAME, 4>; \
        case K_CS_##NAME: return (void*)&FN<V, K_CS_##NAME, 5>;
#define FRAMELOG_STAGES_PLAIN(NAME, FN) \
        case K_VS_##NAME: return (void*)&FN<V, K_VS_##NAME>; \
        case K_PS_##NAME: return (void*)&FN<V, K_PS_##NAME>; \
        case K_GS_##NAME: return (void*)&FN<V, K_GS_##NAME>; \
        case K_HS_##NAME: return (void*)&FN<V, K_HS_##NAME>; \
        case K_DS_##NAME: return (void*)&FN<V, K_DS_##NAME>; \
        case K_CS_##NAME: return (void*)&FN<V, K_CS_##NAME>;
        FRAMELOG_STAGES(CB, h_set_cb)
        FRAMELOG_STAGES(SRV, h_set_srv)
        FRAMELOG_STAGES_PLAIN(SAMPLERS, h_set_samplers)
        FRAMELOG_STAGES(SHADER, h_set_shader)
        FRAMELOG_STAGES_PLAIN(CB1, h_set_cb1)
#undef FRAMELOG_STAGES
#undef FRAMELOG_STAGES_PLAIN
        case K_IA_LAYOUT: return (void*)&h_ia_layout<V>;
        case K_IA_VB: return (void*)&h_ia_vb<V>;
        case K_IA_IB: return (void*)&h_ia_ib<V>;
        case K_IA_TOPOLOGY: return (void*)&h_ia_topology<V>;
        case K_OM_BLEND: return (void*)&h_om_blend<V>;
        case K_OM_DEPTH: return (void*)&h_om_depth<V>;
        case K_RS_STATE: return (void*)&h_rs_state<V>;
        case K_RS_VIEWPORTS: return (void*)&h_rs_viewports<V>;
        case K_RS_SCISSORS: return (void*)&h_rs_scissors<V>;
        case K_PREDICATION: return (void*)&h_predication<V>;
        default: return nullptr;
        }
    }

    std::wstring game_dir() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring dir{ path };
        const auto slash = dir.find_last_of(L"\\/");
        return slash == std::wstring::npos ? L"." : dir.substr(0, slash);
    }

    bool switched_on(const std::wstring& dir) {
        FILE* f = _wfopen((dir + L"\\vr_frame_log.txt").c_str(), L"rb");
        if (f == nullptr) {
            return false;
        }
        char buf[8]{};
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        return n >= 2 && (buf[0] == 'o' || buf[0] == 'O') && (buf[1] == 'n' || buf[1] == 'N');
    }

    void set_status(std::string text) {
        std::scoped_lock _{ s_status_mtx };
        s_status = std::move(text);
    }

    void write_file() {
        std::vector<Event> events{};
        std::vector<std::string> marks{};
        std::unordered_map<uintptr_t, Tex> textures{};
        {
            std::scoped_lock _{ s_mtx };
            events.swap(s_events);
            marks.swap(s_marks);
            textures.swap(s_textures);
        }

        const auto dir = game_dir() + L"\\vr_capture";
        CreateDirectoryW(dir.c_str(), nullptr);
        wchar_t name[64]{};
        swprintf(name, 64, L"\\frame_steps_%d.txt", ++s_file_index);
        FILE* f = _wfopen((dir + name).c_str(), L"wb");
        if (f == nullptr) {
            set_status("could not write the record");
            return;
        }
        for (const auto& [ptr, t] : textures) {
            fprintf(f, "TEX %llx dim %d %ux%u fmt %d mips %u array %u samples %u bind %x\n", (unsigned long long)ptr, t.dimension, t.w, t.h, t.format, t.mips,
                    t.array, t.samples, t.bind);
        }
        for (const auto& e : events) {
            fprintf(f, "E %u t%u c%llx%c %s", e.seq, e.thread, (unsigned long long)e.context, e.deferred ? 'D' : 'I', k_names[e.kind]);
            switch (e.kind) {
            case K_MARK:
                fprintf(f, " %s", (e.mark >= 0 && (size_t)e.mark < marks.size()) ? marks[e.mark].c_str() : "");
                break;
            case K_COPY_REGION:
            case K_COPY:
            case K_RESOLVE:
                fprintf(f, " dst %llx src %llx sub %u %u", (unsigned long long)e.p0, (unsigned long long)e.p1, e.a, e.b);
                break;
            case K_CLEAR_RT:
                fprintf(f, " %llx", (unsigned long long)e.p0);
                break;
            case K_CLEAR_DS:
                fprintf(f, " %llx flags %u depth %g", (unsigned long long)e.p0, e.a, e.f0);
                break;
            case K_EXECUTE:
            case K_FINISH:
                fprintf(f, " list %llx keep %u", (unsigned long long)e.p0, e.a);
                break;
            case K_OM_SET:
            case K_OM_SET_UAV:
                fprintf(f, " n %u rt", e.a);
                for (int i = 0; i < 5; ++i) fprintf(f, " %llx", (unsigned long long)e.rt[i]);
                fprintf(f, " ds %llx", (unsigned long long)e.ds);
                break;
            case K_DISPATCH:
            case K_DISPATCH_INDIRECT:
                fprintf(f, " n %u %u cs %llx uav", e.a, e.b, (unsigned long long)e.ps);
                for (int i = 0; i < 4; ++i) fprintf(f, " %llx", (unsigned long long)e.rt[i]);
                fprintf(f, " srv");
                for (int i = 0; i < e.srv_count; ++i) fprintf(f, " %u:%llx", e.srv_slot[i], (unsigned long long)e.srv[i]);
                break;
            default:
                fprintf(f, " n %u inst %u ps %016llx psptr %llx vs %llx rt", e.a, e.b, (unsigned long long)shaderdump::hash_of((ID3D11PixelShader*)e.ps),
                        (unsigned long long)e.ps, (unsigned long long)e.vs);
                for (int i = 0; i < 5; ++i) fprintf(f, " %llx", (unsigned long long)e.rt[i]);
                fprintf(f, " ds %llx dsflags %u blend %u %u %u mask %x depth %u %u %u stencil %u vp %gx%g srv", (unsigned long long)e.ds, e.ds_flags, e.blend,
                        e.blend_src, e.blend_dst, e.write_mask, e.depth_on, e.depth_write, e.depth_func, e.stencil_on, e.vp_w, e.vp_h);
                for (int i = 0; i < e.srv_count; ++i) fprintf(f, " %u:%llx", e.srv_slot[i], (unsigned long long)e.srv[i]);
                break;
            }
            fputc('\n', f);
        }
        fclose(f);
        char text[160]{};
        snprintf(text, sizeof(text), "saved %zu steps as vr_capture\\frame_steps_%d.txt%s", events.size(), s_file_index,
                 events.size() >= k_max_events ? " (cut short: too many steps)" : "");
        set_status(text);
        spdlog::info("[FrameLog] {}", text);
    }
}

void framelog::install(ID3D11Device* any_device) {
    // The hooks are always put in: drawing the world for the other eye rests on them. The file
    // (vr_frame_log.txt saying "on") only brings the recorder's button into the developer's tools.
    const bool recorder = switched_on(game_dir());
    if (any_device == nullptr || s_hooked) {
        return;
    }
    ComPtr<ID3D11DeviceContext> immediate{};
    any_device->GetImmediateContext(&immediate);
    if (immediate == nullptr) {
        return;
    }
    ComPtr<ID3D11DeviceContext> deferred{};
    any_device->CreateDeferredContext(0, &deferred);

    void** tables[2]{ *(void***)immediate.Get(), deferred != nullptr ? *(void***)deferred.Get() : nullptr };
    int hooked = 0, failed = 0, shared = 0;
    // The state-setting functions are hooked only when second lists are wanted. If any of them
    // cannot be, second lists are not possible (the second context would miss settings).
    const bool want_state = scenetwin::second_wanted_at_startup() && deferred != nullptr;
    int state_hooked = 0, state_failed = 0;
    std::vector<void*> taken{};
    for (int kind = 0; kind < K_COUNT; ++kind) {
        const int slot = k_slots[kind];
        if (slot < 0) {
            continue;
        }
        const bool state = kind >= k_first_state;
        if (state && !want_state) {
            continue;
        }
        for (int v = 0; v < 2; ++v) {
            if (tables[v] == nullptr) {
                continue;
            }
            if (v == 1 && tables[1][slot] == tables[0][slot]) {
                ++shared;
                continue; // same function: the first hook covers it
            }
            // Two different operations must never end up behind one hook: if the library uses one
            // piece of code for both, leave the later one alone.
            if (std::find(taken.begin(), taken.end(), tables[v][slot]) != taken.end()) {
                ++(state ? state_failed : failed);
                spdlog::error("[FrameLog] {} ({}) shares its code with an operation already hooked; left alone", k_names[kind],
                              v == 0 ? "immediate" : "deferred");
                continue;
            }
            taken.push_back(tables[v][slot]);
            void* dest = v == 0 ? handler<0>(kind) : handler<1>(kind);
            auto& hook = s_hooks[v][kind];
            hook = safetyhook::create_inline(tables[v][slot], dest, safetyhook::InlineHook::StartDisabled);
            s_orig[v][kind] = hook ? hook.original<void*>() : nullptr;
            if (!hook || s_orig[v][kind] == nullptr || !hook.enable()) {
                ++(state ? state_failed : failed);
                spdlog::error("[FrameLog] could not hook {} ({})", k_names[kind], v == 0 ? "immediate" : "deferred");
                hook = {};
                continue;
            }
            ++(state ? state_hooked : hooked);
        }
    }
    s_hooked = hooked > 0;
    s_installed = s_hooked && recorder;
    s_hooks_ok = s_hooked && failed == 0;
    if (want_state) {
        scenetwin::set_state_hooks(s_hooked && failed == 0 && state_failed == 0);
        spdlog::info("[FrameLog] for second lists: {} state-setting functions hooked, {} failed", state_hooked, state_failed);
    }
    spdlog::info("[FrameLog] {} functions hooked, {} failed, {} shared between immediate and deferred contexts (deferred context {}); recorder {}",
                 hooked, failed, shared, deferred != nullptr ? "available" : "not available", recorder ? "on" : "off");
}

bool framelog::available() {
    return s_installed;
}

bool framelog::hooks_installed() {
    return s_hooks_ok;
}

std::string framelog::second_status() {
    char text[220]{};
    snprintf(text, sizeof(text), "Buffers the game wrote inside lists since the last time this was written: %u copied into the second lists (%llu KB), %u left "
                                 "to be read as the game's list leaves them",
             s_maps_copied.exchange(0), (unsigned long long)(s_map_bytes.exchange(0) >> 10), s_maps_left.exchange(0));
    return text;
}

void framelog::arm() {
    if (!s_installed || s_capturing) {
        return;
    }
    s_quiet_presents = 0;
    s_armed = true;
    set_status("waiting for the menu to close");
}

bool framelog::capturing() {
    return s_capturing;
}

void framelog::mark(const std::string& text) {
    if (!s_capturing) {
        return;
    }
    Event e{};
    e.kind = K_MARK;
    e.seq = ++s_seq;
    e.thread = GetCurrentThreadId();
    std::scoped_lock _{ s_mtx };
    e.mark = (int)s_marks.size();
    s_marks.push_back(text);
    s_events.push_back(e);
}

void framelog::on_present_end(bool menu_open) {
    if (!s_installed) {
        return;
    }
    if (s_capturing) {
        mark("present end");
        if (++s_frames_done >= 2) {
            s_capturing = false;
            write_file();
        }
        return;
    }
    if (!s_armed) {
        return;
    }
    // Start about a second and a half after the menu has closed.
    s_quiet_presents = menu_open ? 0 : s_quiet_presents + 1;
    if (s_quiet_presents < 120) {
        return;
    }
    s_armed = false;
    s_frames_done = 0;
    {
        std::scoped_lock _{ s_mtx };
        s_events.clear();
        s_events.reserve(120000);
        s_marks.clear();
        s_textures.clear();
    }
    set_status("recording");
    s_capturing = true;
    mark("recording starts (after a present)");
}

std::string framelog::status() {
    std::scoped_lock _{ s_status_mtx };
    return s_status;
}
