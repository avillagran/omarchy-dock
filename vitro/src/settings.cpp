#include "vitro.hpp"
#include "swutil.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <list>
#include <map>
#include <fcntl.h>
#include <sstream>
#include <unistd.h>

using namespace vitro;
using namespace vitro::swu;

// The switcher's settings panel: what it saves, how the saved choices combine with the Lua config, and how a change is
// applied to an open session. The panel's texture is in ui.cpp, the style switch in carousel.cpp.
//
//   * Precedence: a value in $XDG_STATE_HOME/vitro/settings.conf wins over the Lua config for its key; a key that is
//     not in the file follows the Lua config. hl.plugin.vitro.reset_settings() deletes the file.
//   * The file is plain key=value text, written to a temporary file in the same directory and renamed over the old one.
//     Nothing else is ever created, changed or removed there.

namespace {
    constexpr uint32_t K_S = 31, K_D = 32, K_B = 48, K_M = 50, K_LB = 26, K_RB = 27, K_PGUP = 104, K_PGDN = 109, K_1 = 2;
    constexpr uint32_t BTN_LEFT_CODE = 272;
    constexpr double   DARK_MS = 220;

    std::filesystem::path stateDir() {
        const char* x = getenv("XDG_STATE_HOME");
        if (x && x[0] == '/')
            return std::filesystem::path(x) / "vitro";
        const char* h = getenv("HOME");
        if (h && h[0] == '/')
            return std::filesystem::path(h) / ".local" / "state" / "vitro";
        return {};
    }

    std::filesystem::path filePath() {
        const auto d = stateDir();
        return d.empty() ? d : d / "settings.conf";
    }

    std::string lower(std::string v) {
        std::ranges::transform(v, v.begin(), [](unsigned char c) { return std::tolower(c); });
        return v;
    }

    std::string trim(const std::string& v) {
        const auto a = v.find_first_not_of(" \t\r\n");
        if (a == std::string::npos)
            return "";
        return v.substr(a, v.find_last_not_of(" \t\r\n") - a + 1);
    }

    // The Lua value of every option the panel or the file can touch: key -> (type, getter). Types: s, i, f, b.
    struct SOptLua {
        char                        type = 's';
        std::function<std::string()> get;
    };
    std::map<std::string, SOptLua>& luaOpts() {
        static std::map<std::string, SOptLua> m;
        return m;
    }
    std::string fmtNum(double v) {
        char b[32];
        snprintf(b, sizeof b, "%g", v);
        return b;
    }

    bool parseNum(const std::string& s, double& out) {
        char* end = nullptr;
        out       = strtod(s.c_str(), &end);
        return end && end != s.c_str() && *end == 0;
    }

    // Whether a stored value is acceptable for an option (the file is untrusted text).
    bool valid(const std::string& key, const std::string& v) {
        const auto it = luaOpts().find(key);
        if (it == luaOpts().end() || v.empty() || v.size() > 40)
            return false;
        double n;
        switch (it->second.type) {
            case 'i':
            case 'f': return parseNum(v, n) && n > -1000 && n < 100000;
            case 'b': return v == "true" || v == "false";
            default:
                for (unsigned char c : v)
                    if (!(std::isalnum(c) || c == '+' || c == '-' || c == '_' || c == '#' || c == '.'))
                        return false;
                return true;
        }
    }

    // The index of a stored value among a row's values, -1 when it is none of them.
    int indexOf(const SPRow& r, const std::string& value) {
        double a;
        const bool num = parseNum(value, a);
        for (int i = 0; i < r.n; ++i) {
            double b;
            if (value == r.value[i] || (num && parseNum(r.value[i], b) && std::abs(a - b) < 1e-3))
                return i;
        }
        return -1;
    }

    void save() {
        const auto dir = stateDir();
        if (dir.empty())
            return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec)
            return;
        std::ostringstream out;
        out << "# Written by the vitro settings panel. These values win over the Lua config; remove the file with hl.plugin.vitro.reset_settings().\n";
        for (const auto& [k, v] : g_settings.kv)
            out << k << "=" << v << "\n";
        const std::string text = out.str();

        // a temporary file next to the target, then rename: a reader never sees half a file
        std::string tmp = (dir / "settings.conf.XXXXXX").string();
        const int   fd  = mkstemp(tmp.data());
        if (fd < 0)
            return;
        size_t done = 0;
        bool   ok   = true;
        while (done < text.size()) {
            const ssize_t n = write(fd, text.data() + done, text.size() - done);
            if (n <= 0) {
                ok = false;
                break;
            }
            done += (size_t)n;
        }
        ok = ok && fsync(fd) == 0;
        close(fd);
        if (!ok || rename(tmp.c_str(), filePath().c_str()) != 0)
            unlink(tmp.c_str());
    }

    int styleId(const std::string& name) {
        if (name == "sounding")
            return 0;
        if (name == "reel")
            return 2;
        if (name == "cradle")
            return 3;
        return 1;
    }

    template <typename T, typename V>
    void addOpt(const char* key, char type, const char* desc, V def, std::function<std::string()> get = nullptr) {
        static std::list<std::string> names; // the config value keeps the pointer
        names.push_back(std::string("plugin:vitro:") + key);
        auto v = makeShared<T>(names.back().c_str(), desc, def);
        HyprlandAPI::addConfigValueV2(VITRO_HANDLE, v);
        luaOpts()[key] = {type, [v, type] {
                              if constexpr (std::is_same_v<T, Config::Values::CBoolValue>)
                                  return std::string(v->value() ? "true" : "false");
                              else if constexpr (std::is_same_v<T, Config::Values::CStringValue>)
                                  return std::string(v->value());
                              else
                                  return fmtNum((double)v->value());
                          }};
    }
}

#define EFFECTS_SEG {"None", "Outline", "Glow", "Corners", "Underline", "Lift", "Spotlight", "Shimmer", "Pulse", "Wash", "Lift + glow", "Lift + outline", "Spotlight + glow"}
#define EFFECTS_VAL {"none", "outline", "glow", "corners", "underline", "lift", "spotlight", "shimmer", "pulse", "wash", "lift+glow", "lift+outline", "spotlight+glow"}
#define ONOFF(label, opt) {label, nullptr, opt, false, 2, {"On", "Off"}, {"true", "false"}}

namespace vitro {
    const SPPage PANEL[PANEL_PAGES] = {
        {"Switcher", 7, {
            {"Style", "S", "switcher_style", false, 4, {"Noria", "Reel", "Cradle", "Sounding"}, {"noria", "reel", "cradle", "sounding"}},
            {"Backdrop", "B", "switcher_darkness", false, 3, {"Light", "Medium", "Dark"}, {"light", "medium", "dark"}},
            {"Delay ms", "D", "switcher_delay", false, 3, {"0", "150", "300"}, {"0", "150", "300"}},
            {"Thumbnails", nullptr, "thumb_size", false, 3, {"Small", "Medium", "Large"}, {"small", "medium", "large"}},
            {"Speed", nullptr, "anim_speed", false, 3, {"Slow", "Normal", "Fast"}, {"slow", "normal", "fast"}},
            {"Scrim click", nullptr, "scrim_click", false, 2, {"None", "Cancel"}, {"none", "cancel"}},
            ONOFF("Workspaces", "switcher_workspaces")}},
        {"Look", 7, {
            {"Highlight", nullptr, "highlight", true, 13, EFFECTS_SEG, EFFECTS_VAL},
            {"Colour", nullptr, "highlight_color", false, 4, {"Accent", "White", "Theme", "Custom"}, {"accent", "white", "foreground", "custom"}},
            {"Opacity %", nullptr, "highlight_opacity", false, 4, {"25", "50", "75", "100"}, {"0.25", "0.5", "0.75", "1"}},
            {"Thickness", nullptr, "highlight_thickness", false, 4, {"1", "2", "3", "5"}, {"1", "2", "3", "5"}},
            {"Gap", nullptr, "highlight_gap", false, 4, {"Inset", "Flush", "Near", "Float"}, {"-3", "0", "4", "10"}},
            {"Glow size", nullptr, "highlight_glow", false, 3, {"Small", "Medium", "Large"}, {"10", "18", "30"}},
            {"Home mark", nullptr, "home_marker", false, 5, {"Outline", "Ghost", "Corners", "Dot", "None"}, {"outline", "ghost", "corners", "dot", "none"}}}},
        {"Labels", 5, {
            ONOFF("Captions", "show_captions"), ONOFF("Badges", "show_badges"), ONOFF("Strip", "show_strip"), ONOFF("Close (x)", "show_close"), ONOFF("Key hints", "show_hints")}},
        {"Overview", 7, {
            {"Highlight", nullptr, "overview_highlight", true, 13, EFFECTS_SEG, EFFECTS_VAL},
            ONOFF("Titles", "overview_titles"),
            ONOFF("Workspaces", "overview_workspaces"),
            {"Desktop", nullptr, "desktop_style", false, 2, {"Thumbs", "Edges"}, {"thumbs", "edges"}},
            {"Tilt angle", nullptr, "desktop_angle", false, 4, {"70°", "76°", "80°", "84°"}, {"70", "76", "80", "84"}},
            {"Edge peek", nullptr, "desktop_peek", false, 3, {"28", "40", "64"}, {"28", "40", "64"}},
            ONOFF("Float focus", "float_focus_anim")}},
        {"Windows", 7, {
            {"Drag fx", nullptr, "drag_effect", true, 10, {"Glass", "Cloth", "Accordion", "Echoes", "Emulsion", "Deck", "Peel", "Threads", "Tilt", "Off"}, {"glass", "cloth", "accordion", "echoes", "emulsion", "deck", "peel", "threads", "tilt", "off"}},
            {"Drag power", nullptr, "drag_tilt_max", false, 3, {"Soft", "Normal", "Strong"}, {"9", "14", "22"}},
            {"Snap", nullptr, "snap_mode", false, 4, {"Super", "Shift", "Always", "Off"}, {"super", "shift", "always", "off"}},
            {"Top edge", nullptr, "top_edge", false, 2, {"Widget", "Minimize"}, {"widget", "minimize"}},
            {"Minimize", "M", "box_style", false, 3, {"Slats", "Slips", "Beads"}, {"slats", "slips", "beads"}},
            {"Peek width", nullptr, "box_peek_width", false, 4, {"Auto", "240", "320", "440"}, {"0", "240", "320", "440"}},
            {"Peek frame", nullptr, "box_peek_frame", false, 2, {"Outline", "None"}, {"outline", "none"}}}},
        {"Gestures", 7, {
            {"Invert", nullptr, "gesture_invert", false, 2, {"Off", "On"}, {"false", "true"}},
            {"Step", nullptr, "gesture_step", false, 3, {"Short", "Normal", "Long"}, {"200", "300", "450"}},
            {"Distance", nullptr, "gesture_distance", false, 3, {"Short", "Normal", "Long"}, {"200", "300", "450"}},
            {"Switcher", nullptr, "switcher_mouse_button", false, 3, {"Off", "Mouse 4", "Mouse 5"}, {"off", "mouse4", "mouse5"}},
            {"Overview", nullptr, "overview_mouse_button", false, 3, {"Off", "Mouse 4", "Mouse 5"}, {"off", "mouse4", "mouse5"}},
            {"4f pinch", nullptr, "desktop_pinch_style", false, 3, {"Thumbs", "Edges", "Off"}, {"thumbs", "edges", "off"}},
            {"4f up/down", nullptr, "desktop_swipe_style", false, 3, {"Edges", "Thumbs", "Off"}, {"edges", "thumbs", "off"}}}},
    };

    std::string optStr(const char* key) {
        if (const auto it = g_settings.kv.find(key); it != g_settings.kv.end())
            return it->second;
        if (const auto it = luaOpts().find(key); it != luaOpts().end() && it->second.get)
            return it->second.get();
        return "";
    }
    double optNum(const char* key) {
        double n = 0;
        parseNum(optStr(key), n);
        return n;
    }
    bool optBool(const char* key) {
        return optStr(key) == "true";
    }

    std::string effSwitcherStyle() {
        return lower(optStr("switcher_style"));
    }
    std::string effSwitcherDarkness() {
        const std::string v = lower(optStr("switcher_darkness"));
        return v == "light" || v == "dark" ? v : "medium";
    }
    std::string effBoxStyle() {
        return lower(optStr("box_style"));
    }
    bool effTopEdgeWidget() {
        return lower(optStr("top_edge")) != "minimize";
    }
    int effSwitcherDelay() {
        return (int)optNum("switcher_delay");
    }
    int effDragEffect() {
        const std::string dfx = lower(optStr("drag_effect"));
        if (dfx == "off" || dfx == "none")
            return 0;
        if (dfx == "glass")
            return 2;
        if (dfx == "cloth")
            return 3;
        if (dfx == "accordion")
            return 4;
        if (dfx == "echoes")
            return 5;
        if (dfx == "emulsion")
            return 6;
        if (dfx == "deck")
            return 7;
        if (dfx == "peel")
            return 8;
        if (dfx == "threads")
            return 9;
        if (g_config.dragTilt && !g_config.dragTilt->value() && !g_settings.kv.contains("drag_effect"))
            return 0;
        return 1;
    }

    // The existing options keep their registration in main.cpp; the new ones are registered here.
    void registerOptions(HANDLE) {
        using namespace Config::Values;
        auto bind = [](const char* key, char type, std::function<std::string()> get) { luaOpts()[key] = {type, std::move(get)}; };
        bind("switcher_style", 's', [] { return g_config.switcherStyle->value(); });
        bind("switcher_darkness", 's', [] { return g_config.switcherDarkness->value(); });
        bind("box_style", 's', [] { return g_config.boxStyle->value(); });
        bind("switcher_delay", 'i', [] { return std::to_string(g_config.switcherDelay->value()); });
        bind("box_peek_width", 'i', [] { return std::to_string(g_config.boxPeekWidth->value()); });
        bind("gesture_invert", 'b', [] { return std::string(g_config.gestureInvert->value() ? "true" : "false"); });
        bind("gesture_step", 'f', [] { return fmtNum(g_config.gestureStep->value()); });
        bind("gesture_distance", 'f', [] { return fmtNum(g_config.gestureDistance->value()); });
        bind("show_hints", 'b', [] { return std::string(g_config.showHints->value() ? "true" : "false"); });
        bind("drag_tilt_max", 'f', [] { return fmtNum(g_config.dragTiltMax ? g_config.dragTiltMax->value() : 14.0); });

        const char* fxDoc = "effects joined with +: none, outline, glow, corners, underline, lift, spotlight, shimmer, pulse, wash";
        addOpt<CStringValue>("highlight", 's', fxDoc, "lift+glow");
        addOpt<CStringValue>("overview_highlight", 's', fxDoc, "lift+glow");
        addOpt<CStringValue>("highlight_color", 's', "Highlight colour: accent, white, foreground, custom, or a #rrggbb value", "white");
        addOpt<CStringValue>("highlight_custom", 's', "The colour used when highlight_color is custom (#rrggbb)", "#ff9f43");
        addOpt<CFloatValue>("highlight_opacity", 'f', "Opacity of the highlight, 0 to 1", 0.5F);
        addOpt<CIntValue>("highlight_thickness", 'i', "Thickness of outline, corners and underline, logical px", 2);
        addOpt<CIntValue>("highlight_gap", 'i', "Distance of the frame from the window edge in px; negative draws it inside", 0);
        addOpt<CIntValue>("highlight_glow", 'i', "Reach of the glow and the spotlight, logical px", 18);
        addOpt<CStringValue>("home_marker", 's', "Where the selection lands: outline, ghost, corners, dot or none", "ghost");
        addOpt<CBoolValue>("show_captions", 'b', "Show the caption under the selection and the labels under the thumbnails", true);
        addOpt<CBoolValue>("show_badges", 'b', "Show the origin badges (Front, Minimized, Workspace N)", true);
        addOpt<CBoolValue>("show_strip", 'b', "Show the strip under the carousel, and the ladder of Reel and Sounding", true);
        addOpt<CBoolValue>("show_close", 'b', "Show the round (x) at the corner of every window of the switcher", true);
        addOpt<CStringValue>("thumb_size", 's', "Size of the neighbouring windows of the carousel: small, medium or large", "medium");
        addOpt<CStringValue>("anim_speed", 's', "Speed of vitro's animations: slow, normal or fast", "normal");
        addOpt<CBoolValue>("overview_titles", 'b', "Show the window titles under the overview's windows", true);
        addOpt<CBoolValue>("overview_workspaces", 'b', "Show side previews of other workspaces in the overview", true);
        addOpt<CBoolValue>("switcher_workspaces", 'b', "Show windows from other workspaces in the switcher", true);
        addOpt<CStringValue>("scrim_click", 's', "A click on the empty backdrop of the switcher: none (nothing happens) or cancel", "none");
        addOpt<CBoolValue>("mouse_buttons", 'b', "Legacy: both side buttons open and step the sticky switcher (overridden by switcher_mouse_button / overview_mouse_button)", false);
        addOpt<CStringValue>("switcher_mouse_button", 's', "Mouse side button that toggles the sticky switcher: off, mouse4 or mouse5", "off");
        addOpt<CStringValue>("overview_mouse_button", 's', "Mouse side button that toggles the overview: off, mouse4 or mouse5", "off");
        addOpt<CStringValue>("box_peek_frame", 's', "Frame of the peek card of a minimized window: outline or none", "outline");
        addOpt<CStringValue>("top_edge", 's', "Action when a window is dragged to the top edge: widget (send to desktop background) or minimize", "widget");
        addOpt<CStringValue>("desktop_style", 's', "Default style for toggle_desktop(): thumbs (live edge thumbnails) or edges (macOS edge peek)", "thumbs");
        addOpt<CStringValue>("desktop_pinch_style", 's', "Style for 4-finger pinch Show Desktop gesture: thumbs, edges or off", "thumbs");
        addOpt<CStringValue>("desktop_swipe_style", 's', "Style for 4-finger up/down Show Desktop gesture: edges, thumbs or off", "edges");
        addOpt<CStringValue>("desktop_thumbs_mouse_button", 's', "Mouse side button (with SUPER held) for Show Desktop thumbs mode: mouse4, mouse5 or off", "mouse4");
        addOpt<CStringValue>("desktop_edges_mouse_button", 's', "Mouse side button (with SUPER held) for Show Desktop edges mode: mouse4, mouse5 or off", "mouse5");
        addOpt<CIntValue>("desktop_peek", 'i', "Visible edge width in logical px for Show Desktop edges mode", 40);
        addOpt<CFloatValue>("desktop_angle", 'f', "Apparent 3D fold angle in degrees for Show Desktop thumbs mode (70-84 recommended)", 80.F);
        addOpt<CBoolValue>("float_focus_anim", 'b', "Smooth optical cross-dissolve when switching focus between overlapping floating windows", true);
        addOpt<CStringValue>("snap_mode", 's', "Magnetic window snap and push-to-edge stretch while dragging: super (hold SUPER), shift, always, or off", "super");
        addOpt<CIntValue>("snap_distance", 'i', "Magnetic edge capture distance in logical px while dragging", 18);
        addOpt<CIntValue>("snap_push", 'i', "Push distance past screen edge in logical px to show full-edge stretch preview", 32);
        addOpt<CStringValue>("drag_effect", 's', "Window grab/drag visual effect: glass, cloth, accordion, echoes, emulsion, deck, peel, threads, tilt or off", "tilt");
        addOpt<CBoolValue>("panel_open", 'b', "Keep the settings panel expanded until minimized", false);
    }

    // Reads the saved choices; unknown keys and invalid values are ignored.
    void loadSettings() {
        g_settings = {};
        const auto path = filePath();
        if (path.empty())
            return;
        std::ifstream in(path);
        std::string   line;
        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#')
                continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = trim(line.substr(0, eq)), v = lower(trim(line.substr(eq + 1)));
            if (valid(k, v))
                g_settings.kv[k] = v;
        }
        g_speedK = optStr("anim_speed") == "slow" ? 1.7 : optStr("anim_speed") == "fast" ? 0.6 : 1.0;
    }
}

// ---------------------------------------------------------------------------------------------

bool CManager::swPanelOn() const {
    return !g_config.switcherSettings || g_config.switcherSettings->value();
}

const SPRow& CManager::swRow(int row) const {
    return PANEL[m_panelPage].rows[row];
}

int CManager::swSettingIndex(int row) const {
    if (row < 0 || row >= PANEL[m_panelPage].n)
        return -1;
    return indexOf(swRow(row), lower(optStr(swRow(row).opt)));
}

// The panel sits at the top right of the work area, just under the bar.
CBox CManager::swPanelBox(const PHLMONITOR& mon) const {
    const auto&  geo = const_cast<CManager*>(this)->uiPanelGeo(mon->m_scale, m_panelPage);
    const CBox   wa  = workArea(mon);
    return CBox{wa.x + wa.w - geo.w - 14, wa.y + 12, geo.w, geo.h};
}

CBox CManager::panelBtnBox(const PHLMONITOR& mon) const {
    const CBox wa = workArea(mon);
    return CBox{wa.x + wa.w - 34 - 14, wa.y + 12, 34, 34};
}

CBox CManager::panelAreaBox(const PHLMONITOR& mon) const {
    return m_panelOpen ? swPanelBox(mon) : panelBtnBox(mon);
}

int CManager::panelAt(const PHLMONITOR& mon, Vec2 pos) const {
    if (!mon)
        return -1;
    if (!m_panelOpen)
        return panelBtnBox(mon).containsPoint(Vector2D{pos.x, pos.y}) ? 2000 : -1;
    const CBox b = swPanelBox(mon);
    if (!b.containsPoint(Vector2D{pos.x, pos.y}))
        return -1;
    const auto&  geo = const_cast<CManager*>(this)->uiPanelGeo(mon->m_scale, m_panelPage);
    const double lx = pos.x - b.x, ly = pos.y - b.y;
    if (lx >= geo.w - geo.pad - 22 && lx <= geo.w - geo.pad + 2 && ly >= geo.pad - 6 && ly <= geo.pad + 18)
        return 2000;
    if (ly >= geo.tabY && ly < geo.tabY + geo.tabH)
        for (int p = 0; p < PANEL_PAGES; ++p)
            if (lx >= geo.tabX[p] && lx < geo.tabX[p + 1])
                return 1000 + p;
    for (int r = 0; r < PANEL[m_panelPage].n; ++r) {
        const auto& rg = geo.row[r];
        if (ly < rg.y || ly > rg.y + geo.trackH)
            continue;
        for (int i = 0; i < rg.zones; ++i)
            if (lx >= rg.x[i] && lx < rg.x[i + 1])
                return r * 16 + i;
    }
    return -2;
}

int CManager::swPanelAt(Vec2 pos) const {
    return panelAt(sw.mon.lock(), pos);
}

void CManager::panelSetOpen(bool open) {
    if (m_panelOpen == open && optBool("panel_open") == open)
        return;
    sw.panelHover = -1;
    ov.panelHover = -1;
    swSetOpt("panel_open", open ? "true" : "false");
}

bool CManager::panelClick(int at) {
    if (at == -1)
        return false;
    if (at == 2000)
        panelSetOpen(!m_panelOpen);
    else if (at >= 1000)
        swPageSet(at - 1000);
    else if (at >= 0)
        swSet(at / 16, at % 16);
    return true;
}

void CManager::panelDrawOn(Render::CRenderContext& ctx, const PHLMONITOR& mon, double ui, int hover, bool sticky, bool immediate) {
    if (!swPanelOn() || !mon || ui <= 0.003)
        return;
    const double S = mon->m_scale;
    if (!m_panelOpen) {
        const auto tex = uiPanelBtn(S, hover == 2000);
        if (!tex || !tex->ok())
            return;
        CBox b = panelBtnBox(mon);
        b.x -= mon->m_position.x;
        b.y -= mon->m_position.y;
        const CBox pb = b.scale(S);
        if (immediate) {
            Render::GL::g_pHyprOpenGL->scissor(ctx, pb);
            Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, pb, {.a = (float)ui});
        } else {
            queue(
                ctx,
                [tex, pb, ui](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, pb);
                    Render::GL::g_pHyprOpenGL->renderTexture(c, tex, pb, {.a = (float)ui});
                },
                pb);
        }
        return;
    }
    std::array<int, 7> sel{};
    for (int r = 0; r < 7; ++r)
        sel[r] = swSettingIndex(r);
    const auto tex = uiPanel(S, m_panelPage, sel, hover, sticky);
    if (!tex || !tex->ok())
        return;
    CBox b = swPanelBox(mon);
    b.x -= mon->m_position.x;
    b.y -= mon->m_position.y;
    const CBox pb = b.scale(S);
    if (immediate) {
        Render::GL::g_pHyprOpenGL->scissor(ctx, pb);
        Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, pb, {.a = (float)ui});
        m_hlImmediate = true;
        hlPreviewDraw(ctx, b, ui);
        m_hlImmediate = false;
    } else {
        queue(
            ctx,
            [tex, pb, ui](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, pb);
                Render::GL::g_pHyprOpenGL->renderTexture(c, tex, pb, {.a = (float)ui});
            },
            pb);
        hlPreviewDraw(ctx, b, ui);
    }
}

void CManager::swPanelDraw(Render::CRenderContext& ctx) {
    if (!swPanelOn() || !sw.shown)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != sw.mon.lock())
        return;
    const double ui  = std::clamp(sw.dim.v, 0.0, 1.0);
    const int    hov = sw.active && !sw.leaving && sw.panelHover != -1 ? sw.panelHover : -1;
    panelDrawOn(ctx, mon, ui, hov, sw.sticky, false);
}

// ---------------------------------------------------------------------------------------------
// Input

void CManager::swOnMove(Vec2 pos) {
    if (!sw.active || !sw.shown || sw.leaving)
        return;
    sw.pointer      = pos;
    sw.pointerKnown = true;
    const auto mon      = sw.mon.lock();
    const auto oldBadge = swToolBadge(mon);
    const int  at       = swPanelOn() ? swPanelAt(pos) : -1;
    const auto clw      = at == -1 ? swCloseAt(pos) : nullptr; // the (x) of a window, unless the panel is in the way
    void*      cl       = clw ? (void*)clw.get() : nullptr;
    void*      nh       = nullptr;
    void*      tKey     = nullptr;
    int        tk       = 0;
    if (at == -1) {
        if (cl) {
            nh = cl;
        } else {
            bool       onBridge = false;
            const auto tw       = swToolAt(pos, &tk, &onBridge);
            if (tw) {
                nh   = tw.get();
                tKey = tk ? tw.get() : nullptr;
            } else if (const auto cw = swCardAt(pos)) {
                nh = cw.get();
            }
        }
    }
    void*       wh     = (at == -1 && !cl && !nh) ? swWingAt(pos) : nullptr;
    const int   prevAt = sw.panelHover;
    void* const prevCl = sw.closeHover;
    void* const prevNh = sw.hoverKey;
    void* const prevTk = sw.toolHoverKey;
    const int   prevKd = sw.toolHoverKind;
    void* const prevWh = sw.wingHover;
    sw.panelHover      = at;
    sw.closeHover      = cl;
    sw.hoverKey        = nh;
    sw.toolHoverKey    = tKey;
    sw.toolHoverKind   = tk;
    sw.wingHover       = wh;
    if (at != prevAt) {
        if (mon)
            swDamageBox(CBox{panelAreaBox(mon)}.expand(8.0));
    }
    if (cl != prevCl) {
        swDamageCloseBtn(prevCl);
        swDamageCloseBtn(cl);
    }
    if (nh != prevNh || tKey != prevTk || tk != prevKd) {
        if (oldBadge)
            swDamageBox(CBox{oldBadge->box}.expand(12.0));
        if (const auto newBadge = swToolBadge(mon))
            swDamageBox(CBox{newBadge->box}.expand(12.0));
    }
    if (wh != prevWh) {
        swDamageWing(prevWh);
        swDamageWing(wh);
    }
}

// A press on the panel changes a segment (or lands on its body) and is taken; so is its release.
bool CManager::swOnButton(bool press, uint32_t button, Vec2 pos) {
    constexpr uint32_t BTN_MIDDLE_CODE = 274;
    if (!press) {
        if (button == m_panelButton) {
            m_panelButton = 0xFFFFFFFF;
            return true;
        }
        return false;
    }
    if (!sw.active || !sw.shown || sw.leaving)
        return false;
    const int at = swPanelOn() ? swPanelAt(pos) : -1;
    if (at == -1) {
        // Desktop / Pin capsule badge on the hovered window; the switcher stays open
        if (button == BTN_LEFT_CODE) {
            int tKind = 0;
            if (const auto tw = swToolAt(pos, &tKind); tw && tKind != 0) {
                m_panelButton = button;
                if (tKind == 1)
                    toggleWindowDesktop(tw);
                else if (tKind == 2)
                    toggleWindowPin(tw);
                return true;
            }
        }
        // the (x) at a window's corner closes that window; the switcher stays open
        if (const auto w = swCloseAt(pos)) {
            m_panelButton = button;
            swCloseWindow(w);
            return true;
        }
        if (!sw.gesOpen) {
            // the backdrop is modal: a click on a window picks it, middle-click closes it, and a click on the empty
            // scrim does what scrim_click says (nothing, by default); no click reaches a window or a layer under it
            m_panelButton = button;
            if (button == BTN_LEFT_CODE) {
                if (const int i = swWindowAt(pos); i >= 0) {
                    sw.idx = i;
                    swCommit();
                } else if (optStr("scrim_click") == "cancel")
                    swCancel();
            } else if (button == BTN_MIDDLE_CODE) {
                if (const int i = swWindowAt(pos); i >= 0 && i < (int)sw.order.size())
                    if (const auto w = windowOf(sw.order[i]))
                        swCloseWindow(w);
            }
            return true;
        }
        return false;
    }
    m_panelButton = button;
    if (button == BTN_LEFT_CODE)
        panelClick(at);
    return true;
}

void CManager::swPageSet(int p) {
    p = ((p % PANEL_PAGES) + PANEL_PAGES) % PANEL_PAGES;
    if (p == m_panelPage)
        return;
    m_panelPage   = p;
    sw.panelHover = -2;
    ov.panelHover = -2;
    if (sw.active || sw.visual)
        swDamage();
    if (ov.active) {
        if (const auto mon = ov.mon.lock()) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

void CManager::swCycle(int row, int dir) {
    if (row < 0 || row >= PANEL[m_panelPage].n)
        return;
    const int n   = swRow(row).n;
    const int cur = swSettingIndex(row);
    const int nxt = cur < 0 ? (dir > 0 ? 0 : n - 1) : ((cur + dir) % n + n) % n;
    swSet(row, swRow(row).step ? (dir > 0 ? 2 : 0) : nxt);
}

// Alt + S, B, M or D cycle their row (and show its page); [ and ] or PgUp and PgDn turn the page; 1 to 7 cycle the row of
// that position. With Shift they go back. Only these keys are taken, and only while the panel is expanded.
bool CManager::swPanelKey(uint32_t code, bool shift) {
    const bool inSw = sw.active && sw.shown && !sw.leaving;
    const bool inOv = ov.active && ov.open;
    if ((!inSw && !inOv) || !swPanelOn() || !m_panelOpen)
        return false;
    if (code == K_LB || code == K_PGUP || code == K_RB || code == K_PGDN) {
        swPageSet(m_panelPage + (code == K_RB || code == K_PGDN ? 1 : -1));
        return true;
    }
    const char letter = code == K_S ? 'S' : code == K_B ? 'B' : code == K_M ? 'M' : code == K_D ? 'D' : 0;
    if (letter) {
        for (int p = 0; p < PANEL_PAGES; ++p)
            for (int r = 0; r < PANEL[p].n; ++r)
                if (PANEL[p].rows[r].letter && PANEL[p].rows[r].letter[0] == letter) {
                    swPageSet(p);
                    swCycle(r, shift ? -1 : 1);
                    return true;
                }
        return false;
    }
    if (code >= K_1 && code < K_1 + 7) {
        const int r = (int)(code - K_1);
        if (r >= PANEL[m_panelPage].n)
            return false;
        swCycle(r, shift ? -1 : 1);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Changing a setting

void CManager::swSet(int row, int zone) {
    if (row < 0 || row >= PANEL[m_panelPage].n)
        return;
    const auto& def = swRow(row);
    int         seg = zone;
    if (def.step) {
        const int cur = swSettingIndex(row);
        seg = zone == 0 ? (cur <= 0 ? def.n - 1 : cur - 1) : (cur < 0 ? 0 : (cur + 1) % def.n);
    }
    if (seg < 0 || seg >= def.n || seg == swSettingIndex(row))
        return;
    swSetOpt(def.opt, def.value[seg]);
}

void CManager::swSetOpt(const char* key, const std::string& v) {
    g_settings.kv[key] = v;
    // Keep Mouse 4 and Mouse 5 mutually exclusive between Switcher and Overview.
    if (v == "mouse4" || v == "mouse5") {
        if (std::string_view(key) == "switcher_mouse_button" && lower(optStr("overview_mouse_button")) == v)
            g_settings.kv["overview_mouse_button"] = "off";
        else if (std::string_view(key) == "overview_mouse_button" && lower(optStr("switcher_mouse_button")) == v)
            g_settings.kv["switcher_mouse_button"] = "off";
    }
    save();
    swApplySettings();
}

void CManager::resetSettings() {
    g_settings.kv.clear();
    if (const auto p = filePath(); !p.empty())
        unlink(p.c_str()); // only this one file, and a symlink is removed itself, never followed
    swApplySettings();
}

void CManager::refreshOptCache() {
    m_opt.badges         = optBool("show_badges");
    m_opt.captions       = optBool("show_captions");
    m_opt.hints          = optBool("show_hints");
    m_opt.strip          = optBool("show_strip");
    m_opt.close          = optBool("show_close");
    m_opt.ovTitles       = optBool("overview_titles");
    m_opt.ovWorkspaces   = optBool("overview_workspaces");
    m_opt.swWorkspaces   = optBool("switcher_workspaces");
    m_opt.floatFocusAnim = optBool("float_focus_anim");
    m_opt.boxPeekFrame   = optStr("box_peek_frame") != "none";
    m_panelOpen          = optBool("panel_open");
    m_opt.dragEffect     = effDragEffect();
    const double optTilt = optNum("drag_tilt_max");
    m_opt.dragTiltMax    = optTilt > 0.1 ? optTilt : (g_config.dragTiltMax ? g_config.dragTiltMax->value() : 14.0);
    m_opt.snapDist       = std::clamp(optNum("snap_distance"), 6.0, 48.0);
    m_opt.snapPush       = std::clamp(optNum("snap_push"), 14.0, 96.0);
}

// Makes the effective values show: the open session changes style, darkness, thumbnails and highlight at once (each with its
// own blend), the box row repaints, and the delay is read by the next Tab.
void CManager::swApplySettings() {
    g_speedK = optStr("anim_speed") == "slow" ? 1.7 : optStr("anim_speed") == "fast" ? 0.6 : 1.0;
    refreshOptCache();
    m_swRows.clear(); // captions and labels are cached per window: badges may have been switched
    hlRefresh(true);
    if (sw.active || sw.visual) {
        const double k = std::clamp(effSwitcherDarkness() == "light" ? 0.6 : effSwitcherDarkness() == "dark" ? 1.25 : 1.0, 0.3, 1.5);
        sw.kA.set(k, DARK_MS * slowmo(), !animationsOn());
        sw.thumbA.set(thumbTarget(), 240 * slowmo(), !animationsOn());
        if (sw.active && sw.shown && !sw.leaving) {
            swRefreshOrder();
            if (sw.active && sw.shown && !sw.leaving)
                swRestyle(styleId(effSwitcherStyle()));
        } else if (sw.active && !sw.shown)
            sw.style = styleId(effSwitcherStyle());
        swDamage();
    }
    if (ov.active) {
        ovRefresh();
        if (const auto mon = ov.mon.lock()) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
    if (Animation::mgr())
        Animation::mgr()->requestTick(); // the box row notices a new style on its next tick
    if (const auto mon = sw.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

double CManager::thumbTarget() const {
    const std::string v = optStr("thumb_size");
    return v == "small" ? 0.8 : v == "large" ? 1.2 : 1.0;
}

// Pointer focus is dropped while the backdrop is modal, and re-evaluated under the cursor when it ends.
void CManager::swModalSuppress() {
    m_modalWas = true;
    if (g_pSeatManager->m_state.pointerFocus)
        g_pSeatManager->setPointerFocus(nullptr, {});
}

void CManager::swModalTick() {
    const bool now = swModal();
    if (now && !m_modalWas) {
        swModalSuppress();
    } else if (!now && m_modalWas) {
        m_modalWas = false;
        // the window under the cursor gets its pointer focus back; keyboard focus stays where the switcher left it
        const auto keep = Desktop::focusState()->window();
        g_pInputManager->refocusPointer(); // pointer focus only: a simulated move would let follow_mouse take keyboard focus
        if (keep && Desktop::focusState()->window() != keep && keep->mapped())
            Desktop::focusState()->fullWindowFocus(keep, Desktop::FOCUS_REASON_OTHER);
    }
}

// Test driver: the panel's box, the centre of every segment (global logical px), the effective values and the hover.
void CManager::debugPanel() {
    std::string out = "[vitro] panel";
    auto        mon = sw.mon.lock();
    if (!mon)
        mon = ov.mon.lock();
    if (!mon)
        mon = Desktop::focusState()->monitor();
    if (mon) {
        const CBox   b   = swPanelBox(mon);
        const CBox   btn = panelBtnBox(mon);
        const auto&  geo = uiPanelGeo(mon->m_scale, m_panelPage);
        const int    hov = sw.active ? sw.panelHover : ov.panelHover;
        out += " page=" + std::to_string(m_panelPage) + " on=" + std::to_string(swPanelOn()) + " box=" + std::to_string((int)b.x) + "," + std::to_string((int)b.y) + "," + std::to_string((int)b.w) + "," + std::to_string((int)b.h);
        out += " open=" + std::to_string(m_panelOpen ? 1 : 0) + " btn=" + std::to_string((int)(btn.x + btn.w / 2)) + "," + std::to_string((int)(btn.y + btn.h / 2));
        out += " min=" + std::to_string((int)(b.x + geo.w - geo.pad - 10)) + "," + std::to_string((int)(b.y + geo.pad + 6));
        out += " hover=" + std::to_string(hov) + " k=" + std::to_string(sw.kA.v) + " style=" + effSwitcherStyle() + " dark=" + effSwitcherDarkness() + " box_style=" + effBoxStyle() + " delay=" + std::to_string(effSwitcherDelay());
        out += " segs=";
        for (int r = 0; r < PANEL[m_panelPage].n; ++r)
            for (int i = 0; i < geo.row[r].zones; ++i)
                out += std::to_string(r) + ":" + std::to_string(i) + ":" + std::to_string((int)(b.x + (geo.row[r].x[i] + geo.row[r].x[i + 1]) / 2)) + "," + std::to_string((int)(b.y + geo.row[r].y + geo.trackH / 2)) + ";";
        out += " tabs=";
        for (int p = 0; p < PANEL_PAGES; ++p)
            out += std::to_string(p) + ":" + std::to_string((int)(b.x + (geo.tabX[p] + geo.tabX[p + 1]) / 2)) + "," + std::to_string((int)(b.y + geo.tabY + geo.tabH / 2)) + ";";
    }
    out += " eff=";
    for (int p = 0; p < PANEL_PAGES; ++p)
        for (int r = 0; r < PANEL[p].n; ++r)
            out += std::string(PANEL[p].rows[r].opt) + ":" + optStr(PANEL[p].rows[r].opt) + ";";
    fprintf(stderr, "%s\n", out.c_str());
}
