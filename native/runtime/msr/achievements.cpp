// msr-native's achievements (achievements.h): Metroid II's set on RetroAchievements fitted to the remake, local only.
// - The list: achievements.txt, built into the program (achievements_list.inc, made by CMake), or the player's own
//   achievements.txt beside settings.ini. Its conditions are achievements_eval.cpp's, which knows nothing of the game.
// - What the game shows: Samus's inventory items by name (msr_item, cheats.cpp), read on the main thread every 2 s where
//   the Discord presence reads the Metroids left (main.c), so never while the game's thread is writing a frame's worth.
//   msr_item needs each item's key global: the known ones (cheats.h) lie together near 0x7086B8, and the others are found
//   there by their names, once, at the first moment in play. UNVERIFIED: that every item's key is in that range (see
//   docs/conquistas-estado-do-jogo.md); a name the scan does not find is logged and its achievements stay locked.
// - Nothing unlocks while a cheat keeps energy, missiles or Aeion full (the Cheats tab).
// - The unlocked ones: user/msr/achievements.ini [unlocked] id=when, written at once (MsrIni: a temporary file renamed
//   over the old one), so closing the game loses none.
// - The notice: the overlay draws the newest unlock's name and description in the top right corner for a few seconds,
//   over the game and below the menu, when the player's "Achievement notices" setting has it.
// - The sound: a short two-note chime made here (no file: nothing from the game or anywhere else), added to the game's
//   own audio output (dsp.c's callback), so it follows the Volume setting and --mute; the "Achievement sound" setting.
// - The list: the Game tab shows every achievement, locked or unlocked (with when), in the game and in the launcher,
//   whose process reads achievements.ini again while the list is open (the game's process writes it).
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <imgui.h>
#include "achievements.h"
#include "achievements_eval.h"
#include "ini.h"
#include "msr.h"
#include "msr/cheats.h"
#include "msr/overlay.h"
#include "cpu.h"
extern "C" {
#include "kernel.h"
}

namespace {
namespace A = MsrAchievements;
namespace C = MSR::Cheats;
using u32 = std::uint32_t;

constexpr char BuiltIn[] =
#include "achievements_list.inc"
    ;

// The Metroid counts' key globals (discord.cpp, compositor.cpp: verified)
constexpr u32 KeyMetroids = 0x7086BC, KeyMetroidsTotal = 0x7086C0;
// Where the item name globals are looked for: the known ones are 0x7086B8..0x70873C (cheats.h), the range around them
// is a guess (UNVERIFIED)
constexpr u32 KeysFrom = 0x708000, KeysTo = 0x70A000;
// The cheats that make an unlock worthless
constexpr u32 Cheats = C::InfiniteEnergy | C::InfiniteMissiles | C::InfiniteAeion;
constexpr double NoticeSeconds = 5.0;

// The list and what is unlocked: written by the main thread (start, tick) under `lock`, read by the menu under it
std::vector<A::Achievement> list;
std::set<std::string> unlocked;
std::map<std::string, std::string> unlocked_when;   // id -> "2026-11-30 18:20:00", as achievements.ini keeps it
// Main thread only (start and tick)
std::map<std::string, u32> keys;   // item name -> its key global, once found
std::string progress;              // achievements.ini; "" when there is no settings file
bool started = false, scanned = false, cheat_noted = false;
double loaded = -1.0;              // when the list and progress were last read (the launcher reads them again)

std::mutex lock;   // the list and progress (above), the scenario (the file system's thread), the notices (the overlay's)
std::string scenario;

// The chime: mono samples at the DSP's rate (dsp.c, 32728 Hz), made at the start; chime_at the next one to play, -1
// when none plays (the audio thread advances it, an unlock sets it to 0)
constexpr int ChimeRate = 32728;
std::vector<std::int16_t> chime;
std::atomic<int> chime_at{-1};
struct Notice {
    std::string category, name, description;
};
std::deque<Notice> notices;
double notice_shown = -1.0;

double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A guest range is readable (cheats.cpp's)
bool Valid(u32 address) { return address >= 0x00100000 && k_region_state(address) != 0; }

// The item name a key global points at (as msr_item reads it: a name object whose first word is its text), "" when it
// is not one: unreadable, longer than 64 or not printable
std::string NameAt(u32 key) {
    const u32 object = Valid(key) ? rd32(key) : 0;
    const u32 text = Valid(object + 0x14) ? rd32(object) : 0;
    std::string name;
    for (u32 i = 0; i < 64; ++i) {
        if (!Valid(text + i)) return {};
        const u32 c = rd8(text + i);
        if (c == 0) return name;
        if (c < 0x20 || c > 0x7E) return {};
        name.push_back(static_cast<char>(c));
    }
    return {};
}

// The key globals of the list's items, by their names; every ITEM_ name in the range logged once, for checking the list
void FindKeys() {
    const std::vector<std::string> wanted = A::ItemNames(list);
    std::string seen;
    for (u32 at = KeysFrom; at < KeysTo; at += 4) {
        const std::string name = NameAt(at);
        if (name.rfind("ITEM_", 0) != 0) continue;
        seen += (seen.empty() ? "" : " ") + name;
        if (!keys.count(name) && std::binary_search(wanted.begin(), wanted.end(), name)) keys[name] = at;
    }
    if (keys.empty()) return;   // (not set up yet: again at the next tick)
    scanned = true;
    std::fprintf(stderr, "achievements: the game's item names: %s\n", seen.c_str());
    for (const std::string& name : wanted)
        if (!keys.count(name)) std::fprintf(stderr, "achievements: no item %s in this game: its achievements stay locked\n", name.c_str());
}

std::string Folder(const char* file) {
    const std::string path = file ? file : "";
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void Unlock(const A::Achievement& a, bool notice, bool sound) {
    char when[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    {
        std::scoped_lock hold{lock};
        unlocked.insert(a.id);
        unlocked_when[a.id] = when;
    }
    std::fprintf(stderr, "achievements: unlocked %s (%s)\n", a.id.c_str(), a.name.c_str());
    if (sound && !chime.empty()) chime_at.store(0, std::memory_order_release);
    if (!progress.empty()) {
        MsrIni::File file(progress);
        file.SetString("unlocked", a.id, when);
        if (!file.Save()) std::fprintf(stderr, "achievements: could not write %s\n", progress.c_str());
    }
    if (notice) {
        std::scoped_lock hold{lock};
        notices.push_back({a.category, a.name, a.description});
    }
}

// "packs/maps/<scenario>/<scenario>.pkg" -> "<scenario>" (discord.cpp's ScenarioOf); "" for anything else
std::string ScenarioOf(const char* path) {
    static constexpr char Maps[] = "packs/maps/";
    if (!path || std::strncmp(path, Maps, sizeof Maps - 1)) return {};
    const char* folder = path + sizeof Maps - 1;
    const char* slash = std::strchr(folder, '/');
    if (!slash) return {};
    const std::string name(folder, slash);
    return std::strcmp(slash + 1, (name + ".pkg").c_str()) == 0 ? name : std::string();
}
// The notice's badge: a hexagon in the category's color with its mark, drawn (no image: nothing from the game or from
// anywhere else). Items a diamond, Remake a four-pointed star, Collectibles a plus, Metroids a crosshair, any other
// category (a player's own list) a dot.
void DrawBadge(ImDrawList* draw, ImVec2 c, float r, const std::string& category, float alpha) {
    struct Style {
        const char* category;
        ImU32 rgb;
    };
    static constexpr Style Styles[] = {{"Items", IM_COL32(60, 170, 255, 0)},
                                       {"Remake", IM_COL32(170, 110, 255, 0)},
                                       {"Collectibles", IM_COL32(60, 210, 140, 0)},
                                       {"Metroids", IM_COL32(255, 170, 50, 0)}};
    ImU32 rgb = IM_COL32(150, 165, 180, 0);
    int mark = -1;
    for (int i = 0; i < 4; ++i)
        if (category == Styles[i].category) rgb = Styles[i].rgb, mark = i;
    const auto with = [alpha](ImU32 color, float a) { return color | (static_cast<ImU32>(255 * a * alpha) << IM_COL32_A_SHIFT); };
    ImVec2 hex[6];
    for (int i = 0; i < 6; ++i) {
        const float angle = 3.14159265f / 3.f * static_cast<float>(i) + 3.14159265f / 6.f;
        hex[i] = {c.x + r * std::cos(angle), c.y + r * std::sin(angle)};
    }
    draw->AddConvexPolyFilled(hex, 6, with(rgb, .35f));
    draw->AddPolyline(hex, 6, with(rgb, 1.f), ImDrawFlags_Closed, std::max(1.5f, r * .1f));
    const ImU32 ink = with(IM_COL32(255, 255, 255, 0), 1.f);
    const float m = r * .45f, line = std::max(1.5f, r * .12f);
    switch (mark) {
    case 0: draw->AddQuadFilled({c.x, c.y - m}, {c.x + m * .7f, c.y}, {c.x, c.y + m}, {c.x - m * .7f, c.y}, ink); break;
    case 1: {
        ImVec2 star[8];
        for (int i = 0; i < 8; ++i) {
            const float angle = 3.14159265f / 4.f * static_cast<float>(i) - 3.14159265f / 2.f, k = i % 2 ? m * .35f : m;
            star[i] = {c.x + k * std::cos(angle), c.y + k * std::sin(angle)};
        }
        for (int i = 0; i < 8; i += 2) draw->AddTriangleFilled(c, star[i], star[(i + 1) % 8], ink), draw->AddTriangleFilled(c, star[(i + 7) % 8], star[i], ink);
        break;
    }
    case 2:
        draw->AddRectFilled({c.x - m, c.y - line}, {c.x + m, c.y + line}, ink);
        draw->AddRectFilled({c.x - line, c.y - m}, {c.x + line, c.y + m}, ink);
        break;
    case 3:
        draw->AddCircle(c, m * .75f, ink, 0, line);
        draw->AddLine({c.x - m, c.y}, {c.x + m, c.y}, ink, line * .7f);
        draw->AddLine({c.x, c.y - m}, {c.x, c.y + m}, ink, line * .7f);
        break;
    default: draw->AddCircleFilled(c, m * .4f, ink); break;
    }
}
// Two soft bell notes a fifth apart, each a sine with a little of its octave, a quick attack and a slow fade: 0.8 s
void MakeChime() {
    struct Note {
        float start, hz;
    };
    constexpr Note Notes[] = {{0.f, 784.f}, {.11f, 1174.7f}};
    constexpr float Seconds = .8f, Peak = 5000.f, Pi = 3.14159265f;
    chime.assign(static_cast<std::size_t>(Seconds * ChimeRate), 0);
    for (std::size_t i = 0; i < chime.size(); ++i) {
        const float t = static_cast<float>(i) / ChimeRate;
        float v = 0.f;
        for (const Note& n : Notes) {
            const float u = t - n.start;
            if (u < 0.f) continue;
            const float envelope = std::min(u / .005f, 1.f) * std::exp(-u / .18f);
            v += envelope * (std::sin(2.f * Pi * n.hz * u) + .3f * std::sin(4.f * Pi * n.hz * u)) / 1.3f;
        }
        chime[i] = static_cast<std::int16_t>(std::clamp(v * Peak, -32767.f, 32767.f));
    }
}

// The list (the player's achievements.txt beside settings.ini, else the built-in one) and the progress
// (achievements.ini there); log: say what was read (the game's start), not again each time the launcher reads it
void Load(bool log) {
    const std::string folder = Folder(msr_settings_file());
    std::string text = folder.empty() ? std::string() : ReadFile(folder + "achievements.txt");
    const bool own = !text.empty();
    if (!own) text = BuiltIn;
    std::vector<std::string> errors;
    std::vector<A::Achievement> read = A::Parse(text, &errors);
    if (log)
        for (const std::string& e : errors)
            std::fprintf(stderr, "achievements: %s, %s\n", own ? "achievements.txt" : "the built-in list", e.c_str());
    std::set<std::string> done;
    std::map<std::string, std::string> when;
    progress = folder.empty() ? std::string() : folder + "achievements.ini";
    if (!progress.empty()) {
        const MsrIni::File file(progress);
        for (const A::Achievement& a : read)
            if (file.Raw("unlocked", a.id)) done.insert(a.id), when[a.id] = file.String("unlocked", a.id, "");
    }
    {
        std::scoped_lock hold{lock};
        list = std::move(read);
        unlocked = std::move(done);
        unlocked_when = std::move(when);
    }
    loaded = Now();
    if (log)
        std::fprintf(stderr, "achievements: %zu in the %s list, %zu unlocked (%s)\n", list.size(), own ? "player's" : "built-in",
                     unlocked.size(), MSR::GetOverlay().GetPlayerSettings().achievements ? "on" : "off");
}
} // namespace

extern "C" void msr_achievements_start(void) {
    Load(true);
    MakeChime();
    started = true;
}

extern "C" void msr_achievements_scenario(const char* path) {
    std::string s = ScenarioOf(path);
    if (s.empty()) return;
    std::scoped_lock hold{lock};
    scenario = std::move(s);
}

extern "C" void msr_achievements_tick(void) {
    if (!started) return;
    const MSR::PlayerSettings settings = MSR::GetOverlay().GetPlayerSettings();
    if (!settings.achievements || unlocked.size() == list.size()) return;
    if (C::enabled.load() & Cheats) {
        if (!cheat_noted) std::fprintf(stderr, "achievements: a cheat is on: nothing unlocks while it is\n");
        cheat_noted = true;
        return;
    }
    cheat_noted = false;
    const float total = msr_item(KeyMetroidsTotal, "ITEM_METROID_TOTAL_COUNT");
    if (total < 0.f) return;   // (out of play, or not this game: msr_item cannot tell)
    if (!scanned) FindKeys();

    A::Snapshot now;
    for (const auto& [name, key] : keys) now.items[name] = msr_item(key, name.c_str());
    const float killed = msr_item(KeyMetroids, "ITEM_METROID_COUNT");
    if (killed >= 0.f && total > 0.f) now.metroids_left = std::max(0, static_cast<int>(total - killed));
    {
        std::scoped_lock hold{lock};
        now.scenario = scenario;
    }
    for (const std::string& id : A::Evaluate(list, now, unlocked)) {
        const auto a = std::find_if(list.begin(), list.end(), [&id](const A::Achievement& x) { return x.id == id; });
        Unlock(*a, settings.achievement_notices, settings.achievement_sound);
    }
}

extern "C" void msr_achievements_draw(float scale, float width, float height) {
    std::scoped_lock hold{lock};
    if (notices.empty()) return;
    const double t = Now();
    if (notice_shown < 0.0) notice_shown = t;
    const float age = static_cast<float>(t - notice_shown);
    if (age >= NoticeSeconds) {   // the next one at the next frame
        notices.pop_front();
        notice_shown = -1.0;
        return;
    }
    const float alpha = std::clamp(std::min(age / .25f, (static_cast<float>(NoticeSeconds) - age) / .5f), 0.f, 1.f);
    const Notice& n = notices.front();
    ImFont* font = ImGui::GetFont();
    const float pad = 12.f * scale, wrap = std::min(420.f * scale, width * .4f);
    const float head = 16.f * scale, title = 22.f * scale, body = 18.f * scale;
    const char* heading = "Achievement unlocked";
    const ImVec2 h = font->CalcTextSizeA(head, FLT_MAX, 0.f, heading);
    const ImVec2 a = font->CalcTextSizeA(title, FLT_MAX, wrap, n.name.c_str());
    const ImVec2 b = font->CalcTextSizeA(body, FLT_MAX, wrap, n.description.c_str());
    const float w = std::max({h.x, a.x, b.x}), gap = 4.f * scale, tall = h.y + a.y + b.y + 2 * gap;
    const float badge = std::min(tall, 64.f * scale);   // (the badge's width, left of the text)
    const ImVec2 at{width - 18.f * scale - pad - w, 18.f * scale + pad};
    auto* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled({at.x - pad - badge - pad, at.y - pad}, {at.x + w + pad, at.y + tall + pad},
                        IM_COL32(4, 14, 22, static_cast<int>(200 * alpha)), 6.f * scale);
    DrawBadge(draw, {at.x - pad - badge / 2.f, at.y + tall / 2.f}, badge * .48f, n.category, alpha);
    draw->AddText(font, head, at, IM_COL32(90, 200, 255, static_cast<int>(255 * alpha)), heading);
    draw->AddText(font, title, {at.x, at.y + h.y + gap}, IM_COL32(255, 255, 255, static_cast<int>(255 * alpha)),
                  n.name.c_str(), nullptr, wrap);
    draw->AddText(font, body, {at.x, at.y + h.y + a.y + 2 * gap}, IM_COL32(200, 220, 235, static_cast<int>(255 * alpha)),
                  n.description.c_str(), nullptr, wrap);
    (void)height;
}

extern "C" void msr_achievements_mix(std::int16_t* stereo, int frames, float volume) {
    int at = chime_at.load(std::memory_order_acquire);
    if (at < 0) return;
    const int from = at, size = static_cast<int>(chime.size());
    for (int i = 0; i < frames && at < size; ++i, ++at) {
        const int v = static_cast<int>(static_cast<float>(chime[static_cast<std::size_t>(at)]) * volume);
        for (int c = 0; c < 2; ++c) stereo[2 * i + c] = static_cast<std::int16_t>(std::clamp(stereo[2 * i + c] + v, -32768, 32767));
    }
    int expected = from;   // (an unlock that started the chime again meanwhile wins)
    chime_at.compare_exchange_strong(expected, at >= size ? -1 : at, std::memory_order_acq_rel);
}

extern "C" void msr_achievements_menu(float scale) {
    // The launcher has no game: what the game's process wrote, read again every 2 s while the list is shown
    if (!started && (loaded < 0.0 || Now() - loaded > 2.0)) Load(false);
    struct Row {
        std::string category, name, description, when;
        bool done;
    };
    std::vector<Row> rows;
    {
        std::scoped_lock hold{lock};
        for (const A::Achievement& a : list) {
            const auto w = unlocked_when.find(a.id);
            rows.push_back({a.category, a.name, a.description, w != unlocked_when.end() ? w->second : "", unlocked.count(a.id) != 0});
        }
    }
    const auto got = std::count_if(rows.begin(), rows.end(), [](const Row& r) { return r.done; });
    char header[96];
    std::snprintf(header, sizeof header, "Achievement list: %d of %zu unlocked###achievementlist", static_cast<int>(got), rows.size());
    if (!ImGui::CollapsingHeader(header)) return;
    static int filter = 0;   // all, unlocked, locked
    ImGui::RadioButton("All", &filter, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Unlocked", &filter, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Locked", &filter, 2);
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize(), badge = 2.4f * size, pad = 8.f * scale;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        if ((filter == 1 && !r.done) || (filter == 2 && r.done)) continue;
        const float x = ImGui::GetCursorScreenPos().x, wrap = ImGui::GetContentRegionAvail().x - badge - 2.f * pad;
        const std::string status = r.done ? "Unlocked " + r.when : "Locked";
        const ImVec2 d = font->CalcTextSizeA(size * .85f, FLT_MAX, wrap, r.description.c_str());
        const float tall = std::max(badge, size + d.y + size * .85f + 4.f * scale) + pad;
        ImGui::PushID(static_cast<int>(i));
        const float y = ImGui::GetCursorScreenPos().y;
        ImGui::Selectable("##achievement", false, ImGuiSelectableFlags_None, {0.f, tall});   // (a stop for the D-pad)
        ImGui::PopID();
        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = r.done ? 1.f : .35f, tx = x + badge + 2.f * pad;
        DrawBadge(draw, {x + pad + badge / 2.f, y + tall / 2.f}, badge * .45f, r.category, alpha);
        draw->AddText(font, size, {tx, y + pad / 2.f},
                      r.done ? IM_COL32(255, 255, 255, 255) : IM_COL32(150, 160, 170, 255), r.name.c_str());
        draw->AddText(font, size * .85f, {tx, y + pad / 2.f + size + 2.f * scale}, IM_COL32(170, 190, 205, 255),
                      r.description.c_str(), nullptr, wrap);
        draw->AddText(font, size * .85f, {tx, y + pad / 2.f + size + d.y + 4.f * scale},
                      r.done ? IM_COL32(90, 200, 255, 255) : IM_COL32(120, 130, 140, 255), status.c_str());
    }
}
