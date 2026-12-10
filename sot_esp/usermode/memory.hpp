#pragma once

#include <Windows.h>
#include <winternl.h>
#include <TlHelp32.h>
#include <intrin.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <optional>
#include <vector>

#include "config.hpp"

namespace mem {

#pragma pack(push, 1)
struct IpcCookie {
    volatile std::uint64_t magic;
    volatile std::uint32_t version;
    volatile std::uint32_t client_pid;
    volatile std::uint64_t ipc_user_va;
    volatile std::uint64_t ipc_bytes;
    volatile std::uint64_t driver_seq;
    std::uint8_t _pad[0x1000 - 0x28];
};

struct SharedHeader {
    volatile std::uint64_t header_magic;
    volatile std::uint32_t version;
    volatile std::uint32_t _pad0;
    volatile std::uint32_t cmd_flag;
    volatile std::uint32_t resp_flag;
    volatile std::uint32_t cmd_type;
    volatile std::int32_t  status;
    volatile std::uint32_t target_pid;
    volatile std::uint32_t req_size;
    volatile std::uint64_t req_address;
    volatile std::uint64_t resp_module_base;
    volatile std::uint64_t resp_module_size;
    volatile wchar_t       req_module_name[128];
    std::uint8_t           _pad1[cfg::kSharedHeaderBytes - 0x040 - 256];
};

// Debug ring at offset cfg::kDbgRingOffset, size cfg::kDbgRingBytes.
// Driver appends SOTLOG lines; overlay reads + renders.
struct DbgRing {
    volatile std::uint32_t write_pos;
    volatile std::uint32_t wrapped;
    volatile std::uint32_t capacity;
    volatile std::uint32_t _rsvd;
    char                   buffer[cfg::kDbgRingBytes - 16];
};
#pragma pack(pop)

inline DbgRing* debug_ring(void* shared_base) {
    if (!shared_base) return nullptr;
    return reinterpret_cast<DbgRing*>(
        reinterpret_cast<std::uint8_t*>(shared_base) + cfg::kDbgRingOffset);
}

extern "C" volatile IpcCookie g_ipc_cookie;

struct DriverIo {
    SharedHeader* shared       = nullptr;
    DWORD         attached_pid = 0;
    CRITICAL_SECTION lock{};

    DriverIo()  { InitializeCriticalSection(&lock); }
    ~DriverIo() { DeleteCriticalSection(&lock); }

    bool open() {
        if (shared) return true;
        g_ipc_cookie.client_pid = GetCurrentProcessId();

        for (int i = 0; i < 180; ++i) {
            if (g_ipc_cookie.ipc_user_va != 0) break;
            Sleep(1000);
        }
        if (g_ipc_cookie.ipc_user_va == 0) return false;

        auto* cand = reinterpret_cast<SharedHeader*>(g_ipc_cookie.ipc_user_va);
        __try {
            if (cand->header_magic != cfg::kHeaderMagic) return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        shared = cand;
        return true;
    }

    bool attach(DWORD pid) {
        if (!open()) return false;
        attached_pid = pid;
        return true;
    }

    bool wait_response(DWORD timeout_ms) {
        const ULONGLONG start = GetTickCount64();
        int spins = 0;
        while (shared->resp_flag == 0) {
            if (++spins < 2048) {
                _mm_pause();
            } else {
                Sleep(0);
                if (GetTickCount64() - start > timeout_ms) return false;
            }
        }
        MemoryBarrier();
        return true;
    }

    bool do_read_chunk(std::uint64_t addr, void* dst, std::uint32_t size) {
        shared->target_pid  = attached_pid;
        shared->req_address = addr;
        shared->req_size    = size;
        shared->cmd_type    = cfg::SUB_READ;
        shared->status      = 0;
        shared->resp_flag   = 0;
        MemoryBarrier();
        shared->cmd_flag    = 1;

        if (!wait_response(2000)) return false;
        const bool ok = (shared->status == 0);
        if (ok) {
            std::memcpy(dst,
                        reinterpret_cast<std::uint8_t*>(shared) + cfg::kSharedHeaderBytes,
                        size);
        }
        shared->resp_flag = 0;
        return ok;
    }

    bool read_raw(std::uint64_t addr, void* dst, std::uint32_t size) {
        if (!shared || size == 0 || !dst) return false;

        EnterCriticalSection(&lock);
        bool ok = true;
        auto* p = static_cast<std::uint8_t*>(dst);
        std::uint32_t left = size;
        std::uint64_t cur  = addr;
        while (left > 0 && ok) {
            const std::uint32_t chunk =
                left > cfg::kSharedDataBytes ? cfg::kSharedDataBytes : left;
            ok = do_read_chunk(cur, p, chunk);
            p    += chunk;
            cur  += chunk;
            left -= chunk;
        }
        LeaveCriticalSection(&lock);
        return ok;
    }

    struct ModuleInfo { std::uint64_t base = 0; std::uint64_t size = 0; };

    std::optional<ModuleInfo> module_base(std::wstring_view name) {
        if (!shared || name.empty() || name.size() >= 128) return std::nullopt;

        EnterCriticalSection(&lock);
        std::optional<ModuleInfo> out;

        shared->target_pid       = attached_pid;
        shared->cmd_type         = cfg::SUB_MODULE;
        shared->resp_module_base = 0;
        shared->resp_module_size = 0;
        for (std::size_t i = 0; i < 128; ++i) {
            shared->req_module_name[i] = (i < name.size()) ? name[i] : L'\0';
        }
        shared->status    = 0;
        shared->resp_flag = 0;
        MemoryBarrier();
        shared->cmd_flag  = 1;

        if (wait_response(5000)) {
            if (shared->status == 0 && shared->resp_module_base != 0) {
                out = ModuleInfo{ shared->resp_module_base, shared->resp_module_size };
            }
        }
        shared->resp_flag = 0;
        LeaveCriticalSection(&lock);
        return out;
    }

    struct ManualMapResult {
        std::uint64_t remote_image_base = 0;
        std::uint64_t size_of_image     = 0;
        std::int32_t  status            = 0;
    };

    ManualMapResult manual_map(DWORD target_pid, const void* dll_bytes, std::uint32_t size) {
        ManualMapResult r{};
        if (!shared || target_pid == 0 || !dll_bytes ||
            size < 0x400 || size > cfg::kSharedDataBytes) {
            r.status = static_cast<std::int32_t>(0xC000000DL);
            return r;
        }

        EnterCriticalSection(&lock);

        std::memcpy(
            reinterpret_cast<std::uint8_t*>(shared) + cfg::kSharedHeaderBytes,
            dll_bytes, size);

        shared->target_pid       = target_pid;
        shared->cmd_type         = cfg::SUB_MANUAL_MAP;
        shared->req_size         = size;
        shared->resp_module_base = 0;
        shared->resp_module_size = 0;
        shared->status           = 0;
        shared->resp_flag        = 0;
        MemoryBarrier();
        shared->cmd_flag         = 1;

        if (wait_response(20000)) {
            r.status            = shared->status;
            r.remote_image_base = shared->resp_module_base;
            r.size_of_image     = shared->resp_module_size;
        } else {
            r.status = static_cast<std::int32_t>(0xC00000B5L);
        }
        shared->resp_flag = 0;
        LeaveCriticalSection(&lock);
        return r;
    }

    DWORD find_pid(std::wstring_view image_name) {
        // Kernel truncates to 15 chars (EPROCESS.ImageFileName buffer),
        // so a 16-char name like "SeaOfThieves.exe" is fine - only the first
        // 15 bytes drive the comparison. Upper bound is just req buffer size.
        if (!shared || image_name.empty() || image_name.size() >= 128) return 0;

        EnterCriticalSection(&lock);
        DWORD out = 0;
        shared->cmd_type         = cfg::SUB_FIND_PID;
        shared->resp_module_base = 0;
        for (std::size_t i = 0; i < 128; ++i) {
            shared->req_module_name[i] = (i < image_name.size()) ? image_name[i] : L'\0';
        }
        shared->status    = 0;
        shared->resp_flag = 0;
        MemoryBarrier();
        shared->cmd_flag  = 1;

        if (wait_response(10000)) {
            if (shared->status == 0) {
                out = static_cast<DWORD>(shared->resp_module_base);
            }
        }
        shared->resp_flag = 0;
        LeaveCriticalSection(&lock);
        return out;
    }
};

inline DriverIo& io() {
    static DriverIo g;
    return g;
}

inline bool plausible(std::uint64_t ptr) {
    if (ptr < 0x10000) return false;
    if (ptr > 0x00007FFFFFFEFFFFull) return false;
    return true;
}

template <typename T>
inline bool read(std::uint64_t addr, T& out) {
    static_assert(std::is_trivially_copyable_v<T>, "trivial only");
    if (!plausible(addr)) return false;
    return io().read_raw(addr, &out, sizeof(T));
}

template <typename T>
inline T read_or(std::uint64_t addr, T fallback = T{}) {
    T v{};
    if (!read(addr, v)) return fallback;
    return v;
}

inline bool read_bytes(std::uint64_t addr, void* dst, std::uint32_t size) {
    if (!plausible(addr)) return false;
    return io().read_raw(addr, dst, size);
}

inline std::uint64_t chain(std::uint64_t base, std::initializer_list<std::uint32_t> offsets) {
    std::uint64_t cur = base;
    for (auto off : offsets) {
        if (!plausible(cur)) return 0;
        std::uint64_t next = 0;
        if (!read(cur + off, next)) return 0;
        cur = next;
    }
    return cur;
}

inline std::string read_narrow_string(std::uint64_t addr, std::uint32_t max_len = 256) {
    if (!plausible(addr)) return {};
    char buf[257]{};
    if (max_len > 256) max_len = 256;
    if (!io().read_raw(addr, buf, max_len)) return {};
    buf[max_len] = '\0';
    return std::string(buf);
}

inline std::wstring read_wide_string(std::uint64_t addr, std::uint32_t max_chars = 256) {
    if (!plausible(addr)) return {};
    wchar_t buf[257]{};
    if (max_chars > 256) max_chars = 256;
    if (!io().read_raw(addr, buf, max_chars * sizeof(wchar_t))) return {};
    buf[max_chars] = L'\0';
    return std::wstring(buf);
}

struct ModuleCache {
    std::unordered_map<std::wstring, DriverIo::ModuleInfo> entries;

    std::uint64_t base(std::wstring_view name) {
        auto it = entries.find(std::wstring(name));
        if (it != entries.end()) return it->second.base;
        auto info = io().module_base(name);
        if (!info) return 0;
        entries[std::wstring(name)] = *info;
        return info->base;
    }

    std::uint64_t size(std::wstring_view name) {
        auto it = entries.find(std::wstring(name));
        if (it == entries.end()) {
            if (!base(name)) return 0;
            it = entries.find(std::wstring(name));
        }
        return it->second.size;
    }

    void clear() { entries.clear(); }
};

inline ModuleCache& modules() {
    static ModuleCache g;
    return g;
}

struct PatternBytes {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> mask;
};

inline bool parse_pattern(const char* ida, PatternBytes& out) {
    out.bytes.clear();
    out.mask.clear();
    if (!ida || !*ida) return false;
    const char* p = ida;
    while (*p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        if (*p == '?') {
            out.bytes.push_back(0);
            out.mask.push_back(0);
            while (*p == '?') ++p;
        } else {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int hi = hex(p[0]);
            int lo = (p[1] ? hex(p[1]) : -1);
            if (hi < 0 || lo < 0) return false;
            out.bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
            out.mask.push_back(0xFF);
            p += 2;
        }
    }
    return !out.bytes.empty();
}

inline std::uint64_t kernel_pattern_scan(std::uint64_t module_base,
                                         std::uint64_t module_size,
                                         const char*   ida_pattern)
{
    if (!module_base || !module_size || !ida_pattern || !*ida_pattern) return 0;
    PatternBytes pat;
    if (!parse_pattern(ida_pattern, pat)) return 0;

    constexpr std::uint64_t kChunk = 2ull * 1024 * 1024;
    const std::size_t pat_len = pat.bytes.size();
    if (module_size < pat_len) return 0;

    std::vector<std::uint8_t> buf(static_cast<std::size_t>(kChunk + pat_len), 0);

    for (std::uint64_t offset = 0; offset < module_size; ) {
        const std::uint64_t remaining = module_size - offset;
        const std::uint64_t to_read_want = kChunk + pat_len - 1;
        const std::uint64_t to_read = remaining < to_read_want ? remaining : to_read_want;

        if (!io().read_raw(module_base + offset, buf.data(),
                           static_cast<std::uint32_t>(to_read)))
            break;

        if (to_read < pat_len) break;
        const std::size_t end = static_cast<std::size_t>(to_read - pat_len + 1);
        for (std::size_t i = 0; i < end; ++i) {
            bool match = true;
            for (std::size_t j = 0; j < pat_len; ++j) {
                if ((buf[i + j] & pat.mask[j]) != (pat.bytes[j] & pat.mask[j])) {
                    match = false;
                    break;
                }
            }
            if (match) return offset + i;
        }

        offset += kChunk;
    }
    return 0;
}

inline std::uint64_t decode_rip_relative(std::uint64_t module_base,
                                         std::uint64_t module_size,
                                         std::uint64_t hit_rva,
                                         std::uint32_t rip_offset)
{
    std::int32_t disp = 0;
    if (!read(module_base + hit_rva + rip_offset, disp)) return 0;
    const std::int64_t next_ip = static_cast<std::int64_t>(hit_rva) + rip_offset + 4;
    const std::int64_t target  = next_ip + disp;
    if (target < 0) return 0;
    const std::uint64_t t = static_cast<std::uint64_t>(target);
    if (t >= module_size) return 0;
    return t;
}

inline DWORD find_pid_by_image(std::wstring_view image_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{ sizeof(pe) };
    DWORD out = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, image_name.data()) == 0) {
                out = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

} // namespace mem
