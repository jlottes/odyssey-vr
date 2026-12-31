// Crash diagnostics: logs access violations (module + offset + likely return addresses) and
// writes a minidump on unhandled exceptions. Installed first thing in Framework's constructor.

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <filesystem>
#include <string>

#include <spdlog/spdlog.h>

#include "Framework.hpp"

namespace {
std::atomic<int> g_logged{ 0 };
// Memory set aside at the start and given back when the game crashes: writing the dump needs
// some, and a PC that has run out of memory it can promise has none to give (26 Dec: the dump of
// such a crash was an empty file, and the log said "wrote minidump" all the same).
void* g_reserve{ nullptr };
constexpr SIZE_T k_reserve_bytes = 48u << 20;
std::atomic<bool> g_dumping{ false };

std::string describe_address(uintptr_t addr) {
    HMODULE mod{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) && mod != nullptr) {
        char name[MAX_PATH]{};
        GetModuleFileNameA(mod, name, MAX_PATH);
        const char* base = strrchr(name, '\\');
        return std::string{ base ? base + 1 : name } + "+0x" + fmt::format("{:x}", addr - (uintptr_t)mod);
    }
    return fmt::format("0x{:x}", addr);
}

bool is_code_address(uintptr_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

void log_exception(EXCEPTION_POINTERS* ep, const char* kind) {
    const auto rec = ep->ExceptionRecord;
    const auto ctx = ep->ContextRecord;

    spdlog::critical("[crash] {} exception 0x{:08x} at {} (thread {})", kind, rec->ExceptionCode,
                     describe_address((uintptr_t)rec->ExceptionAddress), GetCurrentThreadId());
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
        spdlog::critical("[crash]   {} address 0x{:x}", rec->ExceptionInformation[0] == 0 ? "read" : rec->ExceptionInformation[0] == 1 ? "write" : "execute",
                         rec->ExceptionInformation[1]);
    }
    spdlog::critical("[crash]   rax={:x} rbx={:x} rcx={:x} rdx={:x} rsi={:x} rdi={:x} rsp={:x} rbp={:x}", ctx->Rax, ctx->Rbx, ctx->Rcx,
                     ctx->Rdx, ctx->Rsi, ctx->Rdi, ctx->Rsp, ctx->Rbp);

    // Heuristic stack scan: values on the stack that point into executable image memory.
    int found = 0;
    auto sp = reinterpret_cast<const uintptr_t*>(ctx->Rsp);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(sp, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
        spdlog::default_logger()->flush();
        return;
    }
    const auto stack_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    for (int i = 0; i < 512 && found < 24; ++i) {
        if (reinterpret_cast<uintptr_t>(&sp[i + 1]) > stack_end) {
            break;
        }
        const uintptr_t value = sp[i];
        if (is_code_address(value)) {
            spdlog::critical("[crash]   stack[{:3}] {}", i, describe_address(value));
            ++found;
        }
    }
    spdlog::default_logger()->flush();
}

LONG CALLBACK vectored_handler(EXCEPTION_POINTERS* ep) {
    const auto code = ep->ExceptionRecord->ExceptionCode;
    const bool fatal_kind = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                            code == EXCEPTION_PRIV_INSTRUCTION || code == EXCEPTION_STACK_OVERFLOW ||
                            code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == 0xC0000374 /* heap corruption */;
    if (fatal_kind && g_logged.fetch_add(1) < 8) {
        log_exception(ep, "first-chance");
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
    if (g_dumping.exchange(true)) {
        return EXCEPTION_CONTINUE_SEARCH; // (another thread is at it already)
    }
    if (g_reserve != nullptr) {
        VirtualFree(g_reserve, 0, MEM_RELEASE);
        g_reserve = nullptr;
    }
    log_exception(ep, "UNHANDLED");

    // How much memory the PC could still promise at that moment: a crash of the game's own with
    // next to nothing left is the PC out of memory, not a fault in the game or the mod.
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        const double mb = 1024.0 * 1024.0;
        const double left = (double)ms.ullAvailPageFile / mb - (double)k_reserve_bytes / mb; // (less what was just given back)
        spdlog::critical("[crash] memory at that moment: the PC could promise about {:.0f} MB more (limit {:.1f} GB; {:.1f} GB of RAM free){}", left > 0.0 ? left : 0.0,
                         (double)ms.ullTotalPageFile / (mb * 1024.0), (double)ms.ullAvailPhys / (mb * 1024.0),
                         left < 600.0 ? ": the PC was OUT OF MEMORY it can promise. Close other programs or let Windows manage a page file (docs/DIAGNOSING.md, \"The game crashes\")"
                                      : "");
        spdlog::default_logger()->flush();
    }

    // Written under another name first: a dump that fails must not wipe out an earlier good one.
    const auto path = (Framework::get_persistent_dir() / "vrframework_crash.dmp").wstring();
    const auto fresh = (Framework::get_persistent_dir() / "vrframework_crash_new.dmp").wstring();
    HANDLE file = CreateFileW(fresh.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        spdlog::critical("[crash] no minidump: the file could not be made (Windows' error {})", GetLastError());
        spdlog::default_logger()->flush();
        return EXCEPTION_CONTINUE_SEARCH;
    }
    MINIDUMP_EXCEPTION_INFORMATION info{};
    info.ThreadId = GetCurrentThreadId();
    info.ExceptionPointers = ep;
    info.ClientPointers = FALSE;
    const BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                                      (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &info, nullptr, nullptr);
    const DWORD error = ok ? 0 : GetLastError();
    LARGE_INTEGER size{};
    const bool sized = GetFileSizeEx(file, &size) != FALSE;
    CloseHandle(file);
    if (ok && (!sized || size.QuadPart > 0)) {
        MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        spdlog::critical("[crash] wrote minidump: vrframework_crash.dmp, {} KB", size.QuadPart / 1024);
    } else {
        DeleteFileW(fresh.c_str());
        spdlog::critical("[crash] NO minidump: writing it failed (error 0x{:08x}, {} bytes written); an earlier vrframework_crash.dmp, if there is one, is of an earlier crash",
                         error, size.QuadPart);
    }
    spdlog::default_logger()->flush();
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

void vrf_install_crash_handler() {
    AddVectoredExceptionHandler(1, vectored_handler);
    SetUnhandledExceptionFilter(unhandled_filter);
    g_reserve = VirtualAlloc(nullptr, k_reserve_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); // (promised, never touched: no RAM is used)
    spdlog::info("Crash handler installed");
}
