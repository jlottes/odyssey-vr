#include "GameCamera.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <windows.h>

#include <spdlog/spdlog.h>

namespace {
    // In memory an IdealOffsetData block looks like this (found with the CameraScan diagnostic):
    //   8 bytes  pointer to the class's description inside the game module (same for every block)
    //   4 bytes  UsePitchTop, BypassCenterSettings, UsePitchDefault, UsePitchBottom (each 0 or 1)
    //   4 bytes  padding
    // 144 bytes  twelve offsets of three floats
    constexpr uintptr_t kClassPointerRva = 0x415f050; // game version of 2026-11; checked against the anchor below
    constexpr size_t    kHeader          = 16;
    constexpr size_t    kVectors         = 144;
    constexpr float     kMinBack         = 0.6f; // never bring the camera nearer than this (metres)
    // Right after the twelve offsets comes the first of twelve named rig points; its name tag is
    // the same in every block.
    constexpr uint32_t  kFirstRigPointTag = 0x03e247a9;
    constexpr size_t    kBlock            = kHeader + kVectors + 4;
    constexpr size_t    kMaxBlocks        = 20000; // more than this is a mistake, not camera data

    // IMPORTANT: the search below reads ALL of this process's memory, including the mod's own.
    // Anything of ours that looked like a camera block would be "found" on the next search and
    // then written to. So: the search buffer is skipped by address, and what we remember about
    // each block is kept scrambled (kScramble) so it can never match.
    constexpr uint64_t  kScramble = 0xA5C3F00D5A3C0FF0ull;

    // The walking camera's block (ACD_Ground) in the unmodified game: used to find the class
    // pointer if the fixed address above does not fit this copy of the game.
    const float kAnchor[36] = { 0, -4.0f, 0.8f, 0, -4.0f, 0.8f, 0, -4.0f, 0.8f, 0, -4.0f, 0.8f, 0, -3.5f, 0, 0, -3.5f, 0,
                                0, -3.5f, 0,    0, -3.5f, 0,    0, -1.4f, 0.2f, 0, -1.4f, 0.2f, 0, -1.4f, 0.2f, 0, -1.4f, 0.2f };

    struct Entry {
        uintptr_t address{ 0 };      // of the block's header
        uint32_t  original[36]{};    // the game's own values, scrambled (see kScramble)
        uint32_t  written[36]{};     // what the block holds now, scrambled
        bool      changed{ false };
    };

    void scramble(uint32_t* dst, const void* floats) {
        memcpy(dst, floats, kVectors);
        for (int i = 0; i < 36; ++i) {
            dst[i] ^= 0x5A3C0FF0u;
        }
    }

    void unscramble(float* dst, const uint32_t* src) {
        uint32_t tmp[36];
        for (int i = 0; i < 36; ++i) {
            tmp[i] = src[i] ^ 0x5A3C0FF0u;
        }
        memcpy(dst, tmp, kVectors);
    }

    std::atomic<uint64_t> s_class_scrambled{ 0 }; // class pointer ^ kScramble

    std::mutex            s_mtx{};
    std::vector<Entry>    s_entries{};      // present thread, under s_mtx
    std::vector<Entry>    s_scan_result{};  // from the scan thread, under s_mtx
    bool                  s_have_result{ false };
    std::atomic<bool>     s_scanning{ false };
    std::atomic<uint32_t> s_found{ 0 };
    std::atomic<uint32_t> s_changed{ 0 };
    std::atomic<bool>     s_active{ false };
    float                 s_applied_closer{ -1.0f };
    uint64_t              s_last_scan_ms{ 0 };
    uint64_t              s_last_check_ms{ 0 };
    size_t                s_scan_count{ 0 }; // blocks the last scan found
    uint32_t              s_scans_done{ 0 };

    // Reading or writing game memory that may have been freed meanwhile must not crash the game.
    bool read(uintptr_t address, void* dst, size_t n) {
#ifdef _MSC_VER
        __try {
            memcpy(dst, (const void*)address, n);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
#else
        SIZE_T got = 0;
        return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)address, dst, n, &got) && got == n;
#endif
    }

    bool write(uintptr_t address, const void* src, size_t n) {
#ifdef _MSC_VER
        __try {
            memcpy((void*)address, src, n);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
#else
        SIZE_T put = 0;
        return WriteProcessMemory(GetCurrentProcess(), (LPVOID)address, src, n, &put) && put == n;
#endif
    }

    // `p` points at kBlock bytes: header, twelve offsets, and the tag that follows them.
    bool sensible_block(const uint8_t* p) {
        uint32_t tag;
        memcpy(&tag, p + kHeader + kVectors, 4);
        if (tag != kFirstRigPointTag) {
            return false;
        }
        for (int i = 8; i < 12; ++i) {
            if (p[i] > 1) { // the four on/off settings
                return false;
            }
        }
        for (int i = 0; i < 36; ++i) {
            float f;
            memcpy(&f, p + kHeader + (size_t)i * 4, 4);
            if (!std::isfinite(f) || std::fabs(f) > 200.0f) {
                return false;
            }
        }
        return true;
    }

    template <typename Visit> void for_each_chunk(Visit&& visit) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        auto             addr = (uintptr_t)si.lpMinimumApplicationAddress;
        const auto       end  = (uintptr_t)si.lpMaximumApplicationAddress;
        constexpr size_t kChunk = 4u << 20, kOverlap = 256;
        // The buffer holds copies of game memory, camera blocks included. It gets its own
        // allocation so it can be skipped while searching and handed back afterwards (freed heap
        // memory would keep those copies lying around for the next search to find).
        const size_t buf_size = kChunk + kOverlap;
        auto*        buf      = (uint8_t*)VirtualAlloc(nullptr, buf_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (buf == nullptr) {
            return;
        }
        while (addr < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) == 0) {
                break;
            }
            const auto base = (uintptr_t)mbi.BaseAddress;
            const auto size = (size_t)mbi.RegionSize;
            const bool ours = base < (uintptr_t)buf + buf_size && base + size > (uintptr_t)buf;
            if (!ours && mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE) {
                for (size_t off = 0; off < size; off += kChunk) {
                    const size_t want = (size - off) < buf_size ? (size - off) : buf_size;
                    SIZE_T       got  = 0;
                    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(base + off), buf, want, &got) || got < kBlock) {
                        continue;
                    }
                    visit(buf, (size_t)got, kChunk, base + off);
                }
            }
            addr = base + size;
        }
        VirtualFree(buf, 0, MEM_RELEASE);
    }

    std::vector<Entry> collect(uintptr_t class_pointer) {
        std::vector<Entry> out{};
        for_each_chunk([&](const uint8_t* buf, size_t size, size_t limit, uintptr_t base) {
            for (size_t i = 0; i + kBlock <= size && i < limit; i += 8) {
                uintptr_t q;
                memcpy(&q, buf + i, 8);
                if (q != class_pointer || !sensible_block(buf + i) || out.size() > kMaxBlocks) {
                    continue;
                }
                Entry e{};
                e.address = base + i;
                scramble(e.original, buf + i + kHeader);
                memcpy(e.written, e.original, sizeof(e.written));
                out.push_back(e);
            }
        });
        return out;
    }

    uintptr_t class_pointer_from_anchor() {
        uintptr_t found = 0;
        for_each_chunk([&](const uint8_t* buf, size_t size, size_t limit, uintptr_t) {
            for (size_t i = kHeader; found == 0 && i + kVectors + 4 <= size && i < limit + kHeader; i += 4) {
                if (memcmp(buf + i, kAnchor, kVectors) == 0 && sensible_block(buf + i - kHeader)) {
                    memcpy(&found, buf + i - kHeader, 8);
                }
            }
        });
        return found;
    }

    void scan_thread() {
        const auto module  = (uintptr_t)GetModuleHandleW(nullptr);
        uintptr_t  pointer = module + kClassPointerRva;
        auto       result  = collect(pointer);
        if (result.size() < 20) {
            // Not this copy of the game's layout: work the class pointer out from the walking camera.
            pointer = class_pointer_from_anchor();
            if (pointer != 0) {
                spdlog::info("[GameCamera] class pointer from the walking camera: module+{:x}", pointer - module);
                result = collect(pointer);
            }
        }
        if (result.size() > kMaxBlocks) {
            spdlog::error("[GameCamera] found more than {} blocks - that cannot be right, ignoring them", kMaxBlocks);
            result.clear();
        }
        spdlog::info("[GameCamera] found {} camera offset blocks", result.size());
        {
            std::scoped_lock _{ s_mtx };
            s_class_scrambled = (uint64_t)pointer ^ kScramble;
            s_scan_result     = std::move(result);
            s_have_result     = true;
        }
        s_scanning = false;
    }

    void start_scan() {
        bool expected = false;
        if (s_scanning.compare_exchange_strong(expected, true)) {
            s_last_scan_ms = GetTickCount64();
            std::thread(scan_thread).detach();
        }
    }

    // The values a block should hold for a given move.
    void target_for(const float* original, float closer, float* out) {
        memcpy(out, original, kVectors);
        if (closer <= 0.0f) {
            return;
        }
        for (int k = 0; k < 12; ++k) {
            const float back = original[k * 3 + 1];
            if (back < -kMinBack) {
                out[k * 3 + 1] = std::min(back + closer, -kMinBack);
            }
        }
    }

    // Brings every tracked block to `closer`. Blocks that no longer look like ours are dropped.
    void apply_locked(float closer) {
        const uint64_t klass   = s_class_scrambled.load() ^ kScramble;
        uint32_t       changed = 0;
        for (size_t i = 0; i < s_entries.size();) {
            auto&   e = s_entries[i];
            uint8_t now[kBlock];
            float   original[36], written[36];
            unscramble(original, e.original);
            unscramble(written, e.written);
            // Still the same kind of block, and still holding what we last put there (or the
            // game's own values)? Otherwise the game has reused or rewritten this memory.
            bool ok = read(e.address, now, sizeof(now)) && memcmp(now, &klass, 8) == 0;
            // `now` is a copy of a camera block sitting in this thread's memory: wipe its class
            // pointer at once so a search running on the other thread cannot take it for one.
            memset(now, 0, 8);
            ok = ok && sensible_block(now) && (memcmp(now + kHeader, written, kVectors) == 0 || memcmp(now + kHeader, original, kVectors) == 0);
            if (!ok) {
                s_entries[i] = s_entries.back();
                s_entries.pop_back();
                continue;
            }
            float want[36];
            target_for(original, closer, want);
            if (memcmp(now + kHeader, want, kVectors) == 0 || write(e.address + kHeader, want, kVectors)) {
                scramble(e.written, want);
                e.changed = memcmp(want, original, kVectors) != 0;
            }
            changed += e.changed ? 1u : 0u;
            ++i;
        }
        s_found   = (uint32_t)s_entries.size();
        s_changed = changed;
        s_active  = changed > 0;
    }
}

void GameCamera::tick(bool enabled, float closer) {
    const float    want = enabled ? std::clamp(closer, 0.0f, 10.0f) : 0.0f;
    const uint64_t now  = GetTickCount64();

    std::scoped_lock _{ s_mtx };
    if (s_have_result) {
        // A block we already track may hold our changed values right now: keep what we know
        // about it (the game's own values) instead of taking the changed values for original.
        std::unordered_map<uintptr_t, size_t> known{};
        known.reserve(s_entries.size());
        for (size_t i = 0; i < s_entries.size(); ++i) {
            known.emplace(s_entries[i].address, i);
        }
        for (auto& fresh : s_scan_result) {
            const auto it = known.find(fresh.address);
            if (it != known.end()) {
                const auto& old = s_entries[it->second];
                memcpy(fresh.original, old.original, sizeof(fresh.original));
                memcpy(fresh.written, old.written, sizeof(fresh.written));
                fresh.changed = old.changed;
            }
        }
        s_scan_count     = s_scan_result.size();
        ++s_scans_done;
        s_entries        = std::move(s_scan_result);
        s_scan_result    = {};
        s_have_result    = false;
        s_applied_closer = -1.0f;
    }

    if (want != s_applied_closer || now - s_last_check_ms > 2000) {
        s_last_check_ms  = now;
        s_applied_closer = want;
        apply_locked(want);
    }

    // Look (again) when there is nothing to work with yet (the game may not have loaded its
    // cameras), when a good part of what we tracked has gone (the game reloaded them), and
    // otherwise every few minutes.
    if (want > 0.0f && !s_scanning) {
        const uint64_t since = now - s_last_scan_ms;
        const bool     lost  = s_entries.size() * 10 < s_scan_count * 9;
        // The first few looks come close together: an early one (title screen) can find only
        // part of what the game loads once the world is up.
        const uint64_t routine = s_scans_done < 5 ? 45000 : 300000;
        if ((s_entries.empty() && since > 15000) || (lost && since > 15000) || since > routine) {
            start_scan();
        }
    }
}

bool     GameCamera::active() { return s_active.load(); }
void     GameCamera::rescan() { start_scan(); }
bool     GameCamera::scanning() { return s_scanning.load(); }
uint32_t GameCamera::found() { return s_found.load(); }
uint32_t GameCamera::changed() { return s_changed.load(); }
