#pragma once

#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <optional>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "config.hpp"
#include "memory.hpp"

namespace sdk {

struct FVector {
    double x = 0, y = 0, z = 0;
    bool finite() const {
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
    }
};

struct FRotator {
    double pitch = 0, yaw = 0, roll = 0;
};

inline bool read_vector(std::uint64_t addr, FVector& out) {
    if (!mem::plausible(addr)) return false;
    if (cfg::kUE5Doubles) {
        struct V { double x, y, z; } v{};
        if (!mem::read(addr, v)) return false;
        out.x = v.x; out.y = v.y; out.z = v.z;
    } else {
        struct V { float x, y, z; } v{};
        if (!mem::read(addr, v)) return false;
        out.x = v.x; out.y = v.y; out.z = v.z;
    }
    if (!out.finite()) return false;
    if (std::fabs(out.x) > 1e8 || std::fabs(out.y) > 1e8 || std::fabs(out.z) > 1e8) return false;
    return true;
}

inline bool read_rotator(std::uint64_t addr, FRotator& out) {
    if (!mem::plausible(addr)) return false;
    if (cfg::kUE5Doubles) {
        struct R { double p, y, r; } v{};
        if (!mem::read(addr, v)) return false;
        out.pitch = v.p; out.yaw = v.y; out.roll = v.r;
    } else {
        struct R { float p, y, r; } v{};
        if (!mem::read(addr, v)) return false;
        out.pitch = v.p; out.yaw = v.y; out.roll = v.r;
    }
    return std::isfinite(out.pitch) && std::isfinite(out.yaw) && std::isfinite(out.roll);
}

inline std::size_t vector_size() { return cfg::kUE5Doubles ? 24 : 12; }

// FName — only works when has_GNames + a resolved GNames pointer. Returns
// empty when unavailable; the ESP uses a placeholder label in that case.
struct FName {
    std::uint32_t comparison_index = 0;
    std::uint32_t number = 0;
};

inline std::string read_fname_ue5(std::uint64_t gnames, FName name) {
    if (gnames == 0) return {};
    const std::uint32_t block = name.comparison_index >> cfg::kFNamePool_BlockBits;
    const std::uint32_t offset = (name.comparison_index & (cfg::kFNamePool_BlockSize - 1)) * cfg::kFNamePool_Stride;
    std::uint64_t blocks_array = gnames + 0x10; // Blocks[] starts at +0x10 (UE5 stable)
    std::uint64_t block_ptr = 0;
    if (!mem::read(blocks_array + block * 8, block_ptr)) return {};
    if (!mem::plausible(block_ptr)) return {};
    std::uint64_t entry_ptr = block_ptr + offset;

    std::uint16_t header = 0;
    if (!mem::read(entry_ptr, header)) return {};
    const std::uint32_t len = header >> 6;
    if (len == 0 || len > 1024) return {};
    const bool wide = (header & 1) != 0;

    if (wide) {
        std::wstring w(len, L'\0');
        if (!mem::read_bytes(entry_ptr + 2, w.data(), len * 2)) return {};
        std::string out; out.reserve(len);
        for (wchar_t c : w) out.push_back(static_cast<char>(c & 0xFF));
        return out;
    }
    std::string s(len, '\0');
    if (!mem::read_bytes(entry_ptr + 2, s.data(), len)) return {};
    return s;
}

inline std::string read_fname_ue4(std::uint64_t gnames, FName name) {
    if (gnames == 0) return {};
    const std::uint32_t chunk_idx = name.comparison_index / cfg::kFName_ChunkSize;
    const std::uint32_t entry_idx = name.comparison_index % cfg::kFName_ChunkSize;
    std::uint64_t chunk_ptr = 0;
    if (!mem::read(gnames + chunk_idx * 8 + 0, chunk_ptr)) return {};
    if (!mem::plausible(chunk_ptr)) return {};
    std::uint64_t entry_ptr = 0;
    if (!mem::read(chunk_ptr + entry_idx * 8, entry_ptr)) return {};
    if (!mem::plausible(entry_ptr)) return {};
    char buf[128]{};
    if (!mem::read_bytes(entry_ptr + 0x10, buf, 127)) return {};
    buf[127] = '\0';
    return std::string(buf);
}

inline std::string object_name(std::uint64_t gnames_addr, std::uint64_t uobject) {
    if (!cfg::effective_has_gnames() || gnames_addr == 0 || !mem::plausible(uobject)) return {};
    FName n{};
    if (!mem::read(uobject + cfg::kOff_Object_Name_Index, n)) return {};

    // UE5: GNames is often an INLINE FNamePool (static struct), NOT a ptr-to-pool.
    // UE4: GNames is a POINTER to TNameEntryArray.
    // Try both — whichever gives a non-empty name wins. SoT's custom branch
    // has flipped between the two across patches.
    if (cfg::kAssumeUE5) {
        // Try direct (inline FNamePool) first — most common on UE5.
        std::string s = read_fname_ue5(gnames_addr, n);
        if (!s.empty()) return s;
        // Fallback: treat as pointer-to-pool (older UE5 layout).
        std::uint64_t gnames_deref = 0;
        if (mem::read(gnames_addr, gnames_deref) && mem::plausible(gnames_deref)) {
            s = read_fname_ue5(gnames_deref, n);
            if (!s.empty()) return s;
        }
        return {};
    }
    std::uint64_t gnames = 0;
    if (!mem::read(gnames_addr, gnames)) return {};
    if (!mem::plausible(gnames)) return {};
    return read_fname_ue4(gnames, n);
}

// -- UE actor-chain walk ----------------------------------------------------

inline std::uint64_t resolve_gworld(std::uint64_t image_base) {
    if (!cfg::effective_has_gworld() || image_base == 0) return 0;
    std::uint64_t gw = 0;
    if (!mem::read(image_base + cfg::effective_gworld_rva(), gw)) return 0;
    return mem::plausible(gw) ? gw : 0;
}

inline std::uint64_t resolve_gnames_ptr(std::uint64_t image_base) {
    if (!cfg::effective_has_gnames() || image_base == 0) return 0;
    return image_base + cfg::effective_gnames_rva();
}

inline bool looks_like_fnamepool(std::uint64_t addr) {
    std::uint64_t q0 = 0, q10 = 0;
    if (!mem::read(addr,        q0))  return false;
    if (!mem::read(addr + 0x10, q10)) return false;

    auto looks_utf16 = [](std::uint64_t q) {
        int zeros = 0, ascii = 0;
        for (int i = 0; i < 8; ++i) {
            const std::uint8_t b = static_cast<std::uint8_t>(q >> (i * 8));
            if (i & 1) { if (b == 0) ++zeros; }
            else       { if (b >= 0x20 && b < 0x7F) ++ascii; }
        }
        return zeros >= 3 && ascii >= 3;
    };
    if (looks_utf16(q0))  return false;
    if (looks_utf16(q10)) return false;
    if (!mem::plausible(q10)) return false;
    return true;
}

inline bool looks_like_fuobjectarray(std::uint64_t module_base,
                                     std::uint64_t module_size,
                                     std::uint64_t addr) {
    // Objects* MUST point to heap (user-process heap lives below ~0x7FF0_0000_0000).
    // Loaded DLL text sections live at 0x7FF8_xxxx_xxxx and up on Win10/11, so
    // a plausible pointer that lands there is code, not heap. Also reject any
    // landing inside the SoT image itself.
    constexpr std::uint64_t kDllZoneStart = 0x00007FF000000000ULL;

    std::uint64_t p0 = 0, p10 = 0;
    std::int32_t  n_1c = 0, n_24 = 0;
    if (!mem::read(addr + 0x00, p0))  return false;
    if (!mem::read(addr + 0x10, p10)) return false;
    (void)mem::read(addr + 0x1C, n_1c);
    (void)mem::read(addr + 0x24, n_24);

    auto in_image = [&](std::uint64_t p) {
        return module_size != 0 && p >= module_base && p < module_base + module_size;
    };
    auto is_heap = [&](std::uint64_t p) {
        return mem::plausible(p) && p < kDllZoneStart && !in_image(p);
    };

    // Either slot can hold Objects*, but at least ONE must look like heap.
    if (!is_heap(p0) && !is_heap(p10)) return false;

    // NumElements: SoT carries hundreds of thousands of UObjects. A count under
    // 10k is suspicious (often a code-byte interpretation like 0x7FFC=32764).
    const bool n_sane = (n_1c > 10'000 && n_1c < 10'000'000) ||
                        (n_24 > 10'000 && n_24 < 10'000'000);
    if (!n_sane) return false;
    return true;
}

struct ResolveReport {
    bool          gworld_hit = false;
    bool          gnames_hit = false;
    std::uint64_t gworld_rva = 0;
    std::uint64_t gnames_rva = 0;
    const char*   message    = "";
};

inline ResolveReport resolve_offsets(std::uint64_t module_base, std::uint64_t module_size) {
    ResolveReport r{};
    cfg::rt::scanner_ran = true;

    // Iterate GWorld candidates. For each hit, deref and sanity-check: a real
    // GWorld points to a UWorld struct whose +0x30 (PersistentLevel) is also
    // a plausible pointer. False-positive sigs usually fail this check.
    for (const auto& sig : cfg::kSigs_GWorld) {
        if (!sig.pattern || !*sig.pattern) continue;
        const std::uint64_t hit = mem::kernel_pattern_scan(
            module_base, module_size, sig.pattern);
        if (!hit) continue;
        const std::uint64_t target = mem::decode_rip_relative(
            module_base, module_size, hit, sig.rip_offset);
        if (!target) continue;

        // Quick validation: read GWorld, check it's a plausible pointer,
        // and that UWorld+0x30 (PersistentLevel - very stable offset across
        // UE4/5 point releases) is also plausible.
        std::uint64_t gw = 0;
        if (!mem::read(module_base + target, gw)) continue;
        if (!mem::plausible(gw)) continue;
        std::uint64_t persistent_level = 0;
        if (!mem::read(gw + 0x30, persistent_level)) continue;
        if (!mem::plausible(persistent_level)) continue;

        cfg::rt::gworld_rva = target;
        cfg::rt::has_gworld = true;
        r.gworld_hit = true;
        r.gworld_rva = target;
        break;
    }

    // Same for GNames - with structural validator that rejects string-literal
    // landings (the /Script/CoherentUIGTPlugin bug).
    for (const auto& sig : cfg::kSigs_GNames) {
        if (!sig.pattern || !*sig.pattern) continue;
        const std::uint64_t hit = mem::kernel_pattern_scan(
            module_base, module_size, sig.pattern);
        if (!hit) continue;
        const std::uint64_t target = mem::decode_rip_relative(
            module_base, module_size, hit, sig.rip_offset);
        if (!target) continue;
        if (!looks_like_fnamepool(module_base + target)) continue;
        cfg::rt::gnames_rva = target;
        cfg::rt::has_gnames = true;
        r.gnames_hit = true;
        r.gnames_rva = target;
        break;
    }

    if (!r.gworld_hit) {
        r.message = "GWorld: kein sig-kandidat trifft - SoT patch hat layout geaendert, neue sigs noetig.";
    } else if (!r.gnames_hit) {
        r.message = "GNames: kein sig-kandidat trifft - FName-aufloesung disabled (ESP ohne namen).";
    }
    cfg::rt::last_message = r.message;
    return r;
}

// Brute-force scanner for UE chain offsets. SoT uses a custom UE 4.27 branch
// so GI/LP/PC offsets drift from stock UE. Scanner iterates plausible offset
// windows, validates each candidate by checking the next chain link is also
// plausible, and patches cfg::kOff_* in place when it finds a self-consistent
// chain. Report filled with what was found so F9 can print it.

struct ChainScanResult {
    bool          hit = false;
    std::uint32_t gi_off  = 0;
    std::uint32_t lp_arr_off = 0;
    std::uint32_t lp_pc_off  = 0;
    std::uint64_t gi_ptr  = 0;
    std::uint64_t lp_ptr  = 0;
    std::uint64_t pc_ptr  = 0;
    std::uint32_t checked = 0;
};

// Checks if a UObject* pointer is likely real: deref it, read vtable (first
// qword), confirm vtable address falls inside the module's code range. Real
// UObject vtables always live in the game binary.
inline bool looks_like_uobject(std::uint64_t ptr,
                               std::uint64_t module_base,
                               std::uint64_t module_size)
{
    if (!mem::plausible(ptr)) return false;
    std::uint64_t vtable = 0;
    if (!mem::read(ptr, vtable)) return false;
    if (vtable < module_base) return false;
    if (vtable >= module_base + module_size) return false;
    return true;
}

inline ChainScanResult auto_find_offsets(std::uint64_t uworld) {
    ChainScanResult r{};
    if (!mem::plausible(uworld)) return r;

    // UObject header occupies 0x00..0x28 (vtable/flags/index/class/name/outer),
    // so no real subclass field lives below 0x28. Starting lower only produces
    // false positives — the earlier pc=0x8 commit was exactly that.
    constexpr std::uint32_t kGiMin  = 0x080, kGiMax = 0x400;
    constexpr std::uint32_t kLpMin  = 0x28,  kLpMax = 0x0C0;
    constexpr std::uint32_t kPcMin  = 0x28,  kPcMax = 0x0A0;
    constexpr std::uint32_t kPcmMin = 0x330, kPcmMax = 0x3C0;

    // Need module bounds to prove chain pointers are real UObjects (vtables
    // live in the game binary's code section, never on the heap).
    std::uint64_t mod_base = 0, mod_size = 0;
    if (auto mi = mem::io().module_base(cfg::kImageName)) {
        mod_base = mi->base;
        mod_size = mi->size;
    }
    auto has_module_vtable = [&](std::uint64_t obj) {
        if (mod_base == 0) return true;  // can't check, trust
        std::uint64_t vt = 0;
        if (!mem::read(obj, vt)) return false;
        return vt >= mod_base && vt < mod_base + mod_size;
    };

    // Only a candidate that produces a plausible POV read (fov 10..170,
    // location finite and in SoT world range) is committed. Small-offset
    // false positives like gi=0x88 lp=0x68 pc=0x10 fail this and the global
    // cfg offsets stay at their defaults.
    for (std::uint32_t gi_off = kGiMin; gi_off <= kGiMax; gi_off += 8) {
        std::uint64_t gi = 0;
        if (!mem::read(uworld + gi_off, gi)) continue;
        if (!mem::plausible(gi)) continue;
        if (!has_module_vtable(gi)) continue;  // GI must be a real UObject

        for (std::uint32_t lp_off = kLpMin; lp_off <= kLpMax; lp_off += 8) {
            std::uint64_t lp_arr = 0;
            if (!mem::read(gi + lp_off, lp_arr)) continue;
            if (!mem::plausible(lp_arr)) continue;

            std::uint64_t lp = 0;
            if (!mem::read(lp_arr, lp)) continue;
            if (!mem::plausible(lp)) continue;
            if (!has_module_vtable(lp)) continue;  // LocalPlayer must be a UObject

            for (std::uint32_t pc_off = kPcMin; pc_off <= kPcMax; pc_off += 8) {
                ++r.checked;
                std::uint64_t pc = 0;
                if (!mem::read(lp + pc_off, pc)) continue;
                if (!mem::plausible(pc)) continue;
                if (!has_module_vtable(pc)) continue;  // PC must be a UObject

                for (std::uint32_t pcm_off = kPcmMin; pcm_off <= kPcmMax; pcm_off += 8) {
                    std::uint64_t pcm = 0;
                    if (!mem::read(pc + pcm_off, pcm)) continue;
                    if (!mem::plausible(pcm)) continue;
                    if (!has_module_vtable(pcm)) continue;  // PCM too

                    // HARD validation: location vector lives inside the camera
                    // cache. Try BOTH possible layouts (UE4 floats, UE5 doubles)
                    // + a few plausible PCM.CameraCache offsets since SoT's
                    // custom branch may differ from UE5 default 0x210.
                    const std::uint64_t cc_base = pcm + cfg::kOff_PCM_CameraCachePrivate;
                    bool loc_ok = false;
                    for (std::uint32_t cc_off : {0x0u, 0x10u, 0x18u, 0x20u}) {
                        const std::uint64_t pov_loc = cc_base + cc_off;
                        // UE5 double layout
                        double d_loc[3] = {0,0,0};
                        if (mem::read(pov_loc, d_loc)) {
                            bool ok = true;
                            int nonzero = 0;
                            for (int i = 0; i < 3; ++i) {
                                if (!std::isfinite(d_loc[i])) { ok = false; break; }
                                if (d_loc[i] != 0.0) {
                                    ++nonzero;
                                    const double a = d_loc[i] < 0 ? -d_loc[i] : d_loc[i];
                                    if (a < 1.0 || a > 1.0e7) { ok = false; break; }
                                }
                            }
                            if (ok && nonzero >= 2) { loc_ok = true; break; }
                        }
                        // UE4 float layout
                        float f_loc[3] = {0,0,0};
                        if (mem::read(pov_loc, f_loc)) {
                            bool ok = true;
                            int nonzero = 0;
                            for (int i = 0; i < 3; ++i) {
                                if (!std::isfinite(f_loc[i])) { ok = false; break; }
                                if (f_loc[i] != 0.0f) {
                                    ++nonzero;
                                    const float a = f_loc[i] < 0 ? -f_loc[i] : f_loc[i];
                                    if (a < 1.0f || a > 1.0e7f) { ok = false; break; }
                                }
                            }
                            if (ok && nonzero >= 2) { loc_ok = true; break; }
                        }
                    }
                    if (!loc_ok) continue;

                    // OPTIONAL FOV probe: not required for commit, but if we
                    // find a plausible FOV float, remember where so read_pov
                    // can use it. If not found, read_pov falls back to 90°
                    // (defined constant) and chain_ok still gets set — we
                    // don't want to throw away a chain that reads location
                    // just because the FOV lives somewhere unexpected.
                    std::uint32_t good_cc = cfg::kOff_CameraCache_POV;
                    std::uint32_t good_fov = cfg::kOff_POV_FOV;
                    for (std::uint32_t cc_off : {0x0u, 0x10u, 0x18u, 0x20u}) {
                        for (std::uint32_t fov_off : {0x30u, 0x18u, 0x28u, 0x40u, 0x44u}) {
                            float f = 0.0f;
                            if (!mem::read(cc_base + cc_off + fov_off, f)) continue;
                            if (!std::isfinite(f) || f < 10.0f || f > 170.0f) continue;
                            good_cc = cc_off;
                            good_fov = fov_off;
                            goto fov_done;
                        }
                    }
                    fov_done:

                    // All validation passed — commit this offset set.
                    cfg::kOff_UWorld_OwningGameInstance    = gi_off;
                    cfg::kOff_GameInstance_LocalPlayers    = lp_off;
                    cfg::kOff_LocalPlayer_PlayerController = pc_off;
                    cfg::kOff_PC_PlayerCameraManager       = pcm_off;
                    cfg::kOff_CameraCache_POV              = good_cc;
                    cfg::kOff_POV_FOV                      = good_fov;

                    r.hit = true;
                    r.gi_off     = gi_off;
                    r.lp_arr_off = lp_off;
                    r.lp_pc_off  = pc_off;
                    r.gi_ptr = gi; r.lp_ptr = lp; r.pc_ptr = pc;
                    return r;
                }
            }
        }
    }
    // No candidate validated. Leave defaults intact.
    return r;
}

// =============================================================================
// EXTERNAL KERNEL DUMPER (Alternative 2 from HANDOVER)
// =============================================================================
// Resolves GObjects sig, walks the FUObjectArray, reads each UObject's class
// name via FName -> FNamePool lookup, and detects UWorld/PlayerController
// instances directly. No injection, no DLL in SoTGame - all reads via driver.
// Finds GI/LP/PC chain offsets by cross-referencing GWorld with heap-found
// PC and walking back through the UObject tree.

struct GObjectsLayout {
    // FUObjectArray + TUObjectArray/FChunkedFixedUObjectArray combined
    std::uint32_t objects_ptr_off   = 0x10;   // FUObjectArray.Objects base
    std::uint32_t max_elements_off  = 0x14;   // Objects.MaxElements
    std::uint32_t num_elements_off  = 0x14;   // Objects.NumElements (UE4)
    std::uint32_t chunk_size_bytes  = 24;     // FUObjectItem = 24 bytes UE5
    std::uint32_t items_per_chunk   = 64 * 1024;
    bool          is_chunked        = true;   // UE5 = chunked, UE4 = flat
};

inline GObjectsLayout gobj_layout() {
    GObjectsLayout l;
    // UE5 defaults, adjust runtime if detected
    l.objects_ptr_off = 0x10;
    l.chunk_size_bytes = 24;
    l.items_per_chunk = 64 * 1024;
    l.is_chunked = cfg::kAssumeUE5;
    return l;
}

// In-buffer variant of looks_like_fuobjectarray for the brute scanner.
// Avoids a driver read per 8-byte position; it reads 1 MB chunks and then
// validates each candidate purely against the local buffer.
inline bool looks_like_fuobjectarray_inline(std::uint64_t module_base,
                                            std::uint64_t module_size,
                                            const std::uint8_t* buf) {
    constexpr std::uint64_t kDllZoneStart = 0x00007FF000000000ULL;
    std::uint64_t p0 = 0, p10 = 0;
    std::int32_t  n_1c = 0, n_24 = 0;
    std::memcpy(&p0,   buf + 0x00, 8);
    std::memcpy(&p10,  buf + 0x10, 8);
    std::memcpy(&n_1c, buf + 0x1C, 4);
    std::memcpy(&n_24, buf + 0x24, 4);

    auto in_image = [&](std::uint64_t p) {
        return module_size != 0 && p >= module_base && p < module_base + module_size;
    };
    auto is_heap = [&](std::uint64_t p) {
        return mem::plausible(p) && p < kDllZoneStart && !in_image(p);
    };
    if (!is_heap(p0) && !is_heap(p10)) return false;
    const bool n_sane = (n_1c > 10'000 && n_1c < 10'000'000) ||
                        (n_24 > 10'000 && n_24 < 10'000'000);
    return n_sane;
}

// Brute scan the module image for an FUObjectArray struct. This is the root
// fix: when none of the 10 pattern signatures match this SoT patch, we walk
// the entire module 8-byte-aligned and let the structural validator find it.
// Reads 1 MB chunks (~195 driver reads for a 195 MB image) -> seconds, not
// minutes. Returns true iff a plausible FUObjectArray was found AND the
// pointer at Objects actually dereferences to another plausible heap pointer
// (double-deref check prevents random data that happens to pass the first filter).
inline bool bruteforce_gobjects_rva(std::uint64_t module_base,
                                    std::uint64_t module_size) {
    // Cooldown: the brute scan is ~195 driver reads and freezes the overlay
    // for 2-10 seconds. If it just failed, don't retry for 60s - the caller
    // was spinning on it 3x per second, which is what caused the HUD hang.
    static std::uint64_t s_last_try_tick = 0;
    const std::uint64_t now = GetTickCount64();
    if (s_last_try_tick != 0 && (now - s_last_try_tick) < 60000) return false;
    s_last_try_tick = now;

    constexpr std::uint32_t kChunk      = 1u * 1024u * 1024u;
    constexpr std::uint32_t kStructSize = 0x40;
    if (module_size <= kChunk) return false;

    std::vector<std::uint8_t> buf(kChunk + kStructSize, 0);

    for (std::uint64_t off = 0; off < module_size; off += kChunk) {
        std::uint64_t want = kChunk + kStructSize;
        if (off + want > module_size) want = module_size - off;
        if (want < kStructSize) break;

        if (!mem::io().read_raw(module_base + off, buf.data(),
                                static_cast<std::uint32_t>(want))) continue;

        const std::uint64_t scan_until = want - kStructSize;
        for (std::uint64_t i = 0; i <= scan_until; i += 8) {
            if (!looks_like_fuobjectarray_inline(module_base, module_size,
                                                 buf.data() + i)) continue;

            // Double-deref check: the candidate's Objects ptr (at +0x00 or
            // +0x10, whichever is heap) must itself point to something whose
            // first qword is a plausible heap pointer (the first chunk/entry).
            std::uint64_t p0 = 0, p10 = 0;
            std::memcpy(&p0,  buf.data() + i + 0x00, 8);
            std::memcpy(&p10, buf.data() + i + 0x10, 8);
            std::uint64_t objects_ptr = 0;
            if (mem::plausible(p0)  && p0  < 0x00007FF000000000ULL) objects_ptr = p0;
            else if (mem::plausible(p10) && p10 < 0x00007FF000000000ULL) objects_ptr = p10;
            if (!objects_ptr) continue;

            std::uint64_t first_entry = 0;
            if (!mem::read(objects_ptr, first_entry)) continue;
            if (!mem::plausible(first_entry)) continue;

            cfg::rt_obj::gobjects_rva = off + i;
            cfg::rt_obj::has_gobjects = true;
            return true;
        }
    }
    return false;
}

// Try each GObjects signature, pick the first whose landing structurally
// looks like an FUObjectArray (not executable code, not a string literal).
// If no signature's landing passes the validator, fall through to a brute
// scan of the module image - that's the root fix for the SoT custom-branch
// case where none of the stock UE patterns hit the real global.
inline bool resolve_gobjects_rva(std::uint64_t module_base, std::uint64_t module_size) {
    for (const auto& sig : cfg::kSigs_GObjects) {
        if (!sig.pattern || !*sig.pattern) continue;
        std::uint64_t hit = mem::kernel_pattern_scan(module_base, module_size, sig.pattern);
        if (!hit) continue;
        std::uint64_t target = mem::decode_rip_relative(module_base, module_size, hit, sig.rip_offset);
        if (!target) continue;
        if (!looks_like_fuobjectarray(module_base, module_size, module_base + target)) continue;

        cfg::rt_obj::gobjects_rva = target;
        cfg::rt_obj::has_gobjects = true;
        return true;
    }
    // No sig landed structurally - brute scan the image.
    return bruteforce_gobjects_rva(module_base, module_size);
}

// Read the UObject* at a given index. UE5 chunked layout:
//   FUObjectItem** Objects = module_base[gobjects_rva + objects_ptr_off]
//   chunk_ptr  = Objects[index / items_per_chunk]
//   item       = chunk_ptr + (index % items_per_chunk) * chunk_size_bytes
//   uobject    = *item
inline std::uint64_t read_uobject_by_index(std::uint64_t module_base, std::int32_t index) {
    if (index < 0 || !cfg::rt_obj::has_gobjects) return 0;
    const auto l = gobj_layout();
    std::uint64_t objects_base = 0;
    if (!mem::read(module_base + cfg::rt_obj::gobjects_rva + l.objects_ptr_off,
                   objects_base)) return 0;
    if (!mem::plausible(objects_base)) return 0;

    std::uint64_t item_addr = 0;
    if (l.is_chunked) {
        const std::uint32_t chunk_idx = static_cast<std::uint32_t>(index) / l.items_per_chunk;
        const std::uint32_t slot_idx  = static_cast<std::uint32_t>(index) % l.items_per_chunk;
        std::uint64_t chunk_ptr = 0;
        if (!mem::read(objects_base + chunk_idx * 8, chunk_ptr)) return 0;
        if (!mem::plausible(chunk_ptr)) return 0;
        item_addr = chunk_ptr + slot_idx * l.chunk_size_bytes;
    } else {
        item_addr = objects_base + static_cast<std::uint32_t>(index) * l.chunk_size_bytes;
    }
    std::uint64_t uobject = 0;
    if (!mem::read(item_addr, uobject)) return 0;
    return uobject;
}

inline std::int32_t gobjects_num_elements(std::uint64_t module_base) {
    if (!cfg::rt_obj::has_gobjects) return 0;
    std::int32_t n = 0;
    if (!mem::read(module_base + cfg::rt_obj::gobjects_rva + 0x24, n)) return 0;
    if (n < 0 || n > 10'000'000) return 0;
    return n;
}

// Read a UObject's class name (via its class's FName). Returns empty if
// GNames isn't resolved or lookup fails.
inline std::string uobject_class_name(std::uint64_t uobject, std::uint64_t gnames_addr) {
    if (!mem::plausible(uobject) || gnames_addr == 0) return {};
    std::uint64_t cls = 0;
    if (!mem::read(uobject + cfg::kOff_Object_Class, cls)) return {};
    if (!mem::plausible(cls)) return {};
    return object_name(gnames_addr, cls);
}

// Walk GObjects, find the FIRST instance whose class name contains `substr`.
// Default 8000 objects ~= 16-40 seconds of driver reads. PlayerController
// usually sits in the first few thousand after world load.
inline std::uint64_t find_object_by_class_substr(std::uint64_t module_base,
                                                 std::uint64_t gnames_addr,
                                                 const char*   substr,
                                                 std::int32_t  max_to_check = 3000)
{
    if (!cfg::rt_obj::has_gobjects || !substr || !*substr) return 0;
    if (gnames_addr == 0) return 0;
    const std::int32_t n = gobjects_num_elements(module_base);
    if (n == 0) return 0;
    const std::int32_t limit = (n < max_to_check) ? n : max_to_check;

    for (std::int32_t i = 0; i < limit; ++i) {
        std::uint64_t obj = read_uobject_by_index(module_base, i);
        if (!mem::plausible(obj)) continue;
        std::string cname = uobject_class_name(obj, gnames_addr);
        ++cfg::rt_obj::walked_objects;
        if (cname.empty()) continue;
        if (cname.find(substr) != std::string::npos) {
            ++cfg::rt_obj::found_classes;
            return obj;
        }
    }
    return 0;
}

// =============================================================================
// REFLECTION-BASED FIELD-OFFSET DUMPER
// =============================================================================
// Walks GObjects for each target UClass by exact name match (e.g. "World",
// "PlayerController"), then walks its property/field linked list reading
// Offset_Internal for each named field. Patches cfg::kOff_* with the actual
// values the running game uses — no blind guessing, no DLL injection.
//
// Tries three plausible layouts per iteration (UE5 FField ChildProperties,
// UE5 UField Children, UE4 UField Children) so it works on either engine
// variant without a compile-time switch.
struct ReflectionTarget {
    const char*   class_name;
    const char*   field_name;
    std::uint32_t* out_offset;
};
struct ReflectionLayout {
    std::uint32_t struct_children_off;  // UStruct → first field in chain
    std::uint32_t field_next_off;       // FField/UField → Next
    std::uint32_t field_name_off;       // FField/UField → NamePrivate(FName)
    std::uint32_t prop_offset_off;      // FProperty/UProperty → Offset_Internal
};
inline constexpr ReflectionLayout kLayouts[] = {
    { 0x50, 0x20, 0x28, 0x4C },  // UE5 UStruct.ChildProperties → FField/FProperty
    { 0x48, 0x28, 0x18, 0x44 },  // UE5 UStruct.Children → UField/UProperty (legacy)
    { 0x38, 0x28, 0x18, 0x44 },  // UE4 UStruct.Children → UField/UProperty
};

// Read a UObject's name string by looking up its NamePrivate via FName.
inline std::string read_uobject_name(std::uint64_t obj, std::uint64_t gnames_addr) {
    return object_name(gnames_addr, obj);
}

// Given a UClass* and a layout guess, walk the field chain looking for a
// field whose name matches `field_name`. Returns Offset_Internal on hit, 0
// on miss. Caps at 1024 fields to avoid infinite loops on bad layout guess.
inline std::uint32_t walk_fields_for_offset(std::uint64_t class_obj,
                                             std::uint64_t gnames_addr,
                                             const char* field_name,
                                             const ReflectionLayout& ly)
{
    std::uint64_t field = 0;
    if (!mem::read(class_obj + ly.struct_children_off, field)) return 0;
    for (int iter = 0; iter < 1024 && mem::plausible(field); ++iter) {
        FName fn{};
        if (mem::read(field + ly.field_name_off, fn)) {
            std::uint64_t gnames = 0;
            if (mem::read(gnames_addr, gnames) && mem::plausible(gnames)) {
                std::string fname = cfg::kAssumeUE5
                    ? read_fname_ue5(gnames, fn)
                    : read_fname_ue4(gnames, fn);
                if (fname == field_name) {
                    std::uint32_t off = 0;
                    if (mem::read(field + ly.prop_offset_off, off)
                        && off > 0 && off < 0x10000) {
                        return off;
                    }
                }
            }
        }
        std::uint64_t next = 0;
        if (!mem::read(field + ly.field_next_off, next)) return 0;
        field = next;
    }
    return 0;
}

// Main entry: dump all configured field offsets from UE reflection data.
// Returns how many offsets were successfully patched.
inline int reflection_dump_offsets(std::uint64_t module_base,
                                    std::uint64_t module_size,
                                    std::uint64_t gnames_addr)
{
    // Distinct sentinels so HUD tells us WHERE this failed, not just that it did.
    // -10 = gnames missing, -11 = gobjects missing, -12 = empty gobjects array.
    if (!cfg::rt::has_gnames || gnames_addr == 0) return -10;
    if (!cfg::rt_obj::has_gobjects) {
        if (!resolve_gobjects_rva(module_base, module_size)) return -11;
    }

    // Open diag log — fallback chain. AV (Norton) may block writes from an
    // unsigned exe to TEMP. Try C:\ roots first (admin-writable), then TEMP,
    // then next to the exe itself.
    const char* candidates[] = {
        "C:\\sot_reflection.log",
        "C:\\ProgramData\\sot_reflection.log",
        "C:\\Users\\Public\\sot_reflection.log",
        nullptr
    };
    char log_path[MAX_PATH]{};
    HANDLE log = INVALID_HANDLE_VALUE;
    for (const char** p = candidates; *p; ++p) {
        log = CreateFileA(*p, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log != INVALID_HANDLE_VALUE) {
            strncpy_s(log_path, MAX_PATH, *p, _TRUNCATE);
            break;
        }
    }
    if (log == INVALID_HANDLE_VALUE) {
        // Last resort: TEMP
        GetTempPathA(MAX_PATH, log_path);
        strncat_s(log_path, MAX_PATH, "sot_reflection.log", _TRUNCATE);
        log = CreateFileA(log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    // Report final log path via OutputDebugString too (DebugView can read).
    {
        char dbg[MAX_PATH + 64]{};
        _snprintf_s(dbg, _TRUNCATE, "sot_reflection log path: %s (handle=%p)",
                    log_path, (void*)log);
        OutputDebugStringA(dbg);
    }
    auto log_line = [&](const char* s) {
        if (log == INVALID_HANDLE_VALUE) return;
        DWORD w = 0;
        WriteFile(log, s, (DWORD)strlen(s), &w, nullptr);
        WriteFile(log, "\r\n", 2, &w, nullptr);
    };
    auto hex_dump = [&](std::uint64_t addr, int bytes, const char* label) {
        std::uint8_t buf[0x100]{};
        if (bytes > (int)sizeof(buf)) bytes = sizeof(buf);
        char hdr[128]{};
        _snprintf_s(hdr, _TRUNCATE, "=== HEX %s @ 0x%llx (%d bytes) ===",
                    label, (unsigned long long)addr, bytes);
        log_line(hdr);
        if (!mem::read_bytes(addr, buf, bytes)) {
            log_line("  READ FAILED");
            return;
        }
        for (int row = 0; row < bytes; row += 16) {
            char line[128]{};
            int hp = _snprintf_s(line, _TRUNCATE, "  +0x%02X  ", row);
            for (int b = 0; b < 16 && row + b < bytes; ++b) {
                hp += _snprintf_s(line + hp, sizeof(line) - hp, _TRUNCATE,
                                  "%02X ", buf[row + b]);
            }
            log_line(line);
        }
    };
    {
        char hdr[160]{};
        _snprintf_s(hdr, _TRUNCATE,
                    "=== sot_reflection: base=0x%llx size=0x%llx gn=0x%llx n=%d ===",
                    (unsigned long long)module_base, (unsigned long long)module_size,
                    (unsigned long long)gnames_addr,
                    gobjects_num_elements(module_base));
        log_line(hdr);
    }
    // CRITICAL DIAG: dump FUObjectArray struct itself so we can see SoT's
    // layout directly instead of assuming. Dump 0x80 bytes at the resolved
    // gobjects_rva, then follow the ptrs at +0x00 and +0x10 (common chunk-
    // array-ptr positions) and dump those too. This tells us WHERE the chunk
    // array pointer lives inside the FUObjectArray wrapper.
    const std::uint64_t go_addr = module_base + cfg::rt_obj::gobjects_rva;
    hex_dump(go_addr, 0x80, "FUObjectArray struct");
    {
        std::uint64_t p0 = 0, p10 = 0;
        if (mem::read(go_addr + 0x00, p0) && mem::plausible(p0)) hex_dump(p0, 0x40, "ptr@+0x00");
        if (mem::read(go_addr + 0x10, p10) && mem::plausible(p10)) hex_dump(p10, 0x40, "ptr@+0x10");
    }
    // Also dump GNames struct (first 0x40) to verify FNamePool layout.
    hex_dump(gnames_addr, 0x40, "GNames struct");

    const ReflectionTarget targets[] = {
        { "World",               "OwningGameInstance",  &cfg::kOff_UWorld_OwningGameInstance },
        { "World",               "PersistentLevel",     &cfg::kOff_UWorld_PersistentLevel    },
        { "GameInstance",        "LocalPlayers",        &cfg::kOff_GameInstance_LocalPlayers },
        { "LocalPlayer",         "PlayerController",    &cfg::kOff_LocalPlayer_PlayerController },
        { "PlayerController",    "PlayerCameraManager", &cfg::kOff_PC_PlayerCameraManager    },
        { "PlayerCameraManager", "CameraCachePrivate",  &cfg::kOff_PCM_CameraCachePrivate    },
        { "Level",               "Actors",              &cfg::kOff_Level_Actors              },
        { "Actor",               "RootComponent",       &cfg::kOff_Actor_RootComponent       },
        { "SceneComponent",      "RelativeLocation",    &cfg::kOff_Scene_RelativeLocation    },
    };

    // Pass 1: walk GObjects once, cache UClass* by exact name match for every
    // target class. Single pass avoids re-walking 10k+ objects per target.
    const std::int32_t n_objects = gobjects_num_elements(module_base);
    if (n_objects <= 0) {
        log_line("ABORT: n_objects <= 0");
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        return -12;
    }
    const std::int32_t walk_limit = (n_objects < 20000) ? n_objects : 20000;

    struct ClassSlot { const char* name; std::uint64_t ptr; };
    ClassSlot slots[] = {
        { "World", 0 }, { "GameInstance", 0 }, { "LocalPlayer", 0 },
        { "PlayerController", 0 }, { "PlayerCameraManager", 0 },
        { "Level", 0 }, { "Actor", 0 }, { "SceneComponent", 0 },
    };
    const int n_slots = sizeof(slots) / sizeof(slots[0]);

    // Early-exit walk: stop as soon as all slots are filled. SoT has ~32k
    // UObjects and each lookup is 3+ kernel reads through the pair channel.
    // Live progress to reflection_hits (-100 .. -1 = walk progress %) so HUD
    // shows forward motion instead of frozen -2.
    int logged = 0;
    int named = 0;
    int slots_filled = 0;
    const ULONGLONG t_start = GetTickCount64();
    const std::int32_t hard_cap = 8000;  // SoT's core classes live in the first few thousand
    const std::int32_t cap = (walk_limit < hard_cap) ? walk_limit : hard_cap;

    for (std::int32_t i = 0; i < cap; ++i) {
        // Heartbeat every 200 objects: update HUD sentinel so user sees progress.
        if ((i % 200) == 0) {
            cfg::rt_obj::reflection_hits = -100 + (i * 100 / cap);
            if (i > 0) {
                char hb[128]{};
                _snprintf_s(hb, _TRUNCATE, "heartbeat i=%d slots=%d/%d named=%d elapsed=%lums",
                            i, slots_filled, n_slots, named,
                            (unsigned long)(GetTickCount64() - t_start));
                log_line(hb);
            }
        }
        // Early-exit: all 8 classes found, stop walking.
        if (slots_filled >= n_slots) {
            char line[96]{};
            _snprintf_s(line, _TRUNCATE, "early-exit at i=%d (all slots filled)", i);
            log_line(line);
            break;
        }
        // Soft timeout: if we spent >15s walking, abort. Something is wrong
        // with reads rather than let it hang forever.
        if (GetTickCount64() - t_start > 15000) {
            log_line("SOFT-TIMEOUT 15s — aborting walk");
            break;
        }

        std::uint64_t obj = read_uobject_by_index(module_base, i);
        if (!mem::plausible(obj)) continue;

        // RAW-DUMP first 3 plausible objects — dumps bytes 0x00..0x40 so we
        // can eyeball where NamePrivate (FName: comparison_index u32 + number u32)
        // actually lives. Known candidate offsets: 0x18 (stock UE5), 0x1C,
        // 0x10 (old UE4), 0x30 (custom). Also try alternate name offsets and
        // log which (if any) decodes to a non-empty string via either FNamePool
        // interpretation.
        static int raw_dumped = 0;
        if (raw_dumped < 3) {
            std::uint8_t raw[0x40]{};
            if (mem::read_bytes(obj, raw, sizeof(raw))) {
                char hex[256]{};
                int hp = 0;
                for (int b = 0; b < 0x40; ++b) {
                    hp += _snprintf_s(hex + hp, sizeof(hex) - hp, _TRUNCATE,
                                      "%02X ", raw[b]);
                    if ((b & 0xF) == 0xF) hp += _snprintf_s(hex + hp, sizeof(hex) - hp, _TRUNCATE, " ");
                }
                char hdr[128]{};
                _snprintf_s(hdr, _TRUNCATE, "RAW obj[%d]=0x%llx bytes:",
                            i, (unsigned long long)obj);
                log_line(hdr);
                log_line(hex);

                // Try FName at each candidate offset, both decoders.
                const std::uint32_t name_candidates[] = { 0x18, 0x1C, 0x10, 0x14, 0x20, 0x28, 0x30 };
                for (auto off : name_candidates) {
                    FName fn{};
                    std::memcpy(&fn, raw + off, sizeof(FName));
                    // direct (inline pool)
                    std::string s1 = read_fname_ue5(gnames_addr, fn);
                    // deref (pointer-to-pool)
                    std::uint64_t pool_ptr = 0;
                    std::string s2;
                    if (mem::read(gnames_addr, pool_ptr) && mem::plausible(pool_ptr)) {
                        s2 = read_fname_ue5(pool_ptr, fn);
                    }
                    char probe[256]{};
                    _snprintf_s(probe, _TRUNCATE,
                                "  probe off=0x%02X idx=%u num=%u direct='%s' deref='%s'",
                                off, fn.comparison_index, fn.number,
                                s1.c_str(), s2.c_str());
                    log_line(probe);
                }
            }
            ++raw_dumped;
        }

        std::string name = read_uobject_name(obj, gnames_addr);
        if (name.empty()) continue;
        ++named;
        if (logged < 50) {
            char line[256]{};
            _snprintf_s(line, _TRUNCATE, "[%d] obj=0x%llx name=%s",
                        i, (unsigned long long)obj, name.c_str());
            log_line(line);
            ++logged;
        }
        for (int s = 0; s < n_slots; ++s) {
            if (slots[s].ptr != 0) continue;
            if (name != slots[s].name) continue;
            slots[s].ptr = obj;
            ++slots_filled;
            char line[160]{};
            _snprintf_s(line, _TRUNCATE, "SLOT-HIT %s -> 0x%llx (idx %d)",
                        slots[s].name, (unsigned long long)obj, i);
            log_line(line);
            break;
        }
    }
    {
        char line[160]{};
        _snprintf_s(line, _TRUNCATE,
                    "walk: scanned_cap=%d named=%d slots=%d/%d elapsed=%lums",
                    cap, named, slots_filled, n_slots,
                    (unsigned long)(GetTickCount64() - t_start));
        log_line(line);
    }

    // Pass 2: for each target, look up the cached UClass* and walk its field
    // chain. Try all three layouts before giving up.
    int hits = 0;
    for (const auto& tgt : targets) {
        std::uint64_t class_obj = 0;
        for (int s = 0; s < n_slots; ++s) {
            if (std::string(slots[s].name) == tgt.class_name) {
                class_obj = slots[s].ptr;
                break;
            }
        }
        if (class_obj == 0) {
            char line[160]{};
            _snprintf_s(line, _TRUNCATE, "MISS class=%s (no slot)", tgt.class_name);
            log_line(line);
            continue;
        }
        bool found = false;
        for (const auto& ly : kLayouts) {
            std::uint32_t off = walk_fields_for_offset(class_obj, gnames_addr, tgt.field_name, ly);
            if (off != 0) {
                *tgt.out_offset = off;
                ++hits;
                found = true;
                char line[200]{};
                _snprintf_s(line, _TRUNCATE,
                            "FIELD-HIT %s.%s = 0x%X (layout ch=%u nx=%u nm=%u po=%u)",
                            tgt.class_name, tgt.field_name, off,
                            ly.struct_children_off, ly.field_next_off,
                            ly.field_name_off, ly.prop_offset_off);
                log_line(line);
                break;
            }
        }
        if (!found) {
            char line[160]{};
            _snprintf_s(line, _TRUNCATE, "FIELD-MISS %s.%s (class=0x%llx)",
                        tgt.class_name, tgt.field_name, (unsigned long long)class_obj);
            log_line(line);
        }
    }
    {
        char line[96]{};
        _snprintf_s(line, _TRUNCATE, "=== DONE hits=%d ===", hits);
        log_line(line);
    }
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    return hits;
}

// Full detect: find PC via GObjects heap-walk, then back-solve chain offsets.
// Returns true on success; patches cfg::kOff_* and cfg::rt_obj::*.
inline bool detect_chain_via_gobjects(std::uint64_t module_base,
                                      std::uint64_t module_size,
                                      std::uint64_t uworld,
                                      std::uint64_t gnames_addr)
{
    cfg::rt_obj::walked_objects = 0;
    cfg::rt_obj::found_classes  = 0;

    // Step 1: resolve GObjects if not already.
    if (!cfg::rt_obj::has_gobjects) {
        if (!resolve_gobjects_rva(module_base, module_size)) {
            cfg::rt_obj::last_message = "GObjects sig: kein kandidat trifft - sigs updaten";
            return false;
        }
    }

    // Step 2: find a PlayerController_C instance in the heap.
    std::uint64_t pc_heap = find_object_by_class_substr(
        module_base, gnames_addr, "PlayerController");
    if (pc_heap == 0) {
        cfg::rt_obj::last_message = "GObjects walk: kein PlayerController gefunden (GNames resolved?)";
        return false;
    }
    cfg::rt_obj::detected_pc_ptr = pc_heap;

    // Step 3: find GameInstance in heap too, for reverse-chain validation.
    std::uint64_t gi_heap = find_object_by_class_substr(
        module_base, gnames_addr, "GameInstance");
    std::uint64_t lp_heap = find_object_by_class_substr(
        module_base, gnames_addr, "LocalPlayer");

    // Step 4: back-solve UWorld.OwningGameInstance - iterate UWorld offsets,
    // find one that points to gi_heap.
    if (gi_heap && mem::plausible(uworld)) {
        for (std::uint32_t off = 0x80; off <= 0x400; off += 8) {
            std::uint64_t cand = 0;
            if (!mem::read(uworld + off, cand)) continue;
            if (cand == gi_heap) {
                cfg::rt_obj::detected_uworld_gi_off = off;
                cfg::kOff_UWorld_OwningGameInstance = off;
                break;
            }
        }
    }

    // Step 5: GameInstance.LocalPlayers (TArray) - iterate, find one whose
    // Data ptr derefs to lp_heap.
    if (gi_heap && lp_heap) {
        for (std::uint32_t off = 0x20; off <= 0xC0; off += 8) {
            std::uint64_t arr_data = 0;
            if (!mem::read(gi_heap + off, arr_data)) continue;
            if (!mem::plausible(arr_data)) continue;
            std::uint64_t first_lp = 0;
            if (!mem::read(arr_data, first_lp)) continue;
            if (first_lp == lp_heap) {
                cfg::rt_obj::detected_gi_lp_off = off;
                cfg::kOff_GameInstance_LocalPlayers = off;
                break;
            }
        }
    }

    // Step 6: LocalPlayer.PlayerController - find offset pointing to pc_heap.
    if (lp_heap) {
        for (std::uint32_t off = 0x8; off <= 0xA0; off += 8) {
            std::uint64_t cand = 0;
            if (!mem::read(lp_heap + off, cand)) continue;
            if (cand == pc_heap) {
                cfg::rt_obj::detected_lp_pc_off = off;
                cfg::kOff_LocalPlayer_PlayerController = off;
                break;
            }
        }
    }

    cfg::rt_obj::last_message = "GObjects walk: PC/GI/LP found, chain offsets reverse-solved";
    return pc_heap != 0;
}

// =============================================================================
// FALLBACK: Level.Actors scan - works WITHOUT GNames or GObjects
// =============================================================================
// Reads gw->PersistentLevel->Actors (stable offsets 0x30 + 0x98), then uses
// a location-fingerprint to find PCM: iterate each actor and probe offsets in
// range 0x100..0x500 for a plausible FVector (3 finite doubles in world range).
// Then finds PC by scanning actors for a pointer field pointing AT that PCM.
// Commits detected_pc_ptr + kOff_PC_PlayerCameraManager. No reflection needed.
inline bool detect_pc_via_actors_scan(std::uint64_t uworld,
                                      std::uint64_t module_base,
                                      std::uint64_t module_size)
{
    (void)module_size;
    if (!mem::plausible(uworld)) {
        cfg::rt_obj::last_message = "actors-scan: uworld not plausible";
        return false;
    }
    std::uint64_t level = 0;
    if (!mem::read(uworld + cfg::kOff_UWorld_PersistentLevel, level) || !mem::plausible(level)) {
        cfg::rt_obj::last_message = "actors-scan: PersistentLevel read failed";
        return false;
    }
    // Brute-scan Actors TArray across ULevel's first 0x200 bytes. SoT's
    // custom branch puts it anywhere; the stock UE5 offset 0x98 is a guess.
    // TArray layout = { T* Data (8); int32 Num (4); int32 Max (4); } = 16 bytes.
    // Validator: data ptr heap-plausible, Num in [1..50000], Max >= Num (TArray
    // invariant), *data is also a plausible pointer (first actor exists).
    std::uint64_t actors_data = 0;
    std::int32_t  actors_num  = 0;
    bool got_actors = false;
    // Range widened 0x400 -> 0x600: SoT's custom ULevel layout pushes
    // Actors TArray past the UE5-stock 0x98 and past our old 0x400 cap.
    // Vtable-hit threshold 3 -> 2: Level.Actors frequently has 2+ nulls
    // in the first 4 slots after Remove(), so 3/4 is too strict.
    for (std::uint32_t off = 0x80; off <= 0x600; off += 8) {
        std::uint64_t data = 0;
        std::int32_t  num  = 0;
        std::int32_t  max_count = 0;
        if (!mem::read(level + off,      data))      continue;
        if (!mem::plausible(data))                   continue;
        if (!mem::read(level + off + 8,  num))       continue;
        if (num < 1 || num > 50000)                  continue;
        if (!mem::read(level + off + 12, max_count)) continue;
        if (max_count < num || max_count > num * 4 + 16) continue;
        // Stride + vtable check: for each of the first 4 slots, deref and
        // verify the vtable (first qword of every UObject) points back into
        // the SoT image's own code range. Every real AActor* has a vtable
        // that lives in the executable; random heap data or chunked-array
        // metadata does not. Nulls count as legal (TArray<AActor*> allows
        // gaps after Remove). Loosened to 2/4 so legitimate levels with
        // post-Remove gaps still pass.
        const std::int32_t probe_n = (num < 4) ? num : 4;
        std::int32_t vtable_hits = 0;
        for (std::int32_t k = 0; k < probe_n; ++k) {
            std::uint64_t slot = 0;
            if (!mem::read(data + k * 8, slot)) break;
            if (slot == 0) { ++vtable_hits; continue; }
            if (!mem::plausible(slot)) continue;
            std::uint64_t vtable = 0;
            if (!mem::read(slot, vtable)) continue;
            if (vtable >= module_base && vtable < module_base + module_size)
                ++vtable_hits;
        }
        if (vtable_hits < 2 && probe_n >= 2) continue;
        std::uint64_t first_actor = 0;
        if (!mem::read(data, first_actor))           continue;
        if (!mem::plausible(first_actor))            continue;
        // ULevel.OuterPrivate (+0x8 in UE5) should deref back to our UWorld.
        // Double-confirms we're sitting on a real ULevel, not a lookalike
        // TArray in an adjacent struct that happened to pass the invariant.
        std::uint64_t outer_world = 0;
        if (mem::read(level + 0x8, outer_world) && outer_world != uworld) {
            // Not a hard reject: some UE5 forks put OuterPrivate elsewhere.
            // Only reject if outer_world is plausible AND different (mismatch);
            // if the read failed or returned null, let it pass.
            if (mem::plausible(outer_world)) continue;
        }
        actors_data = data;
        actors_num  = num;
        cfg::kOff_Level_Actors = off;
        got_actors = true;
        break;
    }
    if (!got_actors) {
        // DISCOVERY from the ULevel dump: SoT's PersistentLevel does NOT point
        // to a single ULevel UObject. Every 8-byte slot in the derefed struct
        // is a module-pointer (0x14... range). That's a raw array of ULevel*
        // (streaming sublevels), not one UObject. So re-interpret `level` as
        // an array of ULevel* and scan each one for the real Actors TArray.
        for (std::uint32_t slot = 0; slot < 0x200; slot += 8) {
            std::uint64_t sublevel = 0;
            if (!mem::read(level + slot, sublevel)) break;
            if (!mem::plausible(sublevel)) continue;
            // sublevel should be a real UObject - vtable must be in module range.
            std::uint64_t vt = 0;
            if (!mem::read(sublevel, vt)) continue;
            if (vt < module_base || vt >= module_base + module_size) continue;
            // Now scan this candidate ULevel for the Actors TArray.
            for (std::uint32_t off = 0x80; off <= 0x600; off += 8) {
                std::uint64_t data = 0;
                std::int32_t  num  = 0;
                std::int32_t  max_count = 0;
                if (!mem::read(sublevel + off,      data))      continue;
                if (!mem::plausible(data))                      continue;
                if (!mem::read(sublevel + off + 8,  num))       continue;
                if (num < 1 || num > 50000)                     continue;
                if (!mem::read(sublevel + off + 12, max_count)) continue;
                if (max_count < num || max_count > num * 4 + 16) continue;
                const std::int32_t probe_n = (num < 4) ? num : 4;
                std::int32_t vtable_hits = 0;
                for (std::int32_t k = 0; k < probe_n; ++k) {
                    std::uint64_t sl = 0;
                    if (!mem::read(data + k * 8, sl)) break;
                    if (sl == 0) { ++vtable_hits; continue; }
                    if (!mem::plausible(sl)) continue;
                    std::uint64_t svt = 0;
                    if (!mem::read(sl, svt)) continue;
                    if (svt >= module_base && svt < module_base + module_size)
                        ++vtable_hits;
                }
                if (vtable_hits < 2 && probe_n >= 2) continue;
                actors_data = data;
                actors_num  = num;
                cfg::kOff_Level_Actors = off;
                got_actors = true;
                break;
            }
            if (got_actors) break;
        }
    }
    if (!got_actors) {
        cfg::rt_obj::last_message = "actors-scan: not in PersistentLevel, not in sublevels";
        return false;
    }

    // Bound the walk hard — ~500 actors × 50 offsets × 2 reads ≈ 50k kernel
    // reads ≈ 10-20 seconds worst case. More actors is nicer but the probe
    // runs in the background every 3s, so keeping it snappy matters more.
    const std::int32_t scan_max = (actors_num < 500) ? actors_num : 500;

    // PASS 0: build vtable histogram — PCM/PC actors are singletons (count 1-4),
    // world meshes/static props appear hundreds of times. Reading all vtables
    // once lets pass 1 skip common mesh actors and lock onto rare ones.
    struct VtEntry { std::uint64_t vt; std::uint32_t cnt; };
    std::vector<VtEntry> hist;
    hist.reserve(256);
    auto vt_count = [&](std::uint64_t v) -> std::uint32_t {
        for (const auto& e : hist) if (e.vt == v) return e.cnt;
        return 0;
    };
    for (std::int32_t i = 0; i < scan_max; ++i) {
        std::uint64_t actor = 0;
        if (!mem::read(actors_data + i * 8, actor)) continue;
        if (!mem::plausible(actor)) continue;
        std::uint64_t vt = 0;
        if (!mem::read(actor, vt)) continue;
        if (vt < module_base || vt >= module_base + module_size) continue;
        bool found = false;
        for (auto& e : hist) if (e.vt == vt) { ++e.cnt; found = true; break; }
        if (!found && hist.size() < 512) hist.push_back({vt, 1u});
    }

    // PASS 1: find PCM candidate — only consider actors whose vtable appears
    // RARELY in the level (singletons like PlayerCameraManager, not meshes).
    // Each actor is tested with BOTH double and float interpretations at
    // offsets 0x100..0x500 step 8.
    std::uint64_t pcm_ptr = 0;
    std::uint32_t pcm_loc_off = 0;
    bool          pcm_doubles = cfg::kUE5Doubles;

    for (std::int32_t i = 0; i < scan_max; ++i) {
        std::uint64_t actor = 0;
        if (!mem::read(actors_data + i * 8, actor)) continue;
        if (!mem::plausible(actor)) continue;
        // actor's vtable must be inside module (real UObject)
        std::uint64_t vt = 0;
        if (!mem::read(actor, vt)) continue;
        if (vt < module_base || vt >= module_base + module_size) continue;
        // Singleton bias: PCM/PC vtables occur <= 4 times per level
        if (vt_count(vt) > 4) continue;

        ++cfg::rt_obj::walked_objects;

        // Narrower offset window + larger step. 0x150..0x400 step 16 ≈ 40 slots
        // instead of 128. PCM/PC location typically sits at 0x1B8/0x1D0/0x2B0
        // range in SoT builds, so 0x100..0x500 was overkill.
        for (std::uint32_t off = 0x150; off <= 0x400; off += 16) {
            // try UE5 doubles first
            double d[3]{};
            if (mem::read(actor + off, d)) {
                bool ok = std::isfinite(d[0]) && std::isfinite(d[1]) && std::isfinite(d[2]);
                int nz = 0;
                if (ok) {
                    for (int k = 0; k < 3; ++k) {
                        if (d[k] == 0.0) continue;
                        ++nz;
                        const double a = d[k] < 0 ? -d[k] : d[k];
                        if (a < 1.0 || a > 1.0e7) { ok = false; break; }
                    }
                }
                if (ok && nz >= 2) {
                    pcm_ptr = actor;
                    pcm_loc_off = off;
                    pcm_doubles = true;
                    break;
                }
            }
            // try UE4 floats
            float f[3]{};
            if (mem::read(actor + off, f)) {
                bool ok = std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]);
                int nz = 0;
                if (ok) {
                    for (int k = 0; k < 3; ++k) {
                        if (f[k] == 0.0f) continue;
                        ++nz;
                        const float a = f[k] < 0 ? -f[k] : f[k];
                        if (a < 1.0f || a > 1.0e7f) { ok = false; break; }
                    }
                }
                if (ok && nz >= 2) {
                    pcm_ptr = actor;
                    pcm_loc_off = off;
                    pcm_doubles = false;
                    break;
                }
            }
        }
        if (pcm_ptr) break;
    }

    if (!pcm_ptr) {
        cfg::rt_obj::last_message = "actors-scan: no PCM candidate found";
        return false;
    }

    // PASS 2: find PC — any actor with a pointer field equaling pcm_ptr.
    std::uint64_t pc_ptr = 0;
    std::uint32_t pc_pcm_off = 0;
    for (std::int32_t i = 0; i < scan_max; ++i) {
        std::uint64_t actor = 0;
        if (!mem::read(actors_data + i * 8, actor)) continue;
        if (!mem::plausible(actor) || actor == pcm_ptr) continue;
        std::uint64_t vt = 0;
        if (!mem::read(actor, vt)) continue;
        if (vt < module_base || vt >= module_base + module_size) continue;

        for (std::uint32_t off = 0x150; off <= 0x400; off += 8) {
            std::uint64_t field = 0;
            if (!mem::read(actor + off, field)) continue;
            if (field == pcm_ptr) {
                pc_ptr = actor;
                pc_pcm_off = off;
                break;
            }
        }
        if (pc_ptr) break;
    }

    // Probe rotation + fov relative to the found location. FVector is 24 bytes
    // (UE5 doubles) / 12 bytes (UE4 floats); FRotator is the same width right
    // after; FOV is the next float after rotator.
    const std::uint32_t vec_size = pcm_doubles ? 24u : 12u;
    const std::uint32_t rot_off  = pcm_loc_off + vec_size;
    const std::uint32_t fov_off  = rot_off + vec_size;

    // Always anchor on the camera actor itself — simpler than hunting for a
    // backing PC that may not exist or sit outside Level.Actors.
    cfg::rt_obj::detected_pc_ptr = pcm_ptr;
    cfg::rt_obj::anchor_is_pcm   = true;
    cfg::kOff_POV_Location       = pcm_loc_off;
    cfg::kOff_POV_Rotation_FromLoc = rot_off;
    cfg::kOff_POV_FOV_FromLoc      = fov_off;
    cfg::kUE5Doubles             = pcm_doubles;

    if (pc_ptr) {
        // Record the back-ref for diagnostics; chain still bypassed via anchor.
        cfg::kOff_PC_PlayerCameraManager = pc_pcm_off;
        cfg::rt_obj::last_message = "actors-scan: PCM anchored, backing PC also found";
    } else {
        cfg::rt_obj::last_message = "actors-scan: PCM anchor committed (no backing PC)";
    }
    return true;
}

inline std::uint64_t local_player_controller(std::uint64_t uworld) {
    if (!cfg::has_UWorld_Layout || !cfg::has_GameInstance_Layout || !cfg::has_LocalPlayer_Layout)
        return 0;
    std::uint64_t game_instance = 0;
    if (!mem::read(uworld + cfg::kOff_UWorld_OwningGameInstance, game_instance)) return 0;
    if (!mem::plausible(game_instance)) return 0;

    std::uint64_t local_players_data = 0; // TArray::Data
    if (!mem::read(game_instance + cfg::kOff_GameInstance_LocalPlayers, local_players_data)) return 0;
    if (!mem::plausible(local_players_data)) return 0;

    std::uint64_t local_player = 0;
    if (!mem::read(local_players_data, local_player)) return 0;
    if (!mem::plausible(local_player)) return 0;

    std::uint64_t pc = 0;
    if (!mem::read(local_player + cfg::kOff_LocalPlayer_PlayerController, pc)) return 0;
    return mem::plausible(pc) ? pc : 0;
}

struct ViewPOV {
    FVector  location;
    FRotator rotation;
    double   fov = 90.0;
};

inline bool read_pov(std::uint64_t pc, ViewPOV& out) {
    if (!cfg::has_PC_Layout || !cfg::has_PCM_Layout) return false;

    // actors-scan anchor path: pc IS the PCM/camera actor. Skip the pc→pcm
    // deref; POV location sits directly on that actor at kOff_POV_Location.
    // Rotation/FOV were probed relative to location by actors-scan; fall back
    // to neutral values when their reads fail.
    if (cfg::rt_obj::anchor_is_pcm) {
        if (!read_vector(pc + cfg::kOff_POV_Location, out.location)) return false;
        if (cfg::kOff_POV_Rotation_FromLoc != 0) {
            if (!read_rotator(pc + cfg::kOff_POV_Rotation_FromLoc, out.rotation)) {
                out.rotation = {};
            }
        } else {
            out.rotation = {};
        }
        float fov = 0.0f;
        if (cfg::kOff_POV_FOV_FromLoc != 0
            && mem::read(pc + cfg::kOff_POV_FOV_FromLoc, fov)
            && std::isfinite(fov) && fov > 10.0f && fov < 170.0f) {
            out.fov = fov;
        } else {
            out.fov = 90.0;
        }
        return true;
    }

    std::uint64_t pcm = 0;
    if (!mem::read(pc + cfg::kOff_PC_PlayerCameraManager, pcm)) return false;
    if (!mem::plausible(pcm)) return false;

    const std::uint64_t pov_addr = pcm
        + cfg::kOff_PCM_CameraCachePrivate
        + cfg::kOff_CameraCache_POV;

    // Location is required — without a world position the ESP can't project
    // actors. Rotation and FOV are nice-to-have; a missing FOV just means the
    // 3D->2D projection uses a sane 90° default. Falling back here lets the
    // chain stay healthy even when SoT's FOV field sits somewhere the scanner
    // didn't locate.
    if (!read_vector(pov_addr + cfg::kOff_POV_Location, out.location)) return false;
    if (!read_rotator(pov_addr + cfg::kOff_POV_Rotation, out.rotation)) {
        out.rotation = {};
    }
    float fov = 0;
    if (mem::read(pov_addr + cfg::kOff_POV_FOV, fov)
        && std::isfinite(fov) && fov > 10.0f && fov < 170.0f) {
        out.fov = fov;
    } else {
        out.fov = 90.0;
    }
    return true;
}

struct Actor {
    std::uint64_t ptr = 0;
    FVector       world_location;
    std::string   name;
};

inline std::vector<Actor> snapshot_actors(std::uint64_t uworld,
                                          std::uint64_t gnames_addr,
                                          std::size_t   max_actors = 4096)
{
    std::vector<Actor> out;
    if (!cfg::has_UWorld_Layout || !cfg::has_Level_Layout || !cfg::has_Actor_Layout || !cfg::has_Scene_Layout)
        return out;

    // Probe PersistentLevel offset too. SoT custom branch may put it off
    // UE5 default 0x30. Candidates cover UE4/UE5 common layouts.
    struct TArrayRaw { std::uint64_t data; std::int32_t count; std::int32_t max; } arr{};
    auto looks_ok = [&](const TArrayRaw& a) {
        return mem::plausible(a.data) && a.count > 0 && a.count <= 50000
            && a.max >= a.count && a.max <= 100000;
    };
    std::uint64_t persistent_level = 0;
    bool got = false;
    for (std::uint32_t pl_off : {0x30u, 0x38u, 0x40u, 0x48u, 0x50u, 0x60u}) {
        std::uint64_t cand = 0;
        if (!mem::read(uworld + pl_off, cand)) continue;
        if (!mem::plausible(cand)) continue;
        // For this candidate try several Level.Actors offsets
        for (std::uint32_t la_off : {0x98u, 0xA0u, 0xA8u, 0xB0u, 0xB8u, 0xC0u, 0xC8u, 0xD0u, 0xE0u, 0xF0u}) {
            TArrayRaw t{};
            if (!mem::read(cand + la_off, t)) continue;
            if (!looks_ok(t)) continue;
            persistent_level = cand;
            arr = t;
            cfg::kOff_UWorld_PersistentLevel = pl_off;
            cfg::kOff_Level_Actors = la_off;
            got = true;
            break;
        }
        if (got) break;
    }
    if (!got) return out;
    if (arr.count > static_cast<std::int32_t>(max_actors))
        arr.count = static_cast<std::int32_t>(max_actors);

    out.reserve(static_cast<std::size_t>(arr.count));
    std::vector<std::uint64_t> raw(static_cast<std::size_t>(arr.count), 0);
    if (!mem::read_bytes(arr.data, raw.data(), static_cast<std::uint32_t>(arr.count) * 8)) return out;

    for (std::uint64_t actor : raw) {
        if (!mem::plausible(actor)) continue;
        std::uint64_t root = 0;
        if (!mem::read(actor + cfg::kOff_Actor_RootComponent, root)) continue;
        if (!mem::plausible(root)) continue;
        FVector loc{};
        if (!read_vector(root + cfg::kOff_Scene_RelativeLocation, loc)) continue;

        Actor a;
        a.ptr = actor;
        a.world_location = loc;
        a.name = object_name(gnames_addr, actor);
        if (a.name.empty()) a.name = "Actor";
        out.push_back(std::move(a));
    }
    return out;
}

// -- World to screen --------------------------------------------------------

struct Viewport {
    float width = 1920.0f;
    float height = 1080.0f;
};

inline bool world_to_screen(const FVector& world,
                            const ViewPOV& pov,
                            const Viewport& vp,
                            float& out_x,
                            float& out_y)
{
    const double deg2rad = 3.14159265358979323846 / 180.0;
    const double p = pov.rotation.pitch * deg2rad;
    const double y = pov.rotation.yaw   * deg2rad;
    const double r = pov.rotation.roll  * deg2rad;

    const double cp = std::cos(p), sp = std::sin(p);
    const double cy = std::cos(y), sy = std::sin(y);
    const double cr = std::cos(r), sr = std::sin(r);

    // UE axes: X forward, Y right, Z up.
    const double fx = cp * cy, fy = cp * sy, fz = sp;
    const double rx = cr * sy - sr * sp * cy;
    const double ry = -cr * cy - sr * sp * sy;
    const double rz = -sr * cp;
    const double ux = -sr * sy - cr * sp * cy;
    const double uy =  sr * cy - cr * sp * sy;
    const double uz = -cr * cp;

    const double dx = world.x - pov.location.x;
    const double dy = world.y - pov.location.y;
    const double dz = world.z - pov.location.z;

    const double fwd = dx * fx + dy * fy + dz * fz;
    if (fwd < 1.0) return false;

    const double right = dx * rx + dy * ry + dz * rz;
    const double up    = dx * ux + dy * uy + dz * uz;

    const double fov_h = std::tan(pov.fov * 0.5 * deg2rad);
    if (fov_h <= 0.0) return false;

    const double sx = (vp.width  * 0.5) / fov_h;
    const double sy2 = (vp.height * 0.5) / fov_h;

    out_x = static_cast<float>((vp.width  * 0.5) + (right / fwd) * sx);
    out_y = static_cast<float>((vp.height * 0.5) - (up    / fwd) * sy2);

    if (!std::isfinite(out_x) || !std::isfinite(out_y)) return false;
    return true;
}

inline double distance(const FVector& a, const FVector& b) {
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx*dx + dy*dy + dz*dz);
}

} // namespace sdk
