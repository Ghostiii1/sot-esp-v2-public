#pragma once

#include <Windows.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <optional>
#include <cstdio>

#include "imgui.h"
#include "config.hpp"
#include "memory.hpp"
#include "sdk.hpp"

namespace esp {

struct Settings {
    bool  enabled        = true;
    bool  draw_boxes     = true;
    bool  draw_names     = true;
    bool  draw_distance  = true;
    bool  draw_snaplines = false;
    bool  overlay_clickable = false;

    float max_distance   = cfg::kMaxDrawDistance;
    float min_distance   = cfg::kMinDrawDistance;

    float color_box[4]   = { 0.95f, 0.95f, 0.95f, 1.0f };
    float color_name[4]  = { 1.0f,  1.0f,  1.0f,  1.0f };
    float color_snap[4]  = { 0.80f, 0.80f, 0.80f, 1.0f };

    float box_thickness  = 1.5f;

    char  config_path[260] = "sea_esp.json";
};

inline Settings& settings() {
    static Settings s;
    return s;
}

// Diagnostic counters surfaced in sys tab so we can see WHY boxes aren't drawn.
struct DiagCounters {
    int actors_total    = 0;  // how many Level.Actors snapshot returned
    int actors_in_range = 0;  // passed min/max distance
    int actors_w2s_ok   = 0;  // projection succeeded
    int actors_drawn    = 0;  // boxes/names actually emitted
    int last_level_actors_num = 0;  // raw TArray Num from Level
};
inline DiagCounters& diag() {
    static DiagCounters d;
    return d;
}

inline bool save_json(const Settings& s, const char* path) {
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || !f) return false;
    std::fprintf(f,
        "{\n"
        "  \"enabled\": %d,\n"
        "  \"draw_boxes\": %d,\n"
        "  \"draw_names\": %d,\n"
        "  \"draw_distance\": %d,\n"
        "  \"draw_snaplines\": %d,\n"
        "  \"max_distance\": %f,\n"
        "  \"min_distance\": %f,\n"
        "  \"color_box\": [%f,%f,%f,%f],\n"
        "  \"color_name\": [%f,%f,%f,%f],\n"
        "  \"color_snap\": [%f,%f,%f,%f],\n"
        "  \"box_thickness\": %f\n"
        "}\n",
        s.enabled, s.draw_boxes, s.draw_names, s.draw_distance, s.draw_snaplines,
        s.max_distance, s.min_distance,
        s.color_box[0], s.color_box[1], s.color_box[2], s.color_box[3],
        s.color_name[0], s.color_name[1], s.color_name[2], s.color_name[3],
        s.color_snap[0], s.color_snap[1], s.color_snap[2], s.color_snap[3],
        s.box_thickness);
    std::fclose(f);
    return true;
}

inline bool load_json(Settings& s, const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss; ss << f.rdbuf();
    const std::string j = ss.str();
    auto find_int = [&](const char* key, int& out) {
        auto p = j.find(key); if (p == std::string::npos) return;
        p = j.find(':', p); if (p == std::string::npos) return;
        out = std::atoi(j.c_str() + p + 1);
    };
    auto find_float = [&](const char* key, float& out) {
        auto p = j.find(key); if (p == std::string::npos) return;
        p = j.find(':', p); if (p == std::string::npos) return;
        out = static_cast<float>(std::atof(j.c_str() + p + 1));
    };
    auto find_vec4 = [&](const char* key, float out[4]) {
        auto p = j.find(key); if (p == std::string::npos) return;
        p = j.find('[', p); if (p == std::string::npos) return;
        auto e = j.find(']', p); if (e == std::string::npos) return;
        const std::string body = j.substr(p + 1, e - p - 1);
        std::sscanf(body.c_str(), "%f,%f,%f,%f", &out[0], &out[1], &out[2], &out[3]);
    };
    int v = 0;
    find_int("enabled", v);        s.enabled = v != 0;
    find_int("draw_boxes", v);     s.draw_boxes = v != 0;
    find_int("draw_names", v);     s.draw_names = v != 0;
    find_int("draw_distance", v);  s.draw_distance = v != 0;
    find_int("draw_snaplines", v); s.draw_snaplines = v != 0;
    find_float("max_distance", s.max_distance);
    find_float("min_distance", s.min_distance);
    find_vec4("color_box", s.color_box);
    find_vec4("color_name", s.color_name);
    find_vec4("color_snap", s.color_snap);
    find_float("box_thickness", s.box_thickness);
    return true;
}

inline std::uint32_t pack_color(const float c[4]) {
    auto b = static_cast<std::uint8_t>(c[2] * 255.0f);
    auto g = static_cast<std::uint8_t>(c[1] * 255.0f);
    auto r = static_cast<std::uint8_t>(c[0] * 255.0f);
    auto a = static_cast<std::uint8_t>(c[3] * 255.0f);
    return (a << 24) | (b << 16) | (g << 8) | r;
}

struct Frame {
    sdk::ViewPOV             pov;
    sdk::Viewport            vp;
    std::vector<sdk::Actor>  actors;
    std::uint64_t            local_pawn = 0;
    bool                     chain_ok = false;
    const char*              gate_reason = nullptr;
};

inline Frame capture(std::uint64_t image_base, std::uint64_t gnames_addr) {
    Frame f{};
    f.vp.width  = static_cast<float>(GetSystemMetrics(SM_CXSCREEN));
    f.vp.height = static_cast<float>(GetSystemMetrics(SM_CYSCREEN));

    if (!cfg::chain_ready()) {
        f.gate_reason = "ESP disabled: chain_ready = false (chain offsets gated in config.hpp).";
        return f;
    }
    std::uint64_t gw_ptr = sdk::resolve_gworld(image_base);
    if (gw_ptr == 0) { f.gate_reason = "GWorld read failed"; return f; }

    std::uint64_t pc = sdk::local_player_controller(gw_ptr);
    if (pc == 0) { f.gate_reason = "PlayerController chain failed"; return f; }

    sdk::ViewPOV pov{};
    if (!sdk::read_pov(pc, pov)) { f.gate_reason = "POV read failed"; return f; }

    std::uint64_t local_pawn = 0;
    mem::read(pc + cfg::kOff_PC_AcknowledgedPawn, local_pawn);

    f.pov = pov;
    f.local_pawn = local_pawn;
    f.actors = sdk::snapshot_actors(gw_ptr, gnames_addr);
    f.chain_ok = true;
    return f;
}

inline void draw(const Frame& frame) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const Settings& s = settings();
    if (!s.enabled) return;

    if (!frame.chain_ok) {
        if (frame.gate_reason) {
            dl->AddText(ImVec2(16, 16), 0xFFFFFFFF, frame.gate_reason);
        }
        return;
    }

    const std::uint32_t c_box  = pack_color(s.color_box);
    const std::uint32_t c_name = pack_color(s.color_name);
    const std::uint32_t c_snap = pack_color(s.color_snap);

    const float cx = frame.vp.width * 0.5f;
    const float cy = frame.vp.height;

    DiagCounters& dc = diag();
    dc.actors_total    = static_cast<int>(frame.actors.size());
    dc.actors_in_range = 0;
    dc.actors_w2s_ok   = 0;
    dc.actors_drawn    = 0;

    for (const auto& a : frame.actors) {
        if (a.ptr == frame.local_pawn) continue;
        const double d = sdk::distance(frame.pov.location, a.world_location);
        if (d < s.min_distance || d > s.max_distance) continue;
        ++dc.actors_in_range;

        float sx = 0, sy = 0;
        if (!sdk::world_to_screen(a.world_location, frame.pov, frame.vp, sx, sy)) continue;
        ++dc.actors_w2s_ok;

        const float scale = 2000.0f / static_cast<float>(d + 1.0);
        const float half_w = scale * 0.5f;
        const float h = scale * 2.0f;

        if (s.draw_boxes) {
            dl->AddRect(ImVec2(sx - half_w, sy - h),
                        ImVec2(sx + half_w, sy + h * 0.1f),
                        c_box, 0.0f, 0, s.box_thickness);
        }
        if (s.draw_snaplines) {
            dl->AddLine(ImVec2(cx, cy), ImVec2(sx, sy + h * 0.1f), c_snap, 1.0f);
        }
        if (s.draw_names && !a.name.empty()) {
            dl->AddText(ImVec2(sx - half_w, sy - h - 14), c_name, a.name.c_str());
        }
        if (s.draw_distance) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.0fm", d / 100.0);
            dl->AddText(ImVec2(sx - half_w, sy + h * 0.1f + 2), c_name, buf);
        }
        ++dc.actors_drawn;
    }
}

inline void draw_menu(bool& show_menu) {
    if (!show_menu) return;
    Settings& s = settings();

    ImGui::SetNextWindowSize(ImVec2(260, 260), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("sea esp", &show_menu, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End(); return;
    }

    if (ImGui::BeginTabBar("##t")) {
        if (ImGui::BeginTabItem("esp")) {
            ImGui::Checkbox("on",        &s.enabled);
            ImGui::Checkbox("boxes",     &s.draw_boxes);
            ImGui::Checkbox("names",     &s.draw_names);
            ImGui::Checkbox("dist",      &s.draw_distance);
            ImGui::Checkbox("snap",      &s.draw_snaplines);
            ImGui::SliderFloat("th",   &s.box_thickness, 0.5f, 4.0f);
            ImGui::SliderFloat("min",  &s.min_distance, 0.0f, 10000.0f);
            ImGui::SliderFloat("max",  &s.max_distance, 1000.0f, 1000000.0f);
            ImGui::ColorEdit4("box",  s.color_box, ImGuiColorEditFlags_NoInputs);
            ImGui::ColorEdit4("name", s.color_name, ImGuiColorEditFlags_NoInputs);
            ImGui::ColorEdit4("snap", s.color_snap, ImGuiColorEditFlags_NoInputs);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("sys")) {
            ImGui::Checkbox("click", &s.overlay_clickable);
            ImGui::TextDisabled("INS=menu  END=exit  F11=hud");
            ImGui::Separator();
            ImGui::Text("gw %s 0x%llX",
                cfg::rt::has_gworld ? "+" : "-",
                static_cast<unsigned long long>(cfg::rt::gworld_rva));
            ImGui::Text("gn %s 0x%llX",
                cfg::rt::has_gnames ? "+" : "-",
                static_cast<unsigned long long>(cfg::rt::gnames_rva));
            ImGui::Text("gi 0x%X  lp 0x%X",
                cfg::kOff_UWorld_OwningGameInstance,
                cfg::kOff_GameInstance_LocalPlayers);
            ImGui::Text("pc 0x%X  pcm 0x%X",
                cfg::kOff_LocalPlayer_PlayerController,
                cfg::kOff_PC_PlayerCameraManager);
            const DiagCounters& dc = diag();
            ImGui::Separator();
            ImGui::Text("actors %d  range %d", dc.actors_total, dc.actors_in_range);
            ImGui::Text("w2s %d    drawn %d", dc.actors_w2s_ok, dc.actors_drawn);
            ImGui::Text("pL 0x%X  lvl.Actors 0x%X",
                cfg::kOff_UWorld_PersistentLevel,
                cfg::kOff_Level_Actors);
            ImGui::Text("anchor %s   refl %d/9",
                cfg::rt_obj::anchor_is_pcm ? "PCM" : "PC",
                cfg::rt_obj::reflection_hits);
            if (cfg::rt::last_message && *cfg::rt::last_message)
                ImGui::TextWrapped("%s", cfg::rt::last_message);
            if (cfg::rt_obj::last_message && *cfg::rt_obj::last_message)
                ImGui::TextWrapped("%s", cfg::rt_obj::last_message);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("cfg")) {
            ImGui::InputText("##p", s.config_path, sizeof(s.config_path));
            if (ImGui::Button("save")) save_json(s, s.config_path);
            ImGui::SameLine();
            if (ImGui::Button("load")) load_json(s, s.config_path);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

} // namespace esp
