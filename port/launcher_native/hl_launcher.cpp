// Hercules launcher, compiled into the game executable.
//
// Runs before the game (psx_game_launcher.h): a 4:3 stage in the style of the
// 1997 title menus (main menu, level select, options, save states, five
// languages), drawn with SDL3 from art decoded off the player's own disc
// (hl_data). "Play" writes settings.toml and mods/state.toml like the Python
// launcher did, then runs this same executable with --no-launcher and waits.
#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "hl_data.h"
#include "texture_image_decode.h"
#include "hl_strings.h"
#include "psx_game_launcher.h"
#include "touch_pad.h"   /* psx_android_haptic */
#if defined(__ANDROID__)
#include <jni.h>
#endif
#include "psx_game_menu.h"

// The framework's keyboard bindings (runtime/include/psx_keybinds.h; that
// header pulls in an SDL2 compatibility layer, so only what is used here,
// with the button order of enum PsxKeybindButton).
extern "C" {
const char* psx_keybinds_button_name(int button);
SDL_Scancode psx_keybinds_get_button(int player, int button);
void psx_keybinds_set_button(int player, int button, SDL_Scancode sc);
void psx_keybinds_set_button_alt(int player, int button, SDL_Scancode sc);
void psx_keybinds_reset_player(int player);
void psx_keybinds_save(void);
}
enum {
    PSX_KB_UP = 0, PSX_KB_DOWN, PSX_KB_LEFT, PSX_KB_RIGHT, PSX_KB_CROSS, PSX_KB_CIRCLE, PSX_KB_SQUARE,
    PSX_KB_TRIANGLE, PSX_KB_L1, PSX_KB_R1, PSX_KB_L2, PSX_KB_R2, PSX_KB_L3, PSX_KB_R3, PSX_KB_START,
    PSX_KB_SELECT, PSX_KB_LS_UP, PSX_KB_LS_DOWN, PSX_KB_LS_LEFT, PSX_KB_LS_RIGHT
};

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId(void);
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace hl {
namespace {

constexpr int W = 320, H = 256, SC = 4;           // stage in PAL pixels, drawn at 4x
// The five PAL releases (hercules/docs/pal_versions.md). Each disc holds one
// language and needs its own build: the launcher's language picks the
// release, the player supplies that release's disc. The German build sits in
// the game folder, the others in lang/<id>/ (own game.toml, saves, caches;
// settings, keys, discs and HD packs stay in the game folder).
struct Release { const char* lang; const char* id; const char* boot; uint32_t dist_table; };
const Release kReleases[] = {
    {"de", "SCES-00893", "SCES_008.93", 0x8006AB3B}, {"en", "SCES-00891", "SCES_008.91", 0x8006AB4F},
    {"fr", "SCES-00892", "SCES_008.92", 0x8006AB3F}, {"it", "SCES-00894", "SCES_008.94", 0x8006AB3B},
    {"es", "SCES-00895", "SCES_008.95", 0x8006AB03},
};
#ifndef HERCULES_GAME_ID
#define HERCULES_GAME_ID "SCES-00893"
#endif
const char* const OWN_ID = HERCULES_GAME_ID;     // the release this exe was built for
// PayPal donation page behind the main menu's donate button; empty hides it.
const char* const kDonateUrl = "https://www.paypal.com/donate/?hosted_button_id=GSN43PWRB92P8";
const Release& release(const std::string& id) {
    for (const auto& r : kReleases) if (id == r.id) return r;
    return kReleases[0];
}
const Release* release_for_lang(const std::string& lang) {
    for (const auto& r : kReleases) if (lang == r.lang) return &r;
    return nullptr;
}

// --------------------------------------------------------------- utilities
std::u32string utf32(const std::string& s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = s[i];
        char32_t cp;
        int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
        else { cp = c & 0x07; n = 4; }
        for (int k = 1; k < n && i + k < s.size(); ++k) cp = (cp << 6) | (s[i + k] & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}

char32_t upper(char32_t c) {
    if (c >= U'a' && c <= U'z') return c - 32;
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7)) return c - 32;     // Latin-1 lower -> upper
    return c;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

bool write_atomic(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
    }
    fs::rename(tmp, p, ec);
    return !ec;
}

// Tiny TOML reader for the flat keys we need: [section] key = value.
std::map<std::string, std::string> toml_flat(const std::string& text) {
    std::map<std::string, std::string> out;
    std::string section;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') { section = trim(line.substr(1, line.find(']') - 1)); continue; }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string v = trim(line.substr(eq + 1));
        if (!v.empty() && v[0] == '"') v = v.substr(1, v.find('"', 1) - 1);
        else v = trim(v.substr(0, v.find('#')));
        out[(section.empty() ? "" : section + ".") + trim(line.substr(0, eq))] = v;
    }
    return out;
}

std::string toml_str(const std::string& s) {
    std::string o = "\"";
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o + "\"";
}

// ---------------------------------------------------------------- settings
// Same keys and defaults as launcher/hercules_launcher.py DEFAULTS.
struct Setting { const char* key; const char* kind; const char* def; };
// Rewind keeps recording states while playing: on a phone that costs about
// 5 % of the frame (measured in level 11 on a Pixel), so it starts off there.
#if defined(__ANDROID__)
constexpr const char* kRewindDefault = "false";
#else
constexpr const char* kRewindDefault = "true";
#endif
const Setting kSettings[] = {
    {"internal_resolution", "s", "1080p"}, {"window_width", "i", "0"}, {"fullscreen", "i", "0"},
    {"aspect_ratio", "s", "4:3"}, {"vsync", "s", "on"}, {"texture_filtering", "s", "nearest"},
    {"antialiasing", "b", "false"}, {"crt_filter", "s", "raw"}, {"scanlines", "b", "false"},
    {"scanline_strength", "f", "0.35"}, {"perspective_texturing", "b", "false"},
    {"geometry_correction", "b", "false"}, {"auto_skip_fmv", "b", "false"}, {"rewind", "b", kRewindDefault},
    {"frequency", "i", "48000"}, {"spu_hq", "b", "true"}, {"hd_sprites", "b", "true"},
    {"hd_levels", "b", "true"}, {"hd_hud", "b", "true"}, {"hero_style", "s", "redraw"}, {"start_level", "s", "off"},
    {"crt_sim", "b", "false"}, {"crt_mask", "f", "0.5"}, {"crt_bloom", "f", "0.35"},
    {"skip_intro", "b", "true"}, {"skip_memcard", "b", "true"}, {"language", "s", ""}, {"fast_cd", "b", "true"},
    {"updates", "b", "true"}, {"frame_blend", "s", "off"}, {"ntsc_speed", "b", "true"}, {"hd_mobile", "b", "false"},
    {"draw_distance", "s", "off"},
    {"touch_show", "b", "true"}, {"touch_size", "s", "100"}, {"touch_alpha", "s", "70"}, {"touch_pos", "s", "low"},
    {"share_events", "s", "ask"}, {"install_id", "s", ""},
};
const char* const kVideoKeys[] = {"internal_resolution", "window_width", "fullscreen", "aspect_ratio", "vsync",
                                  "texture_filtering", "antialiasing", "crt_filter", "scanlines",
                                  "scanline_strength", "perspective_texturing", "geometry_correction",
                                  "rewind"};
const std::map<std::string, std::map<std::string, std::string>> kPresets = {
    {"original", {{"internal_resolution", "native"}, {"texture_filtering", "nearest"}, {"antialiasing", "false"},
                  {"crt_filter", "crt"}, {"scanlines", "true"}, {"crt_sim", "true"}, {"scanline_strength", "0.35"},
                  {"hd_sprites", "false"}, {"hero_style", "original"}, {"hd_levels", "false"}, {"hd_hud", "false"},
                  {"perspective_texturing", "false"}}},
    {"hd", {{"internal_resolution", "1080p"}, {"texture_filtering", "nearest"}, {"antialiasing", "false"},
            {"crt_filter", "raw"}, {"scanlines", "false"}, {"crt_sim", "false"},
            {"hd_sprites", "true"}, {"hero_style", "redraw"}, {"hd_levels", "true"}, {"hd_hud", "true"}}},
};

const Setting* setting(const std::string& key) {
    for (const auto& s : kSettings) if (key == s.key) return &s;
    return nullptr;
}

std::string toml_value(const std::string& key, const std::string& v) {
    const Setting* s = setting(key);
    if (!s || s->kind[0] == 's') return toml_str(v);
    return v;
}

struct Store {
    fs::path path;
    std::map<std::string, std::string> kv;           // settings + slot_name.N / slot_mtime.N
    void load() {
        for (const auto& s : kSettings) kv[s.key] = s.def;
        std::istringstream in(read_text(path));
        for (std::string line; std::getline(in, line);) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
        }
    }
    void save() const {
        std::string t = "# Hercules launcher settings (written by the game's launcher)\n";
        for (const auto& [k, v] : kv) t += k + " = " + v + "\n";
        write_atomic(path, t);
    }
    std::string get(const std::string& k) const { auto it = kv.find(k); return it == kv.end() ? "" : it->second; }
    bool b(const std::string& k) const { return get(k) == "true"; }
};

// ------------------------------------------------------------ the context
// exe_dir is the game folder (launcher.ini, discs, HD packs, keys); id the
// release in use and game_dir/exe its build (game.toml, saves, settings.toml).
struct Ctx {
    fs::path exe, exe_dir, game_toml, disc;
    std::string id = OWN_ID;
    fs::path game_dir, launcher_exe;
    Store store;
    std::map<std::string, std::string> game;         // game.toml flattened
    std::string preset() const {
        for (const auto& [name, values] : kPresets) {
            bool all = true;
            for (const auto& [k, v] : values) all &= store.get(k) == v;
            if (all) return name;
        }
        return "custom";
    }
};

fs::path find_up(const fs::path& start, const fs::path& rel) {
    for (fs::path d = start;; d = d.parent_path()) {
        if (fs::exists(d / rel)) return d / rel;
        if (d == d.parent_path()) break;
    }
    return {};
}

// ---------------------------------------------------------------- packs
fs::path pack_base(const Ctx& c) { return c.exe_dir / "mods" / "texture-packs" / c.id; }

// A finished pack has its config.yaml and images in at least one part. The
// framework creates an empty <pack>/{replacements,dumps} on every start that
// has no pack configured, so "replacements/ exists" alone means nothing.
bool pack_complete(const fs::path& base) {
    if (!fs::exists(base / "config.yaml")) return false;
    for (const char* p : {"sprites", "levels", "hud"}) {
        std::error_code ec;
        if (fs::is_directory(base / "replacements" / p, ec) &&
            !fs::is_empty(base / "replacements" / p, ec)) return true;
    }
    return false;
}

std::vector<std::string> chosen_parts(const Ctx& c) {
    std::vector<std::string> p;
    if (c.store.get("hero_style") != "original") p.push_back("sprites");   // FIGUREN: original / hd / redraw
    if (c.store.b("hd_levels")) p.push_back("levels");
    if (c.store.b("hd_hud")) p.push_back("hud");
    return p;
}

// Hercules' own sprite folders (his blocks; sprite_texpack.py writes them).
// The pack's replacements/sprites hold the HD upscale built from the disc; an
// AI redraw of them can sit in <pack>/variants/hero-redraw/<SDx>/<file>.
// SD4/S4_5, S4_8, S4_15 = the muses on the level cards (same frames as the launcher's); SD1/S1_77 = Medusa
const char* const kHeroDirs[] = {"SD1/S1_1", "SD1/S1_4", "SD3/S3_1", "SD4/S4_1", "SD4/S4_5", "SD4/S4_8", "SD4/S4_15", "SD1/S1_77"};

// "hd" (pack as built), "redraw" (needs variants/hero-redraw, else "hd") or
// "original" (no sprite images: the disc's pixels)
std::string hero_style(const Ctx& c) {
    const std::string v = c.store.get("hero_style");
    if (v == "original") return v;
    if (v == "redraw" && fs::is_directory(pack_base(c) / "variants" / "hero-redraw")) return v;
    return "hd";
}

// The pack folder for the chosen HD parts and character style. The full pack
// as built is used as is; any other choice is a view: a small folder with a
// layers.txt (base pack, folders left out, folders added) that the runtime's
// texture pack loader reads, so nothing is copied and switching is instant.
fs::path pack_for(const Ctx& c) {
    const fs::path base = pack_base(c);
    const auto parts = chosen_parts(c);
    if (parts.empty() || !pack_complete(base)) return {};
    const bool sprites = std::find(parts.begin(), parts.end(), "sprites") != parts.end();
    const std::string style = sprites ? hero_style(c) : "hd";
    std::vector<std::string> present;
    for (const char* p : {"sprites", "levels", "hud"})
        if (fs::is_directory(base / "replacements" / p)) present.push_back(p);
    bool all = true;
    for (const auto& p : present) all &= std::find(parts.begin(), parts.end(), p) != parts.end();
    if (all && style == "hd") return base;
    std::string name = c.id + ".view-";
    for (size_t i = 0; i < parts.size(); ++i) name += (i ? "+" : "") + parts[i];
    if (style != "hd") name += "-" + style;
    const fs::path view = base.parent_path() / name;
    std::string t = "# written by the launcher: " + name + "\nbase " + base.generic_u8string() + "\n";
    for (const auto& p : present)
        if (std::find(parts.begin(), parts.end(), p) == parts.end()) t += "skip " + p + "\n";
    if (style == "redraw")
        for (const char* h : kHeroDirs) {
            t += std::string("skip sprites/") + h + "\n";
            t += "add " + (base / "variants" / "hero-redraw" / h).generic_u8string() + "\n";
        }
    std::error_code ec;
    fs::create_directories(view / "dumps", ec);
    if (read_text(view / "layers.txt") != t) write_atomic(view / "layers.txt", t);
    return view;
}

// ------------------------------------------------------------- HD build
// The HD pack is made on the player's PC from their disc: hd/hd_auto.py in
// the Python that ships for the overlay toolchain fetches what it needs and
// runs the decomp's hd_pack_build.py. It starts by itself after the first
// game, runs at low priority while the launcher (or the game it started) is
// open, stops with the launcher and continues on the next start.
struct HdStatus { std::string state, phase, error; double fraction = 0; long eta = -1; };

fs::path hd_data(const Ctx& c) {
    return c.exe_dir / (c.id == "SCES-00893" ? std::string("hd-build") : "hd-build-" + c.id);
}
bool hd_pack_ready(const Ctx& c) { return pack_complete(pack_base(c)); }
// The CARTOON sprites are settled once the downloader wrote cartoon-release.json
// into the pack with the installed archive's hash. {"none": true} (the release
// had none for this disc, 0.5.9 before the other languages were uploaded) is
// checked again at the next start.
bool cartoon_settled(const Ctx& c) {
    const fs::path m = pack_base(c) / "cartoon-release.json";
    return fs::exists(m) && read_text(m).find("\"none\"") == std::string::npos;
}
fs::path hd_python(const Ctx& c) {
#ifdef _WIN32
    return c.exe_dir / "overlay_toolchain" / "python" / "pythonw.exe";     // no console window
#else
    return c.exe_dir / "overlay_toolchain" / "python" / "bin" / "python3";
#endif
}

// hd-build/progress.json: {"phase": "build", "fraction": 0.35, "eta": 5195, "state": "running", "error": null}
HdStatus hd_read(const Ctx& c) {
    HdStatus st;
    const std::string j = read_text(hd_data(c) / "progress.json");
    auto field = [&](const char* key) -> std::string {
        const size_t k = j.find(std::string("\"") + key + "\":");
        if (k == std::string::npos) return "";
        size_t v = j.find_first_not_of(' ', k + std::strlen(key) + 3);
        if (v == std::string::npos) return "";
        if (j[v] == '"') { const size_t e = j.find('"', v + 1); return e == std::string::npos ? "" : j.substr(v + 1, e - v - 1); }
        const size_t e = j.find_first_of(",}", v);
        const std::string raw = trim(j.substr(v, e - v));
        return raw == "null" ? "" : raw;
    };
    st.state = field("state");
    st.phase = field("phase");
    st.error = field("error");
    st.fraction = std::atof(field("fraction").c_str());
    const std::string eta = field("eta");
    st.eta = eta.empty() ? -1 : std::atol(eta.c_str());
    return st;
}

#if defined(__ANDROID__)
// HerculesActivity.hdStart/hdRunning/hdStop -> HdDownload.java (the ready
// pack from the hd-packs release; hd_auto.py's download part without Python).
constexpr const char* kHdApi = "https://api.github.com/repos/obaidr1/hercules-recompiled/releases/tags/hd-packs";

bool android_hd_call(const char* name) {           // hdRunning / hdStop: ()Z
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !act) return false;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = cls ? env->GetStaticMethodID(cls, name, "()Z") : nullptr;
    const bool r = m && env->CallStaticBooleanMethod(cls, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(act);
    if (cls) env->DeleteLocalRef(cls);
    return r;
}

bool android_hd_allow_mobile(bool on) {            // hdAllowMobile: (Z)Z
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !act) return false;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = cls ? env->GetStaticMethodID(cls, "hdAllowMobile", "(Z)Z") : nullptr;
    const bool r = m && env->CallStaticBooleanMethod(cls, m, (jboolean)on);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(act);
    if (cls) env->DeleteLocalRef(cls);
    return r;
}

bool android_hd_start(const char* api, const std::string& serial, const std::string& pack, const std::string& data) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !act) return false;
    bool ok = false;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = cls ? env->GetStaticMethodID(cls, "hdStart",
                                               "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Z")
                      : nullptr;
    if (m) {
        jstring a = env->NewStringUTF(api), s = env->NewStringUTF(serial.c_str()), p = env->NewStringUTF(pack.c_str()),
                d = env->NewStringUTF(data.c_str());
        ok = env->CallStaticBooleanMethod(cls, m, a, s, p, d);
        for (jstring x : {a, s, p, d}) env->DeleteLocalRef(x);
    }
    if (env->ExceptionCheck()) { env->ExceptionClear(); ok = false; }
    env->DeleteLocalRef(act);
    if (cls) env->DeleteLocalRef(cls);
    return ok;
}
#endif

// --------------------------------------------------------------- updates
// update/updater.py (in the shipped Python) asks GitHub for the latest
// release, downloads and checks it, and swaps the program files after the
// launcher has quit; the player's files are never in the zip.
fs::path upd_dir(const Ctx& c) { return c.exe_dir / "update"; }

// ------------------------------------------------------------- event log
// The hercules.events mod writes hercules_events.jsonl next to the game. With
// the player's consent (share_events = yes) the launcher sends it at its
// start, in batches; what could not be sent waits for the next start.
// Receiver: HerculesRecomp/tools/events_server.
constexpr const char* kEventsUrl = "https://hercules.zidrainvest.com/v1/events";
constexpr size_t kEventsBatchBytes = 200 * 1024, kEventsBatchLines = 4000;

#if defined(__ANDROID__)
// HerculesActivity.postJson(url, body): the HTTP status, 0 without a connection.
int events_post(const std::string& body, const fs::path&, const fs::path&) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !act) return 0;
    int code = 0;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = cls ? env->GetStaticMethodID(cls, "postJson", "(Ljava/lang/String;Ljava/lang/String;)I") : nullptr;
    if (m) {
        jstring u = env->NewStringUTF(kEventsUrl), b = env->NewStringUTF(body.c_str());
        code = env->CallStaticIntMethod(cls, m, u, b);
        env->DeleteLocalRef(u);
        env->DeleteLocalRef(b);
    }
    if (env->ExceptionCheck()) { env->ExceptionClear(); code = 0; }
    env->DeleteLocalRef(act);
    if (cls) env->DeleteLocalRef(cls);
    return code;
}
#else
// update/events_post.py with the bundled Python: exit 0 sent, 2 refused by
// the receiver (the batch is dropped), anything else: try again later.
int events_post(const std::string& body, const fs::path& py, const fs::path& dir) {
    const fs::path script = dir / "update" / "events_post.py", batch = dir / "hercules_events.batch.json";
    if (!fs::exists(py) || !fs::exists(script)) return 0;
    { std::ofstream f(batch, std::ios::binary | std::ios::trunc); f << body; if (!f) return 0; }
    const std::string a_py = py.u8string(), a_script = script.u8string(), a_batch = batch.u8string();
    const char* args[] = {a_py.c_str(), a_script.c_str(), kEventsUrl, a_batch.c_str(), nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    int exitcode = -1;
    if (proc) { SDL_WaitProcess(proc, true, &exitcode); SDL_DestroyProcess(proc); }
    std::error_code ec;
    fs::remove(batch, ec);
    return exitcode == 0 ? 200 : exitcode == 2 ? 400 : 0;
}
#endif

std::string random_install_id() {
    std::random_device rd;
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 32; ++i) s += hex[rd() & 15];
    return s;
}

// One folder's log: the game writes it into its working folder, which is
// lang/<id>/ for the other releases (exe = the launcher's folder: version,
// sender script).
void events_upload_dir(const fs::path& dir, const fs::path& exe, const std::string& install, const fs::path& py) {
    const fs::path live = dir / "hercules_events.jsonl", moving = dir / "hercules_events.moving.jsonl",
                   pend = dir / "hercules_events.sending.jsonl";
    std::error_code ec;
    // the game starts a new file; the moved lines join those still waiting
    if (!fs::exists(moving, ec) && fs::exists(live, ec)) fs::rename(live, moving, ec);
    if (fs::exists(moving, ec)) {
        std::ifstream in(moving, std::ios::binary);
        std::ofstream out(pend, std::ios::binary | std::ios::app);
        out << in.rdbuf();
        out.close();
        in.close();
        if (out) fs::remove(moving, ec);
    }
    std::vector<std::string> lines;
    {
        std::ifstream in(pend, std::ios::binary);
        for (std::string l; std::getline(in, l);) {
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            if (l.size() > 2 && l.front() == '{' && l.back() == '}') lines.push_back(l);   // a cut-off line is dropped
        }
    }
    if (lines.empty()) { fs::remove(pend, ec); return; }
    std::string version = "unknown";
    { std::ifstream f(exe / "psx_game_version.txt"); std::string v; if (std::getline(f, v) && !v.empty()) version = v; }
    while (!version.empty() && (version.back() == '\r' || version.back() == ' ')) version.pop_back();
#if defined(__ANDROID__)
    const char* platform = "android";
#elif defined(_WIN32)
    const char* platform = "windows";
#elif defined(__APPLE__)
    const char* platform = "macos";
#else
    const char* platform = "linux";
#endif
    size_t i = 0;
    while (i < lines.size()) {
        std::string body = std::string("{\"install\":\"") + install + "\",\"app_version\":\"" + version +
                           "\",\"platform\":\"" + platform + "\",\"events\":[";
        size_t n = 0;
        while (i + n < lines.size() && n < kEventsBatchLines && body.size() + lines[i + n].size() < kEventsBatchBytes) {
            if (n) body += ',';
            body += lines[i + n++];
        }
        if (!n) { ++i; continue; }                  // one line alone too big: drop it
        body += "]}";
        const int code = events_post(body, py, exe);
        if (code == 200 || code == 400 || code == 413) i += n;   // sent, or refused for good
        else break;                                              // offline, rate limit: later
    }
    if (i >= lines.size()) { fs::remove(pend, ec); return; }
    std::ofstream out(pend, std::ios::binary | std::ios::trunc);
    for (; i < lines.size(); ++i) out << lines[i] << '\n';
}

// Runs on its own thread: everything it needs is passed by value. The main
// folder, then every lang/<id>/ (until 0.5.9 only the main folder was sent,
// so the other releases' logs waited there).
void events_upload(fs::path dir, std::string install, fs::path py) {
    events_upload_dir(dir, dir, install, py);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir / "lang", ec))
        if (e.is_directory(ec)) events_upload_dir(e.path(), dir, install, py);
}

// A JSON string or literal by key (one level; enough for the updater's files).
std::string json_field(const std::string& j, const std::string& key) {
    size_t k = j.find("\"" + key + "\":");
    if (k == std::string::npos) return "";
    size_t v = j.find_first_not_of(" ", k + key.size() + 3);
    if (v == std::string::npos) return "";
    if (j[v] != '"') {
        const size_t e = j.find_first_of(",}", v);
        return trim(j.substr(v, e - v));
    }
    std::string out;
    for (size_t i = v + 1; i < j.size(); ++i) {
        const char ch = j[i];
        if (ch == '"') break;
        if (ch != '\\' || i + 1 >= j.size()) { out += ch; continue; }
        const char e = j[++i];
        if (e == 'n') out += '\n';
        else if (e == 't') out += ' ';
        else if (e == 'r') {}
        else if (e == 'u' && i + 4 < j.size()) {
            unsigned cp = unsigned(std::strtoul(j.substr(i + 1, 4).c_str(), nullptr, 16));
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < j.size() && j[i + 1] == '\\' && j[i + 2] == 'u') {
                const unsigned lo = unsigned(std::strtoul(j.substr(i + 3, 4).c_str(), nullptr, 16));
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i += 6;
            }
            if (cp < 0x80) out += char(cp);
            else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 63)); }
            else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
            else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 63)); out += char(0x80 | ((cp >> 6) & 63)); out += char(0x80 | (cp & 63)); }
        } else out += e;
    }
    return out;
}

// Release notes (Markdown) as plain lines for the game's font.
// A release text may carry one section per language after the English one,
// each under its own heading ("## Deutsch", "## Français", ...): the player's
// language gets its section, everyone else the English part.
std::string notes_for(const std::string& md, const std::string& lang) {
    static const std::map<std::string, std::string> heads = {
        {"## Deutsch", "de"}, {"## Français", "fr"}, {"## Español", "es"}, {"## Italiano", "it"}, {"## English", "en"}};
    std::map<std::string, std::string> parts;
    std::string cur = "en";
    std::istringstream in(md);
    for (std::string line; std::getline(in, line);) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        const auto h = heads.find(l);
        if (h != heads.end()) { cur = h->second; continue; }
        parts[cur] += line + "\n";
    }
    const auto it = parts.find(lang);
    return it != parts.end() ? it->second : parts["en"];
}

std::string plain_notes(const std::string& md) {
    std::string out;
    std::istringstream in(md);
    for (std::string line; std::getline(in, line);) {
        size_t a = line.find_first_not_of("# ");
        line = a == std::string::npos ? "" : (line[0] == '#' ? line.substr(a) : line);
        std::string t;
        for (size_t i = 0; i < line.size(); ++i) {
            const char ch = line[i];
            if (ch == '*' || ch == '`') continue;
            if (ch == '[') {                                   // [text](url) -> text
                const size_t close = line.find("](", i);
                const size_t end = close == std::string::npos ? close : line.find(')', close);
                if (end != std::string::npos) { t += line.substr(i + 1, close - i - 1); i = end; continue; }
            }
            t += ch;
        }
        for (auto [from, to] : std::initializer_list<std::pair<const char*, const char*>>{
                 {"\u2192", "->"}, {"\u2026", "..."}, {"\u2013", "-"}, {"\u2014", "-"}, {"\u00d7", "X"},
                 {"\u2022", "-"}}) {
            for (size_t q; (q = t.find(from)) != std::string::npos;) t.replace(q, std::strlen(from), to);
        }
        out += t + "\n";
    }
    return out;
}

// ------------------------------------------------- settings.toml / mods
void write_settings(const Ctx& c) {
    const fs::path path = c.game_dir / "settings.toml";
    std::map<std::string, std::map<std::string, std::string>> want;   // section -> key -> toml value
    for (const char* k : kVideoKeys) {
        const std::string key = k;
        std::string v = c.store.get(key);
        if (key == "scanlines") v = (c.store.b("scanlines") || c.store.b("crt_sim")) ? "true" : "false";
        if (key == "aspect_ratio") v = "4:3";                          // 16:9 comes from hercules.widescreen
        if (key == "window_width" && v == "0") { want["video"]["window_width"] = ""; continue; }
        want["video"][key] = toml_value(key, v);
    }
    want["video"]["auto_skip_fmv"] = "false";   // hercules.skip-intro's skip-fmv does it (the runtime leaves it to a mod)
#if defined(__ANDROID__)
    // OpenGL ES at 720p (3x): at 1080p ANGLE, Android's default GL driver,
    // waits on the GPU at every present in some levels and the game falls
    // below full speed. The video rows are hidden on Android.
    want["video"]["renderer"] = "\"opengl\"";
    want["video"]["internal_resolution"] = "\"720p\"";
    want["video"]["antialiasing"] = "false";
#else
    want["video"]["renderer"] = "\"opengl\"";
#endif
    want["audio"]["frequency"] = c.store.get("frequency");
    want["audio"]["spu_hq"] = c.store.get("spu_hq");
    want["launcher"]["skip_launcher"] = "true";
    // Player 1: the first gamepad (release builds otherwise default to the
    // keyboard); PSX_P1_KEYBOARD_TOO keeps the keyboard working alongside it.
    want["controller"]["p1_device"] = "\"auto\"";
    // merge into the existing file: replace our keys, keep everything else
    std::istringstream in(read_text(path));
    std::string out, section;
    std::set<std::string> done;
    auto flush_section = [&](const std::string& sec) {
        auto it = want.find(sec);
        if (it == want.end()) return;
        for (const auto& [k, v] : it->second)
            if (!v.empty() && !done.count(sec + "." + k)) { out += k + " = " + v + "\n"; done.insert(sec + "." + k); }
    };
    for (std::string line; std::getline(in, line);) {
        const std::string t = trim(line);
        if (!t.empty() && t[0] == '[') {
            flush_section(section);
            section = trim(t.substr(1, t.find(']') - 1));
            out += line + "\n";
            continue;
        }
        const size_t eq = t.find('=');
        if (eq != std::string::npos && t[0] != '#') {
            const std::string k = trim(t.substr(0, eq));
            auto it = want.find(section);
            if (it != want.end() && it->second.count(k)) {
                const std::string& v = it->second.at(k);
                if (!v.empty()) out += k + " = " + v + "\n";
                done.insert(section + "." + k);
                continue;
            }
        }
        out += line + "\n";
    }
    flush_section(section);
    for (const auto& [sec, keys] : want) {
        bool any = false;
        for (const auto& [k, v] : keys) any |= !v.empty() && !done.count(sec + "." + k);
        if (!any) continue;
        out += "\n[" + sec + "]\n";
        flush_section(sec);
    }
    write_atomic(path, out);
}

// HD off with a pack present: an empty pack, so hercules.hd-sprites still loads
// and the in-game menu can switch HD on without a restart.
fs::path pack_none(const Ctx& c) {
    const fs::path p = pack_base(c).parent_path() / (c.id + ".launcher-none");
    std::error_code ec;
    fs::create_directories(p / "replacements", ec);
    if (!fs::exists(p / "config.yaml")) write_atomic(p / "config.yaml", "MaxVRAMWriteSplits: 64\n");
    return p;
}

// The wide aspect: the chosen 16:9 or 21:9; on a phone always the screen's
// own (N:9, 18..21), so the picture fills it.
// "screen" (Android): the phone's own N:9, 16..21 (a 20:9 phone -> 20)
int screen_numerator() {
#if defined(__ANDROID__)
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay())) {
        const int a = std::max(m->w, m->h), b = std::min(m->w, m->h);
        if (b > 0) return std::clamp((int)std::lround(9.0 * a / b), 16, 21);
    }
#endif
    return 16;
}

int wide_numerator(const std::string& choice) {
    if (choice == "screen") return screen_numerator();
    return choice == "21:9" ? 21 : 16;
}

void write_mod_state(const Ctx& c, const fs::path& chosen, bool new_game) {
    std::string level = new_game ? c.store.get("start_level") : "off";
    if (level == "0" || level == "4") level = "off";   // no longer offered (outside the run / not startable)
    const bool wide = c.store.get("aspect_ratio") != "4:3";
#if defined(__ANDROID__)
    // HD off is really off on a phone: an (empty) pack keeps the runtime's
    // CPU mirror drawing every frame for the replacement (about 20 % of the
    // frame in level 11 on a Pixel). Switching HD on in the game then takes
    // effect as textures load anew (a level start).
    const fs::path pack = chosen;
#else
    const fs::path pack = !chosen.empty() ? chosen : hd_pack_ready(c) ? pack_none(c) : fs::path{};
#endif
    std::string t = "format_version = 2\n";
    for (const char* p : {"hercules.hd-sprites", "psx.enhancement.hd-textures", "hercules.level-select",
                          "hercules.widescreen", "hercules.skip-intro", "psx.enhancement.cd-speed",
                          "hercules.frame-blend", "hercules.events", "hercules.draw-distance"})
        t += std::string("\n[[package]]\nid = \"") + p + "\"\n";
    auto feature = [&](const char* pkg, const char* id, bool on) {
        t += std::string("\n[[feature]]\npackage_id = \"") + pkg + "\"\nid = \"" + id + "\"\nenabled = " +
             (on ? "true" : "false") + "\n";
    };
    feature("hercules.hd-sprites", "hd-sprites", !pack.empty());
    if (!pack.empty()) t += "\n[feature.resources]\npack = " + toml_str(pack.generic_u8string()) + "\n";
    feature("psx.enhancement.hd-textures", "hd-textures", false);
    feature("hercules.level-select", "level-select", level == "0");
    t += "\n[feature.values]\nlevel = " + toml_str(level) + "\n";
    feature("hercules.widescreen", "widescreen", true);          // 4:3 too: the menu switches live
    t += std::string("\n[feature.values]\naspect = ") +
         toml_str(wide ? std::to_string(wide_numerator(c.store.get("aspect_ratio"))) + ":9" : "4:3") + "\n";
    feature("hercules.skip-intro", "skip-intro", c.store.b("skip_intro"));
    feature("hercules.skip-intro", "skip-memcard", c.store.b("skip_memcard"));
    feature("hercules.skip-intro", "skip-fmv", c.store.b("auto_skip_fmv"));   // the runtime leaves it to a mod
    feature("hercules.ntsc-speed", "ntsc-speed", c.store.b("ntsc_speed"));    // 30 game steps/s like the US release
    feature("hercules.skip-intro", "direct-start", new_game);
    t += "\n[feature.values]\nlevel = " + toml_str(level == "off" || level == "0" ? "1" : level) + "\n";
    feature("hercules.skip-intro", "launcher-return", true);     // game over: back to the launcher
    feature("hercules.events", "event-log", true);               // local file; sent only with consent
    // Faster emulated CD (4x: a level's ~2 MB in ~2 s instead of ~8 s) breaks
    // the HD pack: the level textures (and sprite banks loaded mid-level) stay
    // SD. Off for everyone, whatever launcher.ini says (0.4.0/0.5.0 stored
    // fast_cd = true), until the texture tracking copes with it.
    feature("psx.enhancement.cd-speed", "cd-speed", false);
    t += "\n[feature.values]\nmultiplier = \"4\"\n";
    // Crossfade the game's 25 fps to the display refresh (presentation only).
    // Off in releases for now: with it the CRT filter and overlays are missing.
    const std::string blend = c.store.get("frame_blend");
    feature("hercules.frame-blend", "frame-blend", false);
    t += "\n[feature.values]\nblend = " + toml_str(blend == "adaptive" ? "adaptive" : "linear") + "\n";
    // Track drawn further ahead in the run levels 2, 8 and 10 (issue #22).
    const std::string dd = c.store.get("draw_distance");
    feature("hercules.draw-distance", "draw-distance", dd == "2" || dd == "4");
    t += "\n[feature.values]\nfactor = " + toml_str(dd == "4" ? "4" : "2") + "\n";
    write_atomic(c.game_dir / "mods" / "state.toml", t);
}

// ------------------------------------------------------------ save states
struct State { int slot; std::string name; std::time_t mtime; Image thumb; };

fs::path saves_dir(const Ctx& c) {
    const std::string dir = c.game.count("runtime.memcard_dir") ? c.game.at("runtime.memcard_dir") : "saves";
    fs::path p = dir;
    if (p.is_relative() && c.game_dir != c.exe_dir) p = c.game_dir / p;   // lang/<id>/: its own
    else if (p.is_relative()) {
        const fs::path found = find_up(c.exe_dir, p);
        p = found.empty() ? c.exe_dir / p : found;
    }
    return p / "openbios";
}

unsigned entry_pc(const Ctx& c) {
    auto it = c.game.find("game.entry_pc");
    return it == c.game.end() ? 0x80013710u : unsigned(std::stoul(it->second, nullptr, 16));
}

fs::path slot_path(const Ctx& c, int slot, const char* ext) {
    char n[64];
    std::snprintf(n, sizeof n, "state_%08X_slot%02d.%s", entry_pc(c), slot, ext);
    return saves_dir(c) / n;
}

Image read_thumb(const fs::path& p) {
    const std::string d = read_text(p);
    if (d.size() < 12 || d.compare(0, 4, "PSTH") != 0) return {};
    uint32_t w, h;
    std::memcpy(&w, d.data() + 4, 4);
    std::memcpy(&h, d.data() + 8, 4);
    if (w > 4096 || h > 4096 || d.size() < 12 + size_t(w) * h * 4) return {};
    Image img = Image::make(int(w), int(h));
    for (size_t i = 0; i < size_t(w) * h; ++i) {     // BGRA -> RGBA
        const uint8_t* s = reinterpret_cast<const uint8_t*>(d.data()) + 12 + i * 4;
        uint8_t* o = &img.rgba[i * 4];
        o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255;
    }
    return img;
}

std::vector<State> list_states(const Ctx& c) {
    std::vector<State> out;
    for (int slot = 0; slot < 12; ++slot) {
        const fs::path p = slot_path(c, slot, "pst");
        std::error_code ec;
        if (!fs::exists(p, ec)) continue;
        const auto ft = fs::last_write_time(p, ec);
        const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        State s{slot, "", std::chrono::system_clock::to_time_t(sys), read_thumb(slot_path(c, slot, "thumb"))};
        const std::string nm = c.store.get("slot_name." + std::to_string(slot));
        const std::string nt = c.store.get("slot_mtime." + std::to_string(slot));
        if (!nm.empty() && !nt.empty() && std::llabs(std::atoll(nt.c_str()) - s.mtime) < 2) s.name = nm;
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const State& a, const State& b) { return a.mtime > b.mtime; });
    return out;
}

// --------------------------------------------------------------- the art
struct Art {
    Font font;
    std::map<std::string, Image> bg;                  // menu room beams plaster plaster2
    std::map<std::string, Image> fresco;               // "1".."11"
    std::vector<Image> menu, muse_a, muse_b, muse_c, meg;
    // the muses' frame numbers in their sprite files (SD4/S4.5, S4.8, S4.15), and
    // their CARTOON redraws (4x, from the pack's variants/hero-redraw/launcher)
    std::vector<int> muse_a_id, muse_b_id, muse_c_id;
    std::map<const Image*, Image> hd;
    std::string hd_for;                                // the style + pack the hd map was loaded for
    std::map<std::string, Image> caption, level_name;
    // the start splash (Android): the logo cut out of the menu picture, and
    // Hercules on Pegasus from the flying level's sprites (SD1/S1.48)
    Image logo, logo_shadow;
    int logo_x = 0, logo_y = 0;                       // where the logo sits in TI/TME
    std::vector<Image> pegasus, rider;
};

// "Disney's Hercules" out of TI/TME (the menu picture paints it onto the
// wall): its saturated, bright pixels, small specks (the wall's own coloured
// spots) dropped. No outline (the wall around the letters made a dark frame);
// logo_shadow() gives it a soft shadow instead.
Image cut_logo(const Image& menu, int* at_x = nullptr, int* at_y = nullptr) {
    if (menu.w < 270 || menu.h < 94) return {};
    const int X0 = 50, Y0 = 2, w = 220, h = 92;
    Image out = menu.crop(X0, Y0, X0 + w, Y0 + h);
    std::vector<uint8_t> m(size_t(w) * h, 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t* p = out.at(x, y);
            const int mx = std::max({p[0], p[1], p[2]}), mn = std::min({p[0], p[1], p[2]});
            m[size_t(y) * w + x] = mx > 102 && mx > 0 && (mx - mn) * 100 > 55 * mx;
        }
    std::vector<int> comp(size_t(w) * h, -1), stack;
    for (int i = 0; i < w * h; ++i) {               // 8-connected parts: keep the letters
        if (!m[i] || comp[i] >= 0) continue;
        std::vector<int> part;
        stack = {i};
        comp[i] = i;
        int minx = w, miny = h, maxx = 0, maxy = 0;
        while (!stack.empty()) {
            const int c = stack.back(); stack.pop_back();
            part.push_back(c);
            const int cx = c % w, cy = c / w;
            minx = std::min(minx, cx); maxx = std::max(maxx, cx); miny = std::min(miny, cy); maxy = std::max(maxy, cy);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const int n = ny * w + nx;
                    if (m[n] && comp[n] < 0) { comp[n] = i; stack.push_back(n); }
                }
        }
        if (part.size() < 40 || (maxx < 45 && maxy < 30)) for (int c : part) m[c] = 0;
    }
    int bx = w, by = h;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            out.at(x, y)[3] = m[size_t(y) * w + x] ? 255 : 0;
            if (m[size_t(y) * w + x]) { bx = std::min(bx, x); by = std::min(by, y); }
        }
    if (at_x) *at_x = X0 + bx;
    if (at_y) *at_y = Y0 + by;
    return out.crop_alpha();
}

// A soft dark-brown shadow of an image's shape, 4 px larger on every side
// (draw it 4 px up-left of the image, plus the offset): the alpha grown by a
// pixel and box-blurred twice.
Image logo_shadow(const Image& logo) {
    if (logo.empty()) return {};
    const int P = 4, w = logo.w + 2 * P, h = logo.h + 2 * P;
    std::vector<float> a(size_t(w) * h, 0), b(a.size());
    for (int y = 0; y < logo.h; ++y)
        for (int x = 0; x < logo.w; ++x)
            if (logo.at(x, y)[3])
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) a[size_t(y + P + dy) * w + x + P + dx] = 1;
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float s = 0; int n = 0;
                for (int k = -2; k <= 2; ++k) if (x + k >= 0 && x + k < w) { s += a[size_t(y) * w + x + k]; ++n; }
                b[size_t(y) * w + x] = s / n;
            }
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float s = 0; int n = 0;
                for (int k = -2; k <= 2; ++k) if (y + k >= 0 && y + k < h) { s += b[size_t(y + k) * w + x]; ++n; }
                a[size_t(y) * w + x] = s / n;
            }
    }
    Image out = Image::make(w, h);
    for (int i = 0; i < w * h; ++i) {
        uint8_t* p = &out.rgba[size_t(i) * 4];
        p[0] = 42; p[1] = 14; p[2] = 4; p[3] = uint8_t(std::min(1.0f, a[i]) * 160);
    }
    return out;
}

bool load_art(const Disc& d, const std::string& release, Art& a, std::string* err) {
    const uint32_t dist_table = hl::release(release).dist_table;
    std::vector<uint8_t> b, e1;
    auto pic = [&](const char* file, int index, Image& out) {
        if (!d.read(file, b)) return false;
        auto ims = decode_fullscreen(b);
        if (int(ims.size()) <= index) return false;
        out = std::move(ims[index]);
        return true;
    };
    bool ok = pic("TI/TME.0", 0, a.bg["menu"]) && pic("TI/TPS.0", 0, a.bg["room"]) &&
              pic("TI/TPS.0", 1, a.bg["beams"]) && pic("TI/T03.0", 0, a.bg["plaster"]) &&
              pic("TI/T02.0", 0, a.bg["plaster2"]);
    for (int i = 1; i <= 11; ++i) pic(("TI/TSE" + std::to_string(i) + ".0").c_str(), 0, a.fresco[std::to_string(i)]);
    if (!ok || !d.read("EX/ENGINE1.", e1)) { if (err) *err = "this is not the Hercules disc"; return false; }
    auto sprites = [&](const char* file, SpriteFrames& sf) {
        return d.read(file, b) && decode_sprites(b, e1, dist_table, sf, err);
    };
    SpriteFrames s1, s2, s3, s5, s8, s15, s16;
    if (!sprites("SD4/S4.1", s1) || !sprites("SD4/S4.2", s2) || !sprites("SD4/S4.3", s3) ||
        !sprites("SD4/S4.5", s5) || !sprites("SD4/S4.8", s8) || !sprites("SD4/S4.15", s15) ||
        !sprites("SD4/S4.16", s16))
        return false;
    for (int f = 2; f <= 5; ++f) if (s1.frames.count(f)) a.menu.push_back(s1.frames[f]);
    auto tall = [](SpriteFrames& sf, std::vector<Image>& out, std::vector<int>& ids) {
        for (int k : sf.order()) if (sf.frames[k].h >= 120) { out.push_back(sf.frames[k]); ids.push_back(k); }
    };
    tall(s5, a.muse_a, a.muse_a_id); tall(s8, a.muse_b, a.muse_b_id); tall(s15, a.muse_c, a.muse_c_id);
    {
        const auto ord = s3.order();
        for (size_t i = 1; i < ord.size() && i < 25; ++i) a.meg.push_back(s3.frames[ord[i]]);
    }
    const std::pair<const char*, int> caps[] = {{"load", 1}, {"empty", 31}, {"load_help", 35}};
    for (auto [k, n] : caps) if (s16.frames.count(n)) a.caption[k] = s16.frames[n].crop_alpha();
    if (s2.frames.count(1)) a.caption["back_help"] = s2.frames[1].crop_alpha();
    // the save screen's level names, one per level that can be saved (1, 2, 3, 5 .. 11)
    const std::pair<const char*, int> names[] = {{"1", 16}, {"2", 17}, {"3", 18}, {"5", 19}, {"6", 20},
                                                 {"7", 21}, {"8", 22}, {"9", 23}, {"10", 24}, {"11", 25}};
    for (auto [k, n] : names) if (s16.frames.count(n)) a.level_name[k] = s16.frames[n].crop_alpha();
    pic("TI/LSG.0", 0, a.bg["sky"]);                       // Olympus in the clouds (splash)
    a.logo = cut_logo(a.bg["menu"], &a.logo_x, &a.logo_y);
    a.logo_shadow = logo_shadow(a.logo);
    {
        SpriteFrames peg;
        if (d.read("SD1/S1.48", b) && decode_sprites(b, e1, dist_table, peg, nullptr)) {
            for (int f = 6; f <= 13; ++f) if (peg.frames.count(f)) a.pegasus.push_back(peg.frames[f]);   // wing beats
            for (int f = 54; f <= 61; ++f) if (peg.frames.count(f)) a.rider.push_back(peg.frames[f]);  // Hercules riding, cape
        }
    }
    if (!d.read("STP/STP1.", b) || !build_font(b, a.font, err, release)) return false;
    return true;
}

// The launcher's muses in the CARTOON style: 4x redraws of the disc frames,
// <pack>/variants/hero-redraw/launcher/SD4/S4_<n>/fNNNN.png. Loaded when the
// style (or pack) changes; frames without a redraw keep the disc pixels.
void load_hd_muses(const Ctx& c, Art& a) {
    const std::string key = hero_style(c) + "|" + pack_base(c).u8string();
    if (a.hd_for == key) return;
    a.hd_for = key;
    a.hd.clear();
    if (hero_style(c) != "redraw") return;
    const fs::path dir = pack_base(c) / "variants" / "hero-redraw" / "launcher" / "SD4";
    auto load = [&](const char* sheet, const std::vector<Image>& sd, const std::vector<int>& ids) {
        for (size_t i = 0; i < sd.size() && i < ids.size(); ++i) {
            char name[16];
            std::snprintf(name, sizeof name, "f%04d.png", ids[i]);
            std::ifstream f(dir / sheet / name, std::ios::binary);
            if (!f) continue;
            const std::vector<uint8_t> enc((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            DecodedTextureImage img;
            std::string err;
            if (!texture_image_decode(enc.data(), enc.size(), TEXTURE_IMAGE_DEFAULT_DECODED_BUDGET, img, err)) continue;
            if (img.width != uint32_t(sd[i].w * SC) || img.height != uint32_t(sd[i].h * SC)) continue;
            Image hd = Image::make(int(img.width), int(img.height));
            hd.rgba = std::move(img.rgba);
            a.hd[&sd[i]] = std::move(hd);
        }
    };
    load("S4_5", a.muse_a, a.muse_a_id);
    load("S4_8", a.muse_b, a.muse_b_id);
    load("S4_15", a.muse_c, a.muse_c_id);
}

// ---------------------------------------------------------------- the app
enum class Key { None, Up, Down, Left, Right, Ok, Back, Delete };

struct Hit { SDL_FRect r; std::function<void()> hover, click; };

struct App;
std::string system_language();   // first known language of the system (SDL)
std::string disc_release(const fs::path& p);
std::string disc_none_message(App& a, const fs::path& p);
fs::path find_disc(const Ctx& c, const std::string& id);
void remember_disc(const Ctx& c, const fs::path& p, const std::string& id);
void use_release(Ctx& c, const std::string& id);
fs::path pick_disc(SDL_Window* win);
struct Screen {
    virtual ~Screen() = default;
    virtual void render(App&) = 0;
    virtual void key(App&, Key) = 0;
    // a horizontal swipe on a touch screen: d = +1 finger moved left (next), -1 right
    virtual void swipe(App& a, int d) { key(a, d > 0 ? Key::Right : Key::Left); }
    // a finger held still on an entry (touch screens): what □ / Delete does
    virtual void long_press(App& a) { key(a, Key::Delete); }
};

struct App {
    Ctx ctx;
    Art art;
    SDL_Window* win = nullptr;
    SDL_Renderer* ren = nullptr;
    SDL_Texture* stage = nullptr;
    std::map<const Image*, SDL_Texture*> tex;
    std::vector<Hit> hits;
    std::vector<Screen*> history;
    Screen* screen = nullptr;
    std::vector<State> states;
    bool quit = false, running = false;
    bool launch_here = false;   // Android: start the game in this process after run()
    // Stage width in stage units, the sides included, and the left side's
    // width: the screens keep drawing in the central W x H area. Wider than W
    // on Android, where the launcher fills the whole (wide) screen.
    float sw = W, ox = 0;
    bool back_hot = false;   // Android back button under the finger
    bool pressing = false;   // Android: a finger is down on the entry `press`
    SDL_FRect press{};
    bool touching = false;   // Android: where the finger went down (swipes)
    float touch_x = 0, touch_y = 0;
    uint64_t touch_t = 0;    // when; a still finger after 550 ms is a long press
    bool long_fired = false;
    std::string toast_text;  // Android: a short notice that a setting changed
    uint64_t toast_until = 0;
    void toast(const std::string& s) { toast_text = s; toast_until = SDL_GetTicks() + 1500; }
    std::string message;
    uint64_t t0 = 0;
    SDL_Gamepad* pad = nullptr;
    Key pad_prev = Key::None;
    SDL_Process* hd_proc = nullptr;
    HdStatus hd;
    uint64_t hd_polled = 0;
    bool hd_android_was_running = false;   // Android: the download thread was seen running
    bool hd_gave_up = false;            // failed or impossible this session; the next start retries
    bool hd_cartoon_only = false;       // this run fetches only the CARTOON sprites (the pack is there)
    SDL_Process* upd_proc = nullptr;    // updater check / download
    std::string upd_op, upd_latest, upd_notes, upd_state;   // state: "", ok, download, unpack, ready, failed
    bool upd_newer = false;
    double upd_fraction = 0;
    uint64_t upd_polled = 0;

    // ---------------------------------------------------------- drawing
    SDL_Texture* texture(const Image& img) {
        auto it = tex.find(&img);
        if (it != tex.end()) return it->second;
        SDL_Texture* t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, img.w, img.h);
        SDL_UpdateTexture(t, nullptr, img.rgba.data(), img.w * 4);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_NEAREST);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        tex[&img] = t;
        return t;
    }
    void forget(const Image& img) {
        auto it = tex.find(&img);
        if (it != tex.end()) { SDL_DestroyTexture(it->second); tex.erase(it); }
    }
    void draw(const Image& img, float x, float y, float w = -1, float h = -1, bool flip = false) {
        if (img.empty()) return;
        SDL_FRect d{x * SC, y * SC, (w < 0 ? img.w : w) * SC, (h < 0 ? img.h : h) * SC};
        SDL_RenderTextureRotated(ren, texture(img), nullptr, &d, 0, nullptr, flip ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
    }
    void centered(const Image& img, float y) { draw(img, std::round((W - img.w) / 2.0f), y); }
    // A screen's background. The original fills the central W x H area
    // (titles drawn into it, like the menu's logo, stay whole); on a wider
    // stage the sides get the same picture scaled to the stage width,
    // cropped at the top and bottom and darkened, as a frame. On the PC the
    // stage is W wide: just the full-stage draw.
    // Draw across the whole stage (the sides included): stage x = central x + ox.
    template <class F> void full_stage(F&& f) {
        SDL_Rect vp;
        SDL_GetRenderViewport(ren, &vp);
        SDL_SetRenderViewport(ren, nullptr);
        f();
        SDL_SetRenderViewport(ren, &vp);
    }
    // A picture filling the whole stage: scaled to cover it, cut at the top
    // and bottom (anchor 0 keeps the top, 0.5 the middle).
    void cover(const Image& img, float anchor = 0.5f) {
        if (img.empty()) return;
        full_stage([&] {
            const float k = std::max(sw / img.w, float(H) / img.h), dw = img.w * k, dh = img.h * k;
            draw(img, (sw - dw) / 2, (H - dh) * anchor, dw, dh);
        });
    }
    // The 4:3 picture in the middle, the sides continued with its outer
    // strips, mirrored back and forth (a wall goes on; titles in the middle
    // are not repeated).
    std::map<const Image*, std::pair<Image, Image>> strips;
    void extend(const Image& img, int strip = 48) {
        if (img.empty()) return;
        auto& st = strips[&img];
        if (st.first.empty()) st = {img.crop(0, 0, strip, img.h), img.crop(img.w - strip, 0, img.w, img.h)};
        SDL_Texture* main_t = texture(img);
        SDL_BlendMode bm;
        Uint8 cr, cg, cb;
        SDL_GetTextureBlendMode(main_t, &bm);
        SDL_GetTextureColorMod(main_t, &cr, &cg, &cb);
        for (const Image* side : {&st.first, &st.second}) {   // the strips draw like the picture (beams: screen blend)
            SDL_Texture* t = texture(*side);
            SDL_SetTextureBlendMode(t, bm);
            SDL_SetTextureColorMod(t, cr, cg, cb);
        }
        full_stage([&] {
            draw(img, ox, 0, W, H);
            bool flip = true;
            for (float x = ox - strip; x > -strip; x -= strip, flip = !flip) draw(st.first, x, 0, strip, H, flip);
            flip = true;
            for (float x = ox + W; x < sw; x += strip, flip = !flip) draw(st.second, x, 0, strip, H, flip);
        });
    }
    void backdrop(const Image& img) {
        if (img.empty()) return;
        if (sw > W) { extend(img); return; }   // wide stage: the picture's sides continue it
        if (false) {
            const float h = H * sw / W;
            SDL_Rect vp;
            SDL_GetRenderViewport(ren, &vp);
            SDL_SetRenderViewport(ren, nullptr);
            draw(img, 0, (H - h) / 2, sw, h);
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            rect(0, 0, sw, H, {0, 0, 0, 110});
            SDL_SetRenderViewport(ren, &vp);
        }
        draw(img, 0, 0, W, H);
    }
    void rect(float x, float y, float w, float h, SDL_Color c) {
        SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
        SDL_FRect r{x * SC, y * SC, w * SC, h * SC};
        SDL_RenderFillRect(ren, &r);
    }
    void frame(float x, float y, float w, float h, SDL_Color border) {
        rect(x - 2, y - 2, w + 4, h + 4, {23, 14, 12, 255});
        rect(x - 1, y - 1, w + 2, h + 2, border);
        rect(x, y, w, h, {23, 14, 12, 255});
    }
    void hit(float x, float y, float w, float h, std::function<void()> hover, std::function<void()> click) {
        hits.push_back({{x, y, w, h}, std::move(hover), std::move(click)});
    }
    int anim(size_t n, float fps) const {
        return n ? int((SDL_GetTicks() - t0) * fps / 1000.0f) % int(n) : 0;
    }

    // ------------------------------------------------------------- text
    // The chosen language; none chosen = the system's (looked up again after
    // every launcher.ini reload, so it is never lost and follows the system).
    std::string lang() const {
        const std::string l = ctx.store.get("language");
        if (kStrings.count(l)) return l;
        static const std::string sys = system_language();
        return sys;
    }
    std::string T(const std::string& key, const std::map<std::string, std::string>& vars = {}) const {
        const auto& m = kStrings.at(lang());
        auto it = m.find(key);
        std::string v = it == m.end() ? key : it->second;
        for (const auto& [k, x] : vars) {
            const size_t p = v.find("{" + k + "}");
            if (p != std::string::npos) v.replace(p, k.size() + 2, x);
        }
        return v;
    }
    const std::pair<int, int>& glyph(char32_t c) const {
        auto it = art.font.glyphs.find(upper(c));
        return it == art.font.glyphs.end() ? art.font.glyphs.at(U' ') : it->second;
    }
    int text_width(const std::string& s, float f = 1) const {
        f *= art.font.scale;
        int w = 0;
        for (char32_t c : utf32(s)) w += glyph(c).second + 1;
        return int(std::max(0, w - 1) * f + 0.5f);
    }
    void text(const std::string& s, float x, float y, const char* color = "yellow", const char* align = "left",
              float f = 1) {
        const Image& atlas = std::strcmp(color, "blue") == 0 ? art.font.blue
                           : std::strcmp(color, "orange") == 0 ? art.font.orange : art.font.yellow;
        const int w = text_width(s, f);
        f *= art.font.scale;
        float cx = std::strcmp(align, "center") == 0 ? std::round(x - w / 2.0f)
                 : std::strcmp(align, "right") == 0 ? x - w : x;
        SDL_Texture* t = texture(atlas);
        for (char32_t c : utf32(s)) {
            const auto& g = glyph(c);
            SDL_FRect src{float(g.first), 0, float(g.second), float(art.font.height)};
            SDL_FRect dst{cx * SC, y * SC, float(g.second) * SC * f, float(art.font.height) * SC * f};
            SDL_RenderTexture(ren, t, &src, &dst);
            cx += (g.second + 1) * f;
        }
    }
    std::vector<std::string> wrap(const std::string& s, int max_w, float f = 1) const {
        std::vector<std::string> lines;
        std::string line, word;
        std::istringstream in(s);
        if (s.find('\n') != std::string::npos) {
            for (std::string part; std::getline(in, part);) for (auto& l : wrap(part, max_w, f)) lines.push_back(l);
            return lines;
        }
        if (text_width(s, f) <= max_w) return {s};
        while (in >> word) {
            if (!line.empty() && text_width(line + " " + word, f) > max_w) { lines.push_back(line); line = word; }
            else line = line.empty() ? word : line + " " + word;
        }
        if (!line.empty()) lines.push_back(line);
        return lines;
    }
    float text_block(const std::string& s, float x, float y, const char* color = "yellow", int max_w = 280,
                     float scale = 1.0f) {
        const auto lines = wrap(s, int(max_w / scale));
        // 15 px per line; a line with accented capitals (É Ü Ñ ...: any
        // non-ASCII byte) gets 3 px more so its marks stay clear of the line above
        float dy = 0;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i) dy += scale * (15 + (std::any_of(lines[i].begin(), lines[i].end(),
                                                    [](char ch) { return (unsigned char)ch >= 0x80; }) ? 3 : 0));
            text(lines[i], x, y + dy, color, "center", scale);
        }
        return dy + scale * (15.0f + (art.font.height * art.font.scale - 15));
    }
    // the game's German caption sprite, or the same words in the font
    void caption(const char* sprite, const std::string& key, float y, const char* color = "yellow") {
#if defined(__ANDROID__)
        // controller hints ("X select  triangle back") become touch hints
        if (key == "help_back") { text_block(T("touch.help"), W / 2.0f, y - 14, color, 300); return; }
#endif
        auto it = art.caption.find(sprite ? sprite : "");
        if (disc_art() && it != art.caption.end()) centered(it->second, y);
        else text_block(T(key), W / 2.0f, y, color, 300);
    }
    std::string level_name(const std::string& lv) const {
        const std::string k = lv == "off" ? "1" : lv;
        for (int i = 0; i < 10; ++i) if (k == kLevelKeys[i]) return T("levels." + std::to_string(i));
        return lv;
    }

    // ---------------------------------------------------------- navigation
    void go(Screen* s, bool push = true) { if (push && screen) history.push_back(screen); screen = s; }
    void back() { if (!history.empty()) { screen = history.back(); history.pop_back(); } }
    void set(const std::string& k, const std::string& v) {
        ctx.store.kv[k] = v;
        ctx.store.save();
        if (k == "language") {
            switch_release();
            // the language is on the disc: say so at once, not only at the next start
            if (ctx.exe.empty()) show_message(T("disc.no_build", {{"lang", lang_name()}}));   // e.g. an APK of one release
            else if (ctx.disc.empty()) show_message(T("disc.lang_switch", {{"lang", lang_name()}, {"id", ctx.id}}));
        }
        if (k == "share_events" && v == "yes") events_start();
#if defined(__ANDROID__)
        if (k == "hd_mobile") android_hd_allow_mobile(v == "true");   // a running download follows at once
#endif
    }
    // Sends the event log in the background when the player agreed (once per run).
    void events_start() {
        if (events_started || ctx.store.get("share_events") != "yes") return;
        if (ctx.store.get("install_id").size() != 32) { ctx.store.kv["install_id"] = random_install_id(); ctx.store.save(); }
        events_started = true;
        std::thread(events_upload, ctx.exe_dir, ctx.store.get("install_id"), hd_python(ctx)).detach();
    }
    bool events_started = false;
    // The disc art (captions, level names, menu words) is in its disc's
    // language; elsewhere the texts are drawn in the font.
    std::string art_lang;
    bool disc_art() const { return lang() == art_lang; }
    std::string lang_name() const {
        for (const auto& l : kLangs) if (lang() == l.code) return l.name;
        return lang();
    }
    std::string release_for_ui() const {
        const Release* r = release_for_lang(lang());
        return r ? r->id : OWN_ID;
    }
    bool load_disc_art();
    void switch_release();
    bool ask_disc();
    void show_message(const std::string& m) { message = m; }

    void refresh_states() {
        for (const State& s : states) forget(s.thumb);
        states = list_states(ctx);
    }
    void play(int slot);
    void run();

    // ---------------------------------------------------------- HD build
#if defined(__ANDROID__)
    // a 1.1 GB download (the phone pack): only when the player asked for it in the options
    bool hd_wanted() const { return ctx.store.get("hd_auto") == "true"; }
#else
    bool hd_wanted() const { return ctx.store.get("hd_auto") != "false"; }
#endif
    void hd_start();
    void hd_stop();
    bool hd_busy() const;
    void hd_tick();
    std::string hd_label();
    void hd_toggle();
    void hd_line(float y);

    // ----------------------------------------------------------- updates
    bool upd_spawn(const std::string& op);
    void upd_tick();
    void upd_install();
    void upd_restart();
    void upd_line(float y);
};

// ================================================================ screens
struct MainMenu : Screen {
    int sel = 0;
    std::vector<Image> touch_menu;     // Android: the disc's menu images without their pad hint line
    const Image* touch_src = nullptr;
    std::vector<Image> menu_parts;     // each disc menu image without its second line: top, bottom
    const Image* menu_parts_src = nullptr;
    int last = 0;   // the menu entry the disc's image highlights while the donate button has focus
    void render(App& a) override;
    void key(App& a, Key k) override;
    void activate(App& a);
};
struct LevelScreen : Screen { void render(App& a) override; void key(App& a, Key k) override; };
struct OptionsScreen : Screen {
    int page = 0, row = 0;
    void render(App& a) override;
    void key(App& a, Key k) override;
    void step(App& a, int d);
    void swipe(App& a, int d) override;   // turns the page, whatever row is active
};
struct LoadScreen : Screen {
    int i = 0;
    bool confirm = false, yes = false;
    void render(App& a) override;
    void key(App& a, Key k) override;
};

struct UpdateScreen : Screen {
    int choice = 0, scroll = 0;
    void render(App& a) override;
    void key(App& a, Key k) override;
};

// First start: may the event log be sent (share_events)? Default no.
struct ConsentScreen : Screen {
    int choice = 1;
    void render(App& a) override;
    void key(App& a, Key k) override;
};

MainMenu g_main;
UpdateScreen g_update;
ConsentScreen g_consent;
// Android's start picture: the disc's title backdrop (TI/TME: Disney's
// Hercules logo) with RECOMPILED, ~2 s or until a tap; nothing of Disney in
// the APK. Without a disc yet: the name in the font.
struct SplashScreen : Screen {
    uint64_t start = 0;
    void render(App& a) override;
    void key(App& a, Key) override;
};
SplashScreen g_splash;
LevelScreen g_levels;
OptionsScreen g_options;
LoadScreen g_load;

// Where the title menu's anchor lands on the 320x256 stage (the German
// image, anchor 110,20, sat at 52,98).
constexpr int kMenuAnchorX = 162, kMenuAnchorY = 118;

// PayPal's double-P mark as a small pixel icon (dark blue P behind, light
// blue P in front), for the donate button.
const Image& paypal_icon() {
    static Image img;
    if (!img.empty()) return img;
    static const char* const P[] = {"######..", "#######.", "##...##.", "##...##.", "##...##.", "#######.",
                                    "######..", "##......", "##......", "##......", "##......", "##......"};
    img = Image::make(11, 15);
    auto put = [&](int ox, int oy, uint8_t r, uint8_t g, uint8_t b) {
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 8; ++x)
                if (P[y][x] == '#') { uint8_t* q = img.at(ox + x, oy + y); q[0] = r; q[1] = g; q[2] = b; q[3] = 255; }
    };
    put(3, 0, 0x00, 0x30, 0x87);                  // #003087
    put(0, 3, 0x00, 0x9C, 0xDE);                  // #009CDE
    return img;
}

void MainMenu::render(App& a) {
    // Wide stage: the menu picture's wall continues at the sides (backdrop),
    // the muses move out towards the screen edges.
    a.backdrop(a.art.bg["menu"]);
    const float spread = a.ox * 0.55f;            // how far the muses move out (wide stage)
    if (a.art.hd_for != hero_style(a.ctx) + "|" + pack_base(a.ctx).u8string())
        for (auto& [sd, hd] : a.art.hd) a.forget(hd);   // textures are cached by image address
    load_hd_muses(a.ctx, a.art);
    auto muse = [&](std::vector<Image>& f, float x, float y, float fps, bool flip = false, int offset = 0) {
        if (f.empty()) return;
        const Image& sd = f[(a.anim(f.size(), fps) + offset) % f.size()];
        const auto hd = a.art.hd.find(&sd);
        const Image& im = hd != a.art.hd.end() ? hd->second : sd;   // CARTOON: the redraw, same place and size
        // Place every frame by its anchor (like the game), relative to the
        // first frame's: the frames differ in size, by the top-left corner
        // the muse would bob up and down and sideways.
        const Image& f0 = f.front();
        x -= flip ? float((sd.w - sd.ax) - (f0.w - f0.ax)) : float(sd.ax - f0.ax);
        y -= float(sd.ay - f0.ay);
        if (spread <= 0) { a.draw(im, x, y, float(sd.w), float(sd.h), flip); return; }
        a.full_stage([&] { a.draw(im, a.ox + x + (x < W / 2 ? -spread : spread), y, float(sd.w), float(sd.h), flip); });
    };
    muse(a.art.muse_a, 6, 100, 7); muse(a.art.muse_b, 40, 104, 6);
    muse(a.art.muse_c, 258, 100, 7); muse(a.art.muse_a, 224, 104, 5, true, 3);
    // The disc's menu image (one per highlighted entry) goes where the game
    // puts it: by its anchor, which sits elsewhere in every release's image
    // (the words differ in width), so the left edge differs too.
    const bool de = a.disc_art() && a.art.menu.size() == 4;
    if (sel < 4) last = sel;
    float mx = 70, mw = 180;
    if (de) {
#if defined(__ANDROID__)
        // The disc's image ends in "press X/START to choose": cut that line
        // off (it sits below stage y 203) and say "tap" instead.
        if (touch_src != a.art.menu.data()) {
            touch_src = a.art.menu.data();
            touch_menu.clear();
            for (const Image& src : a.art.menu) {
                const int keep = std::clamp(203 - (kMenuAnchorY - src.ay), 1, src.h);
                Image c = src.crop(0, 0, src.w, keep);
                c.ax = src.ax;
                c.ay = src.ay;
                touch_menu.push_back(std::move(c));
            }
        }
        const Image& m = touch_menu[last];
        if (!a.hd_busy()) a.text(a.T("touch.menu"), W / 2.0f, 210, "yellow", "center", 0.8f);   // HD line below otherwise
#else
        const Image& m = a.art.menu[last];
#endif
        mx = float(kMenuAnchorX - m.ax);
        mw = float(m.w);
        const float my = float(kMenuAnchorY - m.ay);
        // The second entry leads to the level choice, not to the game's
        // password screen: the disc's word (PASSWORDS ...) is left out and
        // the entry is written like the other languages' menus.
        const Image* src = &m - last;                      // the vector m comes from
        if (menu_parts_src != src) {
            for (const Image& p : menu_parts) a.forget(p);
            menu_parts.clear();
            menu_parts.reserve(8);
            for (int k = 0; k < 4; ++k) {
                const Image& im = src[k];
                const int top = int(kMenuAnchorY - im.ay);
                // the cut starts above the row: umlaut dots (PASSWÖRTER) reach up into the gap
                const int c0 = std::clamp(98 + 26 - 6 - top, 1, im.h), c1 = std::clamp(98 + 52 - top, 0, im.h - 1);
                menu_parts.push_back(im.crop(0, 0, im.w, c0));          // crop takes x0, y0, x1, y1
                menu_parts.push_back(im.crop(0, c1, im.w, im.h));
            }
            menu_parts_src = src;
        }
        const int c1 = std::clamp(int(98 + 52 - my), 0, m.h - 1);
        for (int k = 0; k < 2; ++k) {
            const Image& part = menu_parts[size_t(2 * last + k)];
            SDL_Texture* t = a.texture(part);
            if (sel == 4) SDL_SetTextureColorMod(t, 150, 150, 150);   // focus on the donate button: dim the words
            a.draw(part, mx, k ? my + float(c1) : my);
            SDL_SetTextureColorMod(t, 255, 255, 255);
        }
    }
#if defined(__ANDROID__)
    if (!de && !a.hd_busy()) a.text(a.T("touch.menu"), W / 2.0f, 210, "yellow", "center", 0.8f);
#endif
    for (int i = 0; i < 4; ++i) {
        if (!de)   // no disc art for this language: the font at the disc words' size and colour
            a.text(a.T("menu." + std::to_string(i)), W / 2.0f, 101 + i * 26 - 11, i == sel ? "blue" : "yellow", "center", 1.35f);
        else if (i == 1)   // in the disc's menu: as tall and bright as its own words around it
            a.text(a.T("menu.1"), W / 2.0f, 101 + 26 - 11, i == sel ? "blue" : "yellow", "center", 1.35f);
        a.hit(mx, 98 + i * 26, mw, 25, [this, i] { sel = i; }, [this, &a] { activate(a); });
    }
    // Donate: a small framed button in the bottom right corner (right of the
    // HD progress bar), the fifth entry for keys and gamepads.
    if (*kDonateUrl) {
        constexpr float f = 0.6f;
        const std::string label = a.T("donate");
        const float tw = float(a.text_width(label, f)), th = float(a.art.font.height) * a.art.font.scale * f;
        // bottom right; on a wide stage past the 4:3 middle, but clear of the
        // screen's rounded corner. PayPal's mark first, so it is seen at once.
        const Image& icon = paypal_icon();
        const float ih = std::round(th + 2), iw = icon.w * ih / icon.h;   // on a white tile, PayPal's own look
        const float bw = iw + tw + 15, bh = ih + 6;
        const float bx = a.ox > 0 ? (a.sw - a.ox) - bw - 22 : W - bw - 4, by = H - bh - 6;
        a.full_stage([&] {
            a.frame(a.ox + bx, by, bw, bh, sel == 4 ? SDL_Color{90, 140, 255, 255} : SDL_Color{107, 58, 26, 255});
            a.rect(a.ox + bx + 2, by + 2, iw + 4, ih + 2, {255, 255, 255, 255});
            a.draw(icon, a.ox + bx + 4, by + 3, iw, ih);
            a.text(label, a.ox + bx + iw + 10, by + (bh - th) / 2, sel == 4 ? "blue" : "yellow", "left", f);
        });
        a.hit(bx, by, bw, bh, [this] { sel = 4; }, [this, &a] { sel = 4; activate(a); });
    }
    const std::string lv = a.ctx.store.get("start_level");
    if (lv != "off") {
        auto it = a.art.level_name.find(lv);
        if (a.disc_art() && it != a.art.level_name.end()) a.centered(it->second, 6);
        else a.text_block(a.level_name(lv), W / 2.0f, -5, "yellow", 300);
    }
    if (!a.hd_busy() && a.upd_newer) a.upd_line(225);
    else a.hd_line(225);
}
void MainMenu::key(App& a, Key k) {
    const int n = *kDonateUrl ? 5 : 4;
    if (k == Key::Up) sel = (sel + n - 1) % n;
    else if (k == Key::Down) sel = (sel + 1) % n;
    else if (k == Key::Ok) activate(a);
}
void MainMenu::activate(App& a) {
    if (sel == 0) a.play(-1);
    else if (sel == 1) a.go(&g_levels);
    else if (sel == 2) a.go(&g_options);
    else if (sel == 4) { if (!SDL_OpenURL(kDonateUrl)) std::fprintf(stderr, "launcher: cannot open %s: %s\n", kDonateUrl, SDL_GetError()); }
    else { a.refresh_states(); a.go(&g_load); }
}

// The levels to start, in the game's numbers ("off" = a normal start = level 1);
// shown as EBENE 1..10. Level 0 (outside the game's run) and 4 (cannot be
// started) are left out.
const char* const kLevels[] = {"off", "2", "3", "5", "6", "7", "8", "9", "10", "11"};
constexpr int kLevelCount = int(std::size(kLevels));
int level_index(const std::string& lv) {
    for (int j = 0; j < kLevelCount; ++j) if (lv == kLevels[j] || (lv == "1" && j == 0)) return j;
    return 0;
}
const std::map<std::string, std::string> kFresco = {{"off", "6"}, {"2", "5"}, {"3", "4"}, {"5", "1"},
                                                    {"6", "11"}, {"7", "2"}, {"8", "3"}, {"9", "10"}, {"10", "8"},
                                                    {"11", "7"}};

void LevelScreen::render(App& a) {
    a.backdrop(a.art.bg["room"]);
    {   // light shafts: screen blend at 85 %
        SDL_Texture* t = a.texture(a.art.bg["beams"]);
        SDL_SetTextureBlendMode(t, SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE_MINUS_SRC_COLOR,
                                SDL_BLENDOPERATION_ADD, SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD));
        SDL_SetTextureColorMod(t, 217, 217, 217);
        a.backdrop(a.art.bg["beams"]);
    }
    const std::string lv = a.ctx.store.get("start_level");
    a.text(a.T("level_title"), W / 2.0f, 2, "blue", "center");
    auto fr = a.art.fresco.find(kFresco.count(lv) ? kFresco.at(lv) : "6");
    if (fr != a.art.fresco.end() && !fr->second.empty()) {
        const float fw = 128, fh = 102, fx = (W - fw) / 2, fy = 28;
        a.frame(fx, fy, fw, fh, {107, 58, 26, 255});
        SDL_SetTextureScaleMode(a.texture(fr->second), SDL_SCALEMODE_LINEAR);
        a.draw(fr->second, fx, fy, fw, fh);
    }
    const std::string label = a.T("level_n", {{"n", std::to_string(level_index(lv) + 1)}});
    auto sp = a.art.level_name.find(lv == "off" ? "1" : lv);
    if (a.disc_art() && sp != a.art.level_name.end()) {
        a.centered(sp->second, 134);
        a.text(label, W / 2.0f, std::round(134 + sp->second.h - a.art.font.height * a.art.font.scale + 15 + 6), "yellow", "center");
    } else {
        const float h = a.text_block(a.level_name(lv), W / 2.0f, 130, "yellow", 200);
        a.text(label, W / 2.0f, 130 + h + 2, "yellow", "center");
    }
#if defined(__ANDROID__)
    // touch: the arrows well away from the picture (a finger meant for one
    // must not start the level), Megara moved out into the wide screen's side
    const float shift = std::min(a.ox, 70.0f);
    if (!a.art.meg.empty())
        a.full_stage([&] { a.draw(a.art.meg[a.anim(a.art.meg.size(), 6)], a.ox + 22 - shift, 96); });
    a.text("<", 64, 68, "blue");
    a.text(">", 250, 68, "blue");
    a.hit(44, 28, 44, 102, [] {}, [this, &a] { key(a, Key::Left); });
    a.hit(234, 28, 44, 102, [] {}, [this, &a] { key(a, Key::Right); });
    a.hit(104, 28, 112, 102, [] {}, [this, &a] { key(a, Key::Ok); });
#else
    if (!a.art.meg.empty()) a.draw(a.art.meg[a.anim(a.art.meg.size(), 6)], 22, 96);
    a.text("<", 84, 68, "blue");
    a.text(">", 228, 68, "blue");
    a.hit(70, 28, 30, 102, [] {}, [this, &a] { key(a, Key::Left); });
    a.hit(222, 28, 30, 102, [] {}, [this, &a] { key(a, Key::Right); });
    a.hit(96, 28, 128, 102, [] {}, [this, &a] { key(a, Key::Ok); });
#endif
#if defined(__ANDROID__)
    a.text_block(a.T("touch.help_levels"), W / 2.0f, 220, "yellow", 300);
#else
    a.caption("back_help", "help_back", 234);
#endif
}
void LevelScreen::key(App& a, Key k) {
    const std::string cur = a.ctx.store.get("start_level");
    const int i = level_index(cur);
    if (k == Key::Left || k == Key::Right)
        a.set("start_level", kLevels[(i + (k == Key::Left ? kLevelCount - 1 : 1)) % kLevelCount]);
    else if (k == Key::Ok) a.play(-1);
    else if (k == Key::Back) a.back();
}

// options: rows as [key, {value, label}] where label is a val.* key, on/off, or "=literal"
struct Row { std::string key; std::vector<std::pair<std::string, std::string>> choices; };
std::vector<std::pair<std::string, std::string>> pct(std::vector<double> vs) {
    std::vector<std::pair<std::string, std::string>> out;
    for (double v : vs) {
        char b[16];
        std::snprintf(b, sizeof b, "%g", v);
        out.push_back({b, "=" + std::to_string(int(std::lround(v * 100)))});
    }
    return out;
}
const std::vector<std::pair<std::string, std::string>> kOnOff = {{"true", "on"}, {"false", "off"}};
std::vector<std::pair<std::string, std::vector<Row>>> all_pages() {
    std::vector<std::pair<std::string, std::string>> langs;
    for (const auto& l : kLangs) langs.push_back({l.code, std::string("=") + l.name});
    return {
        {"general", {{"language", langs}, {"skip_intro", {{"false", "show"}, {"true", "skip"}}},
                     {"ntsc_speed", {{"false", "=50 FPS"}, {"true", "=60 FPS"}}},
                     {"updates", kOnOff},
                     {"share_events", {{"no", "off"}, {"yes", "on"}}}}},
        {"video", {{"internal_resolution", {{"native", "native"}, {"720p", "=720P"}, {"1080p", "=1080P"},
                                            {"1440p", "=1440P"}, {"4k", "=4K"}}},
                   {"aspect_ratio",
#if defined(__ANDROID__)
                    // 16:9, and the phone's own screen (e.g. 20:9) when it is wider
                    screen_numerator() > 16
                        ? std::vector<std::pair<std::string, std::string>>{{"4:3", "ratio43"}, {"16:9", "ratio169"},
                              {"screen", "=" + std::to_string(screen_numerator()) + ":9"}}
                        : std::vector<std::pair<std::string, std::string>>{{"4:3", "ratio43"}, {"16:9", "ratio169"}}},
#else
                    {{"4:3", "ratio43"}, {"16:9", "ratio169"}, {"21:9", "ratio219"}}},
#endif
                   {"fullscreen", {{"0", "window"}, {"1", "full"}, {"2", "exclusive"}}},
                   {"vsync", {{"on", "on"}, {"adaptive", "adaptive"}, {"vrr", "=VRR"}, {"off", "off"}}},
                   {"preset", {{"original", "p_original"}, {"hd", "p_hd"}, {"custom", "p_custom"}}}}},
        // frame_blend ("off"/"linear"/"adaptive") is hidden until CRT and overlays work with it
        {"hd", {{"hd_build", {}}, {"hd_mobile", kOnOff}, {"hero_style", {{"original", "hero_orig"}, {"hd", "hero_hd"}, {"redraw", "hero_redraw"}}},
                {"hd_levels", kOnOff},
                {"hd_hud", kOnOff}}},
        {"gfx", {{"texture_filtering", {{"nearest", "sharp"}, {"bilinear", "soft"}, {"xbr", "=XBR"}}},
                 {"antialiasing", kOnOff}, {"perspective_texturing", kOnOff}, {"geometry_correction", kOnOff},
                 {"draw_distance", {{"off", "off"}, {"2", "=2X"}, {"4", "=4X"}}}}},
        {"filter", {{"crt_sim", kOnOff}, {"crt_mask", pct({0, 0.1, 0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1})},
                    {"crt_bloom", pct({0, 0.1, 0.2, 0.3, 0.35, 0.4, 0.5, 0.6, 0.8, 1})}, {"scanlines", kOnOff},
                    {"scanline_strength", pct({0.1, 0.2, 0.3, 0.35, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9, 1})},
                    {"crt_filter", {{"raw", "raw"}, {"crt", "tube"}, {"composite", "=COMPOSITE"}, {"trinitron", "=TRINITRON"}}}}},
        {"sound", {{"frequency", {{"48000", "=HD"}, {"44100", "=CD"}, {"32000", "=SD"}}},
                   {"spu_hq", {{"true", "high"}, {"false", "normal"}}},
                   {"auto_skip_fmv", {{"false", "show"}, {"true", "skip"}}}, {"rewind", kOnOff}}},
    };
}
// The on-screen controls' settings (Android): page TOUCH in the launcher and
// in the in-game menu.
std::vector<Row> touch_rows() {
    return {{"touch_show", kOnOff},
            {"touch_size", {{"60", "=60 %"}, {"80", "=80 %"}, {"100", "=100 %"}, {"120", "=120 %"}, {"140", "=140 %"}}},
            {"touch_alpha", {{"40", "=40 %"}, {"70", "=70 %"}, {"100", "=100 %"}}},
            {"touch_pos", {{"low", "touch_low"}, {"mid", "touch_mid"}}}};
}

// The option pages as shown. On Android, rows that cannot work there yet are
// left out: the HD rows (HD needs the GPU renderer, and the pack download is
// Python) and automatic updates (a new APK updates the app).
std::vector<std::pair<std::string, std::vector<Row>>> pages() {
    auto ps = all_pages();
#if defined(__ANDROID__)
    static const std::set<std::string> hidden = {"updates"};   // updates: from the APK release page
    for (auto& [name, rows] : ps)
        rows.erase(std::remove_if(rows.begin(), rows.end(), [](const Row& r) { return hidden.count(r.key) > 0; }),
                   rows.end());
    ps.push_back({"touch", touch_rows()});
#else
    for (auto& [name, rows] : ps)                // the PC builds its pack itself
        rows.erase(std::remove_if(rows.begin(), rows.end(), [](const Row& r) { return r.key == "hd_mobile"; }),
                   rows.end());
#endif
    return ps;
}
std::string current(App& a, const std::string& key) {
    if (key == "language") return a.lang();     // none chosen: shows the system's
    return key == "preset" ? a.ctx.preset() : a.ctx.store.get(key);
}
int choice_index(const std::string& v, const std::vector<std::pair<std::string, std::string>>& ch) {
    for (size_t i = 0; i < ch.size(); ++i) if (ch[i].first == v) return int(i);
    // numbers stored with other formatting: nearest
    char* end = nullptr;
    const double x = std::strtod(v.c_str(), &end);
    if (end && end != v.c_str()) {
        int best = 0;
        double bd = 1e9;
        for (size_t i = 0; i < ch.size(); ++i) {
            const double d = std::fabs(std::strtod(ch[i].first.c_str(), nullptr) - x);
            if (d < bd) { bd = d; best = int(i); }
        }
        return best;
    }
    return 0;
}
std::string choice_label(App& a, const std::string& label) {
    if (!label.empty() && label[0] == '=') return label.substr(1);
    if (label == "on" || label == "off") return a.T(label);
    return a.T("val." + label);
}

void OptionsScreen::render(App& a) {
    a.backdrop(a.art.bg["plaster"]);
    const auto ps = pages();
    const auto& [page_key, rows] = ps[page];
    const std::string title = a.T("pages." + page_key);
    a.text(a.T("options"), W / 2.0f, 4, "yellow", "center");
    a.text("< " + title + " >", W / 2.0f, 28, row == 0 ? "blue" : "orange", "center");
#if defined(__ANDROID__)
    // the title's halves: previous / next page (swiping does the same)
    a.hit(40, 26, 120, 22, [this] { row = 0; }, [this, &a] { row = 0; step(a, -1); });
    a.hit(160, 26, 120, 22, [this] { row = 0; }, [this, &a] { row = 0; step(a, 1); });
#else
    a.hit(60, 30, 200, 18, [this] { row = 0; }, [this, &a] { step(a, 1); });
#endif
    for (size_t i = 0; i < rows.size(); ++i) {
        const float y = 54 + i * 20;
        const bool active = row == int(i) + 1;
        a.text(a.T("opt." + rows[i].key), 20, y, active ? "blue" : "yellow");
        const auto& ch = rows[i].choices;
        const std::string value =
            rows[i].key == "hd_build" ? a.hd_label() : choice_label(a, ch[choice_index(current(a, rows[i].key), ch)].second);
#if defined(__ANDROID__)
        // Touch: "<" before the value steps back, the value and ">" step on,
        // the label steps on too; each a full-height row band.
        const float vw = float(a.text_width(value)), vx = 290 - vw;
        a.text(value, 290, y, active ? "blue" : "orange", "right");
        a.text("<", vx - 16, y, active ? "blue" : "yellow");
        a.text(">", 298, y, active ? "blue" : "yellow");
        a.hit(vx - 22, y + 1, 22, 19, [this, i] { row = int(i) + 1; }, [this, &a, i] { row = int(i) + 1; step(a, -1); });
        a.hit(vx, y + 1, 320 - vx, 19, [this, i] { row = int(i) + 1; }, [this, &a, i] { row = int(i) + 1; step(a, 1); });
        a.hit(0, y + 1, vx - 22, 19, [this, i] { row = int(i) + 1; }, [this, &a, i] { row = int(i) + 1; step(a, 1); });
#else
        a.text(value, 300, y, active ? "blue" : "orange", "right");
        a.hit(14, y + 4, 292, 18, [this, i] { row = int(i) + 1; }, [this, &a, i] { row = int(i) + 1; step(a, 1); });
#endif
    }
    for (const auto& r : rows)                    // why game data is sent, below its row
        if (r.key == "share_events") { a.text_block(a.T("opt.share_note"), W / 2.0f, 54 + rows.size() * 20 + 8, "orange", 290, 0.6f); break; }
    a.caption("back_help", "help_back", 234);
}
void OptionsScreen::step(App& a, int d) {
    const auto ps = pages();
    if (row == 0) { page = (page + d + int(ps.size())) % int(ps.size()); return; }
    const Row& r = ps[page].second[row - 1];
    if (r.key == "hd_build") { a.hd_toggle(); return; }
    const int n = int(r.choices.size());
    const std::string nv = r.choices[(choice_index(current(a, r.key), r.choices) + d + n) % n].first;
    if (r.key == "preset") {
        if (nv != "custom") for (const auto& [k, v] : kPresets.at(nv)) a.ctx.store.kv[k] = v;
        a.ctx.store.save();
    } else {
        a.set(r.key, nv);
    }
#if defined(__ANDROID__)
    a.toast(a.T("opt." + r.key) + ": " + choice_label(a, r.choices[choice_index(nv, r.choices)].second));
#endif
}
void OptionsScreen::key(App& a, Key k) {
    const int n = int(pages()[page].second.size()) + 1;
    if (k == Key::Up) row = (row + n - 1) % n;
    else if (k == Key::Down) row = (row + 1) % n;
    else if (k == Key::Left) step(a, -1);
    else if (k == Key::Right || k == Key::Ok) step(a, 1);
    else if (k == Key::Back) a.back();
}
void OptionsScreen::swipe(App& a, int d) {
    const int keep = row;
    row = 0;
    step(a, d);
    row = std::min(keep, int(pages()[page].second.size()));
}

std::string fmt_time(App& a, std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char b[64];
    const std::string l = a.lang();
    std::strftime(b, sizeof b, l == "de" ? "%d.%m.%Y %H:%M" : l == "en" ? "%Y-%m-%d %H:%M" : "%d/%m/%Y %H:%M", &tm);
    return b;
}

void LoadScreen::render(App& a) {
    a.backdrop(a.art.bg["plaster2"]);
    a.caption("load", "load_title", 6);
    auto& st = a.states;
    if (st.empty()) {
        a.caption("empty", "empty", 110);
        a.caption("back_help", "help_back", 234);
        return;
    }
    i = std::min(i, int(st.size()) - 1);
    auto show = [&](int k, float x, float y, float w, float h, bool on) {
        a.frame(x, y, w, h, on ? SDL_Color{140, 185, 243, 255} : SDL_Color{107, 58, 26, 255});
        if (!st[k].thumb.empty()) {
            SDL_Texture* t = a.texture(st[k].thumb);
            SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
            SDL_SetTextureAlphaMod(t, on ? 255 : 140);
            a.draw(st[k].thumb, x, y, w, h);
        }
        a.hit(x, y, w, h, [] {}, [this, &a, k] { if (k == i) key(a, Key::Ok); else i = k; });
    };
    if (i > 0) show(i - 1, 12, 74, 64, 48, false);
    if (i < int(st.size()) - 1) show(i + 1, 244, 74, 64, 48, false);
    show(i, 96, 50, 128, 96, true);
    const State& s = st[i];
    a.text(s.name.empty() ? a.T("slot", {{"n", std::to_string(s.slot + 1)}}) : s.name, W / 2.0f, 148, "blue", "center");
    a.text(fmt_time(a, s.mtime), W / 2.0f, 166, "yellow", "center");
    a.text(a.T("of", {{"i", std::to_string(i + 1)}, {"n", std::to_string(st.size())}}), W / 2.0f, 184, "orange", "center");
#if defined(__ANDROID__)
    a.text_block(a.T("touch.help_load"), W / 2.0f, 204, "yellow", 300);
#else
    a.text_block(a.T("help_load"), W / 2.0f, 204, "yellow", 300);
#endif
    if (confirm) {
        a.rect(0, 0, W, H, {16, 4, 3, 158});
        a.text(a.T("delete_q"), W / 2.0f, 92, "yellow", "center");
        a.text(a.T("yes"), 120, 120, yes ? "blue" : "yellow", "center");
        a.text(a.T("no"), 200, 120, yes ? "yellow" : "blue", "center");
        a.hit(96, 124, 48, 20, [this] { yes = true; }, [this, &a] { yes = true; key(a, Key::Ok); });
        a.hit(172, 124, 56, 20, [this] { yes = false; }, [this, &a] { yes = false; key(a, Key::Ok); });
    }
}
void LoadScreen::key(App& a, Key k) {
    auto& st = a.states;
    if (confirm) {
        if (k == Key::Left || k == Key::Right) yes = !yes;
        else if (k == Key::Back) confirm = false;
        else if (k == Key::Ok) {
            confirm = false;
            if (yes && i < int(st.size())) {
                std::error_code ec;
                for (const char* e : {"pst", "thumb", "hdres"}) fs::remove(slot_path(a.ctx, st[i].slot, e), ec);
                a.ctx.store.kv.erase("slot_name." + std::to_string(st[i].slot));
                a.ctx.store.save();
                a.refresh_states();
            }
        }
        return;
    }
    const int n = int(st.size());
    if (k == Key::Left && n) i = (i + n - 1) % n;
    else if (k == Key::Right && n) i = (i + 1) % n;
    else if (k == Key::Ok && n) a.play(st[i].slot);
    else if (k == Key::Delete && n) { confirm = true; yes = false; }
    else if (k == Key::Back) a.back();
}

// ------------------------------------------------------------------- play
void App::play(int slot) {
    if (running) return;
    // the chosen language's release: its disc first (ask for it), then its build
    if (ctx.disc.empty() && !ask_disc()) return;
    if (ctx.exe.empty()) { show_message(T("disc.no_build", {{"lang", lang_name()}})); return; }
#if defined(__ANDROID__)
    if (ctx.id != OWN_ID) { show_message(T("disc.no_build", {{"lang", lang_name()}})); return; }   // its library did not load
#endif
    const fs::path pack = pack_for(ctx);
    write_settings(ctx);
    write_mod_state(ctx, pack, slot < 0);
#if defined(__ANDROID__)
    // No second process on Android: hand the disc to main() and close the
    // launcher; launcher_main() returns PSX_GAME_LAUNCHER_RUN_HERE.
    SDL_unsetenv_unsafe("PSX_LOAD_SLOT");
    if (slot >= 0) SDL_setenv_unsafe("PSX_LOAD_SLOT", std::to_string(slot).c_str(), 1);
    SDL_setenv_unsafe("PSX_HL_HOME", ctx.exe_dir.u8string().c_str(), 1);
    SDL_setenv_unsafe("PSX_PILLARBOX_FILL", "bg", 1);   // 4:3 screens: the background alone, mirrored once to each side (sprites/text stay in the middle)
    SDL_setenv_unsafe("PSX_KEYBINDS_INI", (ctx.exe_dir / "keybinds.ini").u8string().c_str(), 1);
    SDL_setenv_unsafe("PSX_CRT", ctx.store.b("crt_sim") ? "1" : "0", 1);
    SDL_setenv_unsafe("PSX_CRT_MASK", ctx.store.get("crt_mask").c_str(), 1);
    SDL_setenv_unsafe("PSX_CRT_BLOOM", ctx.store.get("crt_bloom").c_str(), 1);
    if (!ctx.store.get("volume").empty()) SDL_setenv_unsafe("PSX_VOLUME", ctx.store.get("volume").c_str(), 1);
    SDL_setenv_unsafe("PSX_LAUNCH_DISC", ctx.disc.u8string().c_str(), 1);
    SDL_setenv_unsafe("PSX_TOUCH_SHOW", ctx.store.b("touch_show") ? "1" : "0", 1);
    SDL_setenv_unsafe("PSX_TOUCH_SIZE", ctx.store.get("touch_size").c_str(), 1);
    SDL_setenv_unsafe("PSX_TOUCH_ALPHA", ctx.store.get("touch_alpha").c_str(), 1);
    SDL_setenv_unsafe("PSX_TOUCH_POS", ctx.store.get("touch_pos").c_str(), 1);
    // the release's own folder (lang/<id>/ for the other languages): game.toml,
    // mods/state.toml, settings and saves are looked up there, as on a PC
    if (ctx.game_dir != ctx.exe_dir) { std::error_code ec; fs::current_path(ctx.game_dir, ec); }
    launch_here = true;
    quit = true;
    return;
#endif
    SDL_Environment* env = SDL_CreateEnvironment(true);
    for (const char* k : {"PSX_LOAD_SLOT", "PSX_SCANLINES", "PSX_SCANLINE_STRENGTH", "PSX_NO_LAUNCHER", "PSX_VOLUME"})
        SDL_UnsetEnvironmentVariable(env, k);
    if (slot >= 0) SDL_SetEnvironmentVariable(env, "PSX_LOAD_SLOT", std::to_string(slot).c_str(), true);
    SDL_SetEnvironmentVariable(env, "PSX_P1_KEYBOARD_TOO", "1", true);
    // a build in lang/<id>/ keeps using the game folder's settings and keys
    SDL_SetEnvironmentVariable(env, "PSX_HL_HOME", ctx.exe_dir.u8string().c_str(), true);
    SDL_SetEnvironmentVariable(env, "PSX_KEYBINDS_INI", (ctx.exe_dir / "keybinds.ini").u8string().c_str(), true);
    SDL_SetEnvironmentVariable(env, "PSX_CRT", ctx.store.b("crt_sim") ? "1" : "0", true);
    SDL_SetEnvironmentVariable(env, "PSX_CRT_MASK", ctx.store.get("crt_mask").c_str(), true);
    SDL_SetEnvironmentVariable(env, "PSX_CRT_BLOOM", ctx.store.get("crt_bloom").c_str(), true);
    if (!ctx.store.get("volume").empty())
        SDL_SetEnvironmentVariable(env, "PSX_VOLUME", ctx.store.get("volume").c_str(), true);
    const std::string exe = ctx.exe.u8string(), disc = ctx.disc.u8string();
    const char* args[] = {exe.c_str(), "--no-launcher", "--disc", disc.c_str(), nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
    const std::string cwd = ctx.game_dir.u8string();
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_INHERITED);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_INHERITED);
    SDL_Process* proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    SDL_DestroyEnvironment(env);
    if (!proc) { show_message(T("err.start_failed")); return; }
    running = true;
    SDL_HideWindow(win);
    int code = 0;
    while (!SDL_WaitProcess(proc, false, &code)) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_QUIT) {}
        SDL_Delay(100);
    }
    SDL_DestroyProcess(proc);
    running = false;
    SDL_ShowWindow(win);
    SDL_RaiseWindow(win);
    ctx.store.load();                          // changed in the in-game menu
    refresh_states();
    if (hd_wanted() && !ctx.store.b("hd_started")) set("hd_started", "true");   // HD build starts now
    if (code) show_message(T("err.exit", {{"n", std::to_string(code)}}));
}

// --------------------------------------------------------- the releases
// The art of the chosen release's disc, else of any disc the player gave.
bool App::load_disc_art() {
    fs::path p = ctx.disc;
    std::string id = ctx.id;
    for (const auto& r : kReleases) {
        if (!p.empty()) break;
        p = find_disc(ctx, r.id);
        id = r.id;
    }
    if (p.empty()) return false;
    Disc d;
    Art fresh;
    std::string err;
    if (!d.open(p, &err) || !load_art(d, id, fresh, &err)) {
        std::fprintf(stderr, "launcher: no art from %s: %s\n", p.u8string().c_str(), err.c_str());
        return false;
    }
    // one look in every language: the German strip has the most letters
    const fs::path de = id == "SCES-00893" ? fs::path{} : find_disc(ctx, "SCES-00893");
    Disc dd;
    std::vector<uint8_t> stp;
    Font font;
    if (!de.empty() && dd.open(de, &err) && dd.read("STP/STP1.", stp) && build_font(stp, font, &err))
        fresh.font = std::move(font);
    for (auto& [img, t] : tex) SDL_DestroyTexture(t);
    tex.clear();
    art = std::move(fresh);
    art_lang = release(id).lang;
    return true;
}

// The language picks the release: its build, disc, HD pack and saves.
#if defined(__ANDROID__)
bool android_use_lib(const Ctx& c, const std::string& id);
#endif
void App::switch_release() {
    const std::string id = release_for_ui();
    if (id == ctx.id) return;
    hd_stop();
#if defined(__ANDROID__)
    if (android_use_lib(ctx, id)) return;
#endif
    use_release(ctx, id);
    hd = hd_read(ctx);
    hd_gave_up = false;
    refresh_states();
    load_disc_art();
}

// No disc yet for the chosen release: say which one, let the player pick it.
// A disc of another release is remembered for that one.
bool App::ask_disc() {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Hercules Recompiled",
                             T("disc.need", {{"lang", lang_name()}, {"id", ctx.id}}).c_str(), win);
    const fs::path p = pick_disc(win);
    if (p.empty()) return false;
    const std::string got = disc_release(p);
    if (got.empty()) { show_message(disc_none_message(*this, p)); return false; }
    remember_disc(ctx, p, got);
    if (got != ctx.id) {
        show_message(T("disc.wrong", {{"got", got}, {"lang", lang_name()}, {"id", ctx.id}}));
        return false;
    }
    ctx.disc = p;
    load_disc_art();
    return true;
}

// ------------------------------------------------------------ HD build
#if defined(__ANDROID__)
// Android: no Python. HdDownload.java (via HerculesActivity) fetches the ready
// pack of this release from the "hd-packs" GitHub release on its own thread
// and writes the same progress.json as hd_auto.py.
bool App::hd_busy() const { return android_hd_call("hdRunning"); }

void App::hd_start() {
    if (hd_busy()) return;
    if (ctx.exe.empty()) { hd_gave_up = true; return; }   // a release this APK does not hold
    android_hd_allow_mobile(ctx.store.b("hd_mobile"));
    // HL_HD_API (tests only, files/android_env.txt): another release list, e.g. a copy served over adb reverse
    const char* api = std::getenv("HL_HD_API");
    if (!android_hd_start(api && *api ? api : kHdApi, ctx.id, pack_base(ctx).u8string(), hd_data(ctx).u8string())) { hd_gave_up = true; return; }
    hd_polled = 0;
}

void App::hd_stop() {
    android_hd_call("hdStop");
    hd = hd_read(ctx);
}

void App::hd_tick() {
    const uint64_t now = SDL_GetTicks();
    if (hd_polled && now - hd_polled < 1000) return;
    hd_polled = now;
    if (hd_android_was_running) {
        hd = hd_read(ctx);
        if (hd_busy()) return;
        hd_android_was_running = false;
        if (hd_cartoon_only) { hd_cartoon_only = false; if (hd.state != "done") hd_gave_up = true; return; }
        if (hd.state == "done" && hd_pack_ready(ctx)) {
            show_message(T("hd_done"));
        } else {
            hd_gave_up = true;
            if (hd.state == "failed")
                show_message(T(hd.error == "disk" ? "touch.hd_err_disk"
                               : hd.error == "network" ? "hd_err_network" : "hd_err_failed"));
        }
        return;
    }
    if (!hd_gave_up && hd_wanted() && ctx.store.b("hd_started") && !(hd_pack_ready(ctx) && cartoon_settled(ctx))) {
        hd_cartoon_only = hd_pack_ready(ctx);
        hd_start();
        hd_android_was_running = hd_busy();
    }
}
#else
bool App::hd_busy() const { return hd_proc != nullptr; }

void App::hd_start() {
    const fs::path py = hd_python(ctx), script = ctx.exe_dir / "hd" / "hd_auto.py";
    if (hd_proc || ctx.disc.empty() || !fs::exists(py) || !fs::exists(script)) { hd_gave_up = true; return; }
#ifdef _WIN32
    const std::string pid = std::to_string(GetCurrentProcessId());
#else
    const std::string pid = std::to_string(getpid());
#endif
    const std::string a_py = py.u8string(), a_script = script.u8string(), a_disc = ctx.disc.u8string(),
                      a_pack = pack_base(ctx).u8string(), a_data = hd_data(ctx).u8string();
    const char* args[] = {a_py.c_str(), a_script.c_str(), "--disc", a_disc.c_str(), "--pack", a_pack.c_str(),
                          "--data", a_data.c_str(), "--parent-pid", pid.c_str(),
                          hd_cartoon_only ? "--cartoon-only" : nullptr, nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    const std::string cwd = ctx.exe_dir.u8string();
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, cwd.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    hd_proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!hd_proc) hd_gave_up = true;
    hd_polled = 0;
}

void App::hd_stop() {
    if (!hd_proc) return;
    SDL_KillProcess(hd_proc, false);           // it stops its own steps; images made so far stay
    SDL_WaitProcess(hd_proc, true, nullptr);
    SDL_DestroyProcess(hd_proc);
    hd_proc = nullptr;
    hd = hd_read(ctx);
}

void App::hd_tick() {
    const uint64_t now = SDL_GetTicks();
    if (hd_polled && now - hd_polled < 1000) return;
    hd_polled = now;
    if (hd_proc) {
        int code = 0;
        if (!SDL_WaitProcess(hd_proc, false, &code)) { hd = hd_read(ctx); return; }
        SDL_DestroyProcess(hd_proc);
        hd_proc = nullptr;
        hd = hd_read(ctx);
        if (hd_cartoon_only) { hd_cartoon_only = false; if (hd.state != "done") hd_gave_up = true; return; }
        if (hd.state == "done" && hd_pack_ready(ctx)) {
            show_message(T("hd_done"));
        } else {
            hd_gave_up = true;
            if (hd.state == "failed")
                show_message(T(hd.error == "network" || hd.error == "disk" ? "hd_err_" + hd.error : "hd_err_failed"));
        }
        return;
    }
    if (!hd_gave_up && hd_wanted() && ctx.store.b("hd_started") && !(hd_pack_ready(ctx) && cartoon_settled(ctx))) {
        hd_cartoon_only = hd_pack_ready(ctx);
        hd_start();
    }
}
#endif

std::string App::hd_label() {
    const std::string p = std::to_string(int(hd.fraction * 100));
    if (hd_pack_ready(ctx) && !hd_busy()) return T("val.hd_ready");
    if (hd_busy()) return p + " %";
#if !defined(__ANDROID__)
    if (!fs::exists(ctx.exe_dir / "hd" / "hd_auto.py")) return T("val.hd_unavailable");
#endif
    if (!hd.state.empty()) return T("val.hd_paused", {{"p", p}});
    return T("val.hd_make");
}

void App::hd_toggle() {
    if (hd_busy()) { hd_stop(); set("hd_auto", "false"); return; }
    if (hd_pack_ready(ctx)) return;
    set("hd_auto", "true");
    set("hd_started", "true");
    hd_gave_up = false;
    hd_start();
#if defined(__ANDROID__)
    hd_android_was_running = hd_busy();
    if (hd_android_was_running)
        show_message(T(ctx.store.b("hd_mobile") ? "touch.hd_info_mobile" : "touch.hd_info"));
#endif
}

// bottom of the main menu while the pack is being made
void App::hd_line(float y) {
    if (!hd_busy()) return;
    const int p = int(hd.fraction * 100);
    std::string msg;
    if (hd.phase == "build" && hd.eta >= 0) {
        const long m = std::max(1L, std::lround(hd.eta / 60.0));
        char eta[32];
        if (m < 60) std::snprintf(eta, sizeof eta, "%ld MIN", m);
        else std::snprintf(eta, sizeof eta, "%ld:%02ld H", m / 60, m % 60);
        msg = T("hd_progress", {{"p", std::to_string(p)}, {"eta", eta}});
    } else if (hd.phase == "wifi") {                                 // Android: waits for Wi-Fi
        msg = T("touch.hd_wifi", {{"p", std::to_string(p)}});
    } else if (hd.phase == "download" || hd.phase == "install") {   // the ready pack (hd_auto.py)
        msg = T("hd_download", {{"p", std::to_string(p)}});
    } else {
        msg = T("hd_setup", {{"p", std::to_string(p)}});
    }
    // no wider than the bar's surroundings: on a wide stage the muses and the
    // donate button sit right beside it (long "... WIRD HERUNTERGELADEN" ran under both)
    const float fs = std::min(1.0f, 210.0f / std::max(1.0f, float(text_width(msg))));
    text(msg, W / 2.0f, y + (1 - fs) * 8, "yellow", "center", fs);
    const float bw = 200, bx = (W - bw) / 2, by = y + 24;
    rect(bx - 1, by - 1, bw + 2, 6, {107, 58, 26, 255});
    rect(bx, by, bw, 4, {20, 8, 4, 220});
    rect(bx, by, bw * float(hd.fraction), 4, {255, 208, 56, 255});
}

Key key_of(SDL_Keycode k) {
    switch (k) {
    case SDLK_UP: return Key::Up;
    case SDLK_DOWN: return Key::Down;
    case SDLK_LEFT: return Key::Left;
    case SDLK_RIGHT: return Key::Right;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: case SDLK_X: return Key::Ok;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_AC_BACK: return Key::Back;   // AC_BACK: Android's back
    case SDLK_DELETE: case SDLK_Q: return Key::Delete;
    default: return Key::None;
    }
}

Key pad_state(SDL_Gamepad* p) {
    if (!p) return Key::None;
    const int ax = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTX), ay = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFTY);
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_UP) || ay < -20000) return Key::Up;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || ay > 20000) return Key::Down;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || ax < -20000) return Key::Left;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || ax > 20000) return Key::Right;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_SOUTH) || SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_START)) return Key::Ok;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_NORTH) || SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_EAST)) return Key::Back;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_WEST)) return Key::Delete;
    return Key::None;
}

// HL_SCRIPT="500:down 500:ok 800:shot:/tmp/a.bmp 200:quit": timed keys and
// stage screenshots, for testing the launcher without a person at the window
// (Wine cannot be screen-grabbed under Wayland).
struct ScriptStep { uint64_t at; std::string action; };
std::vector<ScriptStep> parse_script() {
    std::vector<ScriptStep> out;
    const char* env = SDL_getenv("HL_SCRIPT");
    if (!env) return out;
    std::istringstream in(env);
    uint64_t t = 0;
    for (std::string tok; in >> tok;) {
        const size_t c = tok.find(':');
        if (c == std::string::npos) continue;
        t += std::strtoull(tok.substr(0, c).c_str(), nullptr, 10);
        out.push_back({t, tok.substr(c + 1)});
    }
    return out;
}

void App::run() {
    t0 = SDL_GetTicks();
    // Game data is sent unless the player switched it off (Options > General,
    // with a note why); "ask" (never answered, or a fresh install) means on.
    // A "no" given in 0.5.7's question stays no.
    if (ctx.store.get("share_events") == "ask") set("share_events", "yes");
#if defined(__ANDROID__)
    screen = &g_splash;
#else
    screen = std::getenv("HL_SPLASH") ? static_cast<Screen*>(&g_splash) : &g_main;   // to look at it on a PC
#endif
    events_start();
    auto script = parse_script();
    size_t next_step = 0;
    std::string pending_shot;
    while (!quit) {
        while (next_step < script.size() && SDL_GetTicks() - t0 >= script[next_step].at) {
            const std::string& act = script[next_step++].action;
            static const std::map<std::string, Key> keys = {{"up", Key::Up}, {"down", Key::Down}, {"left", Key::Left},
                {"right", Key::Right}, {"ok", Key::Ok}, {"back", Key::Back}, {"delete", Key::Delete}};
            if (act == "quit") quit = true;
            else if (act.rfind("shot:", 0) == 0) pending_shot = act.substr(5);
            else if (act.rfind("lang:", 0) == 0) set("language", act.substr(5));
            else if (keys.count(act)) { if (!message.empty()) message.clear(); else screen->key(*this, keys.at(act)); }
        }
        if (quit) break;
        SDL_Event e;
        SDL_FRect view{};
        {   // the 4:3 view inside the window
            int ww, wh;
            SDL_GetWindowSizeInPixels(win, &ww, &wh);
            const float vw = std::min(float(ww), wh * 4.0f / 3.0f), vh = vw * 3.0f / 4.0f;
            view = {(ww - vw) / 2, (wh - vh) / 2, vw, vh};
#if defined(__ANDROID__)
            constexpr bool wide_stage = true;
#else
            static const bool wide_stage = std::getenv("HL_WIDE") != nullptr;   // the phone's stage on a PC (drafts)
#endif
            // Fill the screen: the stage grows sideways to the window's shape
            // (same unit size as the 4:3 view), the screens stay centred.
            if (wide_stage && ww > 0 && wh > 0) {
                const float want = std::max(float(W), std::round(240.0f * ww / wh));
                if (want != sw || !stage) {
                    if (stage) SDL_DestroyTexture(stage);
                    sw = want;
                    ox = (sw - W) / 2;
                    stage = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_TARGET,
                                              int(sw * SC), H * SC);
                    SDL_SetTextureScaleMode(stage, SDL_SCALEMODE_LINEAR);
                }
                view = {0, 0, float(ww), float(wh)};
            }
        }
        auto to_stage = [&](float x, float y, float& sx, float& sy) {
            float px = x, py = y;
            SDL_RenderCoordinatesFromWindow(ren, x, y, &px, &py);
            sx = (px - view.x) / view.w * sw - ox;
            sy = (py - view.y) / view.h * H;
        };
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT: quit = true; break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_F11) {
                    SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
                } else if (!message.empty()) {
                    message.clear();
                } else if (Key k = key_of(e.key.key); k != Key::None) {
                    screen->key(*this, k);
                }
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                if (!pad) pad = SDL_OpenGamepad(e.gdevice.which);
                break;
#if defined(__ANDROID__)
            // Touch (SDL's mouse emulation): the touched entry is selected and
            // lights up while the finger is down, with a haptic tick; it acts
            // on release over the same entry -- sliding off cancels.
            case SDL_EVENT_MOUSE_MOTION:
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                float sx, sy;
                to_stage(e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x,
                         e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y, sx, sy);
                if (!message.empty()) {
                    if (e.type == SDL_EVENT_MOUSE_BUTTON_UP) { message.clear(); psx_android_haptic(PSX_HAPTIC_PRESS); }
                    break;
                }
                Hit* h = nullptr;
                for (auto it = hits.rbegin(); it != hits.rend(); ++it)
                    if (sx >= it->r.x && sy >= it->r.y && sx < it->r.x + it->r.w && sy < it->r.y + it->r.h) { h = &*it; break; }
                auto same = [&](const Hit* x) {
                    return x && x->r.x == press.x && x->r.y == press.y && x->r.w == press.w && x->r.h == press.h;
                };
                if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    pressing = h != nullptr;
                    touch_x = sx; touch_y = sy; touching = true;
                    touch_t = SDL_GetTicks(); long_fired = false;
                    if (h) { press = h->r; h->hover(); psx_android_haptic(PSX_HAPTIC_PRESS); }
                } else if (e.type == SDL_EVENT_MOUSE_MOTION) {
                    if (pressing && !same(h)) pressing = false;      // slid off: cancelled
                } else {
                    const float dx = sx - touch_x, dy = sy - touch_y;
                    if (long_fired) {
                        // the long press already acted
                    } else if (touching && std::fabs(dx) > 40 && std::fabs(dx) > 2 * std::fabs(dy)) {
                        psx_android_haptic(PSX_HAPTIC_CONFIRM);   // a swipe: page / browse
                        screen->swipe(*this, dx < 0 ? 1 : -1);
                    } else if (pressing && same(h)) {
                        psx_android_haptic(PSX_HAPTIC_CONFIRM);
                        h->click();
                    }
                    pressing = false;
                    touching = false;
                }
                break;
            }
#else
            case SDL_EVENT_MOUSE_MOTION:
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                float sx, sy;
                to_stage(e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x,
                         e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y, sx, sy);
                if (!message.empty()) { if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) message.clear(); break; }
                for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
                    if (sx < it->r.x || sy < it->r.y || sx >= it->r.x + it->r.w || sy >= it->r.y + it->r.h) continue;
                    if (e.type == SDL_EVENT_MOUSE_MOTION) it->hover(); else it->click();
                    break;
                }
                break;
            }
#endif
            default: break;
            }
        }
        const Key pk = pad_state(pad);
        if (pk != Key::None && pk != pad_prev) {
            if (!message.empty()) message.clear(); else screen->key(*this, pk);
        }
        pad_prev = pk;
        if (quit) break;
        hd_tick();
        upd_tick();

        // draw the stage at 4x, then fit it into the window as 4:3
        hits.clear();
        SDL_SetRenderTarget(ren, stage);
        SDL_SetRenderDrawColor(ren, 52, 9, 7, 255);
        SDL_RenderClear(ren);
        const SDL_Rect centre{int(ox * SC), 0, W * SC, H * SC};
        SDL_SetRenderViewport(ren, ox > 0 ? &centre : nullptr);
        screen->render(*this);
#if defined(__ANDROID__)
        if (touching && pressing && !long_fired && SDL_GetTicks() - touch_t > 550) {
            long_fired = true;                       // held still: a long press
            pressing = false;
            psx_android_haptic(PSX_HAPTIC_CONFIRM);
            screen->long_press(*this);
        }
        if (!toast_text.empty() && SDL_GetTicks() < toast_until) {   // M7: what just changed
            const float fs = std::min(0.8f, 0.8f * (W - 28) / std::max(1.0f, float(text_width(toast_text, 0.8f))));   // long labels: smaller, never wider than the screen
            const float tw = float(text_width(toast_text, fs)), bw = tw + 16, bx = (W - bw) / 2, by = 196;
            frame(bx, by, bw, 20, SDL_Color{140, 185, 243, 255});
            text(toast_text, W / 2.0f, by + 3, "yellow", "center", 0.8f);
        }
        if (pressing) {   // the touched entry glows while the finger is down
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            const float pulse = 0.5f + 0.5f * std::sin(SDL_GetTicks() / 90.0f);
            rect(press.x - 2, press.y - 1, press.w + 4, press.h + 2,
                 {255, 230, 140, Uint8(40 + 40 * pulse)});
        }
        // No Esc on a phone: a back button in the left frame while a
        // submenu is open (the system back gesture does the same).
        if (!history.empty() && message.empty() && ox >= 40) {
            SDL_SetRenderViewport(ren, nullptr);
            const float bw = 44, bh = 26, bx = 10, by = 10;
            frame(bx, by, bw, bh, back_hot ? SDL_Color{90, 140, 255, 255} : SDL_Color{107, 58, 26, 255});
            text("<", bx + bw / 2, by + 3, back_hot ? "blue" : "yellow", "center");
            SDL_SetRenderViewport(ren, ox > 0 ? &centre : nullptr);
            hit(bx - ox, by, bw, bh, [this] { back_hot = true; }, [this] { back_hot = false; back(); });
        } else back_hot = false;
#endif
        if (!message.empty()) {
            SDL_SetRenderViewport(ren, nullptr);
            rect(0, 0, sw, H, {16, 4, 3, 158});
            SDL_SetRenderViewport(ren, ox > 0 ? &centre : nullptr);
            text_block(message, W / 2.0f, 96, "yellow", 280);
        }
        SDL_SetRenderViewport(ren, nullptr);
        if (!pending_shot.empty()) {
            if (SDL_Surface* sf = SDL_RenderReadPixels(ren, nullptr)) {
                SDL_SaveBMP(sf, pending_shot.c_str());
                SDL_DestroySurface(sf);
            }
            pending_shot.clear();
        }
        SDL_SetRenderTarget(ren, nullptr);
        SDL_SetRenderDrawColor(ren, 16, 9, 7, 255);
        SDL_RenderClear(ren);
        SDL_RenderTexture(ren, stage, nullptr, &view);
        SDL_RenderPresent(ren);
        SDL_Delay(15);
    }
}


// --------------------------------------------------------------- updates
bool App::upd_spawn(const std::string& op) {
    const fs::path py = hd_python(ctx), script = upd_dir(ctx) / "updater.py";
    if (upd_proc || !fs::exists(py) || !fs::exists(script)) return false;
    const std::string a_py = py.u8string(), a_script = script.u8string(), a_game = ctx.exe_dir.u8string();
    const char* args[] = {a_py.c_str(), a_script.c_str(), op.c_str(), "--game", a_game.c_str(), nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, a_game.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    upd_proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    upd_op = op;
    return upd_proc != nullptr;
}

void App::upd_tick() {
    const uint64_t now = SDL_GetTicks();
    if (!upd_proc || now - upd_polled < 250) return;
    upd_polled = now;
    if (upd_op == "download") {
        const std::string j = read_text(upd_dir(ctx) / "progress.json");
        if (!j.empty()) { upd_state = json_field(j, "state"); upd_fraction = std::atof(json_field(j, "fraction").c_str()); }
    }
    int code = 0;
    if (!SDL_WaitProcess(upd_proc, false, &code)) return;
    SDL_DestroyProcess(upd_proc);
    upd_proc = nullptr;
    if (upd_op == "check") {
        const std::string j = read_text(upd_dir(ctx) / "check.json");
        if (json_field(j, "state") != "ok") return;               // offline: say nothing
        upd_newer = json_field(j, "newer") == "true";
        upd_latest = json_field(j, "latest");
        upd_notes = plain_notes(notes_for(json_field(j, "notes"), lang()));
        if (upd_newer && ctx.store.get("update_seen") != upd_latest && screen == &g_main) {
            g_update.choice = 0;
            g_update.scroll = 0;
            go(&g_update);
        }
    } else {
        const std::string j = read_text(upd_dir(ctx) / "progress.json");
        upd_state = json_field(j, "state");
        if (upd_state != "ready") upd_state = "failed";
    }
}

void App::upd_install() {
    upd_state = "download";
    upd_fraction = 0;
    if (!upd_spawn("download")) upd_state = "failed";
}

// Hand over to the new version's updater and Python (nothing it replaces is
// in use), quit; it waits for this process, copies, starts the game again.
void App::upd_restart() {
    const fs::path st = upd_dir(ctx) / "staging";
#ifdef _WIN32
    fs::path py = st / "overlay_toolchain" / "python" / "pythonw.exe";
    const std::string pid = std::to_string(GetCurrentProcessId());
#else
    fs::path py = st / "overlay_toolchain" / "python" / "bin" / "python3";
    const std::string pid = std::to_string(getpid());
#endif
    fs::path script = st / "update" / "updater.py";
    if (!fs::exists(py)) py = hd_python(ctx);
    if (!fs::exists(script)) script = upd_dir(ctx) / "updater.py";
    const std::string a_py = py.u8string(), a_script = script.u8string(), a_game = ctx.exe_dir.u8string(),
                      a_exe = ctx.launcher_exe.u8string();
    const char* args[] = {a_py.c_str(), a_script.c_str(), "apply", "--game", a_game.c_str(), "--wait-pid", pid.c_str(),
                          "--relaunch", a_exe.c_str(), nullptr};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void*)args);
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, a_game.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* p = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!p) { upd_state = "failed"; return; }
    SDL_DestroyProcess(p);                      // keeps running on its own
    quit = true;
}

void App::upd_line(float y) {
    text(T("upd.available", {{"v", upd_latest}}), W / 2.0f, y, "yellow", "center", 0.8f);
    hit(40, y, 240, 20, [] {}, [this] { g_update.choice = 0; g_update.scroll = 0; go(&g_update); });
}

void ConsentScreen::render(App& a) {
    a.backdrop(a.art.bg["plaster"]);
    a.text(a.T("consent.title"), W / 2.0f, 20, "yellow", "center");
    const float f = 0.6f, lh = 14.0f;
    const auto lines = a.wrap(a.T("consent.text"), 280, f);
    for (size_t i = 0; i < lines.size(); ++i) a.text(lines[i], W / 2.0f, 62 + float(i) * lh, "yellow", "center", f);
    const std::string opts[2] = {a.T("consent.yes"), a.T("consent.no")};
    for (int i = 0; i < 2; ++i) {
        const float x = i == 0 ? 95 : 225;
        a.text(opts[i], x, 205, i == choice ? "blue" : "orange", "center", 0.8f);
        a.hit(x - 65, 203, 130, 22, [this, i] { choice = i; }, [this, &a, i] { choice = i; key(a, Key::Ok); });
    }
}
void SplashScreen::render(App& a) {
    // 7 s (or until a tap / key): Olympus in the clouds, Hercules on Pegasus
    // flying left to right behind the light beams, the logo large in the
    // middle and RECOMP below it. All of it from the player's disc.
    constexpr uint64_t kShow = 7000, kFade = 400;
    if (!start) start = SDL_GetTicks();
    const uint64_t el = SDL_GetTicks() - start;
    const float t = float(el) / kShow;
    a.rect(-200, 0, W + 400, H, {0, 0, 0, 255});
    const Image& sky = a.art.bg["sky"];
    if (!sky.empty() && !a.art.logo.empty()) {
        a.cover(sky, 0.55f);
        if (!a.art.pegasus.empty()) a.full_stage([&] {   // behind the light: drawn before the beams
            constexpr float k = 1.5f;                 // a bit larger than in the game
            const size_t f = (el / 90) % a.art.pegasus.size();
            const float x = -180 + t * (a.sw + 360), y = 200 + 6 * std::sin(float(el) / 260.0f);
            auto put = [&](const Image& im) {
                a.draw(im, std::round(x - im.ax * k), std::round(y - im.ay * k), im.w * k, im.h * k);
            };
            put(a.art.pegasus[f]);
            if (!a.art.rider.empty()) put(a.art.rider[f % a.art.rider.size()]);
        });
        const Image& beams = a.art.bg["beams"];
        if (!beams.empty()) {                         // the title room's light beams, added (black = nothing)
            SDL_Texture* bt = a.texture(beams);
            SDL_SetTextureBlendMode(bt, SDL_BLENDMODE_ADD);
            SDL_SetTextureAlphaMod(bt, 130);
            a.cover(beams, 0.5f);
            SDL_SetTextureAlphaMod(bt, 255);
            SDL_SetTextureBlendMode(bt, SDL_BLENDMODE_BLEND);
        }
        const float s = 1.3f, lw = a.art.logo.w * s, lh = a.art.logo.h * s;
        const float lx = std::round((W - lw) / 2), ly = std::round(84 - lh / 2);
        const Image& sh = a.art.logo_shadow;
        a.draw(sh, lx + (2 - 4) * s, ly + (3 - 4) * s, sh.w * s, sh.h * s);
        a.draw(a.art.logo, lx, ly, lw, lh);
        a.text("RECOMP", W / 2.0f, std::round(84 + lh / 2 + 4), "yellow", "center", 1.3f);
        // When Pegasus reaches the middle (half way), the author's name flies
        // in after him from the left and settles under RECOMP.
        constexpr uint64_t kCredit = kShow / 2, kFly = 800;
        if (el >= kCredit) {
            const float u = std::min(1.0f, float(el - kCredit) / kFly), e = 1 - (1 - u) * (1 - u) * (1 - u);
            const float from = -a.ox - 120, x = from + (W / 2.0f - from) * e;
            a.full_stage([&] { a.text("MADE BY OBAIDR1", a.ox + x, std::round(84 + lh / 2 + 44), "orange", "center", 0.8f); });
        }
    } else if (!a.art.bg["menu"].empty()) {
        a.backdrop(a.art.bg["menu"]);
        a.text("RECOMP", W / 2.0f, 104, "yellow", "center", 1.3f);
    } else {
        a.text("HERCULES", W / 2.0f, 86, "yellow", "center", 2.0f);
        a.text("RECOMP", W / 2.0f, 126, "orange", "center", 1.3f);
    }
    const float f = el < kFade ? 1.0f - float(el) / kFade
                  : el > kShow - kFade ? std::min(1.0f, float(el - (kShow - kFade)) / kFade) : 0.0f;
    SDL_SetRenderDrawBlendMode(a.ren, SDL_BLENDMODE_BLEND);
    if (f > 0) a.rect(-200, 0, W + 400, H, {0, 0, 0, Uint8(255 * f)});
    a.hit(-200, 0, W + 400, H, [] {}, [this, &a] { key(a, Key::Ok); });
    if (el >= kShow) a.screen = &g_main;
}
void SplashScreen::key(App& a, Key) { a.screen = &g_main; }

void ConsentScreen::key(App& a, Key k) {
    if (k == Key::Left || k == Key::Right) choice = 1 - choice;
    else if (k == Key::Ok || k == Key::Back) {
        a.set("share_events", k == Key::Ok && choice == 0 ? "yes" : "no");
        a.screen = &g_main;
    }
}

void UpdateScreen::render(App& a) {
    a.backdrop(a.art.bg["plaster"]);
    a.text(a.T("upd.title", {{"v", a.upd_latest}}), W / 2.0f, 4, "yellow", "center");
    const float f = 0.55f, lh = 12.5f;
    const auto lines = a.wrap(a.upd_notes, 290, f);
    const int vis = 12;
    scroll = std::max(0, std::min(scroll, int(lines.size()) - vis));
    for (int i = 0; i < vis && scroll + i < int(lines.size()); ++i)
        a.text(lines[size_t(scroll + i)], 15, 32 + i * lh, "yellow", "left", f);
    if (int(lines.size()) > vis) {
        if (scroll > 0) a.text("<", 306, 30, "orange", "left", 0.6f);
        if (scroll + vis < int(lines.size())) a.text(">", 306, 168, "orange", "left", 0.6f);
    }
    const std::string& st = a.upd_state;
    if (st == "download" || st == "unpack") {
        const int pct = int(a.upd_fraction * 100);
        a.text(a.T("upd.loading", {{"p", std::to_string(pct)}}), W / 2.0f, 196, "yellow", "center", 0.8f);
        a.rect(59, 221, 202, 6, {107, 58, 26, 255});
        a.rect(60, 222, 200, 4, {20, 8, 4, 220});
        a.rect(60, 222, 200 * float(a.upd_fraction), 4, {255, 208, 56, 255});
        return;
    }
    std::vector<std::string> opts;
    if (st == "ready") opts = {a.T("upd.restart"), a.T("upd.later")};
    else opts = {a.T("upd.install"), a.T("upd.later")};
    if (st == "failed") a.text(a.T("upd.failed"), W / 2.0f, 186, "orange", "center", 0.7f);
    choice = std::min(choice, int(opts.size()) - 1);
    for (int i = 0; i < int(opts.size()); ++i) {
        const float x = i == 0 ? 85 : 235;
        a.text(opts[size_t(i)], x, 210, i == choice ? "blue" : "orange", "center", 0.8f);
        a.hit(x - 70, 208, 140, 22, [this, i] { choice = i; }, [this, &a, i] { choice = i; key(a, Key::Ok); });
    }
}
void UpdateScreen::key(App& a, Key k) {
    const std::string& st = a.upd_state;
    if (st == "download" || st == "unpack") { if (k == Key::Back) a.back(); return; }
    if (k == Key::Left || k == Key::Right) choice = 1 - choice;
    else if (k == Key::Up) scroll = std::max(0, scroll - 3);
    else if (k == Key::Down) scroll += 3;
    else if (k == Key::Back || (k == Key::Ok && choice == 1)) {
        a.set("update_seen", a.upd_latest);
        a.back();
    } else if (k == Key::Ok) {
        if (st == "ready") a.upd_restart();
        else a.upd_install();
    }
}

// ---------------------------------------------------------- disc lookup
// Which PAL release of Hercules a disc image is ("" = none), from the boot
// file SYSTEM.CNF names.
std::string disc_release(const fs::path& p) {
    Disc d;
    std::string err;
    std::vector<uint8_t> cnf;
    if (!d.open(p, &err) || !d.read("SYSTEM.CNF", cnf)) return "";
    const std::string t(cnf.begin(), cnf.end());
    for (const auto& r : kReleases) if (t.find(r.boot) != std::string::npos) return r.id;
    return "";
}

// Not one of the PAL releases: say so when it is the US one (SLUS-01029),
// which the port does not support, instead of "not a Hercules disc".
// Packed archives and PSP/ECM images get their own message: players pick
// what a download gave them (issue #20, "THIS IS NOT A HERCULES PAL DISC.").
std::string disc_none_message(App& a, const fs::path& p) {
    {
        unsigned char m[8] = {};
        if (std::FILE* f = std::fopen(p.u8string().c_str(), "rb")) { (void)std::fread(m, 1, sizeof m, f); std::fclose(f); }
        std::string ext = p.extension().u8string();
        for (char& ch : ext) ch = char(std::toupper((unsigned char)ch));
        if (!std::memcmp(m, "PK\x03\x04", 4) || !std::memcmp(m, "7z\xBC\xAF\x27\x1C", 6) || !std::memcmp(m, "Rar!", 4) ||
            ext == ".ZIP" || ext == ".7Z" || ext == ".RAR")
            return a.T("disc.archive");
        if (!std::memcmp(m, "\0PBP", 4) || !std::memcmp(m, "ECM", 3) || ext == ".PBP" || ext == ".ECM" || ext == ".M3U")
            return a.T("disc.format", {{"fmt", ext.empty() ? std::string("?") : ext.substr(1)}});
    }
    Disc d;
    std::string err;
    std::vector<uint8_t> cnf;
    if (d.open(p, &err) && d.read("SYSTEM.CNF", cnf)) {
        const std::string t(cnf.begin(), cnf.end());
        if (t.find("SLUS_010.29") != std::string::npos) return a.T("disc.ntsc");
        // another PlayStation disc or release (e.g. the Danish one, issue #16): name what it boots
        const size_t b = t.find("cdrom:");
        if (b != std::string::npos) {
            size_t s0 = t.find_first_not_of("\\/", b + 6), e = t.find_first_of(";\r\n", s0);
            if (s0 != std::string::npos) {
                std::string boot = t.substr(s0, e == std::string::npos ? std::string::npos : e - s0);
                for (char& ch : boot) if (ch == '_') ch = '-'; else if (ch == '.') ch = 0;
                boot.erase(std::remove(boot.begin(), boot.end(), char(0)), boot.end());
                if (!boot.empty() && boot.size() < 20) {
                    std::fprintf(stderr, "launcher: %s boots %s\n", p.u8string().c_str(), boot.c_str());
                    return a.T("disc.other", {{"boot", boot}});
                }
            }
        }
    }
    std::fprintf(stderr, "launcher: %s: %s\n", p.u8string().c_str(), err.empty() ? "no PAL Hercules boot file" : err.c_str());
    return a.T("disc.none");
}

// One disc per release: disc.cfg (the German one, as before) or disc-<id>.cfg.
fs::path disc_cfg(const Ctx& c, const std::string& id) {
    return c.exe_dir / (id == "SCES-00893" ? std::string("disc.cfg") : "disc-" + id + ".cfg");
}

fs::path find_disc(const Ctx& c, const std::string& id) {
    auto it = c.game.find("game.disc");
    if (id == c.id && it != c.game.end() && !it->second.empty()) {
        fs::path p = fs::u8path(it->second);
        if (p.is_relative()) p = find_up(c.game_dir, p);
        if (!p.empty() && disc_release(p) == id) return p;
    }
    const std::string cached = trim(read_text(disc_cfg(c, id)));
    if (!cached.empty()) {
        fs::path p = fs::u8path(cached);
        if (p.is_relative()) p = c.exe_dir / p;
        if (disc_release(p) == id) return p;
    }
    return {};
}

void remember_disc(const Ctx& c, const fs::path& p, const std::string& id) {
    std::error_code ec;
    const fs::path rel = fs::relative(p, c.exe_dir, ec);
    write_atomic(disc_cfg(c, id), (ec || rel.empty() ? p : rel).generic_u8string() + "\n");
}

#if defined(__ANDROID__)
void android_restart_to_launcher();
// The release id runs from another library: name it for HerculesActivity.
// getLibraries() and start the app anew. False when that was already asked
// (the library did not take over: no loop).
bool android_use_lib(const Ctx& c, const std::string& id) {
    if (id == OWN_ID) {                 // this library: keep the file in step
        if (trim(read_text(c.exe_dir / "android_release.txt")) != id) write_atomic(c.exe_dir / "android_release.txt", id + "\n");
        return false;
    }
    if (trim(read_text(c.exe_dir / "android_release.txt")) == id && fs::exists(c.exe_dir / ".android_release_tried")) return false;
    write_atomic(c.exe_dir / "android_release.txt", id + "\n");
    write_atomic(c.exe_dir / ".android_release_tried", id + "\n");
    android_restart_to_launcher();
    return true;
}
#endif

// Point the context at release id: its build (here, or lang/<id>/), its
// game.toml and its disc.
void use_release(Ctx& c, const std::string& id) {
    c.id = id;
    const fs::path sub = c.exe_dir / "lang" / id;
    c.game_dir = id == OWN_ID && !fs::exists(sub / "game.toml") ? c.exe_dir : sub;
    c.exe.clear();
#if defined(__ANDROID__)
    // No executables on Android: each release is a library of the APK
    // (libmain.so = German, libmain_<id>.so); the app loads the one named in
    // android_release.txt, so another release means a restart (android_use_lib).
    c.exe = c.exe_dir / (id == "SCES-00893" ? std::string("libmain.so") : "libmain_" + id + ".so");
#else
    for (const char* n : {"Hercules_Recompiled.exe", "Hercules_Recompiled"})
        if (fs::exists(c.game_dir / n)) { c.exe = c.game_dir / n; break; }
#endif
    c.game_toml = c.game_dir / "game.toml";
    c.game = toml_flat(read_text(c.game_toml));
    c.disc = find_disc(c, id);
}

// SDL's native file dialog runs asynchronously; pump events until it answers.
#if defined(__ANDROID__)
// Android's picker returns a content:// document, not a path, and grants only
// that one file (a .cue's .bin stays out of reach). Copy it into the app's
// disc/ folder once; the game reads that copy. Name from the document's last
// path part ("primary:Download/Hercules.bin" -> "Hercules.bin").
fs::path import_disc_document(const std::string& uri) {
    std::string name = uri;
    std::string dec;
    for (size_t i = 0; i < name.size(); ++i) {
        if (name[i] == '%' && i + 2 < name.size()) {
            dec += char(std::strtol(name.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else dec += name[i];
    }
    const size_t cut = dec.find_last_of("/:");
    name = cut == std::string::npos ? dec : dec.substr(cut + 1);
    if (name.empty()) name = "disc.bin";
    std::string ext = fs::u8path(name).extension().u8string();
    for (char& ch : ext) ch = char(std::tolower((unsigned char)ch));
    if (ext == ".cue") return fs::path("cue-only");   // pick_disc() asks again
    const fs::path dir = fs::current_path() / "disc";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path out = dir / fs::u8path(name);
    SDL_IOStream* in = SDL_IOFromFile(uri.c_str(), "rb");
    if (!in) { std::fprintf(stderr, "launcher: cannot open %s: %s\n", uri.c_str(), SDL_GetError()); return {}; }
    SDL_IOStream* o = SDL_IOFromFile(out.u8string().c_str(), "wb");
    bool ok = o != nullptr;
    std::vector<char> buf(1 << 20);
    while (ok) {
        const size_t n = SDL_ReadIO(in, buf.data(), buf.size());
        if (n == 0) break;
        ok = SDL_WriteIO(o, buf.data(), n) == n;
    }
    SDL_CloseIO(in);
    if (o) ok = SDL_CloseIO(o) && ok;
    if (!ok) { fs::remove(out, ec); return {}; }
    return out;
}
#endif

fs::path pick_disc(SDL_Window* win) {
    struct Result { bool done = false; std::string path; } r;
    static const SDL_DialogFileFilter filters[] = {{"PlayStation disc image (*.cue, *.bin, *.img, *.iso, *.chd)", "cue;bin;img;iso;chd"}};
#if defined(__ANDROID__)
    // Android filters by MIME type, and disc images have none: show all files.
    for (;;) {
        r = Result{};
        SDL_ShowOpenFileDialog(
            [](void* ud, const char* const* list, int) {
                auto* res = static_cast<Result*>(ud);
                if (list && list[0]) res->path = list[0];
                res->done = true;
            },
            &r, win, nullptr, 0, nullptr, false);
        while (!r.done) {
            SDL_Event e;
            while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_QUIT) return {};
            SDL_Delay(20);
        }
        if (r.path.empty()) return {};
        if (r.path.rfind("content://", 0) != 0) return fs::u8path(r.path);
        const fs::path got = import_disc_document(r.path);
        if (got != fs::path("cue-only")) return got;
        const auto& strings = kStrings.at(system_language());
        const auto it = strings.find("disc.single");
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Hercules Recompiled",
                                 it == strings.end() ? "disc.single" : it->second.c_str(), win);
    }
#endif
    SDL_ShowOpenFileDialog(
        [](void* ud, const char* const* list, int) {
            auto* res = static_cast<Result*>(ud);
            if (list && list[0]) res->path = list[0];
            res->done = true;
        },
        &r, win, filters, 1, nullptr, false);
    while (!r.done) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) if (e.type == SDL_EVENT_QUIT) return {};
        SDL_Delay(20);
    }
    return fs::u8path(r.path);
}

#if defined(__ANDROID__)
// Back to the launcher from a running game: the launcher and the game share
// this process, so HerculesActivity.restartToLauncher() starts the app anew
// (it then opens on the launcher) and ends this process.
void android_restart_to_launcher() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject act = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !act) return;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = cls ? env->GetStaticMethodID(cls, "restartToLauncher", "()V") : nullptr;
    if (m) env->CallStaticVoidMethod(cls, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(act);
    if (cls) env->DeleteLocalRef(cls);
}
#endif

std::string system_language() {
    int n = 0;
    SDL_Locale** locs = SDL_GetPreferredLocales(&n);
    std::string out = "en";
    for (int i = 0; locs && i < n; ++i)
        if (locs[i] && kStrings.count(locs[i]->language)) { out = locs[i]->language; break; }
    SDL_free(locs);
    return out;
}

int launcher_main(int argc, char** argv) {
    (void)argc;
    // PSX_DISC_PROBE=<image>: print which release the launcher sees on it
    // (or why none) and quit -- for bug reports about rejected discs.
    if (const char* probe = SDL_getenv("PSX_DISC_PROBE"); probe && *probe) {
        Disc d;
        std::string err;
        std::vector<uint8_t> cnf;
        const bool ok = d.open(fs::u8path(probe), &err);
        if (ok) d.read("SYSTEM.CNF", cnf);
        std::printf("disc probe: %s\n  open: %s%s\n  SYSTEM.CNF: %s\n  release: %s\n", probe,
                    ok ? "ok" : "failed: ", err.c_str(),
                    cnf.empty() ? "(none)" : std::string(cnf.begin(), cnf.end()).c_str(),
                    disc_release(fs::u8path(probe)).c_str());
        if (disc_release(fs::u8path(probe)).empty()) {
            App a;
            std::printf("  message: %s\n", disc_none_message(a, fs::u8path(probe)).c_str());
        }
        return 0;
    }
    App app;
    Ctx& c = app.ctx;
    const char* base = SDL_GetBasePath();
    c.exe_dir = base ? fs::u8path(base) : fs::current_path();
#if defined(__ANDROID__)
    c.exe_dir = fs::current_path();   // main() moved to the app's files folder
#endif
    c.launcher_exe = fs::u8path(argv[0]);
    if (c.launcher_exe.is_relative() || !fs::exists(c.launcher_exe)) {
        for (const char* n : {"Hercules_Recompiled.exe", "Hercules_Recompiled"})
            if (fs::exists(c.exe_dir / n)) { c.launcher_exe = c.exe_dir / n; break; }
    }
    c.store.path = c.exe_dir / "launcher.ini";
    c.store.load();
#if defined(__ANDROID__)
    {
        std::error_code ec;
        const std::string want = app.release_for_ui();
        if (want == OWN_ID) fs::remove(c.exe_dir / ".android_release_tried", ec);   // the library took over
        if (android_use_lib(c, want)) return 0;
    }
#endif
    use_release(c, app.release_for_ui());
    if (c.exe.empty() && c.id == OWN_ID) c.exe = c.launcher_exe;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "launcher: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
#if defined(__ANDROID__)
    app.win = SDL_CreateWindow("Hercules Recompiled", 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
#else
    int win_w = 1024, win_h = 768;
    if (const char* e = std::getenv("HL_WINDOW")) std::sscanf(e, "%dx%d", &win_w, &win_h);   // drafts: e.g. 2856x1280
    app.win = SDL_CreateWindow("Hercules Recompiled", win_w, win_h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
#endif
    app.ren = app.win ? SDL_CreateRenderer(app.win, nullptr) : nullptr;
    if (!app.ren) {
        std::fprintf(stderr, "launcher: no window: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(app.ren, 1);

    // The launcher draws itself from a disc: the chosen release's, else any
    // the player gave. With none at all, ask for one; a disc of another
    // release than the language's switches the language to it.
    while (!app.load_disc_art()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Hercules Recompiled", app.T("disc.first").c_str(), app.win);
        const fs::path p = pick_disc(app.win);
        if (p.empty()) { SDL_Quit(); return 0; }
        const std::string got = disc_release(p);
        if (got.empty()) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Hercules Recompiled", disc_none_message(app, p).c_str(), app.win);
            continue;
        }
        remember_disc(c, p, got);
        if (got != c.id) app.set("language", release(got).lang);
        else c.disc = p;
    }
    app.stage = SDL_CreateTexture(app.ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_TARGET, W * SC, H * SC);
    SDL_SetTextureScaleMode(app.stage, SDL_SCALEMODE_LINEAR);
    int npads = 0;
    SDL_JoystickID* pads = SDL_GetGamepads(&npads);
    if (pads && npads > 0) app.pad = SDL_OpenGamepad(pads[0]);
    SDL_free(pads);
    app.hd = hd_read(c);
    {   // just updated: say so once
        const fs::path applied = upd_dir(c) / "applied.json";
        const std::string v = json_field(read_text(applied), "version");
        if (!v.empty()) {
            app.show_message(app.T("upd.done", {{"v", v}}));
            std::error_code ec;
            fs::remove(applied, ec);
        }
    }
    if (c.store.get("updates") != "false") app.upd_spawn("check");
    app.run();
    app.hd_stop();
    for (auto& [img, t] : app.tex) SDL_DestroyTexture(t);
    SDL_DestroyTexture(app.stage);
    SDL_DestroyRenderer(app.ren);
    SDL_DestroyWindow(app.win);
    if (app.launch_here) return PSX_GAME_LAUNCHER_RUN_HERE;   // SDL stays up for the game
    SDL_Quit();
    return 0;
}

// ======================================================== the in-game menu
// Esc / Select+Start in the running game (psx_game_menu.h): the launcher's
// options that work live, the controls, resume and back to the launcher. The
// guest is frozen meanwhile. Drawn on the CPU into a window-sized image in
// the launcher's look (the game's font and plaster from the disc); settings
// go to launcher.ini, which the launcher reloads when the game ends.
namespace ingame {

struct Canvas {
    int w = 0, h = 0, k = 1, ox = 0, oy = 0;      // stage px -> k window px, 4:3 stage area at ox
    float sw = W;                                  // stage width incl. the sides
    std::vector<uint32_t> px;
    void resize(int ww, int wh) {
        w = std::max(ww, 320); h = std::max(wh, 240);
        k = std::max(1, h / 240);
        oy = (h - 240 * k) / 2;
        sw = float(w) / k;
        ox = (w - 320 * k) / 2;
        px.assign(size_t(w) * h, 0);
    }
    static uint32_t blend(uint32_t d, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (a == 255) return 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
        const uint32_t da = d >> 24, dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
        const uint32_t oa = a + da * (255 - a) / 255;
        if (!oa) return 0;
        auto mix = [&](uint32_t s, uint32_t dd) { return (s * a + dd * da * (255 - a) / 255) / oa; };
        return (oa << 24) | (mix(r, dr) << 16) | (mix(g, dg) << 8) | mix(b, db);
    }
    // stage rect (x relative to the 4:3 area), straight alpha colour
    void fill(float x, float y, float fw, float fh, SDL_Color c) {
        const int x0 = std::max(0, ox + int(x * k)), y0 = std::max(0, oy + int(y * k));
        const int x1 = std::min(w, ox + int((x + fw) * k)), y1 = std::min(h, oy + int((y + fh) * k));
        for (int yy = y0; yy < y1; ++yy)
            for (int xx = x0; xx < x1; ++xx) px[size_t(yy) * w + xx] = blend(px[size_t(yy) * w + xx], c.r, c.g, c.b, c.a);
    }
    // src rect of an RGBA image to stage (dx, dy) at f stage px per source px
    void blit(const Image& im, int sx, int sy, int sw_, int sh, float dx, float dy, float f = 1, uint8_t alpha = 255,
              bool flip = false) {
        const int x0 = ox + int(std::floor(dx * k)), y0 = oy + int(std::floor(dy * k));
        const int ow = int(sw_ * f * k + 0.5f), oh = int(sh * f * k + 0.5f);
        for (int yy = 0; yy < oh; ++yy) {
            const int ty = y0 + yy;
            if (ty < 0 || ty >= h) continue;
            const int syy = sy + std::min(sh - 1, int(yy / (f * k)));
            for (int xx = 0; xx < ow; ++xx) {
                const int tx = x0 + xx;
                if (tx < 0 || tx >= w) continue;
                const int col = std::min(sw_ - 1, int(xx / (f * k)));
                const uint8_t* s = im.at(sx + (flip ? sw_ - 1 - col : col), syy);
                const uint8_t a = uint8_t(s[3] * alpha / 255);
                if (a) px[size_t(ty) * w + tx] = blend(px[size_t(ty) * w + tx], s[0], s[1], s[2], a);
            }
        }
    }
};

struct Menu {
    bool loaded = false, failed = false, open = false, dirty = true, quit_armed = false;
    bool levels_note = false;     // HD scenery switched on: it shows from the next level
    int capture = -1;             // keys page: button waiting for its new key
    Ctx ctx;
    Font font;
    Image plaster;
    Canvas cv;
    int page = 0, row = 1;
    bool options = false;                         // the option pages (from PAUSE's OPTIONS), else PAUSE
    int press_row = -1, press_d = 0;              // touch: the row under a finger (-1 none)
    int flash_row = -1;                           // a value just changed: it flashes until flash_until
    uint64_t flash_until = 0;
    uint32_t pad_prev = 0;
    uint64_t pad_repeat_at = 0;
};
Menu m;
constexpr int kBackRow = 1000;                    // touch: the BACK button of the option pages

// the launcher's language: the chosen one, else the system's
std::string menu_lang() {
    const std::string l = m.ctx.store.get("language");
    if (kStrings.count(l)) return l;
    static const std::string sys = system_language();
    return sys;
}

std::string T(const std::string& key) {
    const auto& tbl = kStrings.at(menu_lang());
    auto it = tbl.find(key);
    return it == tbl.end() ? key : it->second;
}

const std::pair<int, int>& glyph(char32_t c) {
    auto it = m.font.glyphs.find(upper(c));
    return it == m.font.glyphs.end() ? m.font.glyphs.at(U' ') : it->second;
}
float text_width(const std::string& s, float f = 1) {
    f *= m.font.scale;
    int w = 0;
    for (char32_t c : utf32(s)) w += glyph(c).second + 1;
    return std::max(0, w - 1) * f;
}
void text(const std::string& s, float x, float y, const char* color, const char* align = "left", float f = 1) {
    const Image& atlas = std::strcmp(color, "blue") == 0 ? m.font.blue
                       : std::strcmp(color, "orange") == 0 ? m.font.orange : m.font.yellow;
    const float tw = text_width(s, f);
    f *= m.font.scale;
    float cx = std::strcmp(align, "center") == 0 ? x - tw / 2 : std::strcmp(align, "right") == 0 ? x - tw : x;
    for (char32_t c : utf32(s)) {
        const auto& g = glyph(c);
        m.cv.blit(atlas, g.first, 0, g.second, m.font.height, cx, y, f);
        cx += (g.second + 1) * f;
    }
}

// ------------------------------------------------------------------ pages
struct MRow { std::string key; std::vector<std::pair<std::string, std::string>> choices; };
struct MPage { std::string title; std::vector<MRow> rows; };

// The PlayStation buttons Hercules uses; L3/R3 and the sticks stay as they are.
const int kRebind[] = {PSX_KB_UP, PSX_KB_DOWN, PSX_KB_LEFT, PSX_KB_RIGHT, PSX_KB_CROSS, PSX_KB_CIRCLE,
                       PSX_KB_SQUARE, PSX_KB_TRIANGLE, PSX_KB_L1, PSX_KB_R1, PSX_KB_L2, PSX_KB_R2,
                       PSX_KB_START, PSX_KB_SELECT};

std::string key_label(int button) {
    const SDL_Scancode sc = psx_keybinds_get_button(1, button);
    if (sc == SDL_SCANCODE_UNKNOWN) return "-";
    std::string n = SDL_GetScancodeName(sc);
    for (char& ch : n) ch = char(std::toupper((unsigned char)ch));
    return n.empty() ? "?" : n;
}

// A new key for one button. The framework frees the key from any other
// button, so it cannot also stay on the left stick (by default the arrow keys
// drive both); Hercules reads only the digital pad, so a rebound direction
// clears the stick's key instead of leaving the old one there.
void rebind(int button, SDL_Scancode sc) {
    psx_keybinds_set_button(1, button, sc);
    const int stick = button == PSX_KB_UP ? PSX_KB_LS_UP : button == PSX_KB_DOWN ? PSX_KB_LS_DOWN
                    : button == PSX_KB_LEFT ? PSX_KB_LS_LEFT : button == PSX_KB_RIGHT ? PSX_KB_LS_RIGHT : -1;
    if (stick >= 0) {
        psx_keybinds_set_button(1, stick, SDL_SCANCODE_UNKNOWN);
        psx_keybinds_set_button_alt(1, stick, SDL_SCANCODE_UNKNOWN);
    }
    psx_keybinds_save();
}

std::vector<MPage> menu_pages() {
    auto from_launcher = [](const char* key) {
        for (const auto& [name, rows] : pages())
            for (const auto& r : rows) if (r.key == key) return MRow{r.key, r.choices};
        return MRow{key, kOnOff};
    };
    std::vector<MPage> out;
    if (!m.options) {                            // PAUSE is a page of its own; OPTIONS opens the others
        out.push_back({"pause", {{"act.resume", {}}, {"act.save", {}}, {"act.load", {}}, {"act.options", {}},
                                 {"act.quit", {}}}});
        return out;
    }
    MPage gfx{"gfx", {}};
    if (hd_pack_ready(m.ctx))
        for (const char* k : {"hero_style", "hd_levels", "hd_hud"}) gfx.rows.push_back(from_launcher(k));
    for (const char* k : {"texture_filtering", "aspect_ratio"}) gfx.rows.push_back(from_launcher(k));
#if !defined(__ANDROID__)                        // always fullscreen on a phone
    gfx.rows.push_back({"fullscreen", {{"0", "window"}, {"1", "full"}}});
#endif
    for (const char* k : {"perspective_texturing", "geometry_correction"}) gfx.rows.push_back(from_launcher(k));
    out.push_back(gfx);
    MPage filter{"filter", {}};
    for (const char* k : {"crt_sim", "crt_mask", "crt_bloom", "scanlines", "scanline_strength", "crt_filter"})
        filter.rows.push_back(from_launcher(k));
    out.push_back(filter);
#if defined(__ANDROID__)
    {
        MPage touch{"touch", {}};
        for (const Row& r : touch_rows()) touch.rows.push_back({r.key, r.choices});
        out.push_back(touch);
    }
#endif
    MRow vol{"volume", {}};
    for (int v = 0; v <= 100; v += 10) vol.choices.push_back({std::to_string(v), "=" + std::to_string(v) + " %"});
    out.push_back({"sound", {vol}});
#if !defined(__ANDROID__)                        // keyboard pages: not on a phone
    MPage keys{"keys", {}};                      // player 1's keyboard keys, live (keybinds.ini)
    for (int b : kRebind) keys.rows.push_back({std::string("kb.") + psx_keybinds_button_name(b), {}});
    keys.rows.push_back({"act.kb_reset", {}});
    out.push_back(keys);
    out.push_back({"hotkeys", {}});              // what cannot be changed here
#endif
    return out;
}

std::string value_of(const std::string& key) {
    if (key == "volume") {
        const std::string v = m.ctx.store.get("volume");
        return v.empty() ? std::to_string(psx_host_get_volume()) : v;
    }
    if (key == "fullscreen") return psx_host_get_fullscreen() ? "1" : "0";
    return m.ctx.store.get(key);
}
std::string label_of(const MRow& r) {
    if (r.choices.empty()) return "";
    const std::string l = r.choices[choice_index(value_of(r.key), r.choices)].second;
    if (!l.empty() && l[0] == '=') return l.substr(1);
    if (l == "on" || l == "off") return T(l);
    return T("val." + l);
}

// ------------------------------------------------------------ apply live
float num(const std::string& k, float def) {
    const std::string v = m.ctx.store.get(k);
    return v.empty() ? def : float(std::atof(v.c_str()));
}
void apply(const std::string& key) {
    const auto& st = m.ctx.store;
    if (key.rfind("touch_", 0) == 0) {           // the on-screen controls, live
        touch_pad_configure(st.b("touch_show"), std::atoi(st.get("touch_size").c_str()),
                            std::atoi(st.get("touch_alpha").c_str()), st.get("touch_pos") == "mid");
        return;
    }
    if (key == "hd_sprites" || key == "hd_levels" || key == "hd_hud" || key == "hero_style") {
        if (key == "hd_levels") m.levels_note = st.b("hd_levels");
        const fs::path pack = pack_for(m.ctx);
        psx_host_set_hd_pack(pack.empty() ? "" : pack.u8string().c_str());
    } else if (key == "texture_filtering") {
        const std::string v = st.get(key);
        psx_host_set_texture_filter(v == "bilinear" ? 1 : v == "xbr" ? 3 : 0);
    } else if (key == "aspect_ratio") {
        if (st.get(key) == "4:3") psx_host_set_display_aspect(4, 3);
        else psx_host_set_display_aspect(wide_numerator(st.get(key)), 9);
    } else if (key == "fullscreen") {
        psx_host_set_fullscreen(st.get(key) == "0" ? 0 : 1);
    } else if (key == "perspective_texturing") {
        psx_host_set_perspective(st.b(key));
    } else if (key == "geometry_correction") {
        psx_host_set_geometry(st.b(key));
    } else if (key == "crt_sim" || key == "crt_mask" || key == "crt_bloom" || key == "scanlines" ||
               key == "scanline_strength") {
        psx_host_set_crt(st.b("crt_sim"), num("crt_mask", 0.5f), num("crt_bloom", 0.35f));
        psx_host_set_scanlines(st.b("scanlines") || st.b("crt_sim"), num("scanline_strength", 0.35f));
    } else if (key == "crt_filter") {
        const std::string v = st.get(key);
        psx_host_set_screen_kind(v == "crt" ? 1 : v == "composite" ? 2 : v == "trinitron" ? 3 : 0);
    } else if (key == "volume") {
        psx_host_set_volume(std::atoi(st.get(key).c_str()));
    }
}

// --------------------------------------------------------------- drawing
void render() {
    int ww = 0, wh = 0;
    psx_host_window_size(&ww, &wh);
    if (ww <= 0 || wh <= 0) { ww = 1280; wh = 960; }
    m.cv.resize(ww, wh);
    const float left = -float(m.cv.ox) / m.cv.k;
    m.cv.fill(left, -float(m.cv.oy) / m.cv.k, m.cv.sw, float(m.cv.h) / m.cv.k, {8, 3, 2, 170});   // dim the game
    if (!m.plaster.empty()) {
        const int ph = std::min(m.plaster.h, 240), strip = std::min(48, m.plaster.w);
        m.cv.blit(m.plaster, 0, 0, m.plaster.w, ph, 0, 0, 1, 238);
        // a wide screen: the picture's edge strips continue it, mirrored in turn (as the launcher's backdrop)
        bool flip = true;
        for (float x = -strip; x > left - strip; x -= strip, flip = !flip)
            m.cv.blit(m.plaster, 0, 0, strip, ph, x, 0, 1, 238, flip);
        flip = true;
        for (float x = float(m.plaster.w); x < left + m.cv.sw; x += strip, flip = !flip)
            m.cv.blit(m.plaster, m.plaster.w - strip, 0, strip, ph, x, 0, 1, 238, flip);
    }
    const auto ps = menu_pages();
    const MPage& pg = ps[size_t(m.page) % ps.size()];
    if (m.options) text("< " + T("pages." + pg.title) + " >", W / 2.0f, 6, m.row == 0 ? "blue" : "yellow", "center");
    else text(T("pages.pause"), W / 2.0f, 6, "yellow", "center");
    if (pg.title == "keys") {
        for (size_t i = 0; i < pg.rows.size(); ++i) {
            const MRow& r = pg.rows[i];
            const bool active = m.row == int(i) + 1;
            const float y = 28 + i * 11.6f;
            if (i < std::size(kRebind)) {
                text(T(r.key), 14, y, active ? "blue" : "yellow", "left", 0.6f);
                const bool waiting = m.capture == kRebind[i];
                text(waiting ? T("kb.press") : key_label(kRebind[i]), 306, y,
                     waiting ? "blue" : active ? "blue" : "orange", "right", 0.6f);
            } else {
                text(T("kb.reset"), W / 2.0f, y + 4, active ? "blue" : "yellow", "center", 0.6f);
            }
        }
    } else if (pg.title == "hotkeys") {
        const std::string l = menu_lang();
        for (int i = 5; i < 20; ++i) {               // 0..4 are the game buttons (page TASTEN)
            auto it = kStrings.at(l).find("ingame.keys." + std::to_string(i));
            if (it == kStrings.at(l).end()) break;
            const std::string& line = it->second;
            const size_t bar = line.find('|');
            const float y = 32 + (i - 5) * 16.0f;
            text(line.substr(0, bar), 14, y, "orange", "left", 0.6f);
            if (bar != std::string::npos) text(line.substr(bar + 1), 108, y, "yellow", "left", 0.6f);
        }
    } else {
        for (size_t i = 0; i < pg.rows.size(); ++i) {
            const MRow& r = pg.rows[i];
            const bool active = m.row == int(i) + 1;
            const float y = 38 + i * 21;
            if (m.flash_row == int(i) + 1 && SDL_GetTicks() < m.flash_until)
                m.cv.fill(8, y - 2, 304, 20, {140, 185, 243, 90});
            if (m.press_row == int(i) + 1)       // a finger is on this row (touch)
                m.cv.fill(8, (r.choices.empty() ? 40 + i * 30 - 4 : y - 2), 304, r.choices.empty() ? 26 : 20,
                          {255, 230, 140, 70});
            if (r.choices.empty()) {             // an action
                std::string label = T("ingame." + r.key.substr(4));
                if (r.key == "act.quit" && m.quit_armed) label = T("ingame.quit_sure");
                text(label, W / 2.0f, 40 + i * 30, active ? "blue" : "yellow", "center");
            } else {
                text(T("opt." + r.key), 14, y, active ? "blue" : "yellow", "left", 0.85f);
#if defined(__ANDROID__)
                const std::string v = label_of(r);
                const float vx = 292 - text_width(v, 0.85f);
                text(v, 292, y, active ? "blue" : "orange", "right", 0.85f);
                text("<", vx - 14, y, active ? "blue" : "yellow", "left", 0.85f);
                text(">", 297, y, active ? "blue" : "yellow", "left", 0.85f);
#else
                text(label_of(r), 306, y, active ? "blue" : "orange", "right", 0.85f);
#endif
            }
        }
#if defined(__ANDROID__)
        if (pg.title == "pause") {               // shrunk to fit when a language's line is long
            const std::string hint = T("touch.pause_hint");
            text(hint, W / 2.0f, 192, "orange", "center", std::min(0.6f, 296.0f / std::max(1.0f, text_width(hint, 1.0f))));
        }
#else
        if (pg.title == "pause") text(T("ingame.hint"), W / 2.0f, 192, "orange", "center", 0.6f);
#endif
        // level textures are matched when a level uploads them, so switching
        // HD scenery back on shows from the next level (BUG-20261014-004)
        if (pg.title == "gfx" && m.levels_note)
            text(T("ingame.hd_levels_next"), W / 2.0f, 203, "orange", "center", 0.6f);
    }
#if defined(__ANDROID__)
    if (m.options) {                             // no keys on a phone: a button back to PAUSE
        if (m.press_row == kBackRow) m.cv.fill(110, 214, 100, 20, {255, 230, 140, 70});
        text(T("ingame.back"), W / 2.0f, 216, "yellow", "center", 0.8f);
    } else {
        text(T("touch.help_menu"), W / 2.0f, 218, "yellow", "center", 0.7f);
    }
#else
    text(T("help_back"), W / 2.0f, 218, "yellow", "center", 0.7f);
#endif
    m.dirty = false;
}

// ---------------------------------------------------------------- input
void close_menu() { m.open = false; m.options = false; m.quit_armed = false; m.levels_note = false; m.capture = -1; }

// OPTIONS <-> PAUSE
void open_options() { m.options = true; m.page = 0; m.row = 1; m.quit_armed = false; m.dirty = true; }
void back_to_pause() { m.options = false; m.page = 0; m.row = 4; m.levels_note = false; m.capture = -1; m.dirty = true; }

// Leave the game for the launcher: the menu's "quit", and after a game over
// (hercules.skip-intro launcher-return).
void hook_leave_game() {
    if (m.loaded) m.ctx.store.save();            // the menu's changes (its store is read on open)
#if defined(__ANDROID__)
    android_restart_to_launcher();   // the game is this process: start the app afresh
#endif
    psx_host_quit();
}

void step(int d) {
    const auto ps = menu_pages();
    const int np = int(ps.size());
    if (m.row == 0) { m.page = (m.page + d + np) % np; m.quit_armed = false; m.dirty = true; return; }
    const MPage& pg = ps[size_t(m.page)];
    if (m.row - 1 >= int(pg.rows.size())) return;
    const MRow& r = pg.rows[size_t(m.row - 1)];
    if (r.choices.empty()) {                     // actions: on OK only
        if (d != 0) return;
        if (r.key == "act.resume") close_menu();
        else if (r.key == "act.options") open_options();
        else if (r.key == "act.save" || r.key == "act.load") {
            // No F-keys on a phone: save into the first free slot (else the
            // oldest), load the newest; the launcher's LOAD GAME lists them all.
            const auto st = list_states(m.ctx);
            if (r.key == "act.load" && st.empty()) { psx_host_osd(T("act.nothing").c_str(), 1500); return; }
            int slot = 0;
            if (r.key == "act.load") slot = st.front().slot;
            else if (st.size() >= 12) slot = st.back().slot;
            else {
                std::set<int> used;
                for (const auto& s : st) used.insert(s.slot);
                while (used.count(slot)) ++slot;
            }
            close_menu();
            if (r.key == "act.save" ? psx_host_save_state(slot) : psx_host_load_state(slot))
                if (r.key == "act.save") psx_host_osd(T("act.saved").c_str(), 1500);
        }
        else if (r.key == "act.kb_reset") { psx_keybinds_reset_player(1); psx_keybinds_save(); m.dirty = true; }
        else if (r.key.rfind("kb.", 0) == 0) { m.capture = kRebind[m.row - 1]; m.dirty = true; }
        else if (r.key == "act.quit") {
            if (!m.quit_armed) { m.quit_armed = true; m.dirty = true; return; }
            hook_leave_game();
        }
        return;
    }
    const int n = int(r.choices.size());
    const int dd = d == 0 ? 1 : d;
    const std::string nv = r.choices[size_t((choice_index(value_of(r.key), r.choices) + dd + n) % n)].first;
    m.ctx.store.kv[r.key] = nv;
    m.ctx.store.save();
    apply(r.key);
    m.flash_row = m.row;                          // M7: the changed value flashes
    m.flash_until = SDL_GetTicks() + 350;
    m.dirty = true;
}

void nav(Key k) {
    const auto ps = menu_pages();
    const MPage& pg = ps[size_t(m.page) % ps.size()];
    const int n = int(pg.rows.size()) + 1;
    const int first = m.options ? 0 : 1;         // PAUSE's title is not a row
    if (k != Key::Ok) m.quit_armed = false;
    switch (k) {
    case Key::Up: m.row = m.row <= first ? n - 1 : m.row - 1; break;
    case Key::Down: m.row = m.row + 1 >= n ? first : m.row + 1; break;
    case Key::Left: if (m.row > 0 || m.options) step(-1); break;
    case Key::Right: if (m.row > 0 || m.options) step(1); break;
    case Key::Ok: if (m.row == 0) step(1); else step(0); break;
    case Key::Back: if (m.options) back_to_pause(); else close_menu(); break;
    default: return;
    }
    m.dirty = true;
}

// ---------------------------------------------------------------- hooks
bool load() {
    if (m.loaded) return !m.failed;
    m.loaded = true;
    Ctx& c = m.ctx;
    const char* base = SDL_GetBasePath();
    const char* home = SDL_getenv("PSX_HL_HOME");     // a build in lang/<id>/, started by the launcher
    c.exe_dir = home && *home ? fs::u8path(home) : base ? fs::u8path(base) : fs::current_path();
    c.store.path = c.exe_dir / "launcher.ini";
    c.store.load();
    use_release(c, OWN_ID);
    Disc d;
    std::vector<uint8_t> b;
    std::string err;
    // the font as in the launcher: the German disc's strip if there is one
    const fs::path de = find_disc(c, "SCES-00893");
    const fs::path font_disc = de.empty() ? c.disc : de;
    const std::string font_id = de.empty() ? c.id : "SCES-00893";
    Disc fd;
    if (font_disc.empty() || !fd.open(font_disc, &err) || !fd.read("STP/STP1.", b) ||
        !build_font(b, m.font, &err, font_id) || c.disc.empty() || !d.open(c.disc, &err)) {
        std::fprintf(stderr, "hercules menu: no disc art (%s)\n", err.c_str());
        m.failed = true;
        return false;
    }
    std::fprintf(stderr, "hercules menu: %s, HD pack %s\n", c.exe_dir.u8string().c_str(),
                 hd_pack_ready(c) ? "found" : "not found");
    if (d.read("TI/T03.0", b)) {
        auto ims = decode_fullscreen(b);
        if (!ims.empty()) m.plaster = std::move(ims[0]);
    }
    return true;
}

void hook_open() {
    if (!load()) { psx_host_osd("Menu unavailable: disc art not found", 2500); return; }
    m.ctx.store.load();
    m.open = true;
    m.options = false;
    m.page = 0;
    m.row = 1;
    m.quit_armed = false;
    m.pad_prev = psx_host_p1_buttons();          // the opening chord is not a press
    m.dirty = true;
}
int hook_is_open() { return m.open ? 1 : 0; }
void hook_key(int key, int scancode, int, int repeat) {
    if (m.capture >= 0) {                        // waiting for a new key
        if (repeat) return;
        const SDL_Scancode sc = SDL_Scancode(scancode);
        const bool host = (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) || sc == SDL_SCANCODE_TAB;
        if (key != SDLK_ESCAPE && !host && sc != SDL_SCANCODE_UNKNOWN) rebind(m.capture, sc);
        m.capture = -1;                          // Esc (or a host key) cancels
        m.dirty = true;
        return;
    }
    switch (key) {
    case SDLK_UP: nav(Key::Up); break;
    case SDLK_DOWN: nav(Key::Down); break;
    case SDLK_LEFT: nav(Key::Left); break;
    case SDLK_RIGHT: nav(Key::Right); break;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: case SDLK_X: if (!repeat) nav(Key::Ok); break;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_AC_BACK: if (!repeat) nav(Key::Back); break;
    default: break;
    }
}
void hook_tick(uint32_t now) {
    if (m.flash_row >= 0) {                       // let the flash run out
        m.dirty = true;
        if (SDL_GetTicks() >= m.flash_until) m.flash_row = -1;
    }
    const uint32_t b = psx_host_p1_buttons();
    auto bit = [](int code) { return 1u << code; };
    const uint32_t pressed = b & ~m.pad_prev;
    const uint32_t dirs = bit(SDL_GAMEPAD_BUTTON_DPAD_UP) | bit(SDL_GAMEPAD_BUTTON_DPAD_DOWN) |
                          bit(SDL_GAMEPAD_BUTTON_DPAD_LEFT) | bit(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    uint32_t fire = pressed;
    if (b & dirs) {                              // held direction: repeat
        if (pressed & dirs) m.pad_repeat_at = now + 350;
        else if (now >= m.pad_repeat_at) { fire |= b & dirs; m.pad_repeat_at = now + 110; }
    }
    m.pad_prev = b;
    if (m.capture >= 0) {                        // keys are rebound from the keyboard only
        if (pressed) { m.capture = -1; m.dirty = true; }
        return;
    }
    if (fire & bit(SDL_GAMEPAD_BUTTON_DPAD_UP)) nav(Key::Up);
    if (fire & bit(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) nav(Key::Down);
    if (fire & bit(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) nav(Key::Left);
    if (fire & bit(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) nav(Key::Right);
    if (pressed & bit(SDL_GAMEPAD_BUTTON_SOUTH)) nav(Key::Ok);
    if (pressed & (bit(SDL_GAMEPAD_BUTTON_EAST) | bit(SDL_GAMEPAD_BUTTON_NORTH) | bit(SDL_GAMEPAD_BUTTON_START)))
        nav(Key::Back);
}
int hook_image(const uint32_t** px, int* w, int* h) {
    if (!m.open) return 0;
    int ww = 0, wh = 0;
    psx_host_window_size(&ww, &wh);
    if (m.dirty || std::max(ww, 320) != m.cv.w || std::max(wh, 240) != m.cv.h) render();
    *px = m.cv.px.data();
    *w = m.cv.w;
    *h = m.cv.h;
    return 1;
}

// Touch: which row, and which part of it, a finger is on (stage coordinates of
// the 4:3 area). Returns the row (0 = the page title, -1 none) and in *d the
// step a release there makes (-1 / +1, 0 = an action's OK).
int touch_target(float sx, float sy, int* d) {
    const auto ps = menu_pages();
    const MPage& pg = ps[size_t(m.page) % ps.size()];
    if (m.options && sy >= 210 && sy < 236 && sx >= 100 && sx < 220) { *d = 0; return kBackRow; }
    if (sy >= 0 && sy < 26) {
        if (!m.options) return -1;
        *d = sx < W / 2.0f ? -1 : 1;
        return 0;
    }
    for (size_t i = 0; i < pg.rows.size(); ++i) {
        const MRow& r = pg.rows[i];
        if (r.choices.empty()) {
            const float y = 40 + i * 30;
            if (sy >= y - 4 && sy < y + 22) { *d = 0; return int(i) + 1; }
        } else {
            const float y = 38 + i * 21;
            if (sy >= y - 2 && sy < y + 19) {
                const float vx = 292 - text_width(label_of(r), 0.85f);
                *d = (sx >= vx - 20 && sx < vx) ? -1 : 1;
                return int(i) + 1;
            }
        }
    }
    return -1;
}
// A finger down marks its row (and it glows), moving off cancels, lifting
// on the same row acts -- with the launcher's haptic ticks.
void hook_touch(float x, float y, int phase) {
    if (!m.open || m.cv.k <= 0) return;
    const float sx = (x * m.cv.w - m.cv.ox) / m.cv.k, sy = (y * m.cv.h - m.cv.oy) / m.cv.k;
    int d = 0;
    const int row = touch_target(sx, sy, &d);
    if (phase == 0) {
        m.press_row = row;
        m.press_d = d;
        if (row >= 0) { if (row != kBackRow) m.row = row; psx_android_haptic(PSX_HAPTIC_PRESS); }
    } else if (phase == 1) {
        if (m.press_row >= 0 && (row != m.press_row || d != m.press_d)) m.press_row = -1;
    } else {
        if (m.press_row >= 0 && row == m.press_row && d == m.press_d) {
            psx_android_haptic(PSX_HAPTIC_CONFIRM);
            if (row == kBackRow) { back_to_pause(); m.press_row = -1; return; }
            m.row = row;
            if (row == 0 || d != 0) step(d); else step(0);
        }
        m.press_row = -1;
    }
    m.dirty = true;
}

// Phones have no Esc: while the game's own pause screen (UNTERBROCHEN) is
// up, a line under it says how to reach this menu. The pause byte is the
// German release's D_8003504C (0 while playing, 2/3 while paused; checked
// with movement and fights in levels 3, 6 and 8 -- 0x8003600F, used first,
// also turned 1 while playing). The main EXE's data sits at the same
// addresses in all five releases (hercules_addrs.h: level 0x80035048, exit
// code 0x8003504B, lives 0x80035054), so every build uses it.
#if defined(__ANDROID__)
extern "C" uint8_t psx_mod_read_byte(uint32_t address);
struct Hint { Canvas cv; int ww = 0, wh = 0; std::string text; bool on = false; } g_hint;
int hook_hint_image(const uint32_t** px, int* w, int* h) {
    if (psx_mod_read_byte(0x8003504Cu) == 0) return 0;
    if (!load()) return 0;
    int ww = 0, wh = 0;
    psx_host_window_size(&ww, &wh);
    const std::string hint = T("touch.pause_hint");
    if (!g_hint.on || ww != g_hint.ww || wh != g_hint.wh || hint != g_hint.text) {
        std::swap(m.cv, g_hint.cv);                  // text() draws into m.cv
        m.cv.resize(ww > 0 ? ww : 1280, wh > 0 ? wh : 960);
        text(hint, W / 2.0f, 206, "orange", "center", std::min(0.6f, 296.0f / std::max(1.0f, text_width(hint, 1.0f))));
        std::swap(m.cv, g_hint.cv);
        g_hint.ww = ww; g_hint.wh = wh; g_hint.text = hint; g_hint.on = true;
    }
    *px = g_hint.cv.px.data();
    *w = g_hint.cv.w;
    *h = g_hint.cv.h;
    return 1;
}
#endif

const PsxGameMenuHooks kHooks = {hook_open, hook_is_open, hook_key, hook_tick, hook_image, hook_touch,
                                 hook_leave_game,
#if defined(__ANDROID__)
                                 hook_hint_image
#else
                                 nullptr
#endif
};

}  // namespace ingame

struct Register {
    Register() {
        psx_game_launcher_register(&launcher_main);
        psx_game_menu_register(&ingame::kHooks);
    }
} g_register;

}  // namespace
}  // namespace hl
