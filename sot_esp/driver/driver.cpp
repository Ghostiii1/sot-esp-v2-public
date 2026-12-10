// WDM driver — manual-map variant, section-IPC (no device / symlink / hook).
//
// Design:
//   * DriverEntry ignores the DRIVER_OBJECT (kdmapper gives a transient one).
//   * One system thread does everything.
//   * Pair phase: iterate PIDs, find the process whose main image carries a
//     PE section named DRV_SECTION_NAME holding IpcCookie{magic=kCookieMagic}.
//     Allocate a non-paged pool shared buffer, wrap it in an MDL, map it into
//     that process' user-mode VA, write the user VA back into the cookie.
//   * Service phase: poll SharedHeader.cmd_flag, handle requests, raise
//     resp_flag. MmCopyVirtualMemory between the client's target process and
//     our kernel pool — no attach needed for reads.
//
// Not touched: ObRegisterCallbacks, PsSetCreateProcessNotifyRoutineEx,
// dispatch tables, SSDT, MSRs, PatchGuard surface. The only kernel
// fingerprints are (a) a system thread whose StartAddress is outside a
// loaded module, (b) a non-paged pool allocation tagged 'IcoM', and (c) a
// user-mode VAD in the client process of type MappedPhysical. Compared to
// dispatch-table modification, the fingerprint surface is much smaller but
// not zero.

#include "driver.h"
#include <ntimage.h>  // PE header types (not auto-included by ntddk/ntifs on WDK 10)
#include <ntstrsafe.h>  // RtlStringCbVPrintfA for debug ring

typedef struct _MY_LDR_DATA_TABLE_ENTRY {
    LIST_ENTRY       InLoadOrderLinks;
    LIST_ENTRY       InMemoryOrderLinks;
    LIST_ENTRY       InInitializationOrderLinks;
    PVOID            DllBase;
    PVOID            EntryPoint;
    ULONG            SizeOfImage;
    UNICODE_STRING   FullDllName;
    UNICODE_STRING   BaseDllName;
} MY_LDR_DATA_TABLE_ENTRY, *PMY_LDR_DATA_TABLE_ENTRY;

typedef struct _MY_PEB_LDR_DATA {
    ULONG      Length;
    BOOLEAN    Initialized;
    HANDLE     SsHandle;
    LIST_ENTRY InLoadOrderModuleList;
    LIST_ENTRY InMemoryOrderModuleList;
    LIST_ENTRY InInitializationOrderModuleList;
} MY_PEB_LDR_DATA, *PMY_PEB_LDR_DATA;

typedef struct _MY_PEB {
    UCHAR               InheritedAddressSpace;
    UCHAR               ReadImageFileExecOptions;
    UCHAR               BeingDebugged;
    UCHAR               BitField;
    PVOID               Mutant;
    PVOID               ImageBaseAddress;
    PMY_PEB_LDR_DATA    Ldr;
} MY_PEB, *PMY_PEB;

// APC routine typedefs. ntddk/wdm expose these only when NTDDI_VERSION +
// _KERNEL_MODE are set to the right combination; different WDK installs
// disagree. Declare them locally so this file builds everywhere.
typedef VOID (NTAPI *PKNORMAL_ROUTINE)(
    PVOID NormalContext, PVOID SystemArgument1, PVOID SystemArgument2);
typedef VOID (NTAPI *PKKERNEL_ROUTINE)(
    PKAPC Apc, PKNORMAL_ROUTINE* NormalRoutine, PVOID* NormalContext,
    PVOID* SystemArgument1, PVOID* SystemArgument2);
typedef VOID (NTAPI *PKRUNDOWN_ROUTINE)(PKAPC Apc);

extern "C" {
NTKERNELAPI VOID NTAPI KeInitializeApc(
    PRKAPC Apc, PRKTHREAD Thread, UCHAR ApcEnvironment,
    PKKERNEL_ROUTINE KernelRoutine, PKRUNDOWN_ROUTINE RundownRoutine,
    PKNORMAL_ROUTINE NormalRoutine, KPROCESSOR_MODE ApcMode, PVOID NormalContext);

NTKERNELAPI BOOLEAN NTAPI KeInsertQueueApc(
    PRKAPC Apc, PVOID SystemArgument1, PVOID SystemArgument2,
    KPRIORITY Increment);
NTKERNELAPI NTSTATUS PsLookupProcessByProcessId(HANDLE, PEPROCESS*);
NTKERNELAPI NTSTATUS PsLookupThreadByThreadId(HANDLE, PETHREAD*);
NTKERNELAPI NTSTATUS MmCopyVirtualMemory(
    PEPROCESS SourceProcess, PVOID SourceAddress,
    PEPROCESS TargetProcess, PVOID TargetAddress,
    SIZE_T BufferSize, KPROCESSOR_MODE PreviousMode,
    PSIZE_T ReturnSize);
NTKERNELAPI PVOID     PsGetProcessPeb(PEPROCESS);
NTKERNELAPI PVOID     PsGetProcessSectionBaseAddress(PEPROCESS);
NTKERNELAPI PUCHAR    PsGetProcessImageFileName(PEPROCESS);
NTKERNELAPI PEPROCESS PsGetThreadProcess(PETHREAD);
NTKERNELAPI BOOLEAN   PsIsSystemThread(PETHREAD);

NTKERNELAPI NTSTATUS ObOpenObjectByPointer(
    PVOID Object, ULONG HandleAttributes, PACCESS_STATE PassedAccessState,
    ACCESS_MASK DesiredAccess, POBJECT_TYPE ObjectType,
    KPROCESSOR_MODE AccessMode, PHANDLE Handle);

// ntifs.h ships ZwAllocate/ZwFree/ZwClose but not this one.
NTKERNELAPI NTSTATUS NTAPI ZwProtectVirtualMemory(
    HANDLE   ProcessHandle,
    PVOID*   BaseAddress,
    PSIZE_T  RegionSize,
    ULONG    NewProtect,
    PULONG   OldProtect);

// Undocumented — forces the alerted flag on target thread so the next
// alertable wait returns at once and runs pending user APCs.
NTKERNELAPI NTSTATUS KeAlertThread(PKTHREAD Thread, KPROCESSOR_MODE AlertMode);
}

// v6.5: fallback dispatch vector — ZwCreateThreadEx. Undocumented but
// exported, resolved via MmGetSystemRoutineAddress. Fires a fresh user thread
// at `StartRoutine(Argument)` in the target process. Bypasses KeInsertQueueApc
// entirely — used when EAC gates user-APC dispatch in SoTGame.
typedef NTSTATUS (NTAPI *pZwCreateThreadEx)(
    PHANDLE ThreadHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    HANDLE ProcessHandle,
    PVOID StartRoutine,
    PVOID Argument,
    ULONG CreateFlags,
    SIZE_T ZeroBits,
    SIZE_T StackSize,
    SIZE_T MaximumStackSize,
    PVOID AttributeList);

// v6.7: thread-hijack vector — direct RIP modification via PsSetContextThread.
// Bypasses BOTH the APC dispatcher AND the thread-creation path. EAC's user-APC
// hook and PsSetCreateThreadNotifyRoutine both see nothing. We pick an
// existing user thread, suspend it, push its original RIP onto its user stack,
// point RIP at the DLL entry with RCX=image_base RDX=1 R8=NULL, resume.
// When the entry function RETs it pops the saved RIP and resumes at the
// original game code — transparent hijack.
typedef NTSTATUS (NTAPI *pPsGetContextThread)(PETHREAD, PCONTEXT, KPROCESSOR_MODE);
typedef NTSTATUS (NTAPI *pPsSetContextThread)(PETHREAD, PCONTEXT, KPROCESSOR_MODE);
typedef NTSTATUS (NTAPI *pPsSuspendThread)(PETHREAD, PULONG);
typedef NTSTATUS (NTAPI *pPsResumeThread)(PETHREAD, PULONG);

struct HijackApis {
    pPsGetContextThread get_ctx = nullptr;
    pPsSetContextThread set_ctx = nullptr;
    pPsSuspendThread    suspend = nullptr;
    pPsResumeThread     resume  = nullptr;
    bool all_ok() const { return get_ctx && set_ctx && suspend && resume; }
};

static HijackApis& hijack_apis() {
    static HijackApis a{};
    static bool probed = false;
    if (probed) return a;
    probed = true;

    struct { const wchar_t* name; PVOID* slot; } probes[] = {
        { L"PsGetContextThread", reinterpret_cast<PVOID*>(&a.get_ctx) },
        { L"PsSetContextThread", reinterpret_cast<PVOID*>(&a.set_ctx) },
        { L"PsSuspendThread",    reinterpret_cast<PVOID*>(&a.suspend) },
        { L"PsResumeThread",     reinterpret_cast<PVOID*>(&a.resume)  },
    };
    for (int i = 0; i < 4; ++i) {
        UNICODE_STRING n;
        RtlInitUnicodeString(&n, probes[i].name);
        *probes[i].slot = MmGetSystemRoutineAddress(&n);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "sotdrv: hijack probe %ws -> %p\n", probes[i].name, *probes[i].slot);
    }
    return a;
}

static pZwCreateThreadEx get_zw_create_thread_ex() {
    static pZwCreateThreadEx fn = nullptr;
    static int attempted = 0;
    if (fn) return fn;

    const wchar_t* names[] = {
        L"ZwCreateThreadEx",
        L"NtCreateThreadEx",
        L"ZwCreateThread",
        L"NtCreateThread",
    };
    for (int i = 0; i < 4; ++i) {
        UNICODE_STRING n;
        RtlInitUnicodeString(&n, names[i]);
        PVOID p = MmGetSystemRoutineAddress(&n);
        if (!attempted) {
            // Log every attempt once so we see which names ntoskrnl actually
            // exports on this build.
            // (DbgPrintEx direct — avoid SOTLOG re-entry while resolving)
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "sotdrv: create_thread probe %ws -> %p\n",
                       names[i], p);
        }
        if (p && !fn) fn = reinterpret_cast<pZwCreateThreadEx>(p);
    }
    attempted = 1;
    return fn;
}

enum { OriginalApcEnvironment = 0 };

namespace {

constexpr ULONG kPoolTag = 'IcoM';

// DbgPrintEx with DPFLTR_IHVDRIVER_ID + DPFLTR_ERROR_LEVEL bypasses the
// Windows kernel debug-print filter (plain DbgPrint goes to DPFLTR_DEFAULT_ID
// at implicit INFO level, which is suppressed out of the box). Error-level
// messages are always passed through to kernel debuggers and DebugView when
// Capture Kernel is on.
//
// SOTLOG also writes into the DbgRing at the end of g_shared, which the
// overlay reads and renders in a HUD panel — so logs are visible without
// DebugView or any registry twiddling.
KSPIN_LOCK g_dbg_lock;

static void dbg_ring_write_raw(const char* line, ULONG len);
static void dbg_log_line(const char* fmt, ...);

#define SOTLOG(fmt, ...) do {                                                 \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,                       \
               "sotdrv: " fmt, __VA_ARGS__);                                  \
    dbg_log_line("sotdrv: " fmt, __VA_ARGS__);                                \
} while (0)

// Per-session state. Globals live in the driver's own non-paged pages (the
// manual map allocated them). No unload path.
drv::SharedHeader* g_shared         = nullptr;
PMDL               g_mdl            = nullptr;
PEPROCESS          g_client_proc    = nullptr;
ULONG32            g_client_pid     = 0;
ULONG64            g_client_user_va = 0;

static void dbg_ring_write_raw(const char* line, ULONG len) {
    if (!g_shared || !line || len == 0) return;
    auto* r = reinterpret_cast<drv::DbgRing*>(
        reinterpret_cast<UCHAR*>(g_shared) + drv::kDbgRingOffset);
    const ULONG cap = drv::kDbgRingBytes - 16;
    KIRQL old;
    KeAcquireSpinLock(&g_dbg_lock, &old);
    if (r->capacity != cap) r->capacity = cap;
    ULONG pos = r->write_pos;
    if (pos >= cap) pos = 0;
    for (ULONG i = 0; i < len; ++i) {
        r->buffer[pos] = line[i];
        pos++;
        if (pos >= cap) { pos = 0; r->wrapped = 1; }
    }
    r->write_pos = pos;
    KeReleaseSpinLock(&g_dbg_lock, old);
}

static void dbg_log_line(const char* fmt, ...) {
    if (!g_shared) return;
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    NTSTATUS st = RtlStringCbVPrintfA(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) return;
    ULONG n = 0;
    while (n < sizeof(buf) && buf[n]) ++n;
    dbg_ring_write_raw(buf, n);
}

PEPROCESS          g_cached_target  = nullptr;
ULONG32            g_cached_pid     = 0;

inline bool valid_user_range(ULONG64 va, ULONG size) {
    if (size == 0) return false;
    if (va < 0x10000) return false;
    if (va + size < va) return false;
    constexpr ULONG64 kUserMax = 0x00007FFFFFFEFFFFull;
    if (va + size > kUserMax) return false;
    return true;
}

PEPROCESS resolve_target(ULONG32 pid) {
    if (!pid) return nullptr;
    if (g_cached_target && g_cached_pid == pid) return g_cached_target;
    if (g_cached_target) {
        ObDereferenceObject(g_cached_target);
        g_cached_target = nullptr;
        g_cached_pid    = 0;
    }
    PEPROCESS p = nullptr;
    NTSTATUS st = PsLookupProcessByProcessId(ULongToHandle(pid), &p);
    if (!NT_SUCCESS(st)) return nullptr;
    g_cached_target = p;
    g_cached_pid    = pid;
    return p;
}

NTSTATUS handle_read() {
    const ULONG32 pid  = g_shared->target_pid;
    const ULONG64 addr = g_shared->req_address;
    const ULONG32 size = g_shared->req_size;

    if (!valid_user_range(addr, size)) return STATUS_INVALID_PARAMETER;
    if (size > drv::kDataBytes)         return STATUS_INVALID_PARAMETER;

    PEPROCESS target = resolve_target(pid);
    if (!target) return STATUS_NOT_FOUND;

    PVOID dst = reinterpret_cast<UCHAR*>(g_shared) + drv::kHeaderBytes;
    SIZE_T copied = 0;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    __try {
        st = MmCopyVirtualMemory(
            target, reinterpret_cast<PVOID>(addr),
            IoGetCurrentProcess(), dst,
            size, KernelMode, &copied);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_UNSUCCESSFUL;
    }
    if (!NT_SUCCESS(st)) return st;
    if (copied != size)  return STATUS_PARTIAL_COPY;
    return STATUS_SUCCESS;
}

NTSTATUS handle_module() {
    const ULONG32 pid = g_shared->target_pid;
    if (!pid) return STATUS_INVALID_PARAMETER;

    // Copy module name locally. The header memory is also visible to user
    // mode and could change mid-op.
    WCHAR want[128]{};
    for (int i = 0; i < 127; ++i) {
        WCHAR c = g_shared->req_module_name[i];
        want[i] = c;
        if (c == L'\0') break;
    }
    want[127] = L'\0';
    size_t want_len = 0;
    while (want_len < 127 && want[want_len] != L'\0') ++want_len;
    if (want_len == 0) return STATUS_INVALID_PARAMETER;

    PEPROCESS target = resolve_target(pid);
    if (!target) return STATUS_NOT_FOUND;

    KAPC_STATE apc{};
    KeStackAttachProcess(target, &apc);

    ULONG64 base  = 0;
    ULONG64 isize = 0;
    NTSTATUS st   = STATUS_NOT_FOUND;

    __try {
        PMY_PEB peb = static_cast<PMY_PEB>(PsGetProcessPeb(target));
        if (peb && peb->Ldr) {
            UNICODE_STRING w{};
            w.Buffer        = want;
            w.Length        = static_cast<USHORT>(want_len * sizeof(WCHAR));
            w.MaximumLength = w.Length;

            PLIST_ENTRY head = &peb->Ldr->InMemoryOrderModuleList;
            for (PLIST_ENTRY it = head->Flink; it != head; it = it->Flink) {
                auto entry = CONTAINING_RECORD(it, MY_LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
                if (!entry->BaseDllName.Buffer || entry->BaseDllName.Length == 0) continue;
                if (RtlEqualUnicodeString(&w, &entry->BaseDllName, TRUE)) {
                    base  = reinterpret_cast<ULONG64>(entry->DllBase);
                    isize = static_cast<ULONG64>(entry->SizeOfImage);
                    st    = STATUS_SUCCESS;
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        st = STATUS_UNSUCCESSFUL;
    }

    KeUnstackDetachProcess(&apc);

    if (NT_SUCCESS(st)) {
        g_shared->resp_module_base = base;
        g_shared->resp_module_size = isize;
    }
    return st;
}

// Find PID by exact image-filename match (case-insensitive). Kernel-side
// enumeration sees processes that EAC hides from CreateToolhelp32Snapshot.
// Input:  req_module_name (WCHAR, NUL-terminated, up to 15 significant chars)
// Output: resp_module_base = PID (0 on no-match)
NTSTATUS handle_find_pid() {
    CHAR want[16]{};
    int want_len = 0;
    for (int i = 0; i < 15; ++i) {
        WCHAR c = g_shared->req_module_name[i];
        if (c == L'\0') break;
        if (c >= L'A' && c <= L'Z') c += 32;
        want[i] = static_cast<CHAR>(c);
        want_len = i + 1;
    }
    if (want_len == 0) return STATUS_INVALID_PARAMETER;

    // Per-call want/NO-MATCH logging removed: overlay polls at 2 Hz in Phase A
    // and 1 Hz in Phase B, flooding the ETW ring and squashing low-rate events
    // like mmap import-resolve diagnostics. MATCH still logs — that's the
    // interesting event. NO MATCH only logs when the scan looks suspicious
    // (zero processes examined, or more null-names than valid ones).
    g_shared->resp_module_base = 0;

    ULONG checked_ok   = 0;
    ULONG null_names   = 0;
    ULONG prefix_hits  = 0;  // names starting with s/S — our prime suspects

    for (ULONG pid = 8; pid < 0x100000; pid += 4) {
        PEPROCESS proc = nullptr;
        if (!NT_SUCCESS(PsLookupProcessByProcessId(ULongToHandle(pid), &proc))) continue;

        ++checked_ok;

        PUCHAR name = PsGetProcessImageFileName(proc);
        if (!name || !name[0]) {
            ++null_names;
            ObDereferenceObject(proc);
            continue;
        }

        // Per-process name logging removed: at 136 s-prefix hits per call and
        // 2 calls/s the ETW buffer flooded and silently dropped later events
        // (including the mmap import-resolve diagnostics on F9). Counters
        // below still give visibility into the scan.
        if (name[0] == 's' || name[0] == 'S') ++prefix_hits;

        // EPROCESS.ImageFileName: 15-byte buffer, byte 15 reserved for NUL,
        // so only the first 14 chars are visible. Longer source names are
        // silently truncated: "SeaOfThieves.exe" (16) → "SeaOfThieves.e" (14).
        // "fontdrvhost.exe" (15) → "fontdrvhost.ex" (14). Measure effective
        // visible length within [0, 14].
        int name_len = 0;
        while (name_len < 14 && name[name_len] != 0) ++name_len;

        // When overlay's want is longer than the kernel buffer can hold
        // visibly (14 chars), compare only the first 14 — the remainder
        // cannot have survived kernel-side truncation anyway.
        int cmp_len = (want_len > 14) ? 14 : want_len;
        if (name_len < cmp_len) { ObDereferenceObject(proc); continue; }

        bool match = true;
        for (int i = 0; i < cmp_len; ++i) {
            UCHAR c = name[i];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (c != static_cast<UCHAR>(want[i])) { match = false; break; }
        }

        // Accept either an exact-length match (name_len == want_len within
        // the visible 14 chars) or the truncation case (want longer than
        // kernel's 14-char ceiling, name sitting at exactly 14).
        bool accept_tail = (want_len <= 14 && name_len == want_len) ||
                           (want_len >  14 && name_len == 14);
        if (match && accept_tail) {
            // Spam-guard: overlay polls find_pid at 2 Hz, so without this we
            // flood the debug ring with the same MATCH line hundreds of times
            // per minute. Log only on the first successful match per PID.
            static ULONG last_logged_pid = 0;
            if (last_logged_pid != pid) {
                last_logged_pid = pid;
                SOTLOG("find_pid MATCH pid=%u (name_len=%d want_len=%d cmp_len=%d)\n",
                       pid, name_len, want_len, cmp_len);
            }
            g_shared->resp_module_base = pid;
            ObDereferenceObject(proc);
            return STATUS_SUCCESS;
        }

        ObDereferenceObject(proc);
    }

    // Gated: only log NO MATCH when the scan itself looks broken. A plain
    // "game isn't up yet" result stays silent to protect the ETW buffer.
    if (checked_ok == 0 || null_names > checked_ok / 2) {
        SOTLOG("find_pid NO MATCH suspicious (examined=%u null_names=%u s_prefix=%u)\n",
               checked_ok, null_names, prefix_hits);
    }
    return STATUS_NOT_FOUND;
}

// ApiSet schema v6 (Win10 1709+, Win11). Walking the namespace lets us
// translate "api-ms-win-*" / "ext-ms-*" forwarder targets into the real
// backing DLL (ucrtbase.dll, kernelbase.dll, …) before chasing them
// through PEB->Ldr. A contract like api-ms-win-crt-stdio-l1-1-0.dll has
// no LDR entry; without this step every forwarder through it dies as
// STATUS_ENTRYPOINT_NOT_FOUND.
typedef struct _API_SET_NAMESPACE_V6 {
    ULONG Version;      // 6
    ULONG Size;
    ULONG Flags;
    ULONG Count;
    ULONG EntryOffset;  // from namespace base
    ULONG HashOffset;
    ULONG HashFactor;
} API_SET_NAMESPACE_V6;

typedef struct _API_SET_NAMESPACE_ENTRY_V6 {
    ULONG Flags;
    ULONG NameOffset;      // UTF-16, NOT NUL-terminated
    ULONG NameLength;      // bytes
    ULONG HashedLength;    // bytes used for hashing (prefix before trailing -N)
    ULONG ValueOffset;
    ULONG ValueCount;
} API_SET_NAMESPACE_ENTRY_V6;

typedef struct _API_SET_VALUE_ENTRY_V6 {
    ULONG Flags;
    ULONG NameOffset;       // alias; empty for default value
    ULONG NameLength;
    ULONG ValueOffset;      // real DLL name, UTF-16, NOT NUL-terminated
    ULONG ValueLength;      // bytes
} API_SET_VALUE_ENTRY_V6;

// PEB->ApiSetMap offset on x64 Win10/11. Stable across every 10.x and
// 11.x build to date. [wahrscheinlich — hat sich seit RS2 nicht verschoben]
static constexpr ULONG kPebApiSetMapOffset = 0x68;

static inline CHAR apiset_lower(CHAR c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<CHAR>(c + 32) : c;
}

// Compare ANSI prefix against UTF-16 stored name. Case-insensitive, ASCII only
// (ApiSet names are ASCII by construction).
static bool apiset_name_equal(const char* in, SIZE_T in_len,
                              const WCHAR* stored, ULONG stored_bytes) {
    if (!in || !stored) return false;
    if (stored_bytes % sizeof(WCHAR)) return false;
    ULONG wlen = stored_bytes / sizeof(WCHAR);
    if (wlen != in_len) return false;
    for (ULONG i = 0; i < wlen; ++i) {
        WCHAR w = stored[i];
        if (w > 0x7F) return false;
        CHAR a = apiset_lower(in[i]);
        CHAR b = apiset_lower(static_cast<CHAR>(w));
        if (a != b) return false;
    }
    return true;
}

// Resolve "api-ms-win-*" / "ext-ms-*" (ANSI, with or without .dll) to its real
// backing DLL name (NUL-terminated ASCII, no .dll appended). Caller must
// already be attached to `target`. Returns true on hit.
static bool resolve_apiset(PEPROCESS target, const char* contract,
                           char* out_buf, SIZE_T out_cap)
{
    if (!target || !contract || !out_buf || out_cap < 64) return false;
    bool ok = false;
    __try {
        PMY_PEB peb = static_cast<PMY_PEB>(PsGetProcessPeb(target));
        if (!peb) return false;

        PVOID apiset_base = *reinterpret_cast<PVOID*>(
            reinterpret_cast<UCHAR*>(peb) + kPebApiSetMapOffset);
        if (!apiset_base) return false;

        auto ns = static_cast<API_SET_NAMESPACE_V6*>(apiset_base);
        if (ns->Version != 6) {
            SOTLOG("apiset: unexpected version %u\n", ns->Version);
            return false;
        }

        // Compute input length, strip trailing ".dll" if present.
        SIZE_T in_len = 0;
        for (; contract[in_len] && in_len < 127; ++in_len) {}
        if (in_len > 4 &&
            apiset_lower(contract[in_len - 4]) == '.' &&
            apiset_lower(contract[in_len - 3]) == 'd' &&
            apiset_lower(contract[in_len - 2]) == 'l' &&
            apiset_lower(contract[in_len - 1]) == 'l') {
            in_len -= 4;
        }
        if (in_len < 7) return false;

        UCHAR* b = static_cast<UCHAR*>(apiset_base);
        auto entries = reinterpret_cast<API_SET_NAMESPACE_ENTRY_V6*>(
            b + ns->EntryOffset);

        for (ULONG i = 0; i < ns->Count; ++i) {
            API_SET_NAMESPACE_ENTRY_V6& e = entries[i];
            auto stored = reinterpret_cast<WCHAR*>(b + e.NameOffset);

            // Primary: exact length match.
            bool hit = apiset_name_equal(contract, in_len, stored, e.NameLength);
            // Fallback: hashed-prefix match (handles forwarder with trailing
            // "-N" version segment the table stores without).
            if (!hit && e.HashedLength &&
                (e.HashedLength / sizeof(WCHAR)) <= in_len) {
                hit = apiset_name_equal(contract,
                                        e.HashedLength / sizeof(WCHAR),
                                        stored, e.HashedLength);
            }
            if (!hit) continue;

            // Pick default value: NameLength == 0 (no alias). Fall back to the
            // first non-empty value entry.
            auto vals = reinterpret_cast<API_SET_VALUE_ENTRY_V6*>(
                b + e.ValueOffset);
            API_SET_VALUE_ENTRY_V6* pick = nullptr;
            for (ULONG v = 0; v < e.ValueCount; ++v) {
                if (vals[v].NameLength == 0 && vals[v].ValueLength > 0) {
                    pick = &vals[v];
                    break;
                }
            }
            if (!pick && e.ValueCount > 0 && vals[0].ValueLength > 0) {
                pick = &vals[0];
            }
            if (!pick) return false;

            auto vstored = reinterpret_cast<WCHAR*>(b + pick->ValueOffset);
            ULONG vwlen = pick->ValueLength / sizeof(WCHAR);
            if (vwlen == 0 || vwlen + 1 > out_cap) return false;
            for (ULONG j = 0; j < vwlen; ++j) {
                WCHAR w = vstored[j];
                if (w > 0x7F) return false;
                out_buf[j] = static_cast<char>(w);
            }
            out_buf[vwlen] = 0;
            ok = true;
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    return ok;
}

// Translate a DLL name through ApiSet if it is a contract. Writes the
// resolved name (with ".dll" appended) into out_buf on hit; leaves out_buf
// untouched on miss or when name is not a contract. `name` is ANSI, may or
// may not include ".dll". Returns true if a translation happened.
static bool apiset_translate(PEPROCESS target, const char* name,
                             char* out_buf, SIZE_T out_cap)
{
    if (!name) return false;
    // Lowercase prefix test — cheap, avoids calling the resolver for
    // ordinary kernel32/user32/… names.
    char p[8]{};
    for (int i = 0; i < 7 && name[i]; ++i) {
        char c = name[i];
        p[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    }
    bool is_contract =
        (p[0]=='a' && p[1]=='p' && p[2]=='i' && p[3]=='-' &&
         p[4]=='m' && p[5]=='s' && p[6]=='-') ||
        (p[0]=='e' && p[1]=='x' && p[2]=='t' && p[3]=='-' &&
         p[4]=='m' && p[5]=='s' && p[6]=='-');
    if (!is_contract) return false;

    char real[132]{};
    if (!resolve_apiset(target, name, real, sizeof(real))) {
        SOTLOG("apiset: unresolved contract '%s'\n", name);
        return false;
    }
    // Append .dll if missing.
    SIZE_T rl = 0;
    for (; real[rl] && rl < 127; ++rl) {}
    bool has_dll = (rl > 4 &&
        real[rl-4] == '.' &&
        (real[rl-3] == 'd' || real[rl-3] == 'D') &&
        (real[rl-2] == 'l' || real[rl-2] == 'L') &&
        (real[rl-1] == 'l' || real[rl-1] == 'L'));
    if (!has_dll && rl + 4 < sizeof(real)) {
        real[rl++] = '.';
        real[rl++] = 'd';
        real[rl++] = 'l';
        real[rl++] = 'l';
        real[rl]   = 0;
    }
    if (rl + 1 > out_cap) return false;
    for (SIZE_T i = 0; i <= rl; ++i) out_buf[i] = real[i];
    SOTLOG("apiset: '%s' -> '%s'\n", name, out_buf);
    return true;
}

// Resolve a named export from a PE64 image loaded in the attached process.
// Caller must already be attached via KeStackAttachProcess. Returns 0 on miss.
// SEH-safe for a corrupt / torn image.
// Forward declaration — follow_forwarder() recurses through the
// resolver and vice versa.
ULONG64 find_module_by_ansi_name_attached(PEPROCESS target, const char* ansi_name);
ULONG64 resolve_export_core(PEPROCESS target, ULONG64 image_base,
                            const char* want_name, USHORT want_ord,
                            bool by_ord, int depth);

// Parse "MODULE.Func" or "MODULE.#123" forwarder strings and chase the
// real export in the target module. Depth-capped against cycles / stuck
// api-set contracts. Logs each miss so the user-mode side sees which
// link of the chain broke.
ULONG64 follow_forwarder(PEPROCESS target, const char* fwd, int depth) {
    if (!fwd || depth > 6) return 0;

    char module_name[132]{};
    int  dot = -1;
    for (int i = 0; i < 128 && fwd[i]; ++i) {
        if (fwd[i] == '.') { dot = i; break; }
    }
    if (dot <= 0) { SOTLOG("fwd: malformed string '%s'\n", fwd); return 0; }

    for (int i = 0; i < dot && i < 123; ++i) module_name[i] = fwd[i];
    // Forwarder strings omit ".dll"; append it so find_module_by_ansi_name
    // sees the same spelling PEB stores (BaseDllName always includes the ext).
    module_name[dot + 0] = '.';
    module_name[dot + 1] = 'd';
    module_name[dot + 2] = 'l';
    module_name[dot + 3] = 'l';
    module_name[dot + 4] = 0;

    // ApiSet contract? Translate "api-ms-win-*.dll" / "ext-ms-*.dll" into the
    // real backing DLL before touching PEB->Ldr — the contract itself never
    // appears there.
    char translated[132]{};
    if (apiset_translate(target, module_name, translated, sizeof(translated))) {
        for (int i = 0; i < 131; ++i) {
            module_name[i] = translated[i];
            if (translated[i] == 0) break;
        }
    }

    ULONG64 next_base = find_module_by_ansi_name_attached(target, module_name);
    if (!next_base) {
        SOTLOG("fwd: target module not loaded '%s' (from '%s')\n", module_name, fwd);
        return 0;
    }

    const char* after = fwd + dot + 1;
    if (after[0] == '#') {
        ULONG v = 0;
        for (int i = 1; after[i] && i < 10; ++i) {
            if (after[i] < '0' || after[i] > '9') break;
            v = v * 10u + static_cast<ULONG>(after[i] - '0');
        }
        return resolve_export_core(target, next_base, nullptr,
                                   static_cast<USHORT>(v & 0xFFFF), true, depth + 1);
    }
    return resolve_export_core(target, next_base, after, 0, false, depth + 1);
}

// One recursive core for both by-name and by-ordinal resolution. Follows
// forwarders through api-set contracts (api-ms-win-*) into the real DLL.
ULONG64 resolve_export_core(PEPROCESS target, ULONG64 image_base,
                            const char* want_name, USHORT want_ord,
                            bool by_ord, int depth)
{
    if (!image_base || depth > 6) return 0;
    ULONG64 out = 0;
    __try {
        auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image_base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
            reinterpret_cast<UCHAR*>(image_base) + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;

        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (dir.VirtualAddress == 0 || dir.Size == 0) return 0;

        auto exp   = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(image_base + dir.VirtualAddress);
        auto funcs = reinterpret_cast<PULONG>(image_base + exp->AddressOfFunctions);

        ULONG idx = 0xFFFFFFFF;
        if (by_ord) {
            if (want_ord < exp->Base) return 0;
            ULONG i = want_ord - exp->Base;
            if (i >= exp->NumberOfFunctions) return 0;
            idx = i;
        } else if (want_name) {
            auto names = reinterpret_cast<PULONG>(image_base + exp->AddressOfNames);
            auto ords  = reinterpret_cast<PUSHORT>(image_base + exp->AddressOfNameOrdinals);
            for (ULONG i = 0; i < exp->NumberOfNames; ++i) {
                const char* nm = reinterpret_cast<const char*>(image_base + names[i]);
                bool match = true;
                int j = 0;
                for (; j < 128; ++j) {
                    char a = nm[j];
                    char b = want_name[j];
                    if (a != b) { match = false; break; }
                    if (a == 0) break;
                }
                if (match) { idx = ords[i]; break; }
            }
            if (idx == 0xFFFFFFFF) return 0;
        } else {
            return 0;
        }

        if (idx >= exp->NumberOfFunctions) return 0;
        ULONG rva = funcs[idx];

        // Forwarder (RVA points back into the export directory) → chase it
        // through to the real module.
        if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) {
            const char* fwd = reinterpret_cast<const char*>(image_base + rva);
            out = follow_forwarder(target, fwd, depth);
        } else {
            out = image_base + rva;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
    }
    return out;
}

// Back-compat wrappers — call sites keep their old names.
ULONG64 resolve_export_attached(ULONG64 image_base, const char* want, PEPROCESS target) {
    return resolve_export_core(target, image_base, want, 0, false, 0);
}

ULONG64 resolve_export_ordinal_attached(ULONG64 image_base, USHORT ordinal, PEPROCESS target) {
    return resolve_export_core(target, image_base, nullptr, ordinal, true, 0);
}

// Walk the target's PEB->Ldr and find a module whose BaseDllName matches the
// ANSI name (case-insensitive). Caller must be attached. Returns the module's
// DllBase or 0 on miss. Used to resolve each import descriptor's Name field.
ULONG64 find_module_by_ansi_name_attached(PEPROCESS target, const char* ansi_name) {
    if (!target || !ansi_name) return 0;
    ULONG64 out = 0;
    __try {
        PMY_PEB peb = static_cast<PMY_PEB>(PsGetProcessPeb(target));
        if (!peb || !peb->Ldr) return 0;

        PLIST_ENTRY head = &peb->Ldr->InMemoryOrderModuleList;
        for (PLIST_ENTRY it = head->Flink; it != head; it = it->Flink) {
            auto entry = CONTAINING_RECORD(it, MY_LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
            if (!entry->BaseDllName.Buffer || entry->BaseDllName.Length == 0) continue;

            const USHORT wlen = entry->BaseDllName.Length / sizeof(WCHAR);
            if (wlen == 0 || wlen > 128) continue;

            bool match = true;
            int i = 0;
            for (; i < wlen && i < 128; ++i) {
                WCHAR w = entry->BaseDllName.Buffer[i];
                CHAR  a = ansi_name[i];
                if (a == 0) { match = false; break; }
                CHAR wl = (w >= L'A' && w <= L'Z') ? static_cast<CHAR>(w + 32) : static_cast<CHAR>(w & 0xFF);
                CHAR al = (a >= 'A' && a <= 'Z') ? static_cast<CHAR>(a + 32) : a;
                if (wl != al) { match = false; break; }
            }
            if (match && ansi_name[i] == 0) {
                out = reinterpret_cast<ULONG64>(entry->DllBase);
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
    }
    return out;
}

// Pick the first non-system user-mode thread in the target. The caller gets
// a referenced PETHREAD and must ObDereferenceObject it later. Brute-force
// TID walk (step 4) — TIDs are not contiguous but all even-aligned; a few
// 10k iterations complete in the sub-ms range.
PETHREAD find_target_user_thread(PEPROCESS target) {
    for (ULONG tid = 4; tid < 0x40000; tid += 4) {
        PETHREAD t = nullptr;
        if (!NT_SUCCESS(PsLookupThreadByThreadId(ULongToHandle(tid), &t))) continue;
        if (!t) continue;
        if (PsGetThreadProcess(t) == target && !PsIsSystemThread(t)) {
            return t;  // caller derefs
        }
        ObDereferenceObject(t);
    }
    return nullptr;
}

// APC kernel + rundown routines: both just free the KAPC pool. The kernel
// routine fires right before the user-mode dispatch; the rundown fires if
// the thread dies with the APC still queued.
VOID apc_kernel_routine(
    PKAPC Apc, PKNORMAL_ROUTINE* /*NormalRoutine*/, PVOID* /*NormalContext*/,
    PVOID* /*SystemArgument1*/, PVOID* /*SystemArgument2*/) {
    if (Apc) ExFreePoolWithTag(Apc, kPoolTag);
}

VOID apc_rundown_routine(PKAPC Apc) {
    if (Apc) ExFreePoolWithTag(Apc, kPoolTag);
}

// Queue a user-mode APC: when the target thread next enters an alertable
// wait (naturally, or forced by KeAlertThread), it dispatches into user
// mode calling `user_start(arg_hinst, arg_reason, arg_reserved)` — three
// args, matches DllMain's signature on x64 (RCX, RDX, R8).
BOOLEAN queue_user_apc(PETHREAD thread, PVOID user_start,
                      PVOID arg_hinst, PVOID arg_reason, PVOID arg_reserved) {
    PKAPC apc = static_cast<PKAPC>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(KAPC), kPoolTag));
    if (!apc) return FALSE;

    KeInitializeApc(
        apc, reinterpret_cast<PKTHREAD>(thread), OriginalApcEnvironment,
        apc_kernel_routine, apc_rundown_routine,
        reinterpret_cast<PKNORMAL_ROUTINE>(user_start),
        UserMode, arg_hinst);

    if (!KeInsertQueueApc(apc, arg_reason, arg_reserved, 0)) {
        ExFreePoolWithTag(apc, kPoolTag);
        return FALSE;
    }
    // Force the thread out of any non-alertable wait so its next wait
    // observes the queued user APC. Harmless if the thread is running.
    KeAlertThread(reinterpret_cast<PKTHREAD>(thread), UserMode);
    return TRUE;
}

// Map Windows section Characteristics bits to a page-protection constant.
// Final (post-reloc, post-import) protection only — during writes the region
// is uniformly PAGE_READWRITE.
ULONG section_protection_from_characteristics(ULONG ch) {
    const bool x = (ch & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool r = (ch & IMAGE_SCN_MEM_READ)    != 0;
    const bool w = (ch & IMAGE_SCN_MEM_WRITE)   != 0;
    if (x &&  w) return PAGE_EXECUTE_READWRITE;
    if (x && !w) return PAGE_EXECUTE_READ;
    if (!x && w) return PAGE_READWRITE;
    if (!x && r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

// Kernel-mode manual mapper. Walks the raw PE bytes in-driver, allocates
// private memory in the target (not SEC_IMAGE), copies sections, applies
// base relocations, resolves imports from the target's existing PEB->Ldr,
// flips page protections per section characteristics, then queues a
// user-mode APC on an existing target thread to invoke DllMain.
//
// Stealth properties:
//   * No PEB->Ldr entry → module-scan enumeration skips this DLL.
//   * No new thread → PsSetCreateThreadNotifyRoutine does not fire.
//   * No image mapping → PsSetLoadImageNotifyRoutine does not fire.
//   * The private RWX regions are still visible to a page-protection
//     memory scan, which some AC vendors run on a cadence. Dumper-7's
//     work completes in the first ~100 ms of DllMain; the dump lands
//     on disk before any such scan.
//
// Dumper-7 imports typically: kernel32, kernelbase, ucrtbase, msvcp140,
// vcruntime140, user32 — all already loaded by SoTGame.exe (UE game using
// MSVC CRT). If one is missing, the import phase logs it and aborts
// cleanly (no half-mapped image stays executable).
NTSTATUS handle_manual_map() {
    const ULONG32 pid       = g_shared->target_pid;
    const ULONG32 dll_bytes = g_shared->req_size;
    if (!pid || dll_bytes < 0x400 || dll_bytes > drv::kDataBytes) {
        return STATUS_INVALID_PARAMETER;
    }

    PEPROCESS target = resolve_target(pid);
    if (!target) return STATUS_NOT_FOUND;

    // Snapshot the raw DLL bytes out of the shared buffer into a private
    // kernel allocation. The shared buffer is writable by user-mode and
    // could change under us; also, kernel pool bytes stay valid across
    // attach/detach where user VA stability depends on context.
    PUCHAR raw = static_cast<PUCHAR>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, dll_bytes, kPoolTag));
    if (!raw) return STATUS_INSUFFICIENT_RESOURCES;

    PUCHAR src = reinterpret_cast<PUCHAR>(g_shared) + drv::kHeaderBytes;
    RtlCopyMemory(raw, src, dll_bytes);

    // Validate PE headers.
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(raw);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        ExFreePoolWithTag(raw, kPoolTag);
        return STATUS_INVALID_IMAGE_NOT_MZ;
    }
    if (static_cast<ULONG>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > dll_bytes) {
        ExFreePoolWithTag(raw, kPoolTag);
        return STATUS_INVALID_IMAGE_FORMAT;
    }
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(raw + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        ExFreePoolWithTag(raw, kPoolTag);
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    const ULONG   size_of_image   = nt->OptionalHeader.SizeOfImage;
    const ULONG   size_of_headers = nt->OptionalHeader.SizeOfHeaders;
    const ULONG64 preferred_base  = nt->OptionalHeader.ImageBase;

    // Open a kernel handle to the target for Zw*VirtualMemory calls.
    HANDLE process_handle = nullptr;
    NTSTATUS st = ObOpenObjectByPointer(
        target, OBJ_KERNEL_HANDLE, nullptr, PROCESS_ALL_ACCESS,
        *PsProcessType, KernelMode, &process_handle);
    if (!NT_SUCCESS(st) || !process_handle) {
        ExFreePoolWithTag(raw, kPoolTag);
        return st;
    }

    // Allocate the image region in the target as plain RW private memory.
    // Private + non-SEC_IMAGE is the whole point of the stealth path.
    PVOID  image_base = nullptr;
    SIZE_T alloc_size = size_of_image;
    st = ZwAllocateVirtualMemory(
        process_handle, &image_base, 0, &alloc_size,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!NT_SUCCESS(st) || !image_base) {
        ExFreePoolWithTag(raw, kPoolTag);
        ZwClose(process_handle);
        return st;
    }
    const ULONG64 remote_base = reinterpret_cast<ULONG64>(image_base);
    const LONG64  reloc_delta = static_cast<LONG64>(remote_base) - static_cast<LONG64>(preferred_base);

    SOTLOG("mmap pid=%u raw=%u img=%u base=%p delta=%lld\n",
           pid, dll_bytes, size_of_image, image_base, reloc_delta);

    // All writes to the image live inside one attach. Copy → reloc → imports
    // → TLS harvest. TLS callbacks are queued as separate user-mode APCs
    // below (outside the attach), so they fire before DllMain in FIFO order.
    PVOID tls_cbs[16]{};
    int   tls_cb_count = 0;

    NTSTATUS phase_st = STATUS_SUCCESS;
    {
        KAPC_STATE apc{};
        KeStackAttachProcess(target, &apc);
        __try {
            // -- 1. Copy PE headers.
            RtlCopyMemory(image_base, raw, size_of_headers);

            // -- 2. Copy each section to its VirtualAddress.
            PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
            for (ULONG i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
                if (sec[i].SizeOfRawData == 0) continue;
                if (sec[i].PointerToRawData + sec[i].SizeOfRawData > dll_bytes) {
                    phase_st = STATUS_INVALID_IMAGE_FORMAT;
                    __leave;
                }
                if (sec[i].VirtualAddress + sec[i].SizeOfRawData > size_of_image) {
                    phase_st = STATUS_INVALID_IMAGE_FORMAT;
                    __leave;
                }
                RtlCopyMemory(
                    reinterpret_cast<PUCHAR>(image_base) + sec[i].VirtualAddress,
                    raw + sec[i].PointerToRawData,
                    sec[i].SizeOfRawData);
            }

            // -- 3. Apply base relocations.
            const auto& reloc_dir =
                nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
            if (reloc_delta != 0 && reloc_dir.VirtualAddress && reloc_dir.Size) {
                auto  block  = reinterpret_cast<PIMAGE_BASE_RELOCATION>(
                    reinterpret_cast<PUCHAR>(image_base) + reloc_dir.VirtualAddress);
                ULONG walked = 0;
                while (block->SizeOfBlock && walked < reloc_dir.Size) {
                    if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION)) break;
                    ULONG count = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(USHORT);
                    auto  list  = reinterpret_cast<USHORT*>(block + 1);
                    for (ULONG j = 0; j < count; ++j) {
                        USHORT ent  = list[j];
                        USHORT kind = ent >> 12;
                        USHORT off  = ent & 0x0FFF;
                        if (kind == IMAGE_REL_BASED_DIR64) {
                            auto fixup = reinterpret_cast<ULONG64*>(
                                reinterpret_cast<PUCHAR>(image_base) + block->VirtualAddress + off);
                            *fixup += reloc_delta;
                        }
                        // IMAGE_REL_BASED_ABSOLUTE (0) = padding, ignore.
                    }
                    walked += block->SizeOfBlock;
                    block = reinterpret_cast<PIMAGE_BASE_RELOCATION>(
                        reinterpret_cast<PUCHAR>(block) + block->SizeOfBlock);
                }
            }

            // -- 4. Resolve imports from the target's own PEB->Ldr.
            const auto& imp_dir =
                nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (imp_dir.VirtualAddress && imp_dir.Size) {
                auto desc = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(
                    reinterpret_cast<PUCHAR>(image_base) + imp_dir.VirtualAddress);
                while (desc->Name) {
                    const char* dll_name = reinterpret_cast<const char*>(
                        reinterpret_cast<PUCHAR>(image_base) + desc->Name);

                    // Resolve apiset contracts before PEB->Ldr lookup. The
                    // contract itself is never a loaded module.
                    char dll_translated[132]{};
                    const char* lookup_name = dll_name;
                    if (apiset_translate(target, dll_name,
                                         dll_translated, sizeof(dll_translated))) {
                        lookup_name = dll_translated;
                    }

                    ULONG64 dll_base = find_module_by_ansi_name_attached(target, lookup_name);
                    if (!dll_base) {
                        SOTLOG("mmap missing import DLL: %s (looked up as '%s')\n",
                               dll_name, lookup_name);
                        phase_st = STATUS_DLL_NOT_FOUND;
                        __leave;
                    }

                    ULONG oft_rva = desc->OriginalFirstThunk
                                        ? desc->OriginalFirstThunk
                                        : desc->FirstThunk;
                    auto oft = reinterpret_cast<PIMAGE_THUNK_DATA64>(
                        reinterpret_cast<PUCHAR>(image_base) + oft_rva);
                    auto ft  = reinterpret_cast<PIMAGE_THUNK_DATA64>(
                        reinterpret_cast<PUCHAR>(image_base) + desc->FirstThunk);

                    while (oft->u1.AddressOfData) {
                        ULONG64 fn_va = 0;
                        if (oft->u1.Ordinal & IMAGE_ORDINAL_FLAG64) {
                            USHORT ord = static_cast<USHORT>(oft->u1.Ordinal & 0xFFFF);
                            fn_va = resolve_export_ordinal_attached(dll_base, ord, target);
                            if (!fn_va) {
                                SOTLOG("mmap unresolved import: %s!#%u\n", dll_name, ord);
                                phase_st = STATUS_ENTRYPOINT_NOT_FOUND;
                                __leave;
                            }
                        } else {
                            auto imp_name = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(
                                reinterpret_cast<PUCHAR>(image_base) + oft->u1.AddressOfData);
                            const char* fn_name = reinterpret_cast<const char*>(imp_name->Name);
                            fn_va = resolve_export_attached(dll_base, fn_name, target);
                            if (!fn_va) {
                                SOTLOG("mmap unresolved import: %s!%s\n", dll_name, fn_name);
                                phase_st = STATUS_ENTRYPOINT_NOT_FOUND;
                                __leave;
                            }
                        }
                        ft->u1.Function = fn_va;
                        ++oft;
                        ++ft;
                    }
                    ++desc;
                }
            }

            // -- 4b. Harvest TLS callbacks. MSVC emits a TLS directory on
            //        almost every /MD-linked C++ DLL for CRT thread-state
            //        bootstrap (locale, errno, exception plumbing). The
            //        callbacks must run with DLL_PROCESS_ATTACH before
            //        DllMain, otherwise static ctors that touch STL blow up.
            //        We do not allocate a TLS slot here — thread_local
            //        access past this point is still UB, but typical
            //        dumper-style DLLs do not use it on the hot path.
            const auto& tls_dir =
                nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
            if (tls_dir.VirtualAddress &&
                tls_dir.Size >= sizeof(IMAGE_TLS_DIRECTORY64)) {
                auto tls = reinterpret_cast<PIMAGE_TLS_DIRECTORY64>(
                    reinterpret_cast<PUCHAR>(image_base) + tls_dir.VirtualAddress);
                if (tls->AddressOfCallBacks) {
                    auto cb = reinterpret_cast<ULONG64*>(tls->AddressOfCallBacks);
                    while (*cb && tls_cb_count < 16) {
                        tls_cbs[tls_cb_count++] = reinterpret_cast<PVOID>(*cb);
                        ++cb;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            phase_st = STATUS_UNSUCCESSFUL;
        }
        KeUnstackDetachProcess(&apc);
    }

    if (!NT_SUCCESS(phase_st)) {
        SIZE_T zero = 0;
        ZwFreeVirtualMemory(process_handle, &image_base, &zero, MEM_RELEASE);
        ZwClose(process_handle);
        ExFreePoolWithTag(raw, kPoolTag);
        return phase_st;
    }

    // -- 5. Flip section protections. Headers → read-only; sections as
    //        declared. Via Zw (handle-based), no attach needed.
    {
        PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
        for (ULONG i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if (sec[i].Misc.VirtualSize == 0) continue;
            PVOID  sec_addr = reinterpret_cast<PUCHAR>(image_base) + sec[i].VirtualAddress;
            SIZE_T sec_size = sec[i].Misc.VirtualSize;
            ULONG  prot     = section_protection_from_characteristics(sec[i].Characteristics);
            ULONG  old_prot = 0;
            // A failed protect does not abort the map — the region stays
            // at PAGE_READWRITE, which still lets DllMain run.
            ZwProtectVirtualMemory(
                process_handle, &sec_addr, &sec_size, prot, &old_prot);
        }
        PVOID  h_addr = image_base;
        SIZE_T h_size = size_of_headers;
        ULONG  h_old  = 0;
        ZwProtectVirtualMemory(process_handle, &h_addr, &h_size, PAGE_READONLY, &h_old);
    }

    // -- 6. Build DllMain parameters and queue the user-mode APC.
    const ULONG64 dll_main_va =
        remote_base + nt->OptionalHeader.AddressOfEntryPoint;

    // Raw DLL bytes no longer needed.
    ExFreePoolWithTag(raw, kPoolTag);

    constexpr ULONG DLL_PROCESS_ATTACH_VAL = 1;

    // Fan-out: queue the DllMain+TLS APCs on EVERY user-mode thread in the
    // target. First alertable thread wins; the rest get freed by the apc
    // rundown routine at thread-exit. find_target_user_thread picked one
    // thread which could be a busy game-tick thread that never waits -
    // APC would sit forever. Fan-out guarantees SOME thread eventually
    // dispatches it. DllMain races are fine for our payloads (ping just
    // appends, dumper-7 uses static-init guards).
    ULONG main_queued = 0;
    ULONG tls_queued  = 0;
    ULONG threads_seen = 0;

    for (ULONG tid = 4; tid < 0x40000; tid += 4) {
        PETHREAD t = nullptr;
        if (!NT_SUCCESS(PsLookupThreadByThreadId(ULongToHandle(tid), &t))) continue;
        if (!t) continue;
        if (PsGetThreadProcess(t) != target || PsIsSystemThread(t)) {
            ObDereferenceObject(t);
            continue;
        }
        ++threads_seen;

        for (int i = 0; i < tls_cb_count; ++i) {
            if (queue_user_apc(
                    t,
                    tls_cbs[i],
                    image_base,
                    reinterpret_cast<PVOID>(DLL_PROCESS_ATTACH_VAL),
                    nullptr)) {
                ++tls_queued;
            }
        }

        if (queue_user_apc(
                t,
                reinterpret_cast<PVOID>(dll_main_va),
                image_base,
                reinterpret_cast<PVOID>(DLL_PROCESS_ATTACH_VAL),
                nullptr)) {
            ++main_queued;
        }

        ObDereferenceObject(t);
    }

    SOTLOG("mmap base=%p size=%u entry=%p threads=%u main_queued=%u tls_queued=%u\n",
           image_base, size_of_image, (PVOID)dll_main_va,
           threads_seen, main_queued, tls_queued);

    // v6.5 fallback — spawn a fresh user thread via ZwCreateThreadEx, bypasses
    // APC-dispatcher (which EAC gates in SoTGame).
    ULONG thread_spawned = 0;
    NTSTATUS tst = STATUS_NOT_SUPPORTED;
    auto zwcte = get_zw_create_thread_ex();
    if (zwcte) {
        HANDLE thandle = nullptr;
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
        tst = zwcte(&thandle, THREAD_ALL_ACCESS, &oa, process_handle,
                    reinterpret_cast<PVOID>(dll_main_va),
                    image_base, 0, 0, 0, 0, nullptr);
        if (NT_SUCCESS(tst) && thandle) {
            thread_spawned = 1;
            ZwClose(thandle);
        }
    }
    SOTLOG("mmap: ZwCreateThreadEx status=0x%08X spawned=%u (fn=%p)\n",
           tst, thread_spawned, (PVOID)zwcte);

    // v6.7 fallback #2 — thread hijack via PsSetContextThread.
    // We pick user-mode threads in the target, push original RIP on the
    // user stack, overwrite RIP with dll_main_va + prime RCX/RDX/R8 for
    // DllMain(hinst=image_base, reason=DLL_PROCESS_ATTACH, reserved=NULL).
    // When DllMain RETs the saved RIP is popped and the game resumes.
    ULONG hijacked = 0;
    ULONG hijack_tried = 0;
    const auto& apis = hijack_apis();
    if (apis.all_ok()) {
        KAPC_STATE apc{};
        KeStackAttachProcess(target, &apc);
        __try {
            for (ULONG tid = 4; tid < 0x40000 && hijacked < 1; tid += 4) {
                PETHREAD t = nullptr;
                if (!NT_SUCCESS(PsLookupThreadByThreadId(ULongToHandle(tid), &t))) continue;
                if (!t) continue;
                if (PsGetThreadProcess(t) != target || PsIsSystemThread(t)) {
                    ObDereferenceObject(t); continue;
                }
                ++hijack_tried;

                ULONG prev_suspend = 0;
                NTSTATUS sst = apis.suspend(t, &prev_suspend);
                if (!NT_SUCCESS(sst)) { ObDereferenceObject(t); continue; }

                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                NTSTATUS gst = apis.get_ctx(t, &ctx, UserMode);
                if (!NT_SUCCESS(gst)) {
                    apis.resume(t, nullptr);
                    ObDereferenceObject(t); continue;
                }

                // sanity: RIP must be user-mode, RSP user-mode and aligned
                if (ctx.Rip < 0x10000 || ctx.Rip >= 0x00007FFFFFFEFFFFULL ||
                    ctx.Rsp < 0x10000 || ctx.Rsp >= 0x00007FFFFFFEFFFFULL) {
                    apis.resume(t, nullptr);
                    ObDereferenceObject(t); continue;
                }

                ULONG64 new_rsp = (ctx.Rsp - 8) & ~0xFULL;   // 16-byte alignment with saved RIP below
                // push original RIP so DllMain's RET pops back into game code
                __try {
                    ProbeForWrite((PVOID)new_rsp, 16, 8);
                    *reinterpret_cast<ULONG64 volatile*>(new_rsp) = ctx.Rip;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    apis.resume(t, nullptr);
                    ObDereferenceObject(t); continue;
                }

                ctx.Rsp = new_rsp;
                ctx.Rip = dll_main_va;
                ctx.Rcx = reinterpret_cast<ULONG64>(image_base);
                ctx.Rdx = DLL_PROCESS_ATTACH_VAL;
                ctx.R8  = 0;

                NTSTATUS cst = apis.set_ctx(t, &ctx, UserMode);
                apis.resume(t, nullptr);

                if (NT_SUCCESS(cst)) {
                    ++hijacked;
                }
                ObDereferenceObject(t);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // swallow — hijack is best-effort fallback
        }
        KeUnstackDetachProcess(&apc);
    }
    SOTLOG("mmap: hijack apis_ok=%d tried=%u hijacked=%u\n",
           (int)apis.all_ok(), hijack_tried, hijacked);

    ZwClose(process_handle);

    if (main_queued == 0 && thread_spawned == 0 && hijacked == 0) return STATUS_UNSUCCESSFUL;

    g_shared->resp_module_base = remote_base;
    g_shared->resp_module_size = size_of_image;
    return STATUS_SUCCESS;
}

void service_one_command() {
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    __try {
        switch (g_shared->cmd_type) {
            case drv::SUB_READ:       st = handle_read();       break;
            case drv::SUB_MODULE:     st = handle_module();     break;
            case drv::SUB_FIND_PID:   st = handle_find_pid();   break;
            case drv::SUB_MANUAL_MAP: st = handle_manual_map(); break;
            default:                  st = STATUS_INVALID_DEVICE_REQUEST; break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        st = STATUS_UNSUCCESSFUL;
    }
    g_shared->status = st;
}

void sleep_ms(LONG ms) {
    LARGE_INTEGER t;
    t.QuadPart = -(10LL * 1000 * ms); // relative, 100 ns units
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

// Whitelist by exact image name. Attaching to any process other than our
// own overlay risks 0x1E on protected / PPL / minimal processes that a
// name-blacklist can never fully cover (lsass PPL, antivirus PPL,
// unnamed minimal processes). SEH does not catch bugchecks from inside
// KeStackAttachProcess — prevention is the only option.
//
// ImageFileName in EPROCESS is a 15-byte buffer. "SeaOverlay.exe" is
// exactly 14 chars; require byte 14 to be NUL so a longer name like
// "SeaOverlay.exe2" does not match.
//
// BSOD-hardening: name-check runs BEFORE touching img_base. Caller may now
// pass a null img_base when PsGetProcessSectionBaseAddress couldn't be
// called safely — the name filter alone already excludes every process
// except SeaOverlay.exe, so skipping the base lookup is fine.
bool should_skip_process(PEPROCESS p, PVOID img_base) {
    if (!p) return true;
    if (p == IoGetCurrentProcess()) return true;

    PUCHAR name = nullptr;
    __try {
        name = PsGetProcessImageFileName(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
    if (!name || name[0] == 0) return true;

    static const char kWant[] = "SeaOverlay.exe";
    for (int i = 0; i < 14; ++i) {
        if (name[i] != static_cast<UCHAR>(kWant[i])) return true;
    }
    if (name[14] != 0) return true;

    // Name matched. img_base is OPTIONAL — callers may pass nullptr to run
    // a name-only pre-filter (then fetch the base themselves). Only when a
    // non-null base is given do we sanity-check it; null means "defer".
    if (img_base) {
        const ULONG64 img = reinterpret_cast<ULONG64>(img_base);
        if (img < 0x10000) return true;
        if (img > 0x00007FFFFFFEFFFFULL) return true;
    }
    return false;
}

ULONG64 find_cookie_in_process(PEPROCESS proc, PVOID img_base) {
    if (!img_base) return 0;

    ULONG64 cookie_va = 0;
    KAPC_STATE apc{};
    KeStackAttachProcess(proc, &apc);
    __try {
        auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(img_base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
                reinterpret_cast<UCHAR*>(img_base) + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
                const ULONG count = nt->FileHeader.NumberOfSections;
                for (ULONG i = 0; i < count && i < 96; ++i) {
                    if (RtlCompareMemory(sec[i].Name, DRV_SECTION_NAME, 8) == 8) {
                        cookie_va = reinterpret_cast<ULONG64>(img_base) + sec[i].VirtualAddress;
                        break;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cookie_va = 0;
    }

    if (cookie_va) {
        ULONG64 magic = 0;
        __try {
            magic = reinterpret_cast<drv::IpcCookie*>(cookie_va)->magic;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            magic = 0;
        }
        if (magic != drv::kCookieMagic) cookie_va = 0;
    }

    KeUnstackDetachProcess(&apc);
    return cookie_va;
}

bool ensure_buffer() {
    if (g_shared && g_mdl) return true;

    if (!g_shared) {
        g_shared = reinterpret_cast<drv::SharedHeader*>(
            ExAllocatePool2(POOL_FLAG_NON_PAGED, drv::kSharedBytes, kPoolTag));
        if (!g_shared) return false;
    }
    if (!g_mdl) {
        g_mdl = IoAllocateMdl(g_shared, drv::kSharedBytes, FALSE, FALSE, nullptr);
        if (!g_mdl) {
            ExFreePoolWithTag(g_shared, kPoolTag);
            g_shared = nullptr;
            return false;
        }
        MmBuildMdlForNonPagedPool(g_mdl);
    }
    return true;
}

bool pair_with_process(PEPROCESS proc, ULONG64 cookie_va, ULONG32 pid) {
    if (!ensure_buffer()) return false;

    PVOID user_va = nullptr;
    KAPC_STATE apc{};
    KeStackAttachProcess(proc, &apc);
    __try {
        user_va = MmMapLockedPagesSpecifyCache(
            g_mdl, UserMode, MmCached, nullptr, FALSE, NormalPagePriority);
        if (user_va) {
            auto* c = reinterpret_cast<drv::IpcCookie*>(cookie_va);
            c->ipc_user_va = reinterpret_cast<ULONG64>(user_va);
            c->ipc_bytes   = drv::kSharedBytes;
            c->client_pid  = pid;
            c->driver_seq  = c->driver_seq + 1;

            g_shared->header_magic = drv::kHeaderMagic;
            g_shared->version      = 1;
            g_shared->cmd_flag     = 0;
            g_shared->resp_flag    = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        user_va = nullptr;
    }
    KeUnstackDetachProcess(&apc);

    if (!user_va) return false;

    g_client_proc    = proc;      // keep the reference — persists until manual-map lives
    g_client_pid     = pid;
    g_client_user_va = reinterpret_cast<ULONG64>(user_va);
    return true;
}

// v6.5 re-pair-on-death: when the paired overlay process exits, its VAD of
// the user-side mapping is torn down automatically by MM — we must NOT call
// MmUnmapLockedPages on it (double-unmap bugcheck). Simpler + safer than
// recycling the MDL: free the MDL and the pool, then let ensure_buffer()
// re-allocate for the next pair. Debug ring loses history, which is fine.
void teardown_client() {
    if (g_client_proc) {
        ObDereferenceObject(g_client_proc);
        g_client_proc = nullptr;
    }
    g_client_pid     = 0;
    g_client_user_va = 0;

    if (g_mdl) {
        IoFreeMdl(g_mdl);
        g_mdl = nullptr;
    }
    if (g_shared) {
        ExFreePoolWithTag(g_shared, kPoolTag);
        g_shared = nullptr;
    }
}

bool try_pair_once() {
    for (ULONG pid = 8; pid < 0x100000; pid += 4) {
        PEPROCESS proc = nullptr;
        NTSTATUS st = STATUS_UNSUCCESSFUL;
        __try {
            st = PsLookupProcessByProcessId(ULongToHandle(pid), &proc);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            continue;
        }
        if (!NT_SUCCESS(st) || !proc) continue;

        // Name-first filter. For every non-SeaOverlay process this bails
        // BEFORE we touch PsGetProcessSectionBaseAddress. That matters:
        // some PPL/minimal processes return garbage bases that crash the
        // subsequent attach path.
        if (should_skip_process(proc, nullptr /* defer base check */)) {
            __try { ObDereferenceObject(proc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            continue;
        }

        PVOID img = nullptr;
        __try {
            img = PsGetProcessSectionBaseAddress(proc);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            img = nullptr;
        }
        if (!img) {
            __try { ObDereferenceObject(proc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            continue;
        }
        // Base sanity recheck now that we have it.
        const ULONG64 imgu = reinterpret_cast<ULONG64>(img);
        if (imgu < 0x10000 || imgu > 0x00007FFFFFFEFFFFULL) {
            __try { ObDereferenceObject(proc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            continue;
        }

        ULONG64 cookie_va = 0;
        __try {
            cookie_va = find_cookie_in_process(proc, img);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            cookie_va = 0;
        }

        if (!cookie_va) {
            __try { ObDereferenceObject(proc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            continue;
        }

        if (!pair_with_process(proc, cookie_va, pid)) {
            __try { ObDereferenceObject(proc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            continue;
        }
        SOTLOG("paired with PID %u\n", pid);
        return true;
    }
    return false;
}

void worker_thread(PVOID) {
    // Settle: give the system a moment before we start attaching across
    // processes. 5s is comfortable headroom — the pair-loop starts up
    // only after KDU's loader has fully returned and anything the mapper
    // touched at IRQL has drained.
    sleep_ms(5000);

    // Outer loop = pair cycle. Service loop exits on client death and we
    // return here to re-pair with the next overlay. No reboot needed for
    // overlay restarts anymore (teardown_client fully frees pool+MDL; the
    // fresh ensure_buffer gives us a clean mapping).
    for (;;) {
        while (!g_client_proc) {
            if (try_pair_once()) break;
            sleep_ms(1000);
        }
        if (!g_client_proc || !g_shared) {
            sleep_ms(1000);
            continue;
        }

        ULONG tick = 0;
        for (;;) {
            if (g_shared->cmd_flag == 1) {
                MemoryBarrier();
                service_one_command();
                MemoryBarrier();
                g_shared->cmd_flag = 0;
                g_shared->resp_flag = 1;
                tick = 0;
            } else {
                sleep_ms(1);
                // Liveness check every ~1s: KeWaitForSingleObject with zero
                // timeout returns SUCCESS when the EPROCESS is signaled
                // (process exited). PASSIVE_LEVEL in a system thread; safe.
                if (++tick >= 1000) {
                    tick = 0;
                    LARGE_INTEGER zero = {};
                    NTSTATUS wst = KeWaitForSingleObject(
                        g_client_proc, Executive, KernelMode, FALSE, &zero);
                    if (wst == STATUS_SUCCESS) {
                        SOTLOG("worker: client PID %u exited, re-pair cycle\n",
                               g_client_pid);
                        teardown_client();
                        break;  // out of service loop, back to pair phase
                    }
                }
            }
        }
    }
}

// Cross-image singleton guard. kdmapper'd drivers are independent images
// without a module-list entry, so a second kdmapper load spawns a second
// worker_thread that races the first on pair-phase pool allocation and
// user-VA mapping — bugcheck territory. A named kernel event in
// \KernelObjects\ outlives this image's own addressing: a second instance
// sees it via ZwOpenEvent and bails before allocating anything.
//
// The name is intentionally generic: no project token, no build id, lives
// outside \BaseNamedObjects\ so user-session enumerators do not surface it.
HANDLE g_instance_lock = nullptr;

NTSTATUS acquire_instance_lock_locked() {
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\KernelObjects\\__Lock_18C7D4A3_F2E6_4A1B");

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        nullptr, nullptr);

    HANDLE probe = nullptr;
    NTSTATUS st = ZwOpenEvent(&probe, EVENT_QUERY_STATE, &oa);
    if (NT_SUCCESS(st)) {
        ZwClose(probe);
        return STATUS_UNSUCCESSFUL;  // another instance is already resident
    }

    st = ZwCreateEvent(&g_instance_lock, EVENT_ALL_ACCESS, &oa,
                       NotificationEvent, FALSE);
    if (!NT_SUCCESS(st)) {
        g_instance_lock = nullptr;
        return st;
    }
    return STATUS_SUCCESS;
}

} // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING reg_path) {
    UNREFERENCED_PARAMETER(driver);
    UNREFERENCED_PARAMETER(reg_path);

    NTSTATUS result = STATUS_UNSUCCESSFUL;

    KeInitializeSpinLock(&g_dbg_lock);

    __try {
        NTSTATUS lock_st = acquire_instance_lock_locked();
        if (!NT_SUCCESS(lock_st)) {
            SOTLOG("DriverEntry: second instance detected (lock=0x%08X) — bailing cleanly\n",
                   lock_st);
            result = lock_st;
            __leave;
        }

        HANDLE th = nullptr;
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
        NTSTATUS st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, &oa, nullptr, nullptr,
                                           worker_thread, nullptr);
        if (!NT_SUCCESS(st)) {
            if (g_instance_lock) { ZwClose(g_instance_lock); g_instance_lock = nullptr; }
            result = st;
            __leave;
        }
        ZwClose(th);
        SOTLOG("DriverEntry: primary instance up, worker thread running\n");
        result = STATUS_SUCCESS;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SOTLOG("DriverEntry: unhandled exception 0x%08X — bailing\n", GetExceptionCode());
        if (g_instance_lock) { ZwClose(g_instance_lock); g_instance_lock = nullptr; }
        result = STATUS_UNSUCCESSFUL;
    }

    return result;
}
