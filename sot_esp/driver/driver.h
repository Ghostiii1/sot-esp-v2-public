#pragma once

#include <ntifs.h>
#include <ntddk.h>

namespace drv {

#define DRV_SECTION_NAME ".pl7q3b"

constexpr ULONG64 kCookieMagic = 0x9D4F7A2E1B3C8650ULL;
constexpr ULONG64 kHeaderMagic = 0x5C7D1E8F3A2B4906ULL;

constexpr ULONG32 kHeaderBytes    = 0x1000;
constexpr ULONG32 kDataBytes      = 0x400000;
constexpr ULONG32 kDbgRingBytes   = 0x10000;   // 64 KB debug ring at end
constexpr ULONG32 kDbgRingOffset  = kHeaderBytes + kDataBytes;
constexpr ULONG32 kSharedBytes    = kHeaderBytes + kDataBytes + kDbgRingBytes;

constexpr ULONG32 SUB_READ        = 2;
constexpr ULONG32 SUB_MODULE      = 3;
constexpr ULONG32 SUB_FIND_PID    = 4;
constexpr ULONG32 SUB_MANUAL_MAP  = 6;

#pragma pack(push, 1)
struct IpcCookie {
    volatile ULONG64 magic;
    volatile ULONG32 version;
    volatile ULONG32 client_pid;
    volatile ULONG64 ipc_user_va;
    volatile ULONG64 ipc_bytes;
    volatile ULONG64 driver_seq;
    UCHAR            _pad[0x1000 - 0x28];
};

struct SharedHeader {
    volatile ULONG64 header_magic;
    volatile ULONG32 version;
    volatile ULONG32 _pad0;
    volatile ULONG32 cmd_flag;
    volatile ULONG32 resp_flag;
    volatile ULONG32 cmd_type;
    volatile LONG    status;
    volatile ULONG32 target_pid;
    volatile ULONG32 req_size;
    volatile ULONG64 req_address;
    volatile ULONG64 resp_module_base;
    volatile ULONG64 resp_module_size;
    volatile WCHAR   req_module_name[128];
    UCHAR            _pad1[kHeaderBytes - 0x040 - 256];
};

// Debug ring at offset kDbgRingOffset, size kDbgRingBytes. Driver appends
// SOTLOG lines, overlay renders them in a HUD panel. Kernel writes directly
// (same pool region overlay has mapped); no attach / copy needed.
struct DbgRing {
    volatile ULONG32 write_pos;   // byte offset into buffer[]
    volatile ULONG32 wrapped;     // 1 once we wrapped at least once
    volatile ULONG32 capacity;    // kDbgRingBytes - 16 (set by driver on first write)
    volatile ULONG32 _rsvd;
    CHAR             buffer[kDbgRingBytes - 16];
};
#pragma pack(pop)

} // namespace drv

extern "C" {
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING reg_path);
}
