#include "ReadWatch.h"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <spdlog/spdlog.h>

namespace
{
    constexpr size_t k_places = 2048, k_deep = 7;
    struct Place {
        std::atomic<uint64_t>  key{ 0 };  // that code and how it was reached (four calls up)
        std::atomic<uintptr_t> code{ 0 }; // the instruction after the one that read
        std::atomic<uint32_t>  hits[4]{};
        std::atomic<bool>      told{ false };
        uintptr_t              from[k_deep]{};
    };
    std::array<Place, k_places> s_places{};
    std::atomic<bool>           s_on{ false }, s_busy{ false };
    std::atomic<uintptr_t>      s_camera{ 0 };

    LONG CALLBACK on_exception(EXCEPTION_POINTERS* e)
    {
        auto* c = e->ContextRecord;
        if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || (c->Dr6 & 0xF) == 0) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const auto which = c->Dr6 & 0xF;
        c->Dr6 = 0;
        if (!s_on.load(std::memory_order_acquire)) {
            c->Dr7 = 0; // (a thread that kept its watch points)
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        uintptr_t from[k_deep]{};
        CONTEXT   at  = *c;
        uint64_t  key = c->Rip;
        for (size_t d = 0; d < k_deep; ++d) {
            DWORD64 base = 0;
            auto*   f    = RtlLookupFunctionEntry(at.Rip, &base, nullptr);
            if (f != nullptr) {
                void*   data  = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, at.Rip, f, &at, &data, &frame, nullptr);
            } else {
                MEMORY_BASIC_INFORMATION m{};
                if (VirtualQuery((void*)at.Rsp, &m, sizeof(m)) == 0 || m.State != MEM_COMMIT) {
                    break;
                }
                at.Rip = *(DWORD64*)at.Rsp;
                at.Rsp += 8;
            }
            if (at.Rip == 0) {
                break;
            }
            from[d] = at.Rip;
            if (d < 4) {
                key = (key ^ at.Rip) * 0x9E3779B97F4A7C15ull;
            }
        }
        key |= 1;
        for (size_t i = key >> 53, n = 0; n < 64; ++n, ++i) {
            auto&     p    = s_places[i % k_places];
            uintptr_t none = 0;
            if (p.key.load() != key && !(p.key.compare_exchange_strong(none, key) || none == key)) {
                continue;
            }
            for (int k = 0; k < 4; ++k) {
                if (which & (1ull << k)) {
                    p.hits[k].fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (!p.told.exchange(true)) {
                p.code = c->Rip;
                std::copy(std::begin(from), std::end(from), std::begin(p.from));
            }
            break;
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    // Every thread but this one: the watch points set, or taken away (count 0).
    int set_on_threads(const uintptr_t* at, int count)
    {
        int    done = 0;
        HANDLE all  = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (all == INVALID_HANDLE_VALUE) {
            return 0;
        }
        THREADENTRY32 t{ sizeof(t) };
        for (BOOL more = Thread32First(all, &t); more; more = Thread32Next(all, &t)) {
            if (t.th32OwnerProcessID != GetCurrentProcessId() || t.th32ThreadID == GetCurrentThreadId()) {
                continue;
            }
            HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, t.th32ThreadID);
            if (h == nullptr) {
                continue;
            }
            if (SuspendThread(h) != (DWORD)-1) {
                alignas(16) CONTEXT c{};
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (GetThreadContext(h, &c)) {
                    c.Dr0 = count > 0 ? at[0] : 0;
                    c.Dr1 = count > 1 ? at[1] : 0;
                    c.Dr2 = count > 2 ? at[2] : 0;
                    c.Dr3 = count > 3 ? at[3] : 0;
                    c.Dr6 = 0;
                    c.Dr7 = 0;
                    for (int i = 0; i < count; ++i) {
                        c.Dr7 |= (1ull << (i * 2)) | (0xBull << (16 + i * 4)); // reads and writes, eight bytes
                    }
                    done += SetThreadContext(h, &c) ? 1 : 0;
                }
                ResumeThread(h);
            }
            CloseHandle(h);
        }
        CloseHandle(all);
        return done;
    }

    std::string name_of(uintptr_t a)
    {
        HMODULE m = nullptr;
        char    path[MAX_PATH]{};
        if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || m == nullptr) {
            return fmt::format("{:x}", a);
        }
        if (m == GetModuleHandleA(nullptr)) {
            return fmt::format("+{:x}", a - (uintptr_t)m); // (the game's own program)
        }
        GetModuleFileNameA(m, path, MAX_PATH);
        const std::string whole = path;
        return fmt::format("{}+{:x}", whole.substr(whole.find_last_of('\\') + 1), a - (uintptr_t)m);
    }
}

void ReadWatch::note_camera(uintptr_t camera)
{
    s_camera.store(camera, std::memory_order_relaxed);
}

void ReadWatch::start(float seconds, const uint32_t* offsets, int count)
{
    const auto camera = s_camera.load();
    if (camera == 0 || count < 1 || s_busy.exchange(true)) {
        spdlog::info("[Watch] not started: {}", camera == 0 ? "the main camera is not known" : count < 1 ? "no place given" : "one is running");
        return;
    }
    std::vector<uint32_t> places(offsets, offsets + std::min(count, 4));
    std::thread([camera, places, seconds] {
        static void* s_handler = AddVectoredExceptionHandler(1, on_exception);
        for (auto& p : s_places) {
            p.key  = 0;
            p.code = 0;
            p.told = false;
            for (auto& h : p.hits) h = 0;
            for (auto& f : p.from) f = 0;
        }
        uintptr_t at[4]{};
        for (size_t i = 0; i < places.size(); ++i) {
            at[i] = (camera + places[i]) & ~7ull;
        }
        s_on = s_handler != nullptr;
        const int threads = set_on_threads(at, (int)places.size());
        Sleep((DWORD)(std::clamp(seconds, 0.05f, 30.0f) * 1000.0f));
        s_on = false;
        set_on_threads(at, 0);
        Sleep(50);
        std::vector<const Place*> found{};
        for (const auto& p : s_places) {
            if (p.code.load() != 0) found.push_back(&p);
        }
        std::sort(found.begin(), found.end(), [](const Place* a, const Place* b) { return a->code.load() < b->code.load(); });
        spdlog::info("[Watch] camera {:x}, {} s, {} threads: {} places in the code touched it", camera, seconds, threads, found.size());
        for (const auto* p : found) {
            std::string line = fmt::format("[Watch] {} times", name_of(p->code));
            for (size_t i = 0; i < places.size(); ++i) line += fmt::format(" {:x}:{}", places[i], p->hits[i].load());
            line += " from";
            for (auto f : p->from) {
                if (f != 0) line += " " + name_of(f);
            }
            spdlog::info("{}", line);
        }
        spdlog::info("[Watch] end");
        s_busy = false;
    }).detach();
}
