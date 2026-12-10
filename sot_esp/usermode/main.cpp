// Driver assumption: sotdrv.sys is mapped by an out-of-tree loader (kdmapper)
// either before or after this exe starts. Pairing + game detection run in a
// background thread so the overlay window is created immediately and the
// INSERT hotkey works regardless of pair/game state. On INSERT the overlay
// shows its current status (waiting for driver, waiting for game, or ready).

#include <Windows.h>
#include <cstdio>  // _snprintf_s, FILE
#include <atomic>
#include <thread>
#include <vector>
#include <cstdio>
#include <cstdint>
#include <cstdlib>

#include "imgui.h"
#include "config.hpp"
#include "memory.hpp"
#include "sdk.hpp"
#include "overlay.hpp"
#include "esp.hpp"

#pragma section(".pl7q3b", read, write)
extern "C" __declspec(allocate(".pl7q3b")) volatile mem::IpcCookie g_ipc_cookie = {
    /* magic       */ cfg::kCookieMagic,
    /* version     */ 1,
    /* client_pid  */ 0,
    /* ipc_user_va */ 0,
    /* ipc_bytes   */ 0,
    /* driver_seq  */ 0,
    /* _pad        */ {}
};

namespace {

enum class State : int {
    WaitingPair = 0,
    WaitingGame = 1,
    ResolvingSDK = 2,
    Ready        = 3,
};

std::atomic<int> g_state{static_cast<int>(State::WaitingPair)};
std::atomic<DWORD> g_game_pid{0};
std::atomic<std::uint64_t> g_image_base{0};
std::atomic<std::uint64_t> g_gnames_addr{0};
std::atomic<std::uint64_t> g_gw_ptr{0};        // last known GWorld deref ptr (for raw dump)
std::atomic<std::uint64_t> g_pc_ptr{0};        // last known PlayerController ptr
std::atomic<bool> g_bg_running{true};
std::atomic<bool> g_dumper_tried{false};       // run external kernel dumper once per attach
std::atomic<bool> g_chain_locked{false};       // once a working chain is found, stop re-scanning
std::atomic<int>  g_chain_fail_streak{0};       // consecutive read_pov failures after lock — triggers unlock

// Swap POV + scene offsets between UE4 (float) and UE5 (LWC doubles).
// Called from F8. Live-patches cfg vars, next frame uses new layout.
inline void toggle_ue5_layout() {
    cfg::kUE5Doubles = !cfg::kUE5Doubles;
    if (cfg::kUE5Doubles) {
        cfg::kOff_POV_Rotation           = 0x18;
        cfg::kOff_POV_FOV                = 0x30;
        cfg::kOff_Scene_RelativeLocation = 0x128;
        cfg::kOff_Actor_RootComponent    = 0x1B0;
        cfg::kOff_PCM_CameraCachePrivate = 0x210;
    } else {
        cfg::kOff_POV_Rotation           = 0xC;
        cfg::kOff_POV_FOV                = 0x18;
        cfg::kOff_Scene_RelativeLocation = 0x120;
        cfg::kOff_Actor_RootComponent    = 0x1A8;
        cfg::kOff_PCM_CameraCachePrivate = 0x1F0;
    }
}

// Candidate matching with hot-swap semantics. Each poll scans the whole
// candidate array in priority order: the first hit wins. If the hit is a
// LOWER-priority candidate than the preferred one (e.g. the Steam launcher),
// we pair with it tentatively and keep polling for a higher-priority hit.
// The moment SoTGame.exe (preferred, index 0) spawns, we re-attach to it and
// re-run SDK resolution against the new image.
struct GameMatch {
    DWORD pid = 0;
    int   candidate_index = -1;
    std::wstring_view name;
};

GameMatch poll_best_candidate() {
    GameMatch m;
    for (int i = 0; i < static_cast<int>(std::size(cfg::kImageCandidates)); ++i) {
        const auto name = cfg::kImageCandidates[i];
        DWORD pid = mem::io().find_pid(name);
        if (pid != 0) { m.pid = pid; m.candidate_index = i; m.name = name; return m; }
    }
    return m;
}

// Attempts the full chain probe + auto-runs scanner on break. Called from bg
// thread so the slow driver reads don't freeze render. On success updates
// g_gw_ptr + g_pc_ptr atomics so F7 raw dump can inspect them.
inline bool try_chain_probe() {
    const std::uint64_t base = g_image_base.load();
    if (base == 0 || !cfg::rt::has_gworld) return false;
    const std::uint64_t gw = sdk::resolve_gworld(base);
    if (gw == 0) return false;
    g_gw_ptr = gw;
    std::uint64_t pc = sdk::local_player_controller(gw);
    if (pc == 0 && !g_chain_locked.load()) {
        // Chain broken AND not yet locked. Run brute scanner (fast).
        // Once chain_locked is set, we trust the committed offsets and never
        // re-scan — prevents the offset-fluctuation you saw in sys-tab.
        auto scan = sdk::auto_find_offsets(gw);
        if (scan.hit) {
            pc = sdk::local_player_controller(gw);
        }
    }
    if (pc == 0 && !g_dumper_tried.load()) {
        // Brute scanner missed - try external kernel dumper (GObjects heap walk).
        // Slow (~20-40s worst case driver reads) so we only try ONCE per attach.
        // Manual F6 retries can override.
        g_dumper_tried = true;
        auto info = mem::io().module_base(cfg::kImageName);
        if (info) {
            const std::uint64_t gn = g_gnames_addr.load();
            // path A: GNames + GObjects dumper (needs class-name reflection)
            if (gn != 0 && cfg::rt::has_gnames) {
                if (sdk::detect_chain_via_gobjects(info->base, info->size, gw, gn)) {
                    pc = sdk::local_player_controller(gw);
                    if (pc == 0 && cfg::rt_obj::detected_pc_ptr != 0) {
                        pc = cfg::rt_obj::detected_pc_ptr;
                    }
                }
            }
            // path B: Level.Actors scan - works WITHOUT GNames. Last resort.
            if (pc == 0) {
                if (sdk::detect_pc_via_actors_scan(gw, info->base, info->size)) {
                    pc = cfg::rt_obj::detected_pc_ptr;
                }
            }
        }
    }
    if (pc == 0) return false;
    g_pc_ptr = pc;
    sdk::ViewPOV pov{};
    if (sdk::read_pov(pc, pov)) {
        // Lock offsets once we have a working chain. Scanner and dumper will
        // not re-run on brief chain hiccups, so the committed offsets stay
        // stable across frames (no more sys-tab fluctuation).
        g_dumper_tried = true;
        g_chain_locked = true;
        g_chain_fail_streak = 0;  // healthy — reset streak
        return true;
    }

    // read_pov failed. If we were locked, bump the streak; after 3 consecutive
    // failures, unlock so the next probe can re-scan. This covers the case
    // where the scanner locked on a false-positive chain (e.g. in the crew
    // menu before the world loads) and needs to re-pick after the real session
    // comes up.
    if (g_chain_locked.load()) {
        if (g_chain_fail_streak.fetch_add(1) >= 2) {
            g_chain_locked = false;
            g_dumper_tried = false;
            g_chain_fail_streak = 0;
            // Also wipe the committed anchor so actors-scan can re-anchor.
            cfg::rt_obj::anchor_is_pcm = false;
            cfg::rt_obj::detected_pc_ptr = 0;
            cfg::kOff_POV_Rotation_FromLoc = 0;
            cfg::kOff_POV_FOV_FromLoc = 0;
            cfg::kOff_UWorld_OwningGameInstance    = 0x180;
            cfg::kOff_GameInstance_LocalPlayers    = 0x38;
            cfg::kOff_LocalPlayer_PlayerController = 0x30;
            cfg::kOff_PC_PlayerCameraManager       = 0x348;
            cfg::kOff_PCM_CameraCachePrivate       = 0x210;
            cfg::kOff_CameraCache_POV              = 0x10;
            cfg::kOff_POV_Location                 = 0x0;
            cfg::kOff_POV_Rotation                 = 0x18;
            cfg::kOff_POV_FOV                      = 0x30;
            cfg::kUE5Doubles                       = true;
        }
    }

    // POV read failed with current layout. Flip to the OTHER layout
    // (UE5->UE4 or UE4->UE5) once and retry. Only persist on success.
    const bool          saved_ue5 = cfg::kUE5Doubles;
    const std::uint32_t saved_rot = cfg::kOff_POV_Rotation;
    const std::uint32_t saved_fov = cfg::kOff_POV_FOV;
    const std::uint32_t saved_pcm = cfg::kOff_PCM_CameraCachePrivate;
    const std::uint32_t saved_scn = cfg::kOff_Scene_RelativeLocation;
    const std::uint32_t saved_act = cfg::kOff_Actor_RootComponent;

    if (saved_ue5) {
        cfg::kUE5Doubles                = false;
        cfg::kOff_POV_Rotation          = 0xC;
        cfg::kOff_POV_FOV               = 0x18;
        cfg::kOff_PCM_CameraCachePrivate = 0x1F0;
        cfg::kOff_Scene_RelativeLocation = 0x120;
        cfg::kOff_Actor_RootComponent    = 0x1A8;
    } else {
        cfg::kUE5Doubles                = true;
        cfg::kOff_POV_Rotation          = 0x18;
        cfg::kOff_POV_FOV               = 0x30;
        cfg::kOff_PCM_CameraCachePrivate = 0x210;
        cfg::kOff_Scene_RelativeLocation = 0x128;
        cfg::kOff_Actor_RootComponent    = 0x1B0;
    }
    if (sdk::read_pov(pc, pov)) return true;

    // Restore - flip didn't help either.
    cfg::kUE5Doubles                 = saved_ue5;
    cfg::kOff_POV_Rotation           = saved_rot;
    cfg::kOff_POV_FOV                = saved_fov;
    cfg::kOff_PCM_CameraCachePrivate = saved_pcm;
    cfg::kOff_Scene_RelativeLocation = saved_scn;
    cfg::kOff_Actor_RootComponent    = saved_act;
    return false;
}

bool attach_and_resolve(const GameMatch& m) {
    if (!mem::io().attach(m.pid)) return false;
    auto info = mem::io().module_base(m.name);
    if (!info) return false;
    g_image_base = info->base;
    mem::modules().entries[std::wstring(m.name)] = *info;
    g_state = static_cast<int>(State::ResolvingSDK);
    g_dumper_tried = false;   // reset per attach - new PID gets a fresh dumper attempt
    g_chain_locked = false;   // reset lock so new PID re-scans fresh
    cfg::rt_obj::anchor_is_pcm = false;   // reset anchor so new chain can take over
    cfg::rt_obj::detected_pc_ptr = 0;
    cfg::rt_obj::has_gobjects = false;
    cfg::kOff_POV_Rotation_FromLoc = 0;
    cfg::kOff_POV_FOV_FromLoc = 0;
    // Restore UE5 defaults so a fresh attach doesn't inherit stale offsets
    // committed by the previous attach's actors-scan or scanner.
    cfg::kOff_UWorld_OwningGameInstance    = 0x180;
    cfg::kOff_GameInstance_LocalPlayers    = 0x38;
    cfg::kOff_LocalPlayer_PlayerController = 0x30;
    cfg::kOff_PC_PlayerCameraManager       = 0x348;
    cfg::kOff_PCM_CameraCachePrivate       = 0x210;
    cfg::kOff_CameraCache_POV              = 0x10;
    cfg::kOff_POV_Location                 = 0x0;
    cfg::kOff_POV_Rotation                 = 0x18;
    cfg::kOff_POV_FOV                      = 0x30;
    cfg::kOff_Level_Actors                 = 0x98;
    cfg::kUE5Doubles                       = true;
    sdk::resolve_offsets(info->base, info->size);
    g_gnames_addr = sdk::resolve_gnames_ptr(info->base);

    // Reflection dump: walk GObjects, read real Offset_Internal values out of
    // UE property metadata, patch cfg::kOff_* with the TRUE field offsets the
    // running game uses. No more blind guessing — either the dump lands and
    // we have real offsets, or it fails and we fall back to scanner. Runs
    // once per attach.
    // Diagnostics: pre-set to -2 so HUD shows if we even reached this line.
    // After the unconditional call, overwrite with real hits count (or sentinel
    // from the function itself). No gate on gn/has_gnames — function has its
    // own guards and will return 0 cleanly if the preconditions aren't met.
    cfg::rt_obj::reflection_hits = -2;
    const std::uint64_t gn = g_gnames_addr.load();
    const int hits = sdk::reflection_dump_offsets(info->base, info->size, gn);
    cfg::rt_obj::reflection_hits = hits;
    char msg[160]{};
    _snprintf_s(msg, _TRUNCATE,
                "reflection: hits=%d gn=0x%llx has_gn=%d has_go=%d",
                hits, (unsigned long long)gn,
                cfg::rt::has_gnames ? 1 : 0,
                cfg::rt_obj::has_gobjects ? 1 : 0);
    OutputDebugStringA(msg);

    // Go Ready immediately — probe runs in the background loop every 3s and
    // mustn't block the attach. actors-scan/dumper can each take tens of
    // seconds, and holding ResolvingSDK while they run leaves the user
    // staring at "Running pattern scan" for minutes.
    g_state = static_cast<int>(State::Ready);
    return true;
}

void background_thread() {
    if (!mem::io().open()) return;
    g_state = static_cast<int>(State::WaitingGame);

    GameMatch current;
    bool      resolved = false;

    // Phase A (pre-resolve): keep polling candidates until we actually attach
    // AND resolve one. A matched-but-un-resolveable candidate is common: the
    // Steam launcher just spawned and its PEB->Ldr isn't populated yet, or it
    // dies between find_pid and module_base. An early return here would leave
    // the overlay stuck in WaitingGame forever even after SoTGame.exe appears
    // a few seconds later.
    //
    // Phase B (post-resolve): watch for an upgrade to a higher-priority
    // candidate or a fresh PID in the same slot.
    while (g_bg_running.load()) {
        if (!resolved) {
            const GameMatch next = poll_best_candidate();
            if (next.pid != 0) {
                g_game_pid = next.pid;
                if (attach_and_resolve(next)) {
                    current  = next;
                    resolved = true;
                    if (current.candidate_index > cfg::kPreferredCandidateIndex) {
                        OutputDebugStringA(
                            "SeaOverlay: paired with fallback candidate, watching for UE binary\n");
                    }
                } else {
                    char buf[160];
                    wsprintfA(buf, "SeaOverlay: attach/resolve failed for candidate[%d] pid=%u, retrying\n",
                              next.candidate_index, next.pid);
                    OutputDebugStringA(buf);
                }
            }
            Sleep(500);
            continue;
        }

        // Phase B: after we have the preferred candidate, keep ONE background
        // thread alive that (a) hot-swaps if a better candidate appears,
        // (b) auto-runs chain probe + scanner every ~3s until chain is OK,
        // (c) re-probes periodically even after OK in case the player
        // transitions world/session and PC ptr changes.
        Sleep(3000);
        if (!g_bg_running.load()) break;

        // Hot-swap check
        const GameMatch next = poll_best_candidate();
        if (next.pid != 0) {
            const bool better_candidate = next.candidate_index < current.candidate_index;
            const bool pid_changed      = next.pid != current.pid;
            if (better_candidate || pid_changed) {
                char buf[160];
                wsprintfA(buf, "SeaOverlay: hot-swap to candidate[%d] pid=%u\n",
                          next.candidate_index, next.pid);
                OutputDebugStringA(buf);
                g_state = static_cast<int>(State::WaitingGame);
                g_game_pid = next.pid;
                if (attach_and_resolve(next)) {
                    current = next;
                }
                continue;
            }
        }

        // Auto chain probe. On success updates g_gw_ptr + g_pc_ptr and
        // patches cfg::kOff_* via scanner. Safe to call every tick.
        try_chain_probe();
    }
}

bool key_edge(int vk) {
    static SHORT last[256]{};
    SHORT now = GetAsyncKeyState(vk);
    bool pressed = (now & 0x8000) && !(last[vk] & 0x8000);
    last[vk] = now;
    return pressed;
}

const char* state_message(State s) {
    switch (s) {
        case State::WaitingPair:  return "Waiting for driver pair (load sotdrv.sys via kdmapper).";
        case State::WaitingGame:  return "Driver paired. Waiting for SoTGame.exe.";
        case State::ResolvingSDK: return "Game found. Running pattern scan.";
        case State::Ready:        return "Ready.";
    }
    return "?";
}

// Last-chance exception logger. If the overlay crashes anywhere, a file at
// %TEMP%\SeaOverlay_crash.txt gets the exception code + fault address + which
// module the IP falls in, so the next session knows what broke without having
// to dig in WER.
LONG WINAPI overlay_crash_filter(EXCEPTION_POINTERS* ep) {
    char path[MAX_PATH]{};
    DWORD n = GetTempPathA(MAX_PATH, path);
    if (n == 0 || n > MAX_PATH - 32) return EXCEPTION_EXECUTE_HANDLER;
    lstrcatA(path, "SeaOverlay_crash.txt");

    FILE* fp = nullptr;
    if (fopen_s(&fp, path, "a") != 0 || !fp) return EXCEPTION_EXECUTE_HANDLER;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(fp, "\n=== SeaOverlay crash %04u-%02u-%02u %02u:%02u:%02u ===\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    if (ep && ep->ExceptionRecord) {
        auto* er = ep->ExceptionRecord;
        fprintf(fp, "ExceptionCode:    0x%08X\n", (unsigned)er->ExceptionCode);
        fprintf(fp, "ExceptionAddress: 0x%p\n", er->ExceptionAddress);
        if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
            fprintf(fp, "AV type:          %s\n",
                er->ExceptionInformation[0] == 0 ? "READ"
                : er->ExceptionInformation[0] == 1 ? "WRITE"
                : "EXEC");
            fprintf(fp, "AV address:       0x%llX\n",
                (unsigned long long)er->ExceptionInformation[1]);
        }
        // Which module the fault address lives in?
        HMODULE mod = nullptr;
        if (GetModuleHandleExA(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                (LPCSTR)er->ExceptionAddress, &mod) && mod) {
            char modname[MAX_PATH]{};
            GetModuleFileNameA(mod, modname, MAX_PATH);
            fprintf(fp, "Module:           %s (base=0x%p)\n", modname, (void*)mod);
            fprintf(fp, "Module offset:    0x%llX\n",
                (unsigned long long)((UINT_PTR)er->ExceptionAddress - (UINT_PTR)mod));
        } else {
            fprintf(fp, "Module:           (none - raw address)\n");
        }
    }
    fclose(fp);
    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    SetUnhandledExceptionFilter(overlay_crash_filter);
    g_ipc_cookie.client_pid = GetCurrentProcessId();

    overlay::Overlay ov;
    if (!ov.create(L"SeaOverlay")) return 1;

    esp::load_json(esp::settings(), esp::settings().config_path);

    std::thread bg(background_thread);

    bool show_menu     = false;
    bool show_dbg      = false;    // driver log panel, F10 toggles
    bool show_hud      = false;    // diag HUD top-right, F11 toggles (silent default)
    bool show_raw_dump = false;    // hex dump around GWorld, F7
    bool running       = true;
    int  last_state_logged = -1;

    char       inject_msg[512] = "";
    ULONGLONG  inject_msg_until = 0;

    static std::vector<char> dbg_buf;
    dbg_buf.reserve(cfg::kDbgRingBytes + 1);

    OutputDebugStringA("SeaOverlay: main loop entered\n");

    while (running) {
        if (!ov.pump()) break;

        if (ov.consume_hotkey_toggle() || key_edge(VK_INSERT)) {
            show_menu = !show_menu;
            OutputDebugStringA(show_menu ? "SeaOverlay: show_menu=on\n" : "SeaOverlay: show_menu=off\n");
        }
        if (key_edge(VK_F10)) {
            show_dbg = !show_dbg;
        }
        if (key_edge(VK_F11)) {
            show_hud = !show_hud;
        }
        if (key_edge(VK_F5)) {
            esp::settings().enabled = !esp::settings().enabled;
            wsprintfA(inject_msg, "F5: ESP = %s",
                      esp::settings().enabled ? "ON" : "OFF");
            inject_msg_until = GetTickCount64() + 2000;
        }
        if (key_edge(VK_F6)) {
            // F6 = Alternative-2 external kernel dumper. Walks GObjects heap,
            // finds PlayerController by class name, reverse-solves chain offsets.
            // Slow (iterates up to 50k objects), prints result to inject_msg.
            const DWORD pid     = g_game_pid.load();
            const std::uint64_t base = g_image_base.load();
            const std::uint64_t gw   = g_gw_ptr.load();
            const std::uint64_t gn   = g_gnames_addr.load();
            if (pid == 0 || base == 0) {
                wsprintfA(inject_msg, "F6: nicht gepaired.");
            } else {
                // Need module size too.
                auto info = mem::io().module_base(cfg::kImageName);
                std::uint64_t size = info ? info->size : 0;
                if (gw == 0 || !cfg::rt::has_gworld) {
                    wsprintfA(inject_msg, "F6: GWorld noch nicht gefunden, warte auf F9 scan zuerst.");
                } else if (gn == 0 || !cfg::rt::has_gnames) {
                    wsprintfA(inject_msg, "F6: GNames nicht resolved - objekt-namen nicht lesbar. F9 nochmal?");
                } else {
                    OutputDebugStringA("SeaOverlay: F6 external kernel dumper start\n");
                    bool ok = sdk::detect_chain_via_gobjects(base, size, gw, gn);
                    wsprintfA(inject_msg,
                              "F6: gobjects=%d walked=%u matches=%u pc=0x%llX gi_off=0x%X lp_off=0x%X pc_off=0x%X %s",
                              (int)cfg::rt_obj::has_gobjects,
                              cfg::rt_obj::walked_objects,
                              cfg::rt_obj::found_classes,
                              (unsigned long long)cfg::rt_obj::detected_pc_ptr,
                              cfg::rt_obj::detected_uworld_gi_off,
                              cfg::rt_obj::detected_gi_lp_off,
                              cfg::rt_obj::detected_lp_pc_off,
                              ok ? "OK" : "fail");
                    (void)ok;
                }
            }
            inject_msg_until = GetTickCount64() + 30000;
        }
        if (key_edge(VK_F7)) {
            show_raw_dump = !show_raw_dump;
        }
        if (key_edge(VK_F8)) {
            toggle_ue5_layout();
            wsprintfA(inject_msg, "F8: layout = %s (POV_Rot=0x%X POV_FOV=0x%X Scene_Loc=0x%X Actor_Root=0x%X)",
                      cfg::kUE5Doubles ? "UE5 doubles" : "UE4 floats",
                      cfg::kOff_POV_Rotation, cfg::kOff_POV_FOV,
                      cfg::kOff_Scene_RelativeLocation, cfg::kOff_Actor_RootComponent);
            inject_msg_until = GetTickCount64() + 10000;
        }
        if (ov.consume_hotkey_quit() || key_edge(VK_END)) { running = false; break; }

        if (key_edge(VK_F9)) {
            // F9 = re-scan + diagnostic dump. Injection path is dead
            // (EAC gates APC, NtCreateThreadEx and PsSetContextThread),
            // so overlay walks UE chain externally via driver reads.
            const DWORD pid     = g_game_pid.load();
            const std::uint64_t base = g_image_base.load();
            if (pid == 0 || base == 0) {
                _snprintf_s(inject_msg, 512, _TRUNCATE,
                          "F9: nicht gepaired (pid=%u base=0x%llX). Starte SoT zuerst.",
                          pid, (unsigned long long)base);
            } else {
                // Re-pull module info (image may have relocated) + rescan sigs.
                auto info = mem::io().module_base(cfg::kImageName);
                if (info) {
                    g_image_base = info->base;
                    cfg::rt::has_gworld = false;
                    cfg::rt::has_gnames = false;
                    cfg::rt::gworld_rva = 0;
                    cfg::rt::gnames_rva = 0;
                    auto report = sdk::resolve_offsets(info->base, info->size);

                    // Probe the chain one step at a time, record first break.
                    const char*   break_at = nullptr;
                    std::uint64_t gw_ptr   = 0;
                    std::uint64_t probe_pc = 0;
                    if (!cfg::rt::has_gworld) {
                        break_at = "GWorld sig not found - pattern needs update";
                    } else if ((gw_ptr = sdk::resolve_gworld(info->base)) == 0) {
                        break_at = "GWorld pointer deref returned 0 / implausible";
                    } else if ((probe_pc = sdk::local_player_controller(gw_ptr)) == 0) {
                        break_at = "PC chain fail";
                    } else {
                        sdk::ViewPOV pov{};
                        if (!sdk::read_pov(probe_pc, pov)) {
                            break_at = "POV read fail (PCM/CameraCache offset)";
                        }
                    }

                    // If PC chain broke, run brute-force scanner and retry.
                    sdk::ChainScanResult scan{};
                    if (break_at && gw_ptr != 0) {
                        scan = sdk::auto_find_offsets(gw_ptr);
                        if (scan.hit) {
                            // Chain offsets patched in cfg::*. Retry probe.
                            probe_pc = sdk::local_player_controller(gw_ptr);
                            if (probe_pc != 0) {
                                sdk::ViewPOV pov2{};
                                break_at = sdk::read_pov(probe_pc, pov2)
                                    ? nullptr
                                    : "POV read fail even after scan";
                            } else {
                                break_at = "PC chain still broken after scan";
                            }
                        }
                    }

                    // Cache for raw-dump HUD and any later probes.
                    g_gw_ptr = gw_ptr;
                    g_pc_ptr = probe_pc;

                    if (break_at) {
                        _snprintf_s(inject_msg, 512, _TRUNCATE,
                                  "F9: gw_rva=0x%llX gw=0x%llX pc=0x%llX scan(chk=%u hit=%d gi=0x%X lp=0x%X pc=0x%X) brk=%s",
                                  (unsigned long long)report.gworld_rva,
                                  (unsigned long long)gw_ptr,
                                  (unsigned long long)probe_pc,
                                  scan.checked, (int)scan.hit,
                                  scan.gi_off, scan.lp_arr_off, scan.lp_pc_off,
                                  break_at ? break_at : "?");
                    } else {
                        _snprintf_s(inject_msg, 512, _TRUNCATE,
                                  "F9 OK: gw_rva=0x%llX gw=0x%llX pc=0x%llX offs(gi=0x%X lp=0x%X pc=0x%X) -- ESP live",
                                  (unsigned long long)report.gworld_rva,
                                  (unsigned long long)gw_ptr,
                                  (unsigned long long)probe_pc,
                                  cfg::kOff_UWorld_OwningGameInstance,
                                  cfg::kOff_GameInstance_LocalPlayers,
                                  cfg::kOff_LocalPlayer_PlayerController);
                    }
                } else {
                    _snprintf_s(inject_msg, 512, _TRUNCATE, "F9: module_base failed");
                }
            }
            inject_msg_until = GetTickCount64() + 30000;
        }

        const int st_i = g_state.load();
        const State st = static_cast<State>(st_i);
        if (st_i != last_state_logged) {
            char buf[64];
            wsprintfA(buf, "SeaOverlay: state=%d\n", st_i);
            OutputDebugStringA(buf);
            last_state_logged = st_i;
        }

        ov.set_visible(true);
        ov.set_clickable(show_menu);

        ov.begin_frame();

        if (st == State::Ready) {
            const auto frame = esp::capture(g_image_base.load(), g_gnames_addr.load());
            esp::draw(frame);
        }

        if (st != State::Ready || show_menu) {
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->AddRectFilled(ImVec2(8, 8), ImVec2(600, 40),
                              IM_COL32(0, 0, 0, 220));
            dl->AddText(ImVec2(16, 14), IM_COL32(255, 255, 255, 255),
                        state_message(st));
        }

        // Diag HUD top-right. Silent by default, F11 toggles.
        // Width 420px, height ~160px.
        // All prints via _snprintf_s — wsprintfA butchers %llX (prints
        // literal "X" instead of the 64-bit hex), which is why every
        // address field showed "0x1X" for days.
        if (show_hud) {
            const float screen_w = static_cast<float>(GetSystemMetrics(SM_CXSCREEN));
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            const float hud_x = screen_w - 436.0f;
            dl->AddRectFilled(ImVec2(hud_x - 4, 8), ImVec2(screen_w - 8, 170),
                              IM_COL32(0, 0, 0, 200));
            char buf[256];
            float y = 14.0f;
            _snprintf_s(buf, 256, _TRUNCATE, "SoT ESP diag -- state=%d pid=%u", st_i, g_game_pid.load());
            dl->AddText(ImVec2(hud_x, y), IM_COL32(180, 255, 180, 255), buf); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "base=0x%llX gw_rva=0x%llX",
                      (unsigned long long)g_image_base.load(),
                      (unsigned long long)cfg::rt::gworld_rva);
            dl->AddText(ImVec2(hud_x, y), IM_COL32(255, 255, 255, 255), buf); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "gw_ptr=0x%llX pc_ptr=0x%llX",
                      (unsigned long long)g_gw_ptr.load(),
                      (unsigned long long)g_pc_ptr.load());
            const bool chain_ok = g_pc_ptr.load() != 0;
            dl->AddText(ImVec2(hud_x, y),
                        chain_ok ? IM_COL32(120, 255, 120, 255)
                                 : IM_COL32(255, 160, 120, 255), buf); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "offs gi=0x%X lp=0x%X pc=0x%X pcm=0x%X",
                      cfg::kOff_UWorld_OwningGameInstance,
                      cfg::kOff_GameInstance_LocalPlayers,
                      cfg::kOff_LocalPlayer_PlayerController,
                      cfg::kOff_PC_PlayerCameraManager);
            dl->AddText(ImVec2(hud_x, y), IM_COL32(200, 200, 255, 255), buf); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "POV rot=0x%X fov=0x%X layout=%s",
                      cfg::kOff_POV_Rotation,
                      cfg::kOff_POV_FOV,
                      cfg::kUE5Doubles ? "UE5-double" : "UE4-float");
            dl->AddText(ImVec2(hud_x, y), IM_COL32(200, 200, 255, 255), buf); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "gobj=%d walked=%u matches=%u detPC=0x%llX",
                      (int)cfg::rt_obj::has_gobjects,
                      cfg::rt_obj::walked_objects,
                      cfg::rt_obj::found_classes,
                      (unsigned long long)cfg::rt_obj::detected_pc_ptr);
            dl->AddText(ImVec2(hud_x, y),
                        cfg::rt_obj::has_gobjects
                            ? IM_COL32(120, 255, 120, 255)
                            : IM_COL32(200, 200, 200, 255), buf); y += 14;
            dl->AddText(ImVec2(hud_x, y), IM_COL32(180, 180, 180, 255),
                        "F5 ESP F6 dumper F7 raw F8 layout F9 scan F10 log F11 hud"); y += 14;
            _snprintf_s(buf, 256, _TRUNCATE, "ESP=%s", esp::settings().enabled ? "ON" : "OFF");
            dl->AddText(ImVec2(hud_x, y),
                        esp::settings().enabled
                            ? IM_COL32(120, 255, 120, 255)
                            : IM_COL32(255, 160, 120, 255), buf);
        }

        if (inject_msg[0] && GetTickCount64() < inject_msg_until) {
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->AddRectFilled(ImVec2(8, 48), ImVec2(680, 80),
                              IM_COL32(0, 0, 0, 220));
            dl->AddText(ImVec2(16, 54), IM_COL32(255, 220, 120, 255),
                        inject_msg);
        } else if (inject_msg[0]) {
            inject_msg[0] = 0;
        }

        esp::draw_menu(show_menu);

        // Driver debug-ring panel. Reads ring buffer sitting at the end of
        // the shared pool (same kernel allocation the driver IPC uses), so
        // no extra section or handle is involved. F10 toggles.
        //
        // v6.8: panel now ALWAYS renders when show_dbg is on. If IPC is not
        // paired yet, the panel shows a diagnostic page instead of the ring
        // — this is the only way to see what went wrong when the pair never
        // completes (the ring lives inside the shared pool we never got).
        if (show_dbg) {
            ImGui::SetNextWindowSize(ImVec2(960, 420), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowBgAlpha(0.85f);
            if (ImGui::Begin("Driver Log (sotdrv) - F10 toggle")) {
                if (mem::io().shared) {
                    auto* r = mem::debug_ring(mem::io().shared);
                    if (r) {
                        const std::uint32_t cap = r->capacity ? r->capacity
                                                              : (cfg::kDbgRingBytes - 16);
                        const std::uint32_t pos = r->write_pos;
                        const bool wrap        = r->wrapped != 0;
                        dbg_buf.clear();
                        if (wrap) {
                            dbg_buf.insert(dbg_buf.end(), r->buffer + pos, r->buffer + cap);
                            dbg_buf.insert(dbg_buf.end(), r->buffer,       r->buffer + pos);
                        } else {
                            dbg_buf.insert(dbg_buf.end(), r->buffer,       r->buffer + pos);
                        }
                        dbg_buf.push_back('\0');

                        ImGui::Text("ring pos=%u cap=%u wrapped=%d  bytes=%zu",
                                    pos, cap, (int)wrap, dbg_buf.size());
                        ImGui::Separator();
                        ImGui::BeginChild("scroll", ImVec2(0, 0), true,
                                          ImGuiWindowFlags_HorizontalScrollbar);
                        ImGui::TextUnformatted(dbg_buf.data(),
                                               dbg_buf.data() + dbg_buf.size() - 1);
                        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 24.0f)
                            ImGui::SetScrollHereY(1.0f);
                        ImGui::EndChild();
                    } else {
                        ImGui::TextColored(ImVec4(1,0.6f,0,1),
                            "Shared buffer exists aber debug_ring pointer null.");
                    }
                } else {
                    // No pair -> no shared buffer -> no ring. Render diagnostic
                    // page so the user can see WHY the pair didn't happen.
                    ImGui::TextColored(ImVec4(1,0.3f,0.3f,1),
                        "DRIVER NICHT GEPAIRED - shared buffer ist NULL");
                    ImGui::Separator();
                    ImGui::TextWrapped("Overlay findet keinen gepairten driver. Moegliche Ursachen:");
                    ImGui::BulletText("sotdrv.sys ist nicht geladen (KDU fail vor overlay start)");
                    ImGui::BulletText("sotdrv.sys ist geladen aber DriverEntry hat 'second instance' bailed");
                    ImGui::BulletText("sotdrv.sys worker_thread ist noch im 5s settle (warte kurz)");
                    ImGui::BulletText("Overlay-Prozess hat keinen IPC-cookie in der PE Section");
                    ImGui::BulletText("Overlay nicht als Admin gestartet (kein MDL map moeglich)");
                    ImGui::Separator();
                    ImGui::Text("Overlay PID:              %u", (unsigned)GetCurrentProcessId());
                    // DIY admin check via process token elevation state.
                    bool is_admin = false;
                    HANDLE tok = nullptr;
                    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
                        TOKEN_ELEVATION elev{};
                        DWORD got = 0;
                        if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &got)) {
                            is_admin = elev.TokenIsElevated != 0;
                        }
                        CloseHandle(tok);
                    }
                    ImGui::Text("Overlay Admin:            %s",
                        is_admin ? "YES" : "NO (das ist das problem!)");
                    ImGui::Text("Cookie magic erwartet:    0x%016llX",
                        (unsigned long long)cfg::kCookieMagic);
                    ImGui::Separator();
                    ImGui::TextWrapped("Workflow wenn driver vor overlay geladen wurde:");
                    ImGui::BulletText("Overlay beenden (END Taste)");
                    ImGui::BulletText("MASTER.bat neu starten (ladet neu)");
                    ImGui::BulletText("ODER: nur overlay via RESTART_ESP.bat neu starten");
                    ImGui::Separator();
                    ImGui::TextWrapped(
                        "Workflow wenn driver nach overlay geladen wurde:");
                    ImGui::BulletText("Overlay weiterlaufen lassen");
                    ImGui::BulletText("Warte 5-10 Sekunden nach KDU-fertig");
                    ImGui::BulletText("Driver worker pairt dann automatisch mit uns");
                }
            }
            ImGui::End();
        }

        // F7 raw-byte HUD. Shows 256 bytes around whichever pointer you pick
        // (GWorld / PlayerController / custom address). Useful when scanner
        // finds a self-consistent chain but ESP shows no actors - inspect the
        // struct layout with ReClass.NET to tune offsets manually.
        if (show_raw_dump && mem::io().shared) {
            static std::uint64_t probe_base = 0;
            static std::uint32_t probe_bytes = 256;
            static int           probe_target = 0;   // 0=gw 1=pc 2=custom
            static char          probe_custom[32] = "0";

            ImGui::SetNextWindowSize(ImVec2(680, 400), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowBgAlpha(0.9f);
            if (ImGui::Begin("Raw Bytes (F7 toggle)")) {
                ImGui::RadioButton("GWorld ptr", &probe_target, 0); ImGui::SameLine();
                ImGui::RadioButton("PlayerCtrl", &probe_target, 1); ImGui::SameLine();
                ImGui::RadioButton("Custom",     &probe_target, 2);
                if (probe_target == 2) {
                    ImGui::InputText("hex addr", probe_custom, sizeof(probe_custom));
                }
                ImGui::SliderInt("bytes", reinterpret_cast<int*>(&probe_bytes), 64, 1024);
                if (ImGui::Button("Read")) {
                    if (probe_target == 0) probe_base = g_gw_ptr.load();
                    else if (probe_target == 1) probe_base = g_pc_ptr.load();
                    else { probe_base = std::strtoull(probe_custom, nullptr, 16); }
                }
                ImGui::Text("Base: 0x%016llX", (unsigned long long)probe_base);
                ImGui::Separator();

                if (probe_base && mem::plausible(probe_base)) {
                    std::vector<std::uint8_t> buf(probe_bytes, 0);
                    bool ok = mem::io().read_raw(probe_base, buf.data(), probe_bytes);
                    ImGui::BeginChild("hex", ImVec2(0, 0), true,
                                      ImGuiWindowFlags_HorizontalScrollbar);
                    if (!ok) {
                        ImGui::TextUnformatted("read failed");
                    } else {
                        for (std::uint32_t row = 0; row < probe_bytes; row += 16) {
                            char line[256];
                            int  n = std::snprintf(line, sizeof(line),
                                "+0x%03X: ", row);
                            for (std::uint32_t i = 0; i < 16 && row + i < probe_bytes; ++i) {
                                n += std::snprintf(line + n, sizeof(line) - n,
                                    "%02X ", buf[row + i]);
                            }
                            n += std::snprintf(line + n, sizeof(line) - n, "  ");
                            for (std::uint32_t i = 0; i < 16 && row + i < probe_bytes; ++i) {
                                char c = static_cast<char>(buf[row + i]);
                                line[n++] = (c >= 0x20 && c < 0x7F) ? c : '.';
                            }
                            line[n] = 0;
                            ImGui::TextUnformatted(line);
                        }
                        // Pointer interpretation column: every 8 bytes as qword
                        ImGui::Separator();
                        ImGui::TextUnformatted("qwords (every +0x8, plausible pointer marked *):");
                        for (std::uint32_t i = 0; i + 8 <= probe_bytes; i += 8) {
                            std::uint64_t q = *reinterpret_cast<std::uint64_t*>(buf.data() + i);
                            bool pl = mem::plausible(q);
                            ImGui::Text("+0x%03X = 0x%016llX%s", i,
                                        (unsigned long long)q, pl ? "  *" : "");
                        }
                    }
                    ImGui::EndChild();
                } else {
                    ImGui::TextUnformatted("Keine base. Druck F9 im SoT fuer scan,");
                    ImGui::TextUnformatted("dann hier 'Read' -> GWorld ptr auswaehlen.");
                }
            }
            ImGui::End();
        }

        ov.end_frame();
    }

    g_bg_running = false;
    if (bg.joinable()) bg.detach();
    return 0;
}
