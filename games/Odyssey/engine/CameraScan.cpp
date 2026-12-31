#include "CameraScan.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include <spdlog/spdlog.h>

namespace {
    std::atomic<bool>     s_running{ false };
    std::atomic<bool>     s_finished{ false };
    std::atomic<uint32_t> s_hits{ 0 };
    std::atomic<uint64_t> s_bytes{ 0 };

    constexpr size_t kChunk    = 4u << 20;
    constexpr size_t kOverlap  = 1024;
    constexpr uint32_t kMaxLog = 1500;

    std::wstring game_dir() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring s{ path };
        const auto slash = s.find_last_of(L"\\/");
        return slash == std::wstring::npos ? L"." : s.substr(0, slash);
    }

    // One offset (three numbers): every number finite and either zero or of a sensible size for
    // an offset in metres.
    bool sensible(const uint32_t* u) {
        for (int i = 0; i < 3; ++i) {
            float f;
            memcpy(&f, &u[i], 4);
            if (!std::isfinite(f)) {
                return false;
            }
            const float a = std::fabs(f);
            if ((u[i] & 0x7fffffffu) != 0 && (a < 0.01f || a > 20.0f)) {
                return false;
            }
        }
        return true;
    }

    bool same3(const uint32_t* a, const uint32_t* b) { return a[0] == b[0] && a[1] == b[1] && a[2] == b[2]; }

    void hex(FILE* out, const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            fprintf(out, "%02x%s", p[i], (i % 4 == 3) ? " " : "");
        }
    }

    // `buf` holds `size` bytes read from `base`; hits may start in the first `limit` bytes.
    void scan_chunk(FILE* out, const uint8_t* buf, size_t size, size_t limit, uintptr_t base) {
        const auto*  u = (const uint32_t*)buf;
        const size_t n = size / 4;
        for (int stride = 3; stride <= 4; ++stride) {
            const size_t block = (size_t)stride * 12;
            for (size_t i = 0; i + block + (size_t)stride <= n && i * 4 < limit; ++i) {
                // The game's camera offset blocks are three rows (Top, Center, Bottom) of four
                // offsets (Back, Right, Front, Left); within a row the four are normally equal.
                // Quick reject: the first two offsets must match.
                if (!same3(&u[i], &u[i + stride])) {
                    continue;
                }
                bool rows_ok = true;
                bool any     = false; // some number is not zero
                bool filled  = true;  // every offset is three equal numbers (just a filled array)
                for (int r = 0; r < 3 && rows_ok; ++r) {
                    const uint32_t* first = &u[i + (size_t)r * 4 * stride];
                    rows_ok               = sensible(first);
                    for (int k = 1; k < 4 && rows_ok; ++k) {
                        rows_ok = same3(first, first + (size_t)k * stride);
                    }
                    any    = any || ((first[0] | first[1] | first[2]) & 0x7fffffffu) != 0;
                    filled = filled && first[0] == first[1] && first[1] == first[2];
                }
                if (!rows_ok || !any || filled) {
                    continue;
                }
                // Exactly twelve: the entry before the first row and the entry after the last row
                // must differ from their neighbours, or this is part of a longer array.
                const size_t after = i + block;
                if (same3(&u[after], &u[after - stride])) {
                    continue;
                }
                if (i >= (size_t)stride && same3(&u[i - stride], &u[i])) {
                    continue;
                }
                const uint32_t hit = ++s_hits;
                if (hit <= kMaxLog) {
                    float top[3], mid[3], low[3];
                    memcpy(top, &u[i], 12);
                    memcpy(mid, &u[i + (size_t)4 * stride], 12);
                    memcpy(low, &u[i + (size_t)8 * stride], 12);
                    const size_t at     = i * 4;
                    const size_t before = at >= 128 ? 128 : at;
                    const size_t tail   = (size - at - block * 4) >= 96 ? 96 : (size - at - block * 4);
                    fprintf(out, "HIT %u  address %016llx  spacing %d  top (%g, %g, %g)  center (%g, %g, %g)  bottom (%g, %g, %g)\n  before: ", hit,
                            (unsigned long long)(base + at), stride * 4, top[0], top[1], top[2], mid[0], mid[1], mid[2], low[0], low[1], low[2]);
                    hex(out, buf + at - before, before);
                    if (stride == 4) {
                        fprintf(out, "\n  fourth numbers: ");
                        for (int k = 0; k < 12; ++k) {
                            fprintf(out, "%08x ", u[i + (size_t)k * 4 + 3]);
                        }
                    }
                    fprintf(out, "\n  after:  ");
                    hex(out, buf + at + block * 4, tail);
                    fprintf(out, "\n");
                }
                i += block - 1;
            }
        }
    }

    void scan() {
        const std::wstring path = game_dir() + L"\\vr_camera_scan.txt";
        FILE*              out  = _wfopen(path.c_str(), L"wb");
        if (out == nullptr) {
            spdlog::error("[CameraScan] cannot write vr_camera_scan.txt");
            s_running = false;
            return;
        }
        fprintf(out, "Camera offset scan. Game module at %016llx\n", (unsigned long long)(uintptr_t)GetModuleHandleW(nullptr));

        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        auto               addr = (uintptr_t)si.lpMinimumApplicationAddress;
        const auto         end  = (uintptr_t)si.lpMaximumApplicationAddress;
        std::vector<uint8_t> buf(kChunk + kOverlap);
        const HANDLE       self = GetCurrentProcess();

        while (addr < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) == 0) {
                break;
            }
            const auto region_base = (uintptr_t)mbi.BaseAddress;
            const auto region_size = (size_t)mbi.RegionSize;
            const bool wanted      = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE;
            if (wanted) {
                for (size_t off = 0; off < region_size; off += kChunk) {
                    const size_t want = (region_size - off) < (kChunk + kOverlap) ? (region_size - off) : (kChunk + kOverlap);
                    SIZE_T       got  = 0;
                    if (!ReadProcessMemory(self, (LPCVOID)(region_base + off), buf.data(), want, &got) || got < 256) {
                        continue; // the game freed or changed this memory meanwhile
                    }
                    scan_chunk(out, buf.data(), (size_t)got & ~(size_t)3, kChunk, region_base + off);
                    s_bytes += (got < kChunk ? got : kChunk);
                }
            }
            addr = region_base + region_size;
        }

        fprintf(out, "\nDONE: %u blocks found (%u listed), %llu MB looked through\n", s_hits.load(), s_hits.load() < kMaxLog ? s_hits.load() : kMaxLog,
                (unsigned long long)(s_bytes.load() >> 20));
        fclose(out);
        spdlog::info("[CameraScan] done: {} blocks, {} MB", s_hits.load(), s_bytes.load() >> 20);
        s_finished = true;
        s_running  = false;
    }
}

void CameraScan::start() {
    bool expected = false;
    if (!s_running.compare_exchange_strong(expected, true)) {
        return;
    }
    s_hits     = 0;
    s_bytes    = 0;
    s_finished = false;
    std::thread(scan).detach();
}

bool     CameraScan::running() { return s_running.load(); }
bool     CameraScan::finished() { return s_finished.load(); }
uint32_t CameraScan::hits() { return s_hits.load(); }
uint32_t CameraScan::megabytes() { return (uint32_t)(s_bytes.load() >> 20); }
