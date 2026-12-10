#pragma once
#include <cstdint>
#include <string_view>

// Sea of Thieves - UE4/5 config.

namespace cfg {

// Steam SoT runs a thin launcher called SeaOfThieves.exe (16 chars -> kernel
// truncates to "SeaOfThieves.e"). The launcher bootstraps EAC, spawns the
// real UE binary SoTGame.exe, and then terminates. If we pair with the
// launcher, F9 ends up mapping Dumper-7 into a dying process (STATUS_
// PROCESS_IS_TERMINATING = 0xC000010A). So the overlay prefers SoTGame.exe
// as the primary target and treats the launcher as a fallback that gets
// hot-swapped when the UE binary appears later.
inline constexpr std::wstring_view kImageCandidates[] = {
    L"SoTGame.exe",       // UE4 shipping binary - the real game, keep until exit
    L"SeaOfThieves.exe",  // Steam launcher - pair tentatively if UE not up yet
};
inline constexpr std::wstring_view kImageName = kImageCandidates[0];
// Index of the preferred ("sticky") candidate: once we resolve to this, we
// stop polling for an alternative.
inline constexpr int kPreferredCandidateIndex = 0;

// SoT runs on UE5 (LWC doubles) since the 2023 engine upgrade. The whole
// ESP chain reads via driver (external walker); kernel reads are safe
// even on wrong offsets because mem::plausible() filters garbage pointers.
// If a chain step breaks the F9 HUD names it, and sdk::auto_find_offsets
// brute-forces the GI/LP/PC offsets when the defaults miss.
inline constexpr bool kAssumeUE5 = true;
inline bool           kUE5Doubles = true;    // runtime-switchable via F8 hotkey

inline constexpr std::uint64_t kGWorld     = 0x0;
inline constexpr bool          has_GWorld  = false;    // runtime scan fills

inline constexpr std::uint64_t kGNames     = 0x0;
inline constexpr bool          has_GNames  = false;    // runtime scan fills

// NOT constexpr: scanner (sdk::auto_find_offsets) patches these at runtime.
// Defaults are UE5 stock; SoT custom branch can drift ±0x8-0x20.
inline std::uint32_t kOff_UWorld_OwningGameInstance = 0x180;
inline std::uint32_t kOff_UWorld_PersistentLevel    = 0x30;
inline constexpr bool has_UWorld_Layout             = true;

inline std::uint32_t kOff_GameInstance_LocalPlayers = 0x38;
inline constexpr bool has_GameInstance_Layout       = true;

inline std::uint32_t kOff_LocalPlayer_PlayerController = 0x30;
inline constexpr bool has_LocalPlayer_Layout          = true;

inline std::uint32_t kOff_PC_AcknowledgedPawn        = 0x340;
inline std::uint32_t kOff_PC_PlayerCameraManager     = 0x348;
inline constexpr bool has_PC_Layout                  = true;

// PCM.CameraCachePrivate: UE5 = 0x210 (new struct has extra fields),
// UE4 legacy = 0x1F0. SoT custom branch usually tracks UE5.
inline std::uint32_t kOff_PCM_CameraCachePrivate   = 0x210;
inline std::uint32_t kOff_CameraCache_POV          = 0x10;
inline std::uint32_t kOff_POV_Location             = 0x0;
inline std::uint32_t kOff_POV_Rotation             = 0x18;  // UE5 double FRotator
inline std::uint32_t kOff_POV_FOV                  = 0x30;  // UE5 FOV after rot

// Absolute offsets from actors-scan anchor (PCM-as-pc path). Set by
// detect_pc_via_actors_scan; read_pov uses these when anchor_is_pcm = true.
inline std::uint32_t kOff_POV_Rotation_FromLoc     = 0;
inline std::uint32_t kOff_POV_FOV_FromLoc          = 0;
inline constexpr bool has_PCM_Layout               = true;

inline std::uint32_t kOff_Level_Actors             = 0x98;
inline constexpr bool has_Level_Layout             = true;

inline std::uint32_t kOff_Actor_RootComponent      = 0x1B0;  // UE5 = 0x1B0
inline constexpr std::uint32_t kOff_Object_Name_Index = 0x18;
inline constexpr std::uint32_t kOff_Object_Class     = 0x10;
inline constexpr bool has_Actor_Layout             = true;

inline std::uint32_t kOff_Scene_RelativeLocation   = 0x128;  // UE5 double = 0x128
inline constexpr bool has_Scene_Layout             = true;

inline constexpr std::uint32_t kFName_ChunkSize              = 0x4000;
inline constexpr std::uint32_t kFNamePool_BlockBits          = 16;
inline constexpr std::uint32_t kFNamePool_BlockSize          = 1 << kFNamePool_BlockBits;
inline constexpr std::uint32_t kFNamePool_Stride             = 2;

inline constexpr char     kSectionName[]      = ".pl7q3b";
inline constexpr unsigned long long kCookieMagic = 0x9D4F7A2E1B3C8650ULL;
inline constexpr unsigned long long kHeaderMagic = 0x5C7D1E8F3A2B4906ULL;

inline constexpr unsigned long kSharedHeaderBytes = 0x1000;
inline constexpr unsigned long kSharedDataBytes   = 0x400000;
inline constexpr unsigned long kDbgRingBytes      = 0x10000;   // 64 KB
inline constexpr unsigned long kDbgRingOffset     = kSharedHeaderBytes + kSharedDataBytes;
inline constexpr unsigned long kSharedTotalBytes  = kSharedHeaderBytes + kSharedDataBytes + kDbgRingBytes;

inline constexpr unsigned long SUB_READ        = 2;
inline constexpr unsigned long SUB_MODULE      = 3;
inline constexpr unsigned long SUB_FIND_PID    = 4;
inline constexpr unsigned long SUB_MANUAL_MAP  = 6;

inline constexpr wchar_t kDumper7Path[] =
    L"C:\\Path\\To\\Dumper-7\\x64\\Release\\Dumper-7.dll";  // set to your path

inline constexpr wchar_t kOverlayClassName[] = L"WndCls_m9k2x1qt";
inline constexpr wchar_t kOverlayTitle[]     = L"";

inline constexpr float kMaxDrawDistance = 400000.0f;
inline constexpr float kMinDrawDistance = 50.0f;

struct Signature {
    const char*   pattern;
    std::uint32_t rip_offset;
    const char*   provenance;
};

// GWorld signature candidates for SoT (UE 4.27 custom branch). Scanner tries
// each in order; first hit wins. Add more if none match a future patch.
// rip_offset = byte offset INTO the match where the 4-byte disp32 starts.
inline constexpr Signature kSigs_GWorld[] = {
    // mov [rip+disp], rax; mov rbx, rdi; mov [rip+disp], rbx
    { "48 89 05 ? ? ? ? 48 8B DF 48 89 1D", 3, "[common UE4 pattern A]" },
    // mov [rip+disp], rax; mov rbx, [rsp+??]; add rsp, 20; pop rdi; retn
    { "48 89 05 ? ? ? ? 48 8B 5C 24 ? 48 83 C4 20 5F C3", 3, "[UE4 stock pattern B]" },
    // mov [rip+disp], rax; test rbx, rbx; jz
    { "48 89 05 ? ? ? ? 48 85 DB 74",                    3, "[UE4 pattern C short]" },
    // mov [rip+disp], rax; call sub; test rbx, rbx
    { "48 89 05 ? ? ? ? E8 ? ? ? ? 48 85 DB",            3, "[UE4 pattern D w/ call]" },
    // mov rbx, [rip+disp]; test rbx, rbx; jz
    { "48 8B 1D ? ? ? ? 48 85 DB 74",                    3, "[reader pattern - MOV RBX from GWorld]" },
    // mov rax, [rip+disp]; mov rax, [rax+??]; test rax, rax
    { "48 8B 05 ? ? ? ? 48 8B 88",                       3, "[reader pattern - deref chain]" },
};

// GNames signature candidates (FNamePool). Same idea.
inline constexpr Signature kSigs_GNames[] = {
    // lea rcx, [rip+disp]; call sub; mov rbx, rax; test rax, rax
    { "48 8D 0D ? ? ? ? E8 ? ? ? ? 48 8B D8 48 85 C0", 3, "[UE5 FNamePool lea pattern A]" },
    // lea rcx, [rip+disp]; call init; mov [mem], 1
    { "48 8D 0D ? ? ? ? E8 ? ? ? ? C6 05",             3, "[UE4/5 pattern B]" },
    // mov rcx, [rip+disp]; test rcx, rcx; jz
    { "48 8B 0D ? ? ? ? 48 85 C9 75",                  3, "[reader pattern GNames]" },
    // lea r8, [rip+disp]; call
    { "4C 8D 05 ? ? ? ? E8",                           3, "[LEA r8 pattern]" },
    // lea rdx, [rip+disp]; call init
    { "48 8D 15 ? ? ? ? E8 ? ? ? ? 48 8B",             3, "[LEA rdx GNames init]" },
    // mov rdx, [rip+disp]; call Lookup
    { "48 8B 15 ? ? ? ? 48 85 D2",                     3, "[MOV rdx reader pattern]" },
    // lea rcx, [rip+disp]; call; mov [mem8], 1  (init-once with byte flag)
    { "48 8D 0D ? ? ? ? E8 ? ? ? ? C6 05 ? ? ? ? 01",  3, "[FNamePool one-time init]" },
    // lea rax, [rip+disp]; retn (pool getter inlined)
    { "48 8D 05 ? ? ? ? C3",                           3, "[LEA rax getter retn]" },
    // mov rax, [rip+disp]; cmp [rax+??], ?; je
    { "48 8B 05 ? ? ? ? 80 B8",                        3, "[MOV rax deref cmp]" },
    // lea rcx, [rip+disp]; mov edx, ??; call
    { "48 8D 0D ? ? ? ? BA ? ? ? ? E8",                3, "[LEA rcx MOV edx call]" },
};

// GObjects (FUObjectArray) signature candidates. The external kernel dumper
// walks this array to find UObject instances by class name - lets us resolve
// UWorld/GameInstance/PlayerController offsets structurally without injection.
inline constexpr Signature kSigs_GObjects[] = {
    // mov rax, [rip+disp]; mov rcx, [rax+r8*8]; lea rax, [rcx+rdx*2]
    { "48 8B 05 ? ? ? ? 48 8B 0C C8 48 8D 04 D1",       3, "[UE5 FChunkedFixed common]" },
    // mov rax, [rip+disp]; mov rcx, [rax+rcx*8]; lea rax, [rcx+rdx*2]
    { "48 8B 05 ? ? ? ? 48 8B 0C C1 48 8D 04 D1",       3, "[UE4 FFixed common]" },
    // lea rcx, [rip+disp]; call sub; mov eax, [rcx+N]
    { "48 8D 0D ? ? ? ? E8 ? ? ? ? 8B 05",              3, "[FUObjectArray init pattern]" },
    // mov rdx, [rip+disp]; shr eax, N; movsxd rax, eax
    { "48 8B 15 ? ? ? ? C1 F8",                         3, "[GObjects shift pattern]" },
    // mov rbx, [rip+disp]; mov rax, [rbx+??]
    { "48 8B 1D ? ? ? ? 48 8B",                         3, "[MOV rbx deref pattern]" },
    // lea rcx, [rip+disp]; mov edx, 1; call
    { "48 8D 0D ? ? ? ? BA 01 00 00 00 E8",             3, "[LEA rcx MOV edx 1 call]" },
    // mov rax, [rip+disp]; test rax, rax; je
    { "48 8B 05 ? ? ? ? 48 85 C0 74",                   3, "[MOV rax test je]" },
    // lea rax, [rip+disp]; retn (getter pattern)
    { "48 8D 05 ? ? ? ? 48 89",                         3, "[LEA rax store]" },
    // mov r9, [rip+disp]; shr eax, 10; mov eax, eax
    { "4C 8B 0D ? ? ? ? C1 E8",                         3, "[MOV r9 shr index-decode]" },
    // mov rdi, [rip+disp]; mov eax, [rdi+??]
    { "48 8B 3D ? ? ? ? 8B 47",                         3, "[MOV rdi NumObjects]" },
};

namespace rt_obj {
    inline std::uint64_t gobjects_rva = 0;
    inline bool          has_gobjects = false;
    // Detected via reflection. 0 means "use kOff_* default".
    inline std::uint32_t detected_uworld_gi_off = 0;
    inline std::uint32_t detected_gi_lp_off     = 0;
    inline std::uint32_t detected_lp_pc_off     = 0;
    inline std::uint64_t detected_pc_ptr        = 0;  // heap-found PC bypassing chain
    inline std::uint32_t walked_objects         = 0;
    inline std::uint32_t found_classes          = 0;  // matched known class names
    inline const char*   last_message           = "";
    // actors-scan sets this when detected_pc_ptr is a PCM (no backing PC
    // found). read_pov checks it and skips the pc→pcm deref.
    inline bool          anchor_is_pcm          = false;
    inline int           reflection_hits        = -1;  // -1 = not yet run; 0..9 = patched count
}

namespace rt {
    inline std::uint64_t gworld_rva   = 0;
    inline std::uint64_t gnames_rva   = 0;
    inline bool          has_gworld   = false;
    inline bool          has_gnames   = false;
    inline bool          scanner_ran  = false;
    inline const char*   last_message = "";
}

inline std::uint64_t effective_gworld_rva() {
    if (rt::has_gworld) return rt::gworld_rva;
    return kGWorld;
}

inline std::uint64_t effective_gnames_rva() {
    if (rt::has_gnames) return rt::gnames_rva;
    return kGNames;
}

inline bool effective_has_gworld() { return has_GWorld || rt::has_gworld; }
inline bool effective_has_gnames() { return has_GNames || rt::has_gnames; }

inline bool chain_ready() {
    return effective_has_gworld() &&
           has_UWorld_Layout &&
           has_GameInstance_Layout &&
           has_LocalPlayer_Layout &&
           has_PC_Layout &&
           has_PCM_Layout &&
           has_Level_Layout &&
           has_Actor_Layout &&
           has_Scene_Layout;
}

} // namespace cfg
