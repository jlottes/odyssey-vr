#include "hooks/ShaderDump.hpp"
#include "hooks/ShaderList.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

#include <safetyhook/easy.hpp>
#include <spdlog/spdlog.h>

namespace {
    using CreatePsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
    // D3DDisassemble from d3dcompiler_47.dll, looked up at run time.
    using DisassembleFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**);

    safetyhook::InlineHook s_hook{};
    CreatePsFn             s_original{ nullptr };
    DisassembleFn          s_disassemble{ nullptr };

    std::mutex                   s_mtx{};
    std::unordered_set<uint64_t> s_seen{};
    std::wstring                 s_dir{};
    FILE*                        s_index{ nullptr };
    FILE*                        s_text{ nullptr };
    FILE*                        s_raw{ nullptr };
    size_t                       s_text_bytes{ 0 };
    int                          s_part{ 0 };
    uint64_t                     s_total{ 0 };
    uint64_t                     s_kept{ 0 };

    constexpr size_t kPartBytes = 40u * 1024u * 1024u;
    constexpr int    kMaxParts  = 12;

    uint64_t fnv1a(const void* data, size_t size) {
        uint64_t h = 1469598103934665603ull;
        const auto* p = (const uint8_t*)data;
        for (size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    std::wstring game_dir() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring s{ path };
        const auto slash = s.find_last_of(L"\\/");
        return slash == std::wstring::npos ? L"." : s.substr(0, slash);
    }

    bool open_part_locked() {
        if (s_text != nullptr) {
            fclose(s_text);
            s_text = nullptr;
        }
        if (s_raw != nullptr) {
            fclose(s_raw);
            s_raw = nullptr;
        }
        if (s_part >= kMaxParts) {
            return false;
        }
        wchar_t name[64]{};
        swprintf(name, 64, L"\\pixel_shaders_%02d.txt", s_part);
        s_text = _wfopen((s_dir + name).c_str(), L"wb");
        swprintf(name, 64, L"\\pixel_shaders_%02d.bin", s_part);
        s_raw = _wfopen((s_dir + name).c_str(), L"wb");
        ++s_part;
        s_text_bytes = 0;
        return s_text != nullptr;
    }

    int count_of(const char* text, const char* needle) {
        int         n   = 0;
        const auto  len = strlen(needle);
        for (const char* p = strstr(text, needle); p != nullptr; p = strstr(p + len, needle)) {
            ++n;
        }
        return n;
    }

    void record(const void* bytecode, SIZE_T size) {
        const uint64_t hash = fnv1a(bytecode, size);

        std::scoped_lock _{ s_mtx };
        if (!s_seen.insert(hash).second) {
            return;
        }
        ++s_total;

        ID3DBlob* blob = nullptr;
        if (s_disassemble == nullptr || FAILED(s_disassemble(bytecode, size, 0, nullptr, &blob)) || blob == nullptr) {
            if (s_index != nullptr) {
                fprintf(s_index, "ps %016llx bytes %llu (no listing)\n", (unsigned long long)hash, (unsigned long long)size);
                fflush(s_index);
            }
            return;
        }

        // The listing is text, but make sure it is terminated before searching it.
        std::string text{ (const char*)blob->GetBufferPointer(), blob->GetBufferSize() };
        blob->Release();
        while (!text.empty() && text.back() == '\0') {
            text.pop_back();
        }

        const int discards = count_of(text.c_str(), "discard");
        const int masks    = count_of(text.c_str(), "oMask");
        const int tables   = count_of(text.c_str(), "dcl_immediateConstantBuffer");
        if (s_index != nullptr) {
            fprintf(s_index, "ps %016llx bytes %llu discard %d coverage %d table %d\n", (unsigned long long)hash, (unsigned long long)size, discards, masks, tables);
            fflush(s_index);
        }

        // Only shaders that can throw pixels away are interesting for the fade.
        if (discards == 0 && masks == 0) {
            return;
        }
        if (s_text == nullptr || s_text_bytes > kPartBytes) {
            if (!open_part_locked()) {
                return;
            }
        }
        ++s_kept;
        const int header = fprintf(s_text, "\n===== ps %016llx bytes %llu =====\n", (unsigned long long)hash, (unsigned long long)size);
        fwrite(text.data(), 1, text.size(), s_text);
        fflush(s_text);
        s_text_bytes += (size_t)(header > 0 ? header : 0) + text.size();

        if (s_raw != nullptr) {
            const uint32_t size32 = (uint32_t)size;
            fwrite(&hash, sizeof(hash), 1, s_raw);
            fwrite(&size32, sizeof(size32), 1, s_raw);
            fwrite(bytecode, 1, size, s_raw);
            fflush(s_raw);
        }

        if (s_total % 500 == 0) {
            spdlog::info("[ShaderDump] {} pixel shaders seen, {} saved", s_total, s_kept);
        }
    }


    // ---------------------------------------------------------------------------------------
    // Taking the fades out of a shader.
    //
    // Assassin's Creed Odyssey's material shaders throw pixels away in two recognisable ways:
    //
    //  * "Camera fade": every other pixel (a checkerboard) of anything nearer to the eye than
    //    PassParams.CameraTAAFadeStartDist:
    //        ftou  t, position.xy
    //        iadd  t, t.x, t.y
    //        and   t, t, 1          <- the 1 is changed to 0, so the test never passes
    //        ine   t, t, 0
    //        and   t, t, <near enough and enabled>
    //        discard_nz t
    //
    //    The distance test itself ("ge t, PassParams.CameraTAAFadeStartDist, distance") is also
    //    changed, to compare against PassParams.alphaDitherEnabled instead: a 0-or-1 switch that
    //    reads as (practically) zero distance, so nothing is ever "near enough". That covers the
    //    shaders where the compiler folded the checkerboard into other code, and the see-through
    //    effects that compensate for the checkerboard.
    //
    //  * "Dissolve": a noise pattern against a per-object amount (objects fading in and out):
    //        mul   n, n, 52.982918
    //        frc   n, n
    //        mad   n, n, scale, bias
    //        lt    n, n, 0.0        <- the 0.0 is changed to -infinity, so the test never passes
    //        discard_nz n
    //
    // Both changes replace one number and leave the shader's size and layout alone.
    bool s_camera_fade_off{ false };
    bool s_dissolve_off{ false };
    std::atomic<uint32_t> s_stat_seen{ 0 };
    std::atomic<uint32_t> s_stat_changed{ 0 };
    std::atomic<uint32_t> s_stat_failures{ 0 };

    constexpr uint32_t kOpAnd = 1, kOpDiscard = 13, kOpFrc = 26, kOpFtou = 28, kOpGe = 29, kOpIadd = 30, kOpIne = 39, kOpLt = 49, kOpMad = 50, kOpCustomData = 53, kOpMul = 56;
    constexpr uint32_t kImmediateScalar = 0x00004001; // operand: one immediate 32-bit value
    constexpr uint32_t kNoiseConstant   = 0x4253ee82; // 52.982918f
    constexpr uint32_t kConstBufferZ    = 0x0020802A; // operand: constantbuffer[i][j].z
    constexpr uint32_t kConstBufferX    = 0x0020800A; // operand: constantbuffer[i][j].x

    uint32_t rd32(const uint8_t* d, size_t pos) {
        uint32_t v;
        memcpy(&v, d + pos, 4);
        return v;
    }

    struct Ins {
        uint32_t op;
        size_t   pos; // byte offset of the instruction
        uint32_t len; // length in 32-bit words
    };

    // Lists the instructions of the shader's code. False if the layout is not what we expect.
    bool list_instructions(const uint8_t* d, size_t size, std::vector<Ins>& out) {
        out.clear();
        if (size < 32 || memcmp(d, "DXBC", 4) != 0) {
            return false;
        }
        const uint32_t chunks = rd32(d, 28);
        if (chunks > 64 || 32 + (size_t)chunks * 4 > size) {
            return false;
        }
        for (uint32_t i = 0; i < chunks; ++i) {
            const size_t off = rd32(d, 32 + (size_t)i * 4);
            if (off + 16 > size) {
                return false;
            }
            if (memcmp(d + off, "SHEX", 4) != 0 && memcmp(d + off, "SHDR", 4) != 0) {
                continue;
            }
            const size_t chunk_size = rd32(d, off + 4);
            const size_t code       = off + 8;
            if (chunk_size < 8 || code + chunk_size > size) {
                return false;
            }
            const size_t words = rd32(d, code + 4);
            if (words < 2 || words * 4 > chunk_size) {
                return false;
            }
            const size_t end = code + words * 4;
            size_t       pos = code + 8;
            while (pos < end) {
                const uint32_t t  = rd32(d, pos);
                const uint32_t op = t & 0x7ff;
                uint32_t       len = (t >> 24) & 0x7f;
                if (op == kOpCustomData) {
                    if (pos + 8 > end) {
                        return false;
                    }
                    len = rd32(d, pos + 4);
                }
                if (len == 0 || pos + (size_t)len * 4 > end) {
                    return false;
                }
                out.push_back({ op, pos, len });
                pos += (size_t)len * 4;
            }
            return pos == end;
        }
        return false;
    }

    // Which constant buffer slot holds the game's "PassParams" (from the shader's own description
    // of its inputs). -1 if it has none.
    int pass_params_slot(const uint8_t* d, size_t size) {
        if (size < 32) {
            return -1;
        }
        const uint32_t chunks = rd32(d, 28);
        if (chunks > 64 || 32 + (size_t)chunks * 4 > size) {
            return -1;
        }
        static const char kName[] = "PassParams_cbuffer";
        for (uint32_t i = 0; i < chunks; ++i) {
            const size_t off = rd32(d, 32 + (size_t)i * 4);
            if (off + 8 > size || memcmp(d + off, "RDEF", 4) != 0) {
                continue;
            }
            const size_t chunk_size = rd32(d, off + 4);
            const size_t base       = off + 8;
            if (chunk_size < 16 || base + chunk_size > size) {
                return -1;
            }
            const size_t bindings = rd32(d, base + 8);
            const size_t first    = rd32(d, base + 12);
            if (bindings > 256 || first + bindings * 32 > chunk_size) {
                return -1;
            }
            for (size_t k = 0; k < bindings; ++k) {
                const size_t e    = base + first + k * 32;
                const size_t name = rd32(d, e);
                const auto   type = rd32(d, e + 4); // 0: constant buffer
                if (type != 0 || name + sizeof(kName) > chunk_size) {
                    continue;
                }
                if (memcmp(d + base + name, kName, sizeof(kName)) == 0) {
                    return (int)rd32(d, e + 20);
                }
            }
            return -1;
        }
        return -1;
    }

    // Byte offsets of the numbers to overwrite.
    void find_fades(const uint8_t* d, const std::vector<Ins>& ins, int pass_slot, std::vector<size_t>& camera, std::vector<size_t>& distance_tests,
                    std::vector<size_t>& dissolve) {
        camera.clear();
        distance_tests.clear();
        dissolve.clear();
        const auto last_is = [&](const Ins& in, uint32_t value) {
            return in.len >= 3 && rd32(d, in.pos + (size_t)(in.len - 2) * 4) == kImmediateScalar && rd32(d, in.pos + (size_t)(in.len - 1) * 4) == value;
        };
        const size_t n = ins.size();
        for (size_t i = 0; i < n; ++i) {
            const auto& in = ins[i];
            if (in.op == kOpAnd && i >= 1 && i + 2 < n && ins[i - 1].op == kOpIadd && ins[i + 1].op == kOpIne && last_is(in, 1) && last_is(ins[i + 1], 0)) {
                bool from_position = false;
                for (size_t j = i >= 4 ? i - 4 : 0; j < i; ++j) {
                    from_position = from_position || ins[j].op == kOpFtou;
                }
                bool discards = false;
                for (size_t j = i + 2; j < n && j < i + 5; ++j) {
                    discards = discards || ins[j].op == kOpDiscard;
                }
                if (from_position && discards) {
                    camera.push_back(in.pos + (size_t)(in.len - 1) * 4);
                }
            }
            if (in.op == kOpGe && pass_slot >= 0) {
                for (uint32_t j = 1; j + 2 < in.len; ++j) {
                    const size_t at = in.pos + (size_t)j * 4;
                    if (rd32(d, at) == kConstBufferZ && rd32(d, at + 4) == (uint32_t)pass_slot && rd32(d, at + 8) == 0) {
                        distance_tests.push_back(at);
                    }
                }
            }
            if (in.op == kOpLt && i >= 3 && i + 1 < n && ins[i + 1].op == kOpDiscard && ins[i - 1].op == kOpMad && ins[i - 2].op == kOpFrc && ins[i - 3].op == kOpMul &&
                last_is(in, 0) && last_is(ins[i - 3], kNoiseConstant)) {
                dissolve.push_back(in.pos + (size_t)(in.len - 1) * 4);
            }
        }
    }

    // The shader container carries a checksum (a variant of MD5 over everything after it); the
    // system refuses a shader whose checksum does not match its contents.
    void md5_block(uint32_t state[4], const uint8_t* block) {
        static const uint32_t shifts[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                             4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
        static uint32_t   table[64]{};
        static std::once_flag once{};
        std::call_once(once, [] {
            for (int i = 0; i < 64; ++i) {
                table[i] = (uint32_t)(uint64_t)(std::fabs(std::sin((double)(i + 1))) * 4294967296.0);
            }
        });
        uint32_t m[16];
        memcpy(m, block, 64);
        uint32_t a = state[0], b = state[1], c = state[2], e = state[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int      g;
            if (i < 16) {
                f = (b & c) | (~b & e);
                g = i;
            } else if (i < 32) {
                f = (e & b) | (~e & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ e;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~e);
                g = (7 * i) % 16;
            }
            f = f + a + table[i] + m[g];
            a = e;
            e = c;
            c = b;
            b = b + ((f << shifts[i]) | (f >> (32 - shifts[i])));
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += e;
    }

    void write_checksum(uint8_t* d, size_t size) {
        const uint8_t* p = d + 20;
        const size_t   n = size - 20;
        uint32_t       state[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };
        const size_t   full = n - (n % 64);
        for (size_t i = 0; i < full; i += 64) {
            md5_block(state, p + i);
        }
        const size_t   rest = n - full;
        const uint32_t bits = (uint32_t)(n * 8);
        const uint32_t tail = (uint32_t)(n * 2) | 1u;
        uint8_t        block[64]{};
        if (rest >= 56) {
            memcpy(block, p + full, rest);
            block[rest] = 0x80;
            md5_block(state, block);
            memset(block, 0, sizeof(block));
            memcpy(block, &bits, 4);
            memcpy(block + 60, &tail, 4);
            md5_block(state, block);
        } else {
            memcpy(block, &bits, 4);
            memcpy(block + 4, p + full, rest);
            block[4 + rest] = 0x80;
            memcpy(block + 60, &tail, 4);
            md5_block(state, block);
        }
        memcpy(d + 4, state, 16);
    }

    // Fills `out` with a changed copy of the shader. Returns the number of changes (0: leave it).
    int remove_fades(const void* bytecode, size_t size, std::vector<uint8_t>& out) {
        static thread_local std::vector<Ins>    ins{};
        static thread_local std::vector<size_t> camera{};
        static thread_local std::vector<size_t> distance_tests{};
        static thread_local std::vector<size_t> dissolve{};
        const auto* d = (const uint8_t*)bytecode;
        if (!list_instructions(d, size, ins)) {
            return 0;
        }
        find_fades(d, ins, pass_params_slot(d, size), camera, distance_tests, dissolve);
        const size_t changes = (s_camera_fade_off ? camera.size() + distance_tests.size() : 0) + (s_dissolve_off ? dissolve.size() : 0);
        if (changes == 0) {
            return 0;
        }
        out.assign(d, d + size);
        if (s_camera_fade_off) {
            for (auto pos : camera) {
                const uint32_t zero = 0;
                memcpy(out.data() + pos, &zero, 4);
            }
            for (auto pos : distance_tests) {
                memcpy(out.data() + pos, &kConstBufferX, 4);
            }
        }
        if (s_dissolve_off) {
            for (auto pos : dissolve) {
                const uint32_t minus_infinity = 0xFF800000u;
                memcpy(out.data() + pos, &minus_infinity, 4);
            }
        }
        write_checksum(out.data(), size);
        return (int)changes;
    }

    // "Name = true" in the saved settings; `fallback` when the line is not there.
    bool saved_setting(const std::string& config, const char* name, bool fallback) {
        const auto at = config.find(name);
        if (at == std::string::npos) {
            return fallback;
        }
        const auto eq  = config.find('=', at);
        const auto eol = config.find('\n', at);
        if (eq == std::string::npos || (eol != std::string::npos && eq > eol)) {
            return fallback;
        }
        const auto value = config.find_first_not_of(" \t", eq + 1);
        return value != std::string::npos && (config[value] == 't' || config[value] == 'T' || config[value] == '1');
    }

    std::string read_text(const std::wstring& path) {
        std::string text{};
        if (FILE* f = _wfopen(path.c_str(), L"rb")) {
            char   buf[4096];
            size_t n = 0;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < (1u << 20)) {
                text.append(buf, n);
            }
            fclose(f);
        }
        return text;
    }

    bool s_dump{ false };

    // Which game shader each live pixel shader object came from (for the frame record).
    std::mutex s_objects_mtx{};
    std::unordered_map<uintptr_t, uint64_t> s_objects{};

    void remember(ID3D11PixelShader** out, const void* bytecode, SIZE_T size) {
        if (out == nullptr || *out == nullptr) {
            return;
        }
        const uint64_t hash = fnv1a(bytecode, size);
        std::scoped_lock _{ s_objects_mtx };
        s_objects[(uintptr_t)*out] = hash;
    }

    HRESULT STDMETHODCALLTYPE hooked_create_ps(ID3D11Device* device, const void* bytecode, SIZE_T size, ID3D11ClassLinkage* linkage, ID3D11PixelShader** out) {
        const bool usable = bytecode != nullptr && size >= 32 && size < (64u << 20);
        if (usable) {
            ++s_stat_seen;
        }
        if (usable && (s_camera_fade_off || s_dissolve_off)) {
            static thread_local std::vector<uint8_t> changed{};
            if (remove_fades(bytecode, size, changed) > 0) {
                const HRESULT hr = s_original(device, changed.data(), size, linkage, out);
                if (SUCCEEDED(hr)) {
                    remember(out, bytecode, size);
                    shaderlist::note('p', bytecode, size, out != nullptr ? *out : nullptr);
                    ++s_stat_changed;
                    if (s_dump) {
                        record(bytecode, size);
                    }
                    return hr;
                }
                // The system did not accept the changed shader: use the game's own.
                if (++s_stat_failures <= 5) {
                    spdlog::error("[ShaderFix] a changed shader was refused ({:x}); using the original", (uint32_t)hr);
                }
            }
        }
        const HRESULT hr = s_original(device, bytecode, size, linkage, out);
        if (SUCCEEDED(hr) && usable) {
            remember(out, bytecode, size);
            shaderlist::note('p', bytecode, size, out != nullptr ? *out : nullptr);
        }
        if (s_dump && SUCCEEDED(hr) && usable) {
            record(bytecode, size);
        }
        return hr;
    }

    bool switched_on(const std::wstring& dir) {
        FILE* f = _wfopen((dir + L"\\vr_shader_dump.txt").c_str(), L"rb");
        if (f == nullptr) {
            return false;
        }
        char   buf[8]{};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        return n >= 2 && (buf[0] == 'o' || buf[0] == 'O') && (buf[1] == 'n' || buf[1] == 'N');
    }
}

void shaderdump::install(ID3D11Device* any_device) {
    if (any_device == nullptr || s_hook) {
        return;
    }
    const auto dir = game_dir();

    // The fade removal is chosen in the mod's menu, but shaders are created before the menu's
    // settings are loaded, so read the saved file directly. Both removals are on unless switched
    // off (3 Dec: the dissolve one too, as in play).
    const auto config = read_text(dir + L"\\vr_config.txt");
    s_camera_fade_off = saved_setting(config, "NoCameraFade", true);
    s_dissolve_off    = saved_setting(config, "NoDissolveFade", true);
    s_dump            = switched_on(dir);
    // (Until 26 Dec nothing was hooked when none of the three was wanted. But this hook is also
    // how the pixel shaders get into the list (shaderlist::note): with both fade boxes unticked no
    // pixel shader was known by its hash, and the HUD's laying-over step and the black bars of
    // the game's scenes were never recognised.)

    if (s_dump) {
        HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
        if (compiler != nullptr) {
            s_disassemble = (DisassembleFn)GetProcAddress(compiler, "D3DDisassemble");
        }
        if (s_disassemble == nullptr) {
            spdlog::error("[ShaderDump] d3dcompiler_47.dll is not available; nothing will be saved");
            s_dump = false;
        } else {
            s_dir = dir + L"\\vr_shader_dump";
            CreateDirectoryW(s_dir.c_str(), nullptr);
            s_index = _wfopen((s_dir + L"\\index.txt").c_str(), L"wb");
        }
    }

    // ID3D11Device::CreatePixelShader is slot 15 of the device's function table; the function is
    // shared by every device, so hooking it here covers the game's device.
    auto vtable = *(void***)any_device;
    s_hook      = safetyhook::create_inline(vtable[15], (void*)&hooked_create_ps, safetyhook::InlineHook::StartDisabled);
    if (!s_hook) {
        spdlog::error("[ShaderFix] could not hook pixel shader creation");
        s_camera_fade_off = s_dissolve_off = false;
        return;
    }
    s_original = s_hook.original<CreatePsFn>();
    if (s_original == nullptr || !s_hook.enable()) {
        spdlog::error("[ShaderFix] could not enable the pixel shader hook");
        s_camera_fade_off = s_dissolve_off = false;
        return;
    }
    spdlog::info("[ShaderFix] watching pixel shaders: remove camera fade {}, remove dissolve {}, save listings {}", s_camera_fade_off, s_dissolve_off, s_dump);
}

shaderdump::Stats shaderdump::stats() {
    Stats st{};
    st.camera_fade_off = s_camera_fade_off;
    st.dissolve_off    = s_dissolve_off;
    st.shaders_seen    = s_stat_seen.load();
    st.shaders_changed = s_stat_changed.load();
    st.failures        = s_stat_failures.load();
    return st;
}

uint64_t shaderdump::hash_of(ID3D11PixelShader* shader) {
    std::scoped_lock _{ s_objects_mtx };
    const auto it = s_objects.find((uintptr_t)shader);
    return it != s_objects.end() ? it->second : 0;
}
