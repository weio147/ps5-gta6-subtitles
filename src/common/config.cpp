#include "config.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace gamesub {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool to_bool(const std::string& v) {
    return v == "1" || v == "true" || v == "on" || v == "yes";
}

} // namespace

bool Config::load(const std::string& path, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "config not found: " + path + " (using defaults)";
        return false;
    }
    char buf[512];
    int lineno = 0;
    while (std::fgets(buf, sizeof(buf), f)) {
        ++lineno;
        std::string line = trim(buf);
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF) line = line.substr(3); // BOM
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(line.substr(0, eq));
        std::string v = line.substr(eq + 1);
        for (size_t i = 1; i < v.size(); ++i) { // "value   ; comment"
            if ((v[i] == ';' || v[i] == '#') && (v[i - 1] == ' ' || v[i - 1] == '\t')) {
                v.resize(i);
                break;
            }
        }
        v = trim(v);
        const int iv = std::atoi(v.c_str());
        const double dv = std::atof(v.c_str());
        if (k == "root_dir") root_dir = v;
        else if (k == "audio_source") audio_source = v;
        else if (k == "replay_wav") replay_wav = v;
        else if (k == "poll_ms") poll_ms = iv;
        else if (k == "mic_device_index") mic_device_index = iv;
        else if (k == "input_gain") input_gain = dv;
        else if (k == "silence_db") silence_db = dv;
        else if (k == "sensitivity") sensitivity = iv;
        else if (k == "worker_threads") worker_threads = iv;
        else if (k == "step_interval_ms") step_interval_ms = iv;
        else if (k == "radio_enabled") radio_enabled = to_bool(v);
        else if (k == "npc_enabled") npc_enabled = to_bool(v);
        else if (k == "music_enabled") music_enabled = to_bool(v);
        else if (k == "police_enabled") police_enabled = to_bool(v);
        else if (k == "police_step_ms") police_step_ms = iv;
        else if (k == "police_phases") police_phases = iv;
        else if (k == "npc_over_radio") npc_over_radio = to_bool(v);
        else if (k == "display_mode") display_mode = iv;
        else if (k == "size") size = iv;
        else if (k == "position") position = v;
        else if (k == "music_position") music_position = v;
        else if (k == "offset_ms") offset_ms = iv;
        else if (k == "caption_hold_ms") caption_hold_ms = iv;
        else if (k == "http_enabled") http_enabled = to_bool(v);
        else if (k == "http_port") http_port = iv;
        else if (k == "overlay_enabled") overlay_enabled = to_bool(v);
        else if (k == "overlay_target") overlay_target = v;
        else if (k == "overlay_motion") overlay_motion = to_bool(v);
        else if (k == "overlay_veil") overlay_veil = to_bool(v);
        else if (k == "overlay_fps") overlay_fps = iv;
        else if (k == "overlay_delta") overlay_delta = to_bool(v);
        else if (k == "overlay_fm_tx") overlay_fm_tx = iv;
        else if (k == "overlay_fm_ty") overlay_fm_ty = iv;
        else if (k == "overlay_dialogue_y") overlay_dialogue_y = dv;
        else if (k == "overlay_npc_y") overlay_npc_y = dv;
        else if (k == "overlay_lyrics_x") overlay_lyrics_x = dv;
        else if (k == "overlay_lyrics_y") overlay_lyrics_y = dv;
        else if (k == "overlay_police_x") overlay_police_x = dv;
        else if (k == "overlay_police_y") overlay_police_y = dv;
        else if (k == "notify_with_overlay") notify_with_overlay = to_bool(v);
        else if (k == "notify_enabled") notify_enabled = to_bool(v);
        else if (k == "notify_min_interval_ms") notify_min_interval_ms = iv;
        else if (k == "run_seconds") run_seconds = iv;
        else if (k == "stats_interval_s") stats_interval_s = iv;
        else if (k == "log_steps") log_steps = to_bool(v);
        else {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "unknown key '%s' at line %d; ", k.c_str(), lineno);
            err += msg;
        }
    }
    std::fclose(f);
    clamp();
    return true;
}

void Config::clamp() {
    display_mode = std::clamp(display_mode, 0, 2);
    size = std::clamp(size, 0, 2);
    sensitivity = std::clamp(sensitivity, 0, 2);
    worker_threads = std::clamp(worker_threads, 1, 4);
    poll_ms = std::clamp(poll_ms, 5, 150);
    run_seconds = std::max(0, run_seconds);
    stats_interval_s = std::clamp(stats_interval_s, 2, 600);
    if (audio_source != "replay") audio_source = "avcap2";
    step_interval_ms = std::clamp(step_interval_ms, 250, 2000);
    police_step_ms = std::clamp(police_step_ms, 200, 1000);
    police_phases = std::clamp(police_phases, 1, 4);
    offset_ms = std::clamp(offset_ms, -5000, 5000);
    caption_hold_ms = std::clamp(caption_hold_ms, 0, 20000);
    input_gain = std::clamp(input_gain, 0.05, 20.0);
    silence_db = std::clamp(silence_db, -100.0, -20.0);
    notify_min_interval_ms = std::clamp(notify_min_interval_ms, 300, 10000);
    if (position != "top" && position != "aboveOfficial") position = "belowOfficial";
    if (music_position != "left") music_position = "right";
    if (http_port <= 0 || http_port > 65535) http_port = 8765;
    if (overlay_target != "gs" && overlay_target != "fm") overlay_target = "auto";
    overlay_fps = std::clamp(overlay_fps, 5, 30);
    overlay_fm_tx = std::clamp(overlay_fm_tx, 0, 26); // the slot is 4 tiles wide
    overlay_fm_ty = std::clamp(overlay_fm_ty, 0, 9);  // and 8 tall, in 30 x 17
    for (double* f : {&overlay_dialogue_y, &overlay_npc_y, &overlay_lyrics_x, &overlay_lyrics_y, &overlay_police_x,
                      &overlay_police_y})
        *f = std::clamp(*f, 0.0, 0.95);
}

} // namespace gamesub
