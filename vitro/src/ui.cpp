#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <cairo/cairo.h>

#include <algorithm>
#include <cmath>

using namespace vitro;

// The legend bar and the cheat sheet. Small glass panels drawn with Cairo into textures, theme neutral
// (dark translucent glass, light text), cached per monitor scale.

namespace {
    struct SRow {
        const char* keys;
        const char* what;
    };
    struct SGroup {
        const char*       title;
        std::vector<SRow> rows;
    };

    const std::vector<SGroup>& groups() {
        static const std::vector<SGroup> g = {
            {"Windows",
             {{"SUPER+ALT+Z", "Small size and back, remembered per app (floating windows)"},
              {"Drag to the bar", "Send to the desktop background as a headerless widget (hover to lift)"}}},
            {"Switcher",
             {{"ALT+TAB  /  ALT+SHIFT+TAB", "Step to the next / previous window by recency, release Alt to go there"},
              {"Esc (Alt held)", "Cancel: nothing moves, focus stays"},
              {"Alt+X  /  Mid-click  /  (x)", "Close that window (the selected one for Alt+X); the others close up"},
              {"Scroll wheel", "Step through windows (or turn settings panel pages when over the panel)"},
              {"switcher_style option", "noria (default), reel, cradle or sounding: how the switcher looks"},
              {"Alt + [ ]  /  Alt + 1-7", "In the open switcher's settings panel: turn the page, change a row (S B M D too; +Shift: back)"},
              {"highlight, home_marker options", "How the selection is marked: outline, glow, corners, underline, lift, spotlight, shimmer, pulse, wash"},
              {"Mouse buttons 4 / 5", "Gestures panel: bind Mouse 4 or Mouse 5 to Switcher or Overview; scroll wheel rotates both"},
              {"The backdrop", "Modal: nothing under it gets the pointer; scrim_click = cancel makes a click on it cancel"},
              {"settings_toggle()", "The settings panel on its own, with a live preview"},
              {"Tap and release quickly", "Jump to the previous window, no preview"}}},
            {"Overview",
             {{"SUPER+ALT+O  /  3 fingers up", "Show every window of every workspace"},
              {"Click  /  arrows + Enter", "Pick a window (Tab / Shift+Tab cycle)"},
              {"Mid-click  /  X", "Close the hovered or selected window"},
              {"Drag onto a card", "Move the window to that workspace"},
              {"Esc", "Close"}}},
            {"Older experiments",
             {{"SUPER+ALT+R", "Put everything back to normal"},
              {"park, flip, tilt, toggle_widget", "Lua functions only"}}},
        };
        return g;
    }

    void roundedRect(cairo_t* cr, double x, double y, double w, double h, double r) {
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
        cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
        cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
        cairo_close_path(cr);
    }

    void glass(cairo_t* cr, double w, double h, double radius, double s, double alpha = 0.84) {
        roundedRect(cr, 0.5, 0.5, w - 1, h - 1, radius);
        cairo_set_source_rgba(cr, 0.06, 0.07, 0.10, alpha);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
        cairo_set_line_width(cr, 1 * s);
        cairo_stroke(cr);
    }

    double textWidth(cairo_t* cr, const std::string& t) {
        cairo_text_extents_t e;
        cairo_text_extents(cr, t.c_str(), &e);
        return e.x_advance;
    }

    SP<Render::ITexture> finish(cairo_t* cr, cairo_surface_t* surf) {
        cairo_destroy(cr);
        cairo_surface_flush(surf);
        auto tex = g_pHyprRenderer->createTexture(surf);
        cairo_surface_destroy(surf);
        return tex;
    }
}

// One line in a pill; the pieces are drawn bold-key / plain-label pairs: "Click|pick".
SP<Render::ITexture> CManager::uiLegend(const std::vector<std::pair<std::string, std::string>>& items, double s) {
    std::string key = std::to_string((int)s) + "L";
    for (auto& [k, v] : items)
        key += k + "|" + v + "/";
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();

    const double px = 13.5 * s, pad = 18 * s, gap = 22 * s, inner = 7 * s;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    cairo_set_font_size(pc, px);
    double width = pad * 2;
    for (size_t i = 0; i < items.size(); ++i) {
        cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        const double kw = textWidth(pc, items[i].first);
        cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        width += kw + inner + textWidth(pc, items[i].second) + (i + 1 < items.size() ? gap : 0);
    }
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    const int  w = (int)std::ceil(width), h = (int)std::ceil(px * 2.5);
    auto*      surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*      cr   = cairo_create(surf);
    glass(cr, w, h, h / 2.0, s);
    cairo_set_font_size(cr, px);
    double x = pad;
    for (size_t i = 0; i < items.size(); ++i) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 1.0);
        cairo_move_to(cr, x, h / 2.0 + px * 0.35);
        cairo_show_text(cr, items[i].first.c_str());
        x += textWidth(cr, items[i].first) + inner;
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_source_rgba(cr, 0.92, 0.94, 0.98, 0.95);
        cairo_move_to(cr, x, h / 2.0 + px * 0.35);
        cairo_show_text(cr, items[i].second.c_str());
        x += textWidth(cr, items[i].second) + gap;
    }
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// The cheat sheet: every binding and gesture, in groups.
SP<Render::ITexture> CManager::uiSheet(double s) {
    const std::string key = std::to_string((int)s) + "S";
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();

    const double px = 13.5 * s, hpx = 12 * s, pad = 26 * s, rowH = px * 1.75, colGap = 28 * s;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, px);
    double keyW = 0;
    for (auto& g : groups())
        for (auto& r : g.rows)
            keyW = std::max(keyW, textWidth(pc, r.keys));
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    double whatW = 0;
    for (auto& g : groups())
        for (auto& r : g.rows)
            whatW = std::max(whatW, textWidth(pc, r.what));
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    double height = pad * 2 + px * 2.4;
    for (auto& g : groups())
        height += hpx * 2.6 + g.rows.size() * rowH;
    const int w = (int)std::ceil(pad * 2 + keyW + colGap + whatW), h = (int)std::ceil(height);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, 18 * s, s, 0.96); // the sheet is read, not glanced at: nearly opaque

    double y = pad + px;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, px * 1.25);
    cairo_set_source_rgba(cr, 0.96, 0.97, 1.0, 1.0);
    cairo_move_to(cr, pad, y);
    cairo_show_text(cr, "Vitro  -  keys and gestures");
    y += px * 1.4;
    for (auto& g : groups()) {
        y += hpx * 1.2;
        cairo_set_font_size(cr, hpx);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.9);
        std::string up = g.title;
        std::ranges::transform(up, up.begin(), [](unsigned char c) { return std::toupper(c); });
        cairo_move_to(cr, pad, y);
        cairo_show_text(cr, up.c_str());
        y += hpx * 1.4;
        for (auto& r : g.rows) {
            y += rowH * 0.5;
            cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, px);
            cairo_set_source_rgba(cr, 0.93, 0.95, 1.0, 1.0);
            cairo_move_to(cr, pad, y);
            cairo_show_text(cr, r.keys);
            cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_source_rgba(cr, 0.78, 0.82, 0.90, 0.95);
            cairo_move_to(cr, pad + keyW + colGap, y);
            cairo_show_text(cr, r.what);
            y += rowH * 0.5;
        }
    }
    cairo_set_font_size(cr, hpx);
    cairo_set_source_rgba(cr, 0.7, 0.74, 0.82, 0.8);
    cairo_move_to(cr, pad, h - pad * 0.55);
    cairo_show_text(cr, "Keys are those of examples/vitro.lua.  Esc closes this sheet.");
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// Translucent frosted-glass placeholder card for empty side workspaces in Overview.
// state: 0 = idle, 1 = hovered.
SP<Render::ITexture> CManager::uiEmptyWsCard(double s, int state) {
    const std::string key = std::to_string((int)std::lround(s * 100.0)) + "EWC|" + std::to_string(state);
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();

    const int    w = std::max(8, (int)std::lround(240.0 * s));
    const int    h = std::max(8, (int)std::lround(150.0 * s));
    const double r = 14.0 * s;
    auto*        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*        cr   = cairo_create(surf);

    const bool hov = state > 0;
    const double pad = 1.5 * s;
    roundedRect(cr, pad, pad, w - 2.0 * pad, h - 2.0 * pad, r);
    auto* grad = cairo_pattern_create_linear(0, 0, 0, h);
    if (hov) {
        cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.20, 0.25, 0.36, 0.56);
        cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.10, 0.13, 0.20, 0.44);
    } else {
        cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.13, 0.16, 0.24, 0.40);
        cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.05, 0.07, 0.11, 0.30);
    }
    cairo_set_source(cr, grad);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(grad);

    cairo_set_source_rgba(cr, 0.78, 0.86, 1.0, hov ? 0.58 : 0.26);
    cairo_set_line_width(cr, (hov ? 2.0 : 1.5) * s);
    cairo_stroke(cr);

    // Subtle inner dashed frame communicates an open drop slot.
    const double ins = 9.0 * s;
    roundedRect(cr, ins, ins, w - 2.0 * ins, h - 2.0 * ins, std::max(4.0 * s, r - ins * 0.6));
    const double dashes[2] = {7.0 * s, 6.0 * s};
    cairo_set_dash(cr, dashes, 2, 0.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hov ? 0.24 : 0.11);
    cairo_set_line_width(cr, 1.0 * s);
    cairo_stroke(cr);
    cairo_set_dash(cr, nullptr, 0, 0.0);

    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// The overview's legend bar and cheat sheet.
void CManager::drawUi(Render::CRenderContext& ctx, double alpha) {
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || alpha <= 0.01)
        return;
    const double S = mon->m_scale;
    auto         place = [&](const SP<Render::ITexture>& tex, double cx, double cy, double a) {
        if (!tex || !tex->ok())
            return;
        CBox b{mon->m_position.x + cx - tex->m_size.x / S / 2 - mon->m_position.x, cy - tex->m_size.y / S / 2, tex->m_size.x / S, tex->m_size.y / S};
        b.scale(S);
        Render::GL::g_pHyprOpenGL->scissor(ctx, b);
        Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, b, {.a = (float)a});
    };

    const double W = mon->m_size.x, H = mon->m_size.y;

    if (help) {
        // dim everything a little more and show the sheet
        CBox b{0, 0, W * S, H * S};
        Render::GL::g_pHyprOpenGL->scissor(ctx, b);
        Render::GL::g_pHyprOpenGL->renderRect(ctx, b, CHyprColor(0.0, 0.0, 0.02, 0.35 * alpha), {});
        place(uiSheet(S), W / 2, H / 2, alpha);
        return;
    }

    if (!m_opt.hints)
        return;
    place(uiLegend({{"Click", "pick"}, {"Scroll", "workspaces"}, {"D", "desktop"}, {"P", "pin"}, {"X", "close"}, {"W", "desktops"}, {"Esc", "close"}, {"?", "help"}}, S), W / 2, H - 34, alpha);
}

// ---------------------------------------------------------------------------------------------
// The window switcher: one row of the ladder per window, and the caption under a summoned window.

namespace {
    // Ellipsises `text` on whole UTF-8 characters so it fits `maxW` with the current font.
    std::string fitText(cairo_t* cr, const std::string& text, double maxW) {
        std::string t = text;
        if (textWidth(cr, t) <= maxW)
            return t;
        while (t.size() > 1) {
            do
                t.pop_back();
            while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80);
            if (textWidth(cr, t + "…") <= maxW)
                return t + "…";
        }
        return t;
    }
}

// The origin badge: one pill per origin, always an icon and a word, so "where does this window live" reads at a glance.
//   Front       accent filled, dark ink: a tile on the surface
//   Minimized   neutral outline: in the box under the bar
//   Workspace N neutral outline, accent ink: on another workspace
namespace {
    std::string badgeWord(int origin, int ws) {
        switch (origin) {
            case 2: return "Minimized";
            case 3: return "Workspace " + std::to_string(ws);
            case 5: return "Widget";
            default: return "Front";
        }
    }

    // `x` is the left edge of a square of side `u` the icon lives in, `cy` the middle line.
    void badgeIcon(cairo_t* cr, int origin, double x, double cy, double u, double s) {
        const double cx = x + u / 2;
        cairo_set_line_width(cr, 1.5 * s);
        if (origin == 0) {
            cairo_arc(cr, cx, cy, u * 0.32, 0, 2 * M_PI);
            cairo_fill(cr);
        } else if (origin == 2) {
            roundedRect(cr, cx - u * 0.42, cy - u * 0.28, u * 0.84, u * 0.56, 1.2 * s);
            cairo_stroke(cr);
            cairo_rectangle(cr, cx - u * 0.42, cy - u * 0.28, u * 0.84, u * 0.2);
            cairo_fill(cr);
        } else if (origin == 5) {
            // recessed desktop card icon
            roundedRect(cr, cx - u * 0.40, cy - u * 0.32, u * 0.80, u * 0.64, 1.5 * s);
            cairo_stroke(cr);
            cairo_move_to(cr, cx - u * 0.22, cy + u * 0.14);
            cairo_line_to(cr, cx + u * 0.22, cy + u * 0.14);
            cairo_stroke(cr);
        } else {
            cairo_rectangle(cr, cx - u * 0.45, cy - u * 0.12, u * 0.52, u * 0.42);
            cairo_stroke(cr);
            cairo_rectangle(cr, cx - u * 0.07, cy - u * 0.38, u * 0.52, u * 0.42);
            cairo_stroke(cr);
        }
    }

    double badgeWidth(cairo_t* probe, int origin, int ws, double h, double s) {
        cairo_select_font_face(probe, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(probe, h * 0.52);
        return h * 0.5 + textWidth(probe, badgeWord(origin, ws)) + h * 0.32 + h * 0.34 + h * 0.18;
    }

    void drawBadge(cairo_t* cr, double x, double y, double w, double h, int origin, int ws, double s) {
        double fill[4], line[4], ink[3];
        bool   filled = origin == 0;
        if (origin == 0) {
            const double f[4] = {0.62, 0.78, 1.0, 0.97}, l[4] = {0, 0, 0, 0}, k[3] = {0.04, 0.07, 0.13};
            std::copy(f, f + 4, fill), std::copy(l, l + 4, line), std::copy(k, k + 3, ink);
        } else if (origin == 2) {
            const double f[4] = {0.07, 0.08, 0.12, 0.92}, l[4] = {0.86, 0.89, 0.96, 0.55}, k[3] = {0.92, 0.94, 0.99};
            std::copy(f, f + 4, fill), std::copy(l, l + 4, line), std::copy(k, k + 3, ink);
        } else {
            const double f[4] = {0.07, 0.08, 0.12, 0.92}, l[4] = {0.62, 0.78, 1.0, 0.65}, k[3] = {0.80, 0.89, 1.0};
            std::copy(f, f + 4, fill), std::copy(l, l + 4, line), std::copy(k, k + 3, ink);
        }
        const double lw = filled ? 0.0 : 1.3 * s;
        roundedRect(cr, x + lw / 2, y + lw / 2, w - lw, h - lw, (h - lw) / 2);
        cairo_set_source_rgba(cr, fill[0], fill[1], fill[2], fill[3]);
        if (filled)
            cairo_fill(cr);
        else {
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, line[0], line[1], line[2], line[3]);
            cairo_set_line_width(cr, lw);
            cairo_stroke(cr);
        }
        cairo_set_source_rgba(cr, ink[0], ink[1], ink[2], 1.0);
        badgeIcon(cr, origin, x + h * 0.34, y + h / 2, h * 0.5, s);
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, h * 0.52);
        cairo_move_to(cr, x + h * 0.34 + h * 0.5 + h * 0.32, y + h / 2 + h * 0.19);
        cairo_show_text(cr, badgeWord(origin, ws).c_str());
    }
}

SP<Render::ITexture> CManager::uiBadge(int origin, int ws, double s, bool big) {
    const std::string key = std::to_string((int)s) + "B" + std::to_string(origin) + "/" + std::to_string(ws) + (big ? "b" : "s");
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();
    const double h     = (big ? 26 : 20) * s;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    const double bw    = badgeWidth(pc, origin, ws, h, s);
    cairo_destroy(pc);
    cairo_surface_destroy(probe);
    const int w = (int)std::ceil(bw), hh = (int)std::ceil(h);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, hh);
    auto*     cr   = cairo_create(surf);
    drawBadge(cr, 0, 0, w, hh, origin, ws, s);
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// The round (x) at the corner of a window in the switcher: dark glass, turning red under the pointer.
SP<Render::ITexture> CManager::uiClose(bool hover, double s) {
    const std::string key = std::to_string((int)s) + "X" + (hover ? "h" : "n");
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();
    const int d    = (int)std::ceil(22 * s);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, d, d);
    auto*     cr   = cairo_create(surf);
    const double c = d / 2.0;
    cairo_arc(cr, c, c, c - 1.0 * s, 0, 2 * M_PI);
    if (hover) {
        cairo_set_source_rgba(cr, 0.92, 0.27, 0.31, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.55);
    } else {
        cairo_set_source_rgba(cr, 0.06, 0.07, 0.11, 0.92);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.40);
    }
    cairo_set_line_width(cr, 1.2 * s);
    cairo_stroke(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, hover ? 1.0 : 0.92);
    cairo_set_line_width(cr, 1.9 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double k = 3.6 * s;
    cairo_move_to(cr, c - k, c - k);
    cairo_line_to(cr, c + k, c + k);
    cairo_move_to(cr, c + k, c - k);
    cairo_line_to(cr, c - k, c + k);
    cairo_stroke(cr);
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// Frosted capsule badge shown on hover over a window in Overview & Switcher: [ ⬇ Desktop | 📌 ] or [ ↑ Lift | 📌 ],
// matching the desktop widget toolbar (uiWidgetLiftBtn) format.
SP<Render::ITexture> CManager::uiWinToolBadge(double s, int hover, bool isWidget, bool pinned) {
    const std::string key = std::to_string((int)std::lround(s * 100)) + "WTB_" + std::to_string(hover) + (isWidget ? "w" : "n") + (pinned ? "p" : "u");
    if (const auto it = m_panelTex.find(key); it != m_panelTex.end())
        return it->second;

    const double deskW = 86.0, pinW = 34.0;
    const int    w = (int)std::ceil((deskW + pinW) * s), h = (int)std::ceil(26 * s);
    auto*        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*        cr   = cairo_create(surf);
    glass(cr, w, h, h * 0.5, s, hover ? 0.95 : 0.88);

    // Clip interior segment highlights cleanly to the outer capsule
    cairo_save(cr);
    roundedRect(cr, 1.0 * s, 1.0 * s, w - 2.0 * s, h - 2.0 * s, (h * 0.5) - 1.0 * s);
    cairo_clip(cr);

    if (isWidget || hover == 1) {
        cairo_rectangle(cr, 0, 0, deskW * s, h);
        if (isWidget)
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hover == 1 ? 0.36 : 0.24);
        else
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.20);
        cairo_fill(cr);
    }
    if (pinned || hover == 2) {
        cairo_rectangle(cr, deskW * s, 0, pinW * s, h);
        if (pinned)
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hover == 2 ? 0.36 : 0.24);
        else
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.18);
        cairo_fill(cr);
    }
    cairo_restore(cr);

    // Outer accent rim when hovered
    if (hover != 0) {
        roundedRect(cr, 0.75 * s, 0.75 * s, w - 1.5 * s, h - 1.5 * s, h * 0.5);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.78);
        cairo_set_line_width(cr, 1.25 * s);
        cairo_stroke(cr);
    }

    // Subtle vertical divider between [ Desktop/Lift | Pin ]
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    cairo_set_line_width(cr, 1.0 * s);
    cairo_move_to(cr, deskW * s, 5.0 * s);
    cairo_line_to(cr, deskW * s, h - 5.0 * s);
    cairo_stroke(cr);

    // Left segment: optically centered Desktop (down-to-tray) or Lift (up arrow) + label
    const bool        deskHov = hover == 1;
    const std::string label   = isWidget ? "Lift" : "Desktop";
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12.0 * s);
    const double tw    = textWidth(cr, label);
    const double iconW = 9.0 * s, gap = 6.0 * s;
    const double x0    = (deskW * s - (iconW + gap + tw)) * 0.5 + 1.0 * s;
    const double ax    = x0 + iconW * 0.5, ay = h * 0.5;

    if (isWidget)
        cairo_set_source_rgba(cr, 0.62, 0.84, 1.0, 1.0);
    else
        cairo_set_source_rgba(cr, deskHov ? 0.62 : 0.84, deskHov ? 0.84 : 0.90, 1.0, deskHov ? 1.0 : 0.94);
    cairo_set_line_width(cr, 1.75 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (isWidget) {
        cairo_move_to(cr, ax, ay + 4.8 * s);
        cairo_line_to(cr, ax, ay - 4.4 * s);
        cairo_stroke(cr);
        cairo_move_to(cr, ax - 3.6 * s, ay - 0.8 * s);
        cairo_line_to(cr, ax, ay - 4.6 * s);
        cairo_line_to(cr, ax + 3.6 * s, ay - 0.8 * s);
        cairo_stroke(cr);
    } else {
        cairo_move_to(cr, ax, ay - 4.8 * s);
        cairo_line_to(cr, ax, ay + 2.0 * s);
        cairo_stroke(cr);
        cairo_move_to(cr, ax - 3.2 * s, ay - 1.1 * s);
        cairo_line_to(cr, ax, ay + 2.2 * s);
        cairo_line_to(cr, ax + 3.2 * s, ay - 1.1 * s);
        cairo_stroke(cr);
        cairo_move_to(cr, ax - 4.4 * s, ay + 5.0 * s);
        cairo_line_to(cr, ax + 4.4 * s, ay + 5.0 * s);
        cairo_stroke(cr);
    }

    if (isWidget || deskHov)
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
    else
        cairo_set_source_rgba(cr, 0.92, 0.94, 0.98, 0.94);
    cairo_move_to(cr, x0 + iconW + gap, ay + 4.2 * s);
    cairo_show_text(cr, label.c_str());

    // Right segment: crisp vector thumbtack (exact same geometry as uiWidgetLiftBtn)
    const bool   pinHov = hover == 2;
    const double px = (deskW + pinW * 0.5 - 1.0) * s, py = h * 0.5;
    cairo_save(cr);
    cairo_translate(cr, px, py);
    if (!pinned)
        cairo_rotate(cr, 0.58);
    if (pinned)
        cairo_set_source_rgba(cr, 0.62, 0.84, 1.0, 1.0);
    else
        cairo_set_source_rgba(cr, pinHov ? 1.0 : 0.84, pinHov ? 1.0 : 0.89, pinHov ? 1.0 : 0.96, pinHov ? 1.0 : 0.78);
    cairo_set_line_width(cr, 1.55 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    cairo_move_to(cr, -3.2 * s, -5.0 * s);
    cairo_line_to(cr, 3.2 * s, -5.0 * s);
    cairo_line_to(cr, 2.3 * s, -1.0 * s);
    cairo_line_to(cr, 4.4 * s, 1.4 * s);
    cairo_line_to(cr, -4.4 * s, 1.4 * s);
    cairo_line_to(cr, -2.3 * s, -1.0 * s);
    cairo_close_path(cr);
    if (pinned) {
        cairo_fill_preserve(cr);
        cairo_stroke(cr);
    } else {
        cairo_stroke(cr);
    }
    cairo_move_to(cr, 0.0, 1.5 * s);
    cairo_line_to(cr, 0.0, 6.0 * s);
    cairo_stroke(cr);
    cairo_restore(cr);

    auto tex = finish(cr, surf);
    m_panelTex.emplace(key, tex);
    return tex;
}

// origin: 0 surface (filled dot), 2 minimized (small box), 3 another workspace (its number); 1 is unused
SP<Render::ITexture> CManager::uiSwRow(const std::string& cls, const std::string& title, int origin, int ws, bool selected, double s) {
    const double rowW = (300 + (selected ? 8 : 0)) * s, rowH = 32 * s;
    const int    w = (int)std::ceil(rowW), h = (int)std::ceil(rowH);
    auto*        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*        cr   = cairo_create(surf);

    roundedRect(cr, 0.5, 0.5, w - 1, h - 1, 9 * s);
    if (selected) {
        cairo_set_source_rgba(cr, 0.13, 0.19, 0.33, 0.97);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.95);
        cairo_set_line_width(cr, 1.6 * s);
        cairo_stroke(cr);
    } else {
        cairo_set_source_rgba(cr, 0.06, 0.07, 0.10, 0.78);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.12);
        cairo_set_line_width(cr, 1 * s);
        cairo_stroke(cr);
    }

    // the origin badge at the right end of the row
    double badgeW = 0;
    {
        const double bh    = 17 * s;
        auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        auto*        pc    = cairo_create(probe);
        badgeW             = badgeWidth(pc, origin, ws, bh, s);
        cairo_destroy(pc);
        cairo_surface_destroy(probe);
        drawBadge(cr, w - 8 * s - badgeW, (h - bh) / 2.0, badgeW, bh, origin, ws, s);
    }

    const double textX = 14 * s, textMax = w - textX - 18 * s - badgeW;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13.5 * s);
    const std::string c = fitText(cr, cls.empty() ? "window" : cls, textMax * 0.42);
    cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, selected ? 1.0 : 0.82);
    cairo_move_to(cr, textX, h / 2.0 + 4.8 * s);
    cairo_show_text(cr, c.c_str());
    const double cw = textWidth(cr, c);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 12.5 * s);
    const double tx = textX + cw + 10 * s;
    const std::string t = fitText(cr, title, w - tx - 18 * s - badgeW);
    cairo_set_source_rgba(cr, 0.78, 0.82, 0.92, selected ? 0.95 : 0.62);
    cairo_move_to(cr, tx, h / 2.0 + 4.5 * s);
    cairo_show_text(cr, t.c_str());
    return finish(cr, surf);
}

// A small glass pill with one word, under a summoned window.
SP<Render::ITexture> CManager::uiCaption(const std::string& text, double s) {
    const std::string key = std::to_string((int)s) + "C" + text;
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();

    const double px = 13.5 * s, pad = 16 * s;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, px);
    const double tw = textWidth(pc, text);
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    const int w = (int)std::ceil(tw + pad * 2), h = (int)std::ceil(px * 2.3);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, h / 2.0, s, 0.88);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, px);
    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 1.0);
    cairo_move_to(cr, pad, h / 2.0 + px * 0.35);
    cairo_show_text(cr, text.c_str());
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// ---------------------------------------------------------------------------------------------
// The carousel switcher: the scrim, the tags, captions, thumbnail labels, the placard and the home outline.

// The dark layer between the desktop and the switcher: rgb(5,7,11), 0.62 in the middle, 0.80 in the corners.
// It is a smooth 3-stop radial vignette, so 128x96 linearly filtered on the GPU is visually identical to
// a quarter-res HiDPI surface while cutting CPU rasterization ~40x.
SP<Render::ITexture> CManager::uiScrim(double w, double h) {
    const int tw = 128, th = std::clamp((int)std::lround(128.0 * std::max(1.0, h) / std::max(1.0, w)), 48, 128);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
    auto*     cr   = cairo_create(surf);
    // an ellipse that follows the screen's shape: radius 1 is a corner, a side's middle is at 0.71
    cairo_translate(cr, tw / 2.0, th / 2.0);
    cairo_scale(cr, tw / 2.0 * M_SQRT2, th / 2.0 * M_SQRT2);
    auto* pat = cairo_pattern_create_radial(0, 0, 0, 0, 0, 1.0);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, 5 / 255.0, 7 / 255.0, 11 / 255.0, 0.62);
    cairo_pattern_add_color_stop_rgba(pat, 0.35, 5 / 255.0, 7 / 255.0, 11 / 255.0, 0.63);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, 5 / 255.0, 7 / 255.0, 11 / 255.0, 0.80);
    cairo_set_source(cr, pat);
    cairo_paint(cr);
    cairo_pattern_destroy(pat);
    return finish(cr, surf);
}

// "class - title" in a glass pill, with the origin badge under it ("Front", "Minimized", ...); `note` is a small extra line.
SP<Render::ITexture> CManager::uiCarCaption(const std::string& cls, const std::string& title, int origin, int ws, const std::string& note, double maxW, double s, bool badge) {
    const double px = 14.5 * s, npx = 11.5 * s, pad = 18 * s, bh = 18 * s;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, px);
    const std::string c  = cls.empty() ? "window" : cls;
    const double      cw = textWidth(pc, c);
    const double      dw = textWidth(pc, "  -  ");
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    const std::string t  = fitText(pc, title, std::max(60.0 * s, maxW - pad * 2 - cw - dw));
    const double      tw = textWidth(pc, t);
    cairo_set_font_size(pc, npx);
    const double noteW = note.empty() ? 0.0 : textWidth(pc, note) + 8 * s;
    const double badgeW = badge ? badgeWidth(pc, origin, ws, bh, s) : 0.0;
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    const int w = (int)std::ceil(std::max(cw + dw + tw, badgeW + noteW) + pad * 2), h = (int)std::ceil(px * 1.35 + (badge || !note.empty() ? px * 0.4 + bh : 0.0) + px * 0.6);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, 14 * s, s, 0.90);
    const double base = px * 1.35;
    double       x    = (w - (cw + dw + tw)) / 2;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, px);
    cairo_set_source_rgba(cr, 0.96, 0.97, 1.0, 1.0);
    cairo_move_to(cr, x, base);
    cairo_show_text(cr, c.c_str());
    x += cw;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_source_rgba(cr, 0.70, 0.76, 0.88, 0.8);
    cairo_move_to(cr, x, base);
    cairo_show_text(cr, "  -  ");
    x += dw;
    cairo_set_source_rgba(cr, 0.86, 0.90, 0.97, 0.98);
    cairo_move_to(cr, x, base);
    cairo_show_text(cr, t.c_str());
    // the origin badge, centred with its note
    const double by = base + px * 0.4;
    const double bx = (w - (badgeW + noteW)) / 2;
    if (badge)
        drawBadge(cr, bx, by, badgeW, bh, origin, ws, s);
    if (!note.empty()) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, npx);
        cairo_set_source_rgba(cr, 0.70, 0.76, 0.88, 0.85);
        cairo_move_to(cr, bx + badgeW + 8 * s, by + bh / 2 + npx * 0.34);
        cairo_show_text(cr, note.c_str());
    }
    return finish(cr, surf);
}

// Under a thumbnail: the app class and, faintly, the key that brings it to the middle ("⇧Tab" on the left, "Tab" on the right).
SP<Render::ITexture> CManager::uiThumbLabel(const std::string& cls, const std::string& hintIn, bool hintLeft, double s) {
    // the shift arrow is drawn, not typed: not every font has the glyph
    const bool        shiftArrow = hintIn.rfind("\u21E7", 0) == 0;
    const std::string hint       = shiftArrow ? hintIn.substr(std::string("\u21E7").size()) : hintIn;
    const double      px = 12.5 * s, hpx = 10.5 * s, pad = 11 * s, gap = 8 * s, arrow = shiftArrow ? 9 * s : 0;
    auto*        probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*        pc    = cairo_create(probe);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, px);
    const std::string c  = fitText(pc, cls.empty() ? "window" : cls, 150 * s);
    const double      cw = textWidth(pc, c);
    cairo_set_font_size(pc, hpx);
    const double hw = textWidth(pc, hint) + arrow;
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    const int w = (int)std::ceil(cw + hw + gap + pad * 2), h = (int)std::ceil(px * 2.1);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, h / 2.0, s, 0.72);
    auto put = [&](const std::string& t, double x, double size, bool bold, double r, double g, double b, double a) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, size);
        cairo_set_source_rgba(cr, r, g, b, a);
        cairo_move_to(cr, x, h / 2.0 + px * 0.34);
        cairo_show_text(cr, t.c_str());
    };
    auto putHint = [&](double x) {
        if (shiftArrow) {
            const double cy = h / 2.0, u = s;
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.65);
            cairo_set_line_width(cr, 1.2 * s);
            cairo_move_to(cr, x + 3.5 * u, cy - 5 * u);
            cairo_line_to(cr, x + 7 * u, cy - 1.2 * u);
            cairo_line_to(cr, x + 5 * u, cy - 1.2 * u);
            cairo_line_to(cr, x + 5 * u, cy + 4 * u);
            cairo_line_to(cr, x + 2 * u, cy + 4 * u);
            cairo_line_to(cr, x + 2 * u, cy - 1.2 * u);
            cairo_line_to(cr, x, cy - 1.2 * u);
            cairo_close_path(cr);
            cairo_stroke(cr);
        }
        put(hint, x + arrow, hpx, false, 0.62, 0.78, 1.0, 0.65);
    };
    if (hintLeft) {
        putHint(pad);
        put(c, pad + hw + gap, px, true, 0.95, 0.97, 1.0, 0.95);
    } else {
        put(c, pad, px, true, 0.95, 0.97, 1.0, 0.95);
        putHint(pad + cw + gap);
    }
    return finish(cr, surf);
}

// A window that cannot be drawn (hidden behind a fullscreen window): a card with its name.
SP<Render::ITexture> CManager::uiPlacard(const std::string& cls, const std::string& title, double aspect, double s) {
    const int w = (int)std::ceil(460 * s), h = (int)std::ceil(460 * s / std::clamp(aspect, 0.5, 3.0));
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    roundedRect(cr, 0.5, 0.5, w - 1, h - 1, 10 * s);
    cairo_set_source_rgba(cr, 0.10, 0.12, 0.17, 0.97);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.35);
    cairo_set_line_width(cr, 1.5 * s);
    cairo_stroke(cr);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 30 * s);
    const std::string c = fitText(cr, cls.empty() ? "window" : cls, w - 40 * s);
    cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, 1.0);
    cairo_move_to(cr, (w - textWidth(cr, c)) / 2, h / 2.0 - 4 * s);
    cairo_show_text(cr, c.c_str());
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 17 * s);
    const std::string t = fitText(cr, title, w - 48 * s);
    cairo_set_source_rgba(cr, 0.80, 0.85, 0.94, 0.95);
    cairo_move_to(cr, (w - textWidth(cr, t)) / 2, h / 2.0 + 26 * s);
    cairo_show_text(cr, t.c_str());
    cairo_set_font_size(cr, 12.5 * s);
    const std::string n = "behind the fullscreen window";
    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.7);
    cairo_move_to(cr, (w - textWidth(cr, n)) / 2, h - 18 * s);
    cairo_show_text(cr, n.c_str());
    return finish(cr, surf);
}

// Home of a window that lives on another workspace: a chevron with the workspace number at the screen edge it is on.
SP<Render::ITexture> CManager::uiChevron(bool left, int ws, double s, const SHlStyle& hl) {
    const std::string key = std::to_string((int)s) + "V" + (left ? "l" : "r") + std::to_string(ws) + std::to_string((int)(hl.r * 255)) + "," + std::to_string((int)(hl.g * 255)) + "," + std::to_string((int)(hl.b * 255));
    if (const auto it = m_ui.find(key); it != m_ui.end())
        return it->second;
    if (m_ui.size() > 256)
        m_ui.clear();
    const int w = (int)std::ceil(58 * s), h = (int)std::ceil(44 * s);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, 14 * s, s, 0.88);
    cairo_set_source_rgba(cr, hl.r, hl.g, hl.b, 1.0);
    cairo_set_line_width(cr, 2.4 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    const double cx = left ? 14 * s : w - 14 * s, d = left ? 1 : -1;
    cairo_move_to(cr, cx + d * 4 * s, h / 2.0 - 7 * s);
    cairo_line_to(cr, cx - d * 3 * s, h / 2.0);
    cairo_line_to(cr, cx + d * 4 * s, h / 2.0 + 7 * s);
    cairo_stroke(cr);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 18 * s);
    const std::string n = std::to_string(ws);
    cairo_move_to(cr, left ? w - 12 * s - textWidth(cr, n) : 12 * s, h / 2.0 + 6.4 * s);
    cairo_show_text(cr, n.c_str());
    auto tex = finish(cr, surf);
    m_ui.emplace(key, tex);
    return tex;
}

// ---------------------------------------------------------------------------------------------
// The settings panel: a tab bar of pages and, under it, one row per option. A row is a segmented control, or a stepper
// (previous, the value, next) when its list is long. One texture holds the whole panel and is cached by (scale, page,
// selected segments, hovered segment), so it is only drawn again when one of them changes.

namespace {
    constexpr double P_PAD = 11, P_HEAD = 20, P_TABS = 28, P_ROW = 28, P_TRACK = 22, P_FOOT = 33, P_SEGPAD = 8, P_CHIP = 16, P_LABEL = 76, P_ARROW = 24;
    constexpr double P_FONT = 11.5, P_HEADFONT = 11, P_FOOTFONT = 10, P_TABFONT = 10.5;
}

const SPanelGeo& CManager::uiPanelGeo(double s, int page) {
    const int key = (int)std::lround(s * 100) * 8 + page;
    if (const auto it = m_panelGeo.find(key); it != m_panelGeo.end())
        return it->second;
    auto*     probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    auto*     pc    = cairo_create(probe);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(pc, P_FONT * s);
    const double x0 = P_PAD + P_LABEL + P_CHIP + 12 + 2; // the track's left edge plus its 2 px inset
    // one width for every page, so the panel does not jump when the page changes
    double trackW = 0;
    for (const auto& pg : PANEL)
        for (int r = 0; r < pg.n; ++r) {
            const auto& def = pg.rows[r];
            if (def.step)
                continue;
            double x = 0;
            for (int i = 0; i < def.n; ++i)
                x += std::max(30.0, textWidth(pc, def.seg[i]) / s + 2 * P_SEGPAD);
            trackW = std::max(trackW, x);
        }
    cairo_set_font_size(pc, P_TABFONT * s);
    double tabsW = 0, tabText[PANEL_PAGES];
    for (int p = 0; p < PANEL_PAGES; ++p) {
        tabText[p] = textWidth(pc, PANEL[p].title) / s + 16;
        tabsW += tabText[p];
    }
    cairo_set_font_size(pc, P_FOOTFONT * s);
    cairo_select_font_face(pc, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    const double foot = textWidth(pc, "Alt + [ ] page   Alt + 1-7 a row   S B M D   +Shift: back") / s;
    cairo_destroy(pc);
    cairo_surface_destroy(probe);

    SPanelGeo g;
    g.w      = std::max({x0 + trackW + 2, tabsW + 2 * P_PAD, P_PAD + foot}) + P_PAD;
    g.trackH = P_TRACK;
    g.labelW = P_LABEL;
    g.chip   = P_CHIP;
    g.pad    = P_PAD;
    g.tabY   = P_PAD + P_HEAD;
    g.tabH   = 22;
    {
        const double extra = (g.w - 2 * P_PAD - tabsW) / PANEL_PAGES;
        double       x     = P_PAD;
        for (int p = 0; p < PANEL_PAGES; ++p) {
            g.tabX[p] = x;
            x += tabText[p] + extra;
        }
        g.tabX[PANEL_PAGES] = g.w - P_PAD;
    }
    const auto& pg = PANEL[page];
    for (int r = 0; r < pg.n; ++r) {
        const auto& def = pg.rows[r];
        auto&       rg  = g.row[r];
        rg.y            = P_PAD + P_HEAD + P_TABS + r * P_ROW + (P_ROW - P_TRACK) / 2;
        if (def.step) {
            rg.zones = 3;
            rg.x[0]  = x0;
            rg.x[1]  = x0 + P_ARROW;
            rg.x[2]  = x0 + trackW - P_ARROW;
            rg.x[3]  = x0 + trackW;
        } else {
            rg.zones = def.n;
            rg.x[0]  = x0;
        }
    }
    // segment widths need the font again
    {
        auto* pr = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        auto* c2 = cairo_create(pr);
        cairo_select_font_face(c2, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(c2, P_FONT * s);
        for (int r = 0; r < pg.n; ++r) {
            const auto& def = pg.rows[r];
            if (def.step)
                continue;
            auto&  rg = g.row[r];
            double x  = x0;
            for (int i = 0; i < def.n; ++i) {
                x += std::max(30.0, textWidth(c2, def.seg[i]) / s + 2 * P_SEGPAD);
                rg.x[i + 1] = x;
            }
        }
        cairo_destroy(c2);
        cairo_surface_destroy(pr);
    }
    g.h = P_PAD + P_HEAD + P_TABS + pg.n * P_ROW + P_FOOT + P_PAD - 8;
    return m_panelGeo.emplace(key, g).first->second;
}

SP<Render::ITexture> CManager::uiPanel(double s, int page, const std::array<int, 7>& sel, int hover, bool sticky) {
    std::string key = std::to_string((int)std::lround(s * 100)) + (sticky ? "Ps" : "P") + std::to_string(page) + ":";
    for (int v : sel)
        key += std::to_string(v) + ",";
    key += std::to_string(hover);
    if (const auto it = m_panelTex.find(key); it != m_panelTex.end())
        return it->second;
    if (m_panelTex.size() > 80)
        m_panelTex.clear();

    const SPanelGeo g = uiPanelGeo(s, page);
    const int       w = (int)std::ceil(g.w * s), h = (int)std::ceil(g.h * s);
    auto*           surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*           cr   = cairo_create(surf);
    glass(cr, w, h, 14 * s, s, 0.90);

    auto font = [&](double px, bool bold) {
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, px * s);
    };
    // header: a small title, page counter, and minimize (-) button
    font(P_HEADFONT, true);
    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 1.0);
    cairo_move_to(cr, P_PAD * s, (P_PAD + 9) * s);
    cairo_show_text(cr, "Vitro settings");
    {
        // minimize button at top-right of header (20 x 16 logical px)
        const double mx = g.w - P_PAD - 20, my = P_PAD - 2, mw = 20, mh = 16;
        const bool   mhov = hover == 2000;
        roundedRect(cr, mx * s, my * s, mw * s, mh * s, 5 * s);
        cairo_set_source_rgba(cr, 1, 1, 1, mhov ? 0.22 : 0.08);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, mhov ? 0.62 : 0.80, mhov ? 0.78 : 0.85, mhov ? 1.0 : 0.94, mhov ? 1.0 : 0.85);
        cairo_set_line_width(cr, 1.6 * s);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_move_to(cr, (mx + 5.5) * s, (my + mh / 2) * s);
        cairo_line_to(cr, (mx + mw - 5.5) * s, (my + mh / 2) * s);
        cairo_stroke(cr);

        const std::string pn = std::to_string(page + 1) + " / " + std::to_string(PANEL_PAGES);
        font(P_FOOTFONT, false);
        cairo_set_source_rgba(cr, 0.70, 0.76, 0.88, 0.8);
        cairo_move_to(cr, (mx - 8) * s - textWidth(cr, pn), (P_PAD + 9) * s);
        cairo_show_text(cr, pn.c_str());
    }

    // the tabs
    for (int p = 0; p < PANEL_PAGES; ++p) {
        const double tx0 = g.tabX[p], tx1 = g.tabX[p + 1] - 2;
        const bool   on = p == page, hov = hover == 1000 + p;
        if (on || hov) {
            roundedRect(cr, tx0 * s, g.tabY * s, (tx1 - tx0) * s, g.tabH * s, g.tabH / 2 * s);
            if (on)
                cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.92);
            else
                cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
            cairo_fill(cr);
        }
        font(P_TABFONT, on);
        if (on)
            cairo_set_source_rgba(cr, 0.05, 0.07, 0.11, 1.0);
        else
            cairo_set_source_rgba(cr, 0.88, 0.91, 0.97, hov ? 1.0 : 0.72);
        cairo_move_to(cr, (tx0 + tx1) / 2 * s - textWidth(cr, PANEL[p].title) / 2, (g.tabY + g.tabH / 2 + 3.8) * s);
        cairo_show_text(cr, PANEL[p].title);
    }

    const auto& pg = PANEL[page];
    for (int r = 0; r < pg.n; ++r) {
        const auto& def = pg.rows[r];
        const auto& rg  = g.row[r];
        const double cy = rg.y + P_TRACK / 2;
        // the label and the key that cycles the row: its letter, or its position
        font(P_FONT, false);
        cairo_set_source_rgba(cr, 0.84, 0.88, 0.95, 0.95);
        cairo_move_to(cr, P_PAD * s, (cy + 4.0) * s);
        cairo_show_text(cr, def.label);
        const double cx0 = P_PAD + P_LABEL;
        roundedRect(cr, cx0 * s, (cy - P_CHIP / 2) * s, P_CHIP * s, P_CHIP * s, 4 * s);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.07);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.5);
        cairo_set_line_width(cr, 1 * s);
        cairo_stroke(cr);
        font(10, true);
        const std::string kc = def.letter ? def.letter : std::to_string(r + 1);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 1.0);
        cairo_move_to(cr, (cx0 + P_CHIP / 2) * s - textWidth(cr, kc) / 2, (cy + 3.6) * s);
        cairo_show_text(cr, kc.c_str());

        // the track and its segments
        const double tx0 = rg.x[0] - 2, tx1 = rg.x[rg.zones] + 2;
        roundedRect(cr, tx0 * s, rg.y * s, (tx1 - tx0) * s, P_TRACK * s, P_TRACK / 2 * s);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.07);
        cairo_fill(cr);
        if (def.step) {
            for (int z : {0, 2}) {
                const bool hov = hover == r * 16 + z;
                const double ax = z == 0 ? (rg.x[0] + rg.x[1]) / 2 : (rg.x[2] + rg.x[3]) / 2;
                if (hov) {
                    roundedRect(cr, (z == 0 ? rg.x[0] : rg.x[2]) * s, (rg.y + 2) * s, P_ARROW * s, (P_TRACK - 4) * s, (P_TRACK - 4) / 2 * s);
                    cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
                    cairo_fill(cr);
                }
                cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hov ? 1.0 : 0.85);
                cairo_set_line_width(cr, 1.8 * s);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                const double d = z == 0 ? -1 : 1;
                cairo_move_to(cr, (ax - d * 2.5) * s, (cy - 4) * s);
                cairo_line_to(cr, (ax + d * 2.5) * s, cy * s);
                cairo_line_to(cr, (ax - d * 2.5) * s, (cy + 4) * s);
                cairo_stroke(cr);
            }
            const bool   hov = hover == r * 16 + 1;
            const double sx0 = rg.x[1], sx1 = rg.x[2];
            roundedRect(cr, sx0 * s, (rg.y + 2) * s, (sx1 - sx0) * s, (P_TRACK - 4) * s, (P_TRACK - 4) / 2 * s);
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hov ? 1.0 : 0.92);
            cairo_fill(cr);
            font(P_FONT, true);
            cairo_set_source_rgba(cr, 0.05, 0.07, 0.11, 1.0);
            const std::string label = sel[r] >= 0 ? def.seg[sel[r]] : "custom";
            cairo_move_to(cr, (sx0 + sx1) / 2 * s - textWidth(cr, label) / 2, (cy + 4.0) * s);
            cairo_show_text(cr, label.c_str());
            continue;
        }
        for (int i = 0; i < def.n; ++i) {
            const double sx0 = rg.x[i], sx1 = rg.x[i + 1];
            const bool   on = sel[r] == i, hov = hover == r * 16 + i;
            const double sh = P_TRACK - 4;
            if (on || hov) {
                roundedRect(cr, sx0 * s, (rg.y + 2) * s, (sx1 - sx0) * s, sh * s, sh / 2 * s);
                if (on)
                    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hov ? 1.0 : 0.92);
                else
                    cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
                cairo_fill(cr);
            }
            font(P_FONT, on);
            if (on)
                cairo_set_source_rgba(cr, 0.05, 0.07, 0.11, 1.0);
            else
                cairo_set_source_rgba(cr, 0.88, 0.91, 0.97, hov ? 1.0 : 0.82);
            cairo_move_to(cr, (sx0 + sx1) / 2 * s - textWidth(cr, def.seg[i]) / 2, (cy + 4.0) * s);
            cairo_show_text(cr, def.seg[i]);
        }
    }

    font(P_FOOTFONT, false);
    cairo_set_source_rgba(cr, 0.70, 0.76, 0.88, 0.75);
    cairo_move_to(cr, P_PAD * s, (g.h - P_PAD - 14) * s);
    cairo_show_text(cr, sticky ? "[ ] page   1-7 a row   S B M D   +Shift: back" : "Alt + [ ] page   Alt + 1-7 a row   S B M D   +Shift: back");
    cairo_move_to(cr, P_PAD * s, (g.h - P_PAD - 1) * s);
    cairo_show_text(cr, sticky ? "X: close the selected window   or click" : "Alt + X: close the selected window   or click");
    auto tex = finish(cr, surf);
    m_panelTex.emplace(key, tex);
    return tex;
}

// Compact settings gear button shown at top-right in both Switcher and Overview while the panel is minimized.
SP<Render::ITexture> CManager::uiPanelBtn(double s, bool hover) {
    const std::string key = std::to_string((int)std::lround(s * 100)) + (hover ? "Bh" : "B");
    if (const auto it = m_panelTex.find(key); it != m_panelTex.end())
        return it->second;
    const int w = (int)std::ceil(34 * s), h = (int)std::ceil(34 * s);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, 10 * s, s, hover ? 0.96 : 0.86);
    if (hover) {
        roundedRect(cr, 0.75 * s, 0.75 * s, w - 1.5 * s, h - 1.5 * s, 10 * s);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.75);
        cairo_set_line_width(cr, 1.2 * s);
        cairo_stroke(cr);
    }
    // Crisp vector gear icon (8 teeth + ring)
    const double cx = w * 0.5, cy = h * 0.5;
    cairo_set_source_rgba(cr, hover ? 0.62 : 0.84, hover ? 0.78 : 0.89, hover ? 1.0 : 0.96, hover ? 1.0 : 0.92);
    cairo_set_line_width(cr, 1.9 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    for (int i = 0; i < 8; ++i) {
        const double ang = i * (M_PI / 4.0);
        cairo_move_to(cr, cx + std::cos(ang) * 5.6 * s, cy + std::sin(ang) * 5.6 * s);
        cairo_line_to(cr, cx + std::cos(ang) * 8.4 * s, cy + std::sin(ang) * 8.4 * s);
        cairo_stroke(cr);
    }
    cairo_arc(cr, cx, cy, 5.2 * s, 0, 2 * M_PI);
    cairo_set_line_width(cr, 2.1 * s);
    cairo_stroke(cr);
    auto tex = finish(cr, surf);
    m_panelTex.emplace(key, tex);
    return tex;
}

// External floating toolbar shown outside a hovered desktop widget: [ ⋮⋮ | ↑ Lift | Pin ].
SP<Render::ITexture> CManager::uiWidgetLiftBtn(double s, int hover, bool pinned) {
    const std::string key = std::to_string((int)std::lround(s * 100)) + "WL3_" + std::to_string(hover) + (pinned ? "p" : "u");
    if (const auto it = m_panelTex.find(key); it != m_panelTex.end())
        return it->second;
    const double gripW = 28.0, liftW = 68.0, pinW = 34.0;
    const double liftX = gripW, pinX = gripW + liftW;
    const int    w = (int)std::ceil((gripW + liftW + pinW) * s), h = (int)std::ceil(26 * s);
    auto*        surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*        cr   = cairo_create(surf);
    glass(cr, w, h, h * 0.5, s, hover ? 0.95 : 0.88);

    // Clip interior segment highlights cleanly to the outer capsule
    cairo_save(cr);
    roundedRect(cr, 1.0 * s, 1.0 * s, w - 2.0 * s, h - 2.0 * s, (h * 0.5) - 1.0 * s);
    cairo_clip(cr);

    if (hover == 1) {
        cairo_rectangle(cr, 0, 0, gripW * s, h);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.22);
        cairo_fill(cr);
    } else if (hover == 2) {
        cairo_rectangle(cr, liftX * s, 0, liftW * s, h);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.20);
        cairo_fill(cr);
    }
    if (pinned || hover == 3) {
        cairo_rectangle(cr, pinX * s, 0, pinW * s, h);
        if (pinned)
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, hover == 3 ? 0.36 : 0.24);
        else
            cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.18);
        cairo_fill(cr);
    }
    cairo_restore(cr);

    // Outer accent rim when hovered
    if (hover != 0) {
        roundedRect(cr, 0.75 * s, 0.75 * s, w - 1.5 * s, h - 1.5 * s, h * 0.5);
        cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.78);
        cairo_set_line_width(cr, 1.25 * s);
        cairo_stroke(cr);
    }

    // Subtle vertical dividers between [ ⋮⋮ | ↑ Lift | Pin ]
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    cairo_set_line_width(cr, 1.0 * s);
    cairo_move_to(cr, liftX * s, 5.0 * s);
    cairo_line_to(cr, liftX * s, h - 5.0 * s);
    cairo_stroke(cr);
    cairo_move_to(cr, pinX * s, 5.0 * s);
    cairo_line_to(cr, pinX * s, h - 5.0 * s);
    cairo_stroke(cr);

    // Left segment: crisp 2x3 six-dot drag handle (⋮⋮)
    {
        const bool   gripHov = hover == 1;
        const double gx = (gripW * 0.5 + 1.0) * s, gy = h * 0.5;
        const double dx = 2.4 * s, dy = 3.5 * s, rad = 1.25 * s;
        cairo_set_source_rgba(cr, gripHov ? 0.62 : 0.84, gripHov ? 0.84 : 0.89, 1.0, gripHov ? 1.0 : 0.76);
        for (int row = -1; row <= 1; ++row) {
            for (int col = -1; col <= 1; col += 2) {
                cairo_arc(cr, gx + col * dx, gy + row * dy, rad, 0, 2 * M_PI);
                cairo_fill(cr);
            }
        }
    }

    // Middle segment: optically center vector upward-lift arrow + "Lift" label
    const bool liftHov = hover == 2;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12.2 * s);
    const double tw    = textWidth(cr, "Lift");
    const double iconW = 8.0 * s, gap = 6.0 * s;
    const double x0    = liftX * s + (liftW * s - (iconW + gap + tw)) * 0.5;
    const double ax    = x0 + iconW * 0.5, ay = h * 0.5;
    cairo_set_source_rgba(cr, liftHov ? 0.62 : 0.84, liftHov ? 0.84 : 0.90, 1.0, liftHov ? 1.0 : 0.94);
    cairo_set_line_width(cr, 1.8 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, ax, ay + 4.8 * s);
    cairo_line_to(cr, ax, ay - 4.4 * s);
    cairo_stroke(cr);
    cairo_move_to(cr, ax - 3.6 * s, ay - 0.8 * s);
    cairo_line_to(cr, ax, ay - 4.6 * s);
    cairo_line_to(cr, ax + 3.6 * s, ay - 0.8 * s);
    cairo_stroke(cr);

    cairo_set_source_rgba(cr, liftHov ? 1.0 : 0.92, liftHov ? 1.0 : 0.94, liftHov ? 1.0 : 0.98, liftHov ? 1.0 : 0.94);
    cairo_move_to(cr, x0 + iconW + gap, ay + 4.3 * s);
    cairo_show_text(cr, "Lift");

    // Right segment: crisp vector thumbtack (Pin)
    const bool   pinHov = hover == 3;
    const double px = (pinX + pinW * 0.5 - 1.0) * s, py = h * 0.5;
    cairo_save(cr);
    cairo_translate(cr, px, py);
    if (!pinned)
        cairo_rotate(cr, 0.58); // ~33 deg tilted when unpinned
    if (pinned)
        cairo_set_source_rgba(cr, 0.62, 0.84, 1.0, 1.0);
    else
        cairo_set_source_rgba(cr, pinHov ? 1.0 : 0.84, pinHov ? 1.0 : 0.89, pinHov ? 1.0 : 0.96, pinHov ? 1.0 : 0.78);
    cairo_set_line_width(cr, 1.55 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    // Thumbtack head + collar
    cairo_move_to(cr, -3.2 * s, -5.0 * s);
    cairo_line_to(cr, 3.2 * s, -5.0 * s);
    cairo_line_to(cr, 2.3 * s, -1.0 * s);
    cairo_line_to(cr, 4.4 * s, 1.4 * s);
    cairo_line_to(cr, -4.4 * s, 1.4 * s);
    cairo_line_to(cr, -2.3 * s, -1.0 * s);
    cairo_close_path(cr);
    if (pinned) {
        cairo_fill_preserve(cr);
        cairo_stroke(cr);
    } else {
        cairo_stroke(cr);
    }
    // Needle
    cairo_move_to(cr, 0.0, 1.5 * s);
    cairo_line_to(cr, 0.0, 6.0 * s);
    cairo_stroke(cr);
    cairo_restore(cr);

    auto tex = finish(cr, surf);
    m_panelTex.emplace(key, tex);
    return tex;
}

// Top-edge drop hint pill shown while dragging a window into the top edge in widget mode.
SP<Render::ITexture> CManager::uiTopHintPill(double s) {
    const std::string key = std::to_string((int)std::lround(s * 100)) + "TH";
    if (const auto it = m_panelTex.find(key); it != m_panelTex.end())
        return it->second;
    const int w = (int)std::ceil(156 * s), h = (int)std::ceil(28 * s);
    auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*     cr   = cairo_create(surf);
    glass(cr, w, h, h * 0.5, s, 0.92);
    roundedRect(cr, 0.75 * s, 0.75 * s, w - 1.5 * s, h - 1.5 * s, h * 0.5);
    cairo_set_source_rgba(cr, 0.62, 0.78, 1.0, 0.68);
    cairo_set_line_width(cr, 1.2 * s);
    cairo_stroke(cr);

    // Optically center downward-sink arrow + "Desktop widget" inside the pill
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12.4 * s);
    const double tw    = textWidth(cr, "Desktop widget");
    const double iconW = 10.0 * s, gap = 7.0 * s;
    const double x0    = (w - (iconW + gap + tw)) * 0.5;
    const double ax    = x0 + iconW * 0.5, ay = h * 0.5;
    cairo_set_source_rgba(cr, 0.62, 0.82, 1.0, 1.0);
    cairo_set_line_width(cr, 1.7 * s);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, ax, ay - 5.2 * s);
    cairo_line_to(cr, ax, ay + 2.8 * s);
    cairo_stroke(cr);
    cairo_move_to(cr, ax - 3.4 * s, ay - 0.6 * s);
    cairo_line_to(cr, ax, ay + 3.0 * s);
    cairo_line_to(cr, ax + 3.4 * s, ay - 0.6 * s);
    cairo_stroke(cr);
    cairo_move_to(cr, ax - 4.8 * s, ay + 5.6 * s);
    cairo_line_to(cr, ax + 4.8 * s, ay + 5.6 * s);
    cairo_stroke(cr);

    cairo_set_source_rgba(cr, 0.94, 0.96, 1.0, 0.98);
    cairo_move_to(cr, x0 + iconW + gap, ay + 4.3 * s);
    cairo_show_text(cr, "Desktop widget");

    auto tex = finish(cr, surf);
    m_panelTex.emplace(key, tex);
    return tex;
}
