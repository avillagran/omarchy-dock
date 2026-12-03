#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <cairo/cairo.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

using namespace vitro;

// Minimize into the box.
//
// The bar is the top of a box and the gap between it and the windows (gaps_out) is its front. Minimized
// windows live ONLY there: a row of small items hanging from the bar's bottom edge, in one of three styles
// (box_style): slats (a leaning strip of the live window), slips (the bottom edge of the window peeking out
// from behind the bar) and beads (an icon on a rail). The window keeps running at its saved place (floating,
// no_focus, so input passes through), only its drawing is displaced, like a parked window. Hovering an item
// peeks at it; a click brings the window back (see input.cpp), re-tiling it if it was tiled.
// docs/design/box-styles.md has the numbers.

namespace {
    double cfgF(const SP<Config::Values::CFloatValue>& v, double fallback) {
        return v ? v->value() : fallback;
    }

    CBox positionOf(const PHLWINDOW& w) {
        if (const auto t = w->layoutTarget())
            return t->position();
        return w->logicalBox().value_or(w->getFullWindowBoundingBox());
    }

    void placeAt(const PHLWINDOW& w, const CBox& b) {
        const auto t = w->layoutTarget();
        if (!t)
            return;
        t->setPositionGlobal(b, Layout::TARGET_UPDATE_NO_CLIENT_CONFIGURE);
        t->warpPositionSize();
    }

    PHLMONITOR monitorAt(const Vec2& p) {
        for (auto& m : State::monitorState()->monitors()) {
            if (m && CBox{m->m_position.x, m->m_position.y, m->m_size.x, m->m_size.y}.containsPoint(Vector2D{p.x, p.y}))
                return m;
        }
        return nullptr;
    }

    constexpr double PEEK_PITCH    = 10.0;  // degrees
    constexpr double INTENT_MS     = 120;   // the pointer must rest on an item this long before it peeks
    constexpr double LEAVE_MS      = 80;    // and must have left it this long before the peek folds away
    constexpr double PEEK_IN_MS    = 160;
    constexpr double PEEK_OUT_MS   = 140;
    constexpr double ROW_FADE_MS   = 120;
    constexpr double DROP_SPLIT    = 0.43;  // of the drop animation: shrink towards the slot, then fold up against the bar
    constexpr int    FAN_MAX       = 5;
    constexpr double PIP_W = 24, PIP_H = 3, PIP_GAP = 4;
    constexpr double COS84 = 0.10452846326765347, COS55 = 0.573576436351046;

    struct SGaps {
        double top = 10, right = 10, bottom = 10, left = 10;
    };

    // general:gaps_out, whatever form it was given in.
    SGaps gapsOut() {
        SGaps                                               out;
        static CConfigValue<Config::IComplexConfigValue> P("general:gaps_out");
        if (P.good()) {
            if (auto* d = P.ptr(); d && d->getDataType() == Config::CVD_TYPE_CSS_VALUE) {
                const auto* c = static_cast<Config::CCssGapData*>(d);
                out           = {(double)c->m_top, (double)c->m_right, (double)c->m_bottom, (double)c->m_left};
            }
        }
        return out;
    }

    EBoxStyle styleOf() {
        const std::string v = effBoxStyle();
        if (v == "slips")
            return EBoxStyle::Slips;
        if (v == "beads")
            return EBoxStyle::Beads;
        return EBoxStyle::Slats;
    }

    struct SBoxGeo {
        EBoxStyle style = EBoxStyle::Slats;
        bool      pip   = false;
        double    barBottom = 0, g = 10, h = 7, ih = 7, wDef = 72, sp = 4, x0 = 0, x1 = 0;
        double    monX = 0, monY = 0, monW = 0, monH = 0, peekW = 320, chipW = 30;
    };

    SBoxGeo geoFor(const PHLMONITOR& mon) {
        SBoxGeo     o;
        const auto  gaps = gapsOut();
        const auto& r    = mon->m_reservedArea;
        o.style          = styleOf();
        o.monX = mon->m_position.x, o.monY = mon->m_position.y, o.monW = mon->m_size.x, o.monH = mon->m_size.y;
        o.barBottom = o.monY + std::max(0.0, r.top());
        o.g         = std::max(0.0, gaps.top);
        o.pip       = o.g < 6;
        o.h         = std::max(3.0, std::round(0.7 * o.g));
        o.ih        = std::min(o.h, 16.0);
        const double bw = g_config.boxWidth ? (double)g_config.boxWidth->value() : 0;
        o.wDef      = bw > 0 ? bw : std::clamp(6 * o.g, 72.0, 140.0);
        o.sp        = std::max(2.0, 0.4 * o.g);
        o.x0        = o.monX + r.left() + gaps.left;
        o.x1        = o.monX + o.monW - r.right() - gaps.right;
        const double pw = optNum("box_peek_width");
        o.peekW     = pw > 0 ? pw : std::min(0.22 * o.monW, 320.0);
        o.chipW     = std::max(26.0, o.h * 3.5);
        return o;
    }

    struct SShape {
        double s, theta;
    };

    // How a window W x H looks as a slat of width `w` and height `h`: the scale and the pitch about its top
    // edge that make its projected height exactly h (within 55 and 84 degrees).
    SShape slatShape(double W, double H, double w, double h) {
        W        = std::max(1.0, W);
        H        = std::max(1.0, H);
        double s = w / W;
        double c = h / (s * H);
        if (c > COS55 || c < COS84) {
            c = std::clamp(c, COS84, COS55);
            s = h / (H * c);
        }
        if (s * W < 2 * h) { // a portrait window: never narrower than two strip heights
            s = 2 * h / W;
            c = std::clamp(h / (s * H), 0.02, 1.0);
        }
        return {s, std::acos(c) / DEG};
    }

    // ---- palette ------------------------------------------------------------------------------

    std::string lower(std::string s) {
        for (auto& c : s)
            c = (char)std::tolower((unsigned char)c);
        return s;
    }

    bool parseHex(const std::string& v, CHyprColor& out) {
        size_t i = v.find('#');
        if (i == std::string::npos || v.size() < i + 7)
            return false;
        auto h = [&](size_t k) { return std::stoi(v.substr(i + 1 + k, 2), nullptr, 16) / 255.0; };
        try {
            out = CHyprColor(h(0), h(2), h(4), 1.0);
        } catch (...) {
            return false;
        }
        return true;
    }

    // The background of the Omarchy theme in use, when it can be found.
    bool themeColour(const char* key, CHyprColor& out) {
        const char* home = getenv("HOME");
        if (!home)
            return false;
        std::string name;
        {
            std::ifstream f(std::string(home) + "/.config/omarchy/theme.json");
            std::string   all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            const auto    k = all.find("\"theme\"");
            if (k != std::string::npos) {
                const auto a = all.find('"', all.find(':', k) + 1);
                const auto b = a == std::string::npos ? a : all.find('"', a + 1);
                if (b != std::string::npos)
                    name = all.substr(a + 1, b - a - 1);
            }
        }
        for (auto& c : name)
            if (c == ' ' || c == '_')
                c = '-';
        name = lower(name);
        std::vector<std::string> files;
        if (!name.empty()) {
            files.push_back(std::string(home) + "/.config/omarchy/themes/" + name + "/colors.toml");
            files.push_back("/usr/share/omarchy/themes/" + name + "/colors.toml");
        }
        files.push_back(std::string(home) + "/.config/omarchy/current/theme/colors.toml");
        for (const auto& path : files) {
            std::ifstream f(path);
            std::string   line;
            while (f && std::getline(f, line))
                if (line.rfind(key, 0) == 0 && parseHex(line, out))
                    return true;
        }
        return false;
    }
}

SBoxPalette vitro::boxPalette() {
    static SBoxPalette cache;
    static auto        at = Clock::time_point{};
    const auto         now = Clock::now();
    if (at != Clock::time_point{} && now - at < std::chrono::seconds(2))
        return cache;
    at = now;

    SBoxPalette p;
    p.accent = CHyprColor(0.47, 0.64, 1.0, 1.0);
    p.bg     = CHyprColor(0.07, 0.08, 0.11, 1.0);
    static CConfigValue<Config::IComplexConfigValue> A("general:col.active_border");
    if (A.good()) {
        if (auto* d = A.ptr(); d && d->getDataType() == Config::CVD_TYPE_GRADIENT) {
            const auto* g = static_cast<Config::CGradientValueData*>(d);
            if (!g->m_colors.empty()) {
                p.accent   = g->m_colors.front();
                p.accent.a = 1.0;
            }
        }
    }
    themeColour("background", p.bg);
    p.fg = CHyprColor(0.93, 0.95, 0.98, 1.0);
    themeColour("foreground", p.fg);
    cache = p;
    return p;
}

double CManager::boxEdgeY(const PHLMONITOR& mon) const {
    return mon->m_position.y + std::max(0.0, mon->m_reservedArea.top());
}

// Where a drop counts as "at the bar": inside its reserved area, or the top few pixels when it reserves none.
double CManager::boxZoneBottom(const PHLMONITOR& mon) const {
    const double top = std::max(0.0, mon->m_reservedArea.top());
    return mon->m_position.y + (top > 1 ? top : 12.0);
}

bool CManager::boxNeeded() const {
    if (boxHint.on || boxHint.a.running || boxHint.a.v > 0.001)
        return true;
    for (auto& [k, s] : m_states)
        if (s->boxed || s->boxA.running || s->boxA.v > 0.001)
            return true;
    return false;
}

bool CManager::boxEligible(const PHLWINDOW& w) const {
    if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || w->onSpecialWorkspace() || Fullscreen::controller()->isFullscreen(w))
        return false;
    const auto* s = const_cast<CManager*>(this)->find(w);
    return !(s && (s->widget || s->dead));
}

bool CManager::boxActive(const SState& s) const {
    return s.boxA.v > 0.0 && s.boxSlot.valid && s.swKind != 2;
}

// ---------------------------------------------------------------------------------------------
// Layout: every (monitor, workspace) has one row, from the left of the work area in minimize order.

namespace {
    struct SEntry {
        SState* s = nullptr; // null for the window being dragged (the ghost)
        double  W = 1, H = 1;
        double  w = 0;       // strip width
        double  slot = 0;
    };

    double stripWidth(const SBoxGeo& G, const SEntry& e, double k) {
        const double target = std::max(3 * G.h, G.wDef * k);
        if (G.style == EBoxStyle::Slats)
            return slatShape(e.W, e.H, target, G.h).s * e.W;
        return target;
    }

    double slotWidth(const SBoxGeo& G, double strip) {
        if (G.pip)
            return PIP_W;
        switch (G.style) {
            case EBoxStyle::Slats: return G.ih + strip - 2;
            case EBoxStyle::Slips: return strip;
            default: return std::clamp(G.g - 4, 4.0, 14.0) + 6;
        }
    }

    double rowWidth(const SBoxGeo& G, std::vector<SEntry>& es, size_t n, double k) {
        double total = 0;
        for (size_t i = 0; i < n; ++i) {
            es[i].w    = stripWidth(G, es[i], k);
            es[i].slot = slotWidth(G, es[i].w);
            total += es[i].slot + (i ? G.sp : 0);
        }
        return total;
    }
}

void CManager::layoutAllBoxes() {
    m_boxChips.clear();

    struct SGroup {
        PHLMONITOR         mon;
        PHLWORKSPACE       ws;
        std::vector<SEntry> es;
    };
    std::vector<SGroup> groups;
    auto                groupOf = [&](const PHLMONITOR& mon, const PHLWORKSPACE& ws) -> SGroup& {
        for (auto& g : groups)
            if (g.mon == mon && g.ws == ws)
                return g;
        groups.push_back({mon, ws, {}});
        return groups.back();
    };

    for (auto& [k, sp] : m_states) {
        const auto w = sp->window.lock();
        if (!w || !sp->boxed || sp->dead || !w->m_workspace)
            continue;
        const auto mon = w->m_monitor.lock();
        if (!mon)
            continue;
        const CBox b = w->getFullWindowBoundingBox();
        groupOf(mon, w->m_workspace).es.push_back({sp.get(), b.w, b.h});
    }
    if (m_boxVirtual.on) {
        const auto mon = m_boxVirtual.mon.lock();
        const auto ws  = m_boxVirtual.ws.lock();
        if (mon && ws)
            groupOf(mon, ws).es.push_back({nullptr, m_boxVirtual.W, m_boxVirtual.H});
    }

    bool ghostPlaced = false;
    for (auto& grp : groups) {
        auto& es = grp.es;
        std::stable_sort(es.begin(), es.end(), [](const SEntry& a, const SEntry& b) {
            const uint64_t sa = a.s ? a.s->boxSeq : ~0ull, sb = b.s ? b.s->boxSeq : ~0ull; // the ghost goes last
            return sa < sb;
        });
        const SBoxGeo G     = geoFor(grp.mon);
        const double  avail = G.x1 - G.x0;
        const size_t  n     = es.size();
        if (!n)
            continue;

        size_t vis = n;
        double k   = 1.0;
        if (rowWidth(G, es, n, 1.0) > avail) {
            const double kMin = std::min(1.0, 3 * G.h / G.wDef);
            if (!G.pip && G.style != EBoxStyle::Beads && rowWidth(G, es, n, kMin) <= avail) {
                double lo = kMin, hi = 1.0; // the widest k that fits
                for (int i = 0; i < 24; ++i) {
                    const double mid = (lo + hi) / 2;
                    (rowWidth(G, es, n, mid) <= avail ? lo : hi) = mid;
                }
                k = lo;
            } else {
                k = (G.pip || G.style == EBoxStyle::Beads) ? 1.0 : kMin;
                rowWidth(G, es, n, k);
                // as many as fit before a "+N" chip
                double used = 0;
                vis         = 0;
                for (size_t i = 0; i < n; ++i) {
                    const double next = used + (i ? G.sp : 0) + es[i].slot;
                    if (next + G.sp + G.chipW > avail && i > 0)
                        break;
                    used = next;
                    vis  = i + 1;
                }
                vis = std::max<size_t>(1, std::min(vis, n - 1));
            }
        }
        rowWidth(G, es, n, k);

        // ---- positions
        double cursor = G.x0;
        for (size_t i = 0; i < n; ++i) {
            auto& e = es[i];
            SBoxSlot sl;
            sl.style = G.style, sl.pip = G.pip, sl.valid = true, sl.hidden = i >= vis;
            sl.barBottom = G.barBottom, sl.g = G.g, sl.h = G.h, sl.ih = G.style == EBoxStyle::Beads ? std::clamp(G.g - 4, 4.0, 14.0) : G.ih;
            sl.monX = G.monX, sl.monW = G.monW, sl.monH = G.monH;
            sl.w = e.w;
            if (!sl.hidden) {
                sl.left  = cursor;
                sl.slotW = e.slot;
                cursor += e.slot + G.sp;
                switch (G.style) {
                    case EBoxStyle::Slats:
                        sl.stripLeft = sl.left + G.ih - 2;
                        sl.top       = G.barBottom + 1;
                        break;
                    case EBoxStyle::Slips:
                        sl.stripLeft = sl.left;
                        sl.top       = G.barBottom;
                        break;
                    default:
                        sl.stripLeft = sl.left;
                        sl.top       = G.barBottom + 1;
                }
                sl.cx = G.pip || G.style == EBoxStyle::Beads ? sl.left + e.slot / 2 : sl.stripLeft + e.w / 2;
                if (G.pip || G.style == EBoxStyle::Beads)
                    sl.cx = sl.left + e.slot / 2;
            }
            sl.peekW = G.peekW;
            if (G.style == EBoxStyle::Slips && !G.pip)
                sl.peekTop = G.barBottom + 3;
            else if (G.style == EBoxStyle::Beads || G.pip)
                sl.peekTop = G.barBottom + G.h + 4;
            else
                sl.peekTop = G.barBottom + 1;
            sl.peekCx = sl.cx;
            if (e.s) {
                e.s->boxSlot = sl;
            } else {
                // the ghost: where the dragged window would hang
                ghostPlaced = true;
                CBox ghost;
                switch (G.style) {
                    case EBoxStyle::Slips: ghost = {sl.left, G.barBottom, sl.slotW, G.h}; break;
                    case EBoxStyle::Beads: ghost = {sl.left, G.barBottom + 1, sl.slotW, std::max(G.h, 4.0)}; break;
                    default: ghost = {sl.left, G.barBottom + 1, sl.slotW, G.h};
                }
                if (G.pip)
                    ghost = {sl.left, G.barBottom - PIP_H, PIP_W, PIP_H};
                boxHint.slot = ghost;
                boxHint.mon  = grp.mon;
            }
        }

        // ---- the "+N" chip and the fan of hidden items
        double rowEnd = cursor - (vis ? G.sp : 0);
        if (vis < n) {
            SBoxChip chip;
            chip.mon  = grp.mon;
            chip.ws   = grp.ws.get();
            chip.left = cursor;
            chip.w    = G.chipW;
            chip.top  = G.barBottom + 1;
            chip.h    = std::max(G.h, 5.0);
            chip.n    = (int)(n - vis);
            m_boxChips.push_back(chip);
            rowEnd = cursor + G.chipW;

            const int    nf   = std::min<int>(FAN_MAX, (int)(n - vis));
            const double fanW = std::max(40.0, std::min({G.peekW, 200.0, (G.monW - 12 - (nf - 1) * 8) / nf}));
            const double tot  = nf * fanW + (nf - 1) * 8;
            double       left = std::clamp(chip.left + chip.w / 2 - tot / 2, G.monX + 6, std::max(G.monX + 6, G.monX + G.monW - 6 - tot));
            for (size_t i = vis; i < n; ++i) {
                if (!es[i].s)
                    continue;
                auto&     sl = es[i].s->boxSlot;
                const int j  = (int)(i - vis);
                sl.cx        = chip.left + chip.w / 2;
                sl.left      = chip.left;
                sl.peekW     = fanW;
                sl.peekTop   = G.barBottom + 3;
                sl.peekCx    = j < nf ? left + fanW / 2 + j * (fanW + 8) : -1e5;
            }
        }
        boxHint.x0 = G.x0, boxHint.x1 = rowEnd;

        // ---- the glide: items move with a spring, the first placement does not
        for (auto& e : es) {
            if (!e.s)
                continue;
            auto& s = *e.s;
            s.boxSx.target = s.boxSlot.left;
            if (!s.boxPlaced) {
                s.boxSx.v   = s.boxSlot.left;
                s.boxSx.vel = 0;
                s.boxPlaced = true;
            }
        }
    }
    (void)ghostPlaced;
}

// ---------------------------------------------------------------------------------------------
// The pose of an item

CManager::SBoxEval CManager::boxEval(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const {
    SBoxEval          e;
    const SBoxSlot&   sl  = s.boxSlot;
    const double      W   = std::max(1.0, box.w), H = std::max(1.0, box.h);
    const Vec2        own{box.x + box.w / 2, box.y + box.h / 2};
    const Camera      mc  = cameraFor(mon, shift);
    const double      b   = s.boxA.v;
    const double      dx  = s.boxPlaced ? s.boxSx.v - sl.left : 0.0;

    // The drop plays as a shrink towards the slot at the peek pose, then a fold up against the bar.
    double pf, mix;
    if (s.boxed) {
        pf  = std::min(1.0, b / DROP_SPLIT);
        mix = std::max(s.boxHover.v, 1.0 - std::clamp((b - DROP_SPLIT) / (1.0 - DROP_SPLIT), 0.0, 1.0));
    } else {
        pf  = b;
        mix = s.boxHover.v;
    }
    mix = std::clamp(mix, 0.0, 1.0);

    struct SP_ {
        double cx, top, s, th;
    } rest, peek;
    const bool surface = !sl.pip && sl.style != EBoxStyle::Beads && !sl.hidden;
    const double cx0   = sl.cx + dx;
    if (surface && sl.style == EBoxStyle::Slats) {
        const SShape sh = slatShape(W, H, sl.w, sl.h);
        rest            = {cx0, sl.top, sh.s, sh.theta};
    } else if (surface) { // slips: flat, slid up under the bar so only the bottom h shows
        const double sc = sl.w / W;
        rest            = {cx0, sl.barBottom + sl.h - sc * H, sc, 0};
    } else { // a point of the row: beads, tabs, the "+N" fan
        const double sc = std::max(0.004, sl.ih / W);
        rest            = {cx0, sl.barBottom + sl.g / 2 - sc * H / 2, sc, 0};
    }
    {
        double sp = sl.peekW / W;
        sp        = std::min(sp, 0.42 * sl.monH / (H * std::cos(PEEK_PITCH * DEG)));
        const double pw = sp * W;
        const double cx = std::clamp(sl.peekCx + (sl.hidden ? 0 : dx), sl.monX + 6 + pw / 2, std::max(sl.monX + 6 + pw / 2, sl.monX + sl.monW - 6 - pw / 2));
        const bool   flat = surface && sl.style == EBoxStyle::Slips;
        peek              = {cx, sl.peekTop, sp, flat ? 0.0 : PEEK_PITCH};
    }

    const SP_ cur{lerp(rest.cx, peek.cx, mix), lerp(rest.top, peek.top, mix), lerp(rest.s, peek.s, mix), lerp(rest.th, peek.th, mix)};
    const double dist = std::max(150.0, 10 * cur.s * H);
    const double cth  = std::cos(cur.th * DEG);

    const Vec2 origin = s.boxed ? Vec2{s.boxOrigin.x + shift.x, s.boxOrigin.y + shift.y} : own;
    e.pose.centre     = {lerp(origin.x, cur.cx + shift.x, pf), lerp(origin.y, cur.top + cur.s * H / 2 * cth + shift.y, pf)};
    e.pose.scale      = lerp(1.0, cur.s, pf);
    e.pose.pitch      = lerp(0.0, cur.th, pf);
    e.cam.vanish      = {lerp(mc.vanish.x, cur.cx + shift.x, pf), lerp(mc.vanish.y, cur.top + shift.y, pf)};
    e.cam.dist        = lerp(mc.dist, dist, pf);

    const double restA = surface ? 1.0 : 0.0;
    double       a     = lerp(1.0, lerp(restA, 1.0, mix), pf);
    a *= lerp(1.0, s.boxRow.v, pf);
    e.pose.alpha = a;
    e.mix        = mix;
    e.pf         = pf;
    e.fog        = (surface && sl.style == EBoxStyle::Slats) ? (1.0 - mix) * pf : 0.0;
    return e;
}

Camera CManager::cameraOf(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const {
    const Camera mc = cameraFor(mon, shift);
    if (s.boxA.v <= 0.0 || !s.boxSlot.valid || s.swKind == 2)
        return mc;
    Camera c = boxEval(s, box, shift, mon).cam;
    const double k = s.ovItem ? ov.p.v : 0.0;
    if (k > 0.0) {
        c.vanish = {lerp(c.vanish.x, mc.vanish.x, k), lerp(c.vanish.y, mc.vanish.y, k)};
        c.dist   = lerp(c.dist, mc.dist, k);
    }
    return c;
}

// Where the switcher lifts a minimized window from: the item as it is drawn, flat.
Pose CManager::boxStartPose(const SState& s, const PHLWINDOW& w) const {
    Pose p;
    const auto mon = w->m_monitor.lock();
    if (!mon)
        return p;
    const CBox box = w->getFullWindowBoundingBox();
    const auto e   = boxEval(s, box, {}, mon); // not poseFor: the switcher has already taken the pose over
    const Quad q   = projectQuad(e.pose, e.cam, box.w, box.h);
    p.centre       = {(q.minX + q.maxX) / 2, (q.minY + q.maxY) / 2};
    p.scale        = std::max(0.01, (q.maxX - q.minX) / std::max(1.0, box.w));
    p.pitch        = 0;
    p.alpha        = s.boxSlot.valid && (s.boxSlot.pip || s.boxSlot.style == EBoxStyle::Beads) ? 0.0 : 1.0;
    return p;
}

// How much room the transformer's work buffer needs around the item's quad for what is drawn with it.
double CManager::boxMargin(const SState& s, double* bottom) const {
    const bool peeky = s.boxHover.v > 0.001 || s.boxHover.running || s.boxA.running || (s.boxed && s.boxA.v < 1.0);
    if (bottom)
        *bottom = peeky ? 40 : 3;
    return peeky ? 16 : 3;
}

// ---------------------------------------------------------------------------------------------

void CManager::minimize(PHLWINDOW w, std::optional<CBox> saved) {
    if (!w || !boxEligible(w))
        return;
    const auto mon = w->m_monitor.lock();
    if (!mon)
        return;

    auto& s = ensure(w);
    if (s.boxed)
        return;
    if (s.parked) {
        s.parked = false;
        s.park.set(0, 0, true);
    }

    const CBox shown = w->getFullWindowBoundingBox(); // where it is drawn right now: the animation starts here
    s.boxOrigin      = {shown.x + shown.w / 2, shown.y + shown.h / 2};

    // A tiled window is floated while it is a card so its neighbours close the gap; it is re-tiled on return.
    const CBox here = positionOf(w);
    if (!w->isFloating()) {
        (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, w);
        placeAt(w, saved.value_or(here));
        s.floatedByBox = true;
    } else if (saved) {
        placeAt(w, *saved); // back to where it was before the drag took hold of it
    }
    if (w->isFloating())
        (void)Config::Actions::alterZOrder("top", w);

    s.boxed     = true;
    s.boxSeq    = ++m_seq;
    s.boxPlaced = false;
    s.boxHover  = {};
    s.boxRow    = {};
    s.boxRow.v = s.boxRow.to = 1.0;
    s.boxSlot   = {};
    m_boxVirtual.on = false;
    layoutAllBoxes();

    // the focus moves on to the window used most recently before this one
    PHLWINDOW next;
    uint64_t  best = 0;
    for (const auto& o : Desktop::windowState()->windows()) {
        if (!o || o == w || !o->mapped() || o->isHidden() || o->m_workspace != w->m_workspace)
            continue;
        const auto* os = find(o);
        if (os && (os->boxed || os->widget))
            continue;
        if (const uint64_t r = recencyOf(o.get()); r >= best) {
            best = r;
            next = o;
        }
    }
    if (next && Desktop::focusState()->window() == w)
        Desktop::focusState()->fullWindowFocus(next, Desktop::FOCUS_REASON_CLICK);

    s.boxA.set(1.0, durationMs() * slowmo(), !animationsOn());
    kick(s);
}

void CManager::unminimize(PHLWINDOW w, bool instant) {
    auto* s = find(w);
    if (!s || !s->boxed)
        return;

    s->boxed = false;
    if (m_boxPeek == s->key)
        m_boxPeek = nullptr;
    s->boxA.set(0.0, durationMs() * slowmo(), instant || !animationsOn());
    if (s->floatedByBox) {
        s->floatedByBox = false;
        if (w->isFloating())
            (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_DISABLE, w);
    } else if (w->isFloating()) {
        (void)Config::Actions::alterZOrder("top", w);
    }
    layoutAllBoxes(); // the others close the gap
    kick(*s);
}

void CManager::toggleMinimize(PHLWINDOW w) {
    if (!w)
        return;
    const auto* s = find(w);
    if (s && s->boxed) {
        unminimize(w);
        Desktop::focusState()->fullWindowFocus(w, Desktop::FOCUS_REASON_CLICK);
        raiseWindow(w);
    } else
        minimize(w);
}

// Called every tick with the window in a move drag (or null). Shows the hint while the pointer is at the bar
// and sends the window to the desktop background (or minimizes it) when the drag ends there.
void CManager::boxTrack(const PHLWINDOW& hand, bool draggingTiled) {
    const auto p = g_pInputManager->getMouseCoordsInternal();
    const Vec2 pt{p.x, p.y};
    const auto mon = monitorAt(pt);
    const bool inZone = mon && pt.y < boxZoneBottom(mon);
    const bool asWidget = effTopEdgeWidget();

    if (hand) {
        if (m_handKey != hand.get()) {
            ensure(hand);
            m_handKey      = hand.get();
            m_handFloating = hand->isFloating() && !draggingTiled;
            // the box the window had before the drag moved it (a few pixels at most are already gone)
            m_handStart = positionOf(hand);
        }

        const bool want = inZone && boxEligible(hand);
        if (want) {
            const auto hm = hand->m_monitor.lock();
            if (hm == mon) {
                boxHint.widgetMode = asWidget;
                boxHint.mon        = hm;
                boxHint.edgeY      = boxEdgeY(hm);
                if (asWidget) {
                    if (m_boxVirtual.on) {
                        m_boxVirtual.on = false;
                        layoutAllBoxes();
                    }
                    const double cx = hm->m_position.x + hm->m_size.x * 0.5;
                    boxHint.x0   = cx - 120;
                    boxHint.x1   = cx + 120;
                    boxHint.slot = m_handStart;
                } else {
                    const CBox hb = hand->getFullWindowBoundingBox();
                    m_boxVirtual.on  = true;
                    m_boxVirtual.mon = hm;
                    m_boxVirtual.ws  = hand->m_workspace;
                    m_boxVirtual.W   = hb.w;
                    m_boxVirtual.H   = hb.h;
                    layoutAllBoxes(); // the ghost's place, and the row makes room for it
                }
            }
        } else if (m_boxVirtual.on) {
            m_boxVirtual.on = false;
            layoutAllBoxes();
        }
        if (want != boxHint.on) {
            boxHint.on = want;
            boxHint.a.set(want ? 1.0 : 0.0, 140, !animationsOn());
        }
        return;
    }

    if (!m_handKey)
        return;

    // the drag ended: where did the pointer let go?
    const auto key        = m_handKey;
    m_handKey             = nullptr;
    const bool dropped    = boxHint.on;
    const bool dropWidget = boxHint.widgetMode;
    boxHint.on            = false;
    boxHint.a.set(0.0, 140, !animationsOn());
    if (m_boxVirtual.on) {
        m_boxVirtual.on = false;
        layoutAllBoxes();
    }

    auto* hs = findByKey(key);
    const auto w = hs ? hs->window.lock() : nullptr;
    if (dropped && inZone && w) {
        if (dropWidget) {
            makeWidget(w, std::nullopt, true, m_handStart);
            // Hand focus to another normal window on this workspace so the widget settles right into the background.
            if (Desktop::focusState()->window() == w) {
                PHLWINDOW next;
                const auto& all = Desktop::windowState()->windows();
                for (auto it = all.rbegin(); it != all.rend(); ++it) {
                    const auto& o = *it;
                    if (!o || o == w || !o->mapped() || o->isHidden() || o->m_workspace != w->m_workspace)
                        continue;
                    const auto* os = find(o);
                    if (os && (os->boxed || os->widget || os->dead))
                        continue;
                    next = o;
                    break;
                }
                Desktop::focusState()->fullWindowFocus(next, Desktop::FOCUS_REASON_CLICK);
            }
        } else {
            std::optional<CBox> saved;
            if (m_handFloating && w->isFloating())
                saved = m_handStart;
            minimize(w, saved);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Hover: peeks and the fan

namespace {
    bool normalWindowAt(const Vec2& pt) {
        Desktop::CViewHitTester hitTester{*Desktop::viewState()};
        return hitTester.windowAt(Vector2D{pt.x, pt.y}, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING) != nullptr;
    }

    CBox zoneOf(const SBoxSlot& sl, double dx) {
        return CBox{sl.left + dx, sl.barBottom - 4, sl.slotW, sl.g + 4};
    }
}

PHLWINDOW CManager::boxHitAt(Vec2 pos, bool* viaPeek) {
    if (viaPeek)
        *viaPeek = false;
    const auto mon = monitorAt(pos);
    if (!mon || ov.active)
        return nullptr;

    // The strip along the bar belongs to the slots (so a pointer sliding along the row hands the peek over);
    // below it a peeking card, which is drawn above everything, holds the pointer.
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || !s.boxed || s.dead || !s.boxSlot.valid || s.boxSlot.hidden || s.boxRow.v < 0.5 || w->m_monitor.lock() != mon || !w->m_workspace || mon->m_activeWorkspace != w->m_workspace)
            continue;
        if (zoneOf(s.boxSlot, s.boxPlaced ? s.boxSx.v - s.boxSlot.left : 0).containsPoint(Vector2D{pos.x, pos.y}))
            return w;
    }
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || !s.boxed || s.dead || !s.boxSlot.valid || s.boxHover.v < 0.3 || w->m_monitor.lock() != mon || !w->m_workspace || mon->m_activeWorkspace != w->m_workspace)
            continue;
        if (contains(quadGlobal(s, w), pos)) {
            if (viaPeek)
                *viaPeek = true;
            return w;
        }
    }
    return nullptr;
}

void CManager::boxOnMove(Vec2 pos) {
    if (!Animation::mgr())
        return;
    if (m_boxPeek || m_boxCand) {
        Animation::mgr()->requestTick();
        return;
    }
    for (auto& [k, s] : m_states) {
        if (s->boxed && s->boxSlot.valid && pos.y < s->boxSlot.barBottom + s->boxSlot.g + 8) {
            Animation::mgr()->requestTick();
            return;
        }
    }
}

void CManager::boxTick(const Clock::time_point& now, double dt, bool& moving) {
    bool anyBoxed = false;
    for (auto& [k, s] : m_states)
        if (s->boxed && !s->dead) {
            anyBoxed = true;
            break;
        }
    if (!anyBoxed && !m_boxVirtual.on) {
        m_boxPeek = m_boxCand = nullptr;
        m_boxLeaving = false;
        return;
    }
    layoutAllBoxes();

    // a change of style, gap or bar repaints the strip even though nothing moves
    bool row = false;
    if (const auto& mons = State::monitorState()->monitors(); !mons.empty() && mons.front()) {
        const SBoxGeo g0  = geoFor(mons.front());
        const double  sig = (double)g0.style * 100000 + g0.g * 1000 + g0.barBottom * 10 + g0.wDef + g0.peekW * 0.01;
        if (sig != m_boxSig) {
            m_boxSig = sig;
            row      = true;
        }
    }

    // ---- which item the pointer is on
    void* const FAN = &m_boxFan;
    void*       cand = nullptr;
    const auto  p    = g_pInputManager->getMouseCoordsInternal();
    const Vec2  pt{p.x, p.y};
    const auto  mon  = monitorAt(pt);
    const bool  blocked = ov.active || sw.active || m_handKey || !mon;
    if (!blocked) {
        // the slots along the bar first (a window drawn over one wins over it), then a peeking card or a card of the fan
        for (auto& [k, sp] : m_states) {
            auto& s = *sp;
            const auto w = s.window.lock();
            if (!w || !s.boxed || !s.boxSlot.valid || s.boxSlot.hidden || s.boxRow.v < 0.5 || w->m_monitor.lock() != mon || mon->m_activeWorkspace != w->m_workspace)
                continue;
            if (zoneOf(s.boxSlot, s.boxPlaced ? s.boxSx.v - s.boxSlot.left : 0).containsPoint(Vector2D{pt.x, pt.y})) {
                cand = k;
                break;
            }
        }
        for (auto& c : m_boxChips)
            if (!cand && c.mon.lock() == mon && mon->m_activeWorkspace && mon->m_activeWorkspace.get() == c.ws &&
                CBox{c.left, c.top - 5, c.w, c.h + 5 + 4}.containsPoint(Vector2D{pt.x, pt.y}))
                cand = FAN;
        if (cand && cand != FAN && normalWindowAt(pt))
            cand = nullptr;
        if (!cand) {
            for (auto& [k, sp] : m_states) {
                auto& s = *sp;
                const auto w = s.window.lock();
                if (!w || !s.boxed || !s.boxSlot.valid || s.boxHover.v < 0.3 || w->m_monitor.lock() != mon)
                    continue;
                if (contains(quadGlobal(s, w), pt)) {
                    cand = s.boxSlot.hidden ? FAN : k;
                    break;
                }
            }
        }
    }

    // ---- intent and leave timers
    bool pending = false;
    const bool instant = !animationsOn();
    if (cand == m_boxPeek) {
        m_boxLeaving = false;
        m_boxCand    = nullptr;
    } else if (cand) {
        m_boxLeaving = false;
        if (m_boxPeek || instant) {
            m_boxPeek = cand; // sliding along the row hands the peek over
            m_boxCand = nullptr;
        } else {
            if (m_boxCand != cand) {
                m_boxCand      = cand;
                m_boxCandSince = now;
            }
            if (std::chrono::duration<double, std::milli>(now - m_boxCandSince).count() >= INTENT_MS) {
                m_boxPeek = cand;
                m_boxCand = nullptr;
            } else
                pending = true;
        }
    } else {
        m_boxCand = nullptr;
        if (m_boxPeek) {
            if (!m_boxLeaving) {
                m_boxLeaving    = true;
                m_boxLeaveSince = now;
            }
            if (instant || std::chrono::duration<double, std::milli>(now - m_boxLeaveSince).count() >= LEAVE_MS) {
                m_boxPeek    = nullptr;
                m_boxLeaving = false;
            } else
                pending = true;
        }
    }
    moving |= pending;

    // ---- apply: every item follows whether it is the one peeking
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || s.dead)
            continue;
        if (s.boxed && s.boxSlot.valid) {
            const bool want = (m_boxPeek == k) || (m_boxPeek == FAN && s.boxSlot.hidden && s.boxSlot.peekCx > -1e4);
            if ((s.boxHover.to > 0.5) != want) {
                s.boxHover.set(want ? 1.0 : 0.0, (want ? PEEK_IN_MS : PEEK_OUT_MS) * slowmo(), instant);
                if (want && !s.boxSlot.hidden && w->isFloating())
                    (void)Config::Actions::alterZOrder("top", w); // a peek is drawn above everything
                else if (want && w->isFloating())
                    (void)Config::Actions::alterZOrder("top", w);
                row = true;
            }
            // the row fades out when its workspace is not the one being looked at, or something is fullscreen
            const auto  wm = w->m_monitor.lock();
            const bool  here = wm && wm->m_activeWorkspace == w->m_workspace && !Fullscreen::controller()->hasFullscreen(w->m_workspace);
            if ((s.boxRow.to > 0.5) != here) {
                s.boxRow.set(here ? 1.0 : 0.0, ROW_FADE_MS * slowmo(), instant);
                row = true;
            }
            s.boxSx.step(dt, 260, 24);
            if (instant)
                s.boxSx.v = s.boxSx.target;
        }
        if (s.boxHover.running || s.boxRow.running) {
            moving |= s.boxHover.step(now);
            moving |= s.boxRow.step(now);
            row = true;
        }
        if (s.boxed && !s.boxSx.settled(0.05)) {
            moving = true;
            row    = true;
        }
    }
    if (row || moving || boxHint.a.running) {
        // the lip, the icons and the tabs are drawn by the overlay outside any window's box: repaint the strip
        for (auto& m : State::monitorState()->monitors()) {
            if (!m)
                continue;
            const SBoxGeo G = geoFor(m);
            g_pHyprRenderer->damageBox(CBox{G.monX, G.barBottom - 6, G.monW, std::max(G.g + 16, boxHint.widgetMode ? 60.0 : 0.0)});
            if (boxHint.widgetMode && boxHint.mon.lock() == m && boxHint.slot.w > 1 && boxHint.slot.h > 1)
                g_pHyprRenderer->damageBox(CBox{boxHint.slot}.expand(8));
            if (row || moving)
                m->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Textures

namespace {
    cairo_surface_t* findIcon(const std::string& cls) {
        namespace fs = std::filesystem;
        std::vector<std::string> names{cls, lower(cls)};
        if (const auto dot = cls.rfind('.'); dot != std::string::npos)
            names.push_back(lower(cls.substr(dot + 1)));
        std::vector<std::string> dirs;
        if (const char* home = getenv("HOME"))
            dirs.push_back(std::string(home) + "/.local/share/icons/hicolor/");
        dirs.push_back("/usr/share/icons/hicolor/");
        static const char* sizes[] = {"48x48", "64x64", "96x96", "128x128", "256x256", "32x32"};
        std::error_code    ec;
        for (const auto& n : names) {
            if (n.empty() || n.find('/') != std::string::npos)
                continue;
            for (const auto& d : dirs)
                for (const char* sz : sizes) {
                    const std::string p = d + sz + "/apps/" + n + ".png";
                    if (fs::is_regular_file(p, ec)) {
                        auto* surf = cairo_image_surface_create_from_png(p.c_str());
                        if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS)
                            return surf;
                        cairo_surface_destroy(surf);
                    }
                }
            const std::string p = "/usr/share/pixmaps/" + n + ".png";
            if (fs::is_regular_file(p, ec)) {
                auto* surf = cairo_image_surface_create_from_png(p.c_str());
                if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS)
                    return surf;
                cairo_surface_destroy(surf);
            }
        }
        return nullptr;
    }

    void roundedPath(cairo_t* cr, double x, double y, double w, double h, double r) {
        r = std::min(r, std::min(w, h) / 2);
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
        cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
        cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
        cairo_close_path(cr);
    }

    // hsl to rgb, for a stable colour per app class
    void hueColor(const std::string& cls, double& r, double& g, double& b) {
        uint32_t h = 2166136261u;
        for (unsigned char c : cls)
            h = (h ^ c) * 16777619u;
        const double hue = (h % 360) / 60.0, sat = 0.55, lig = 0.46;
        const double c = (1 - std::abs(2 * lig - 1)) * sat, x = c * (1 - std::abs(std::fmod(hue, 2.0) - 1)), m = lig - c / 2;
        double       rr = 0, gg = 0, bb = 0;
        switch ((int)hue) {
            case 0: rr = c, gg = x; break;
            case 1: rr = x, gg = c; break;
            case 2: gg = c, bb = x; break;
            case 3: gg = x, bb = c; break;
            case 4: rr = x, bb = c; break;
            default: rr = c, bb = x;
        }
        r = rr + m, g = gg + m, b = bb + m;
    }

    SP<Render::ITexture> finishTex(cairo_t* cr, cairo_surface_t* surf) {
        cairo_destroy(cr);
        cairo_surface_flush(surf);
        auto tex = g_pHyprRenderer->createTexture(surf);
        cairo_surface_destroy(surf);
        return tex;
    }

    std::string ellipsize(cairo_t* cr, const std::string& text, double maxW) {
        cairo_text_extents_t e;
        std::string          t = text;
        cairo_text_extents(cr, t.c_str(), &e);
        if (e.x_advance <= maxW)
            return t;
        while (t.size() > 1) {
            do
                t.pop_back();
            while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80);
            cairo_text_extents(cr, (t + "…").c_str(), &e);
            if (e.x_advance <= maxW)
                return t + "…";
        }
        return t;
    }

    std::string nameOf(const PHLWINDOW& w) {
        return w->metadata().appID().empty() ? "window" : w->metadata().appID();
    }
}

// A flat app icon: the theme's PNG when there is one, else a coloured tile with the class's first letter.
SP<Render::ITexture> CManager::boxIcon(const std::string& cls, double px) {
    const int         n   = std::max(2, (int)std::lround(px));
    const std::string key = "i" + std::to_string(n) + "|" + cls;
    if (const auto it = m_boxTex.find(key); it != m_boxTex.end())
        return it->second;
    if (m_boxTex.size() > 80)
        m_boxTex.clear();

    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, n, n);
    auto* cr   = cairo_create(surf);
    if (auto* png = findIcon(cls)) {
        const double iw = cairo_image_surface_get_width(png), ih = cairo_image_surface_get_height(png);
        cairo_scale(cr, n / iw, n / ih);
        cairo_set_source_surface(cr, png, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
        cairo_paint(cr);
        cairo_surface_destroy(png);
    } else {
        double r, g, b;
        hueColor(cls, r, g, b);
        roundedPath(cr, 0, 0, n, n, std::max(1.0, n * 0.22));
        cairo_set_source_rgba(cr, r, g, b, 1.0);
        cairo_fill(cr);
        if (n >= 10) {
            std::string letter = cls.empty() ? "?" : cls.substr(0, 1);
            for (auto& c : letter)
                c = (char)std::toupper((unsigned char)c);
            cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, n * 0.66);
            cairo_text_extents_t e;
            cairo_text_extents(cr, letter.c_str(), &e);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
            cairo_move_to(cr, (n - e.x_advance) / 2 - e.x_bearing * 0, n / 2.0 + e.height / 2);
            cairo_show_text(cr, letter.c_str());
        }
    }
    auto tex = finishTex(cr, surf);
    m_boxTex.emplace(key, tex);
    return tex;
}

// A pill with a short text ("+3").
SP<Render::ITexture> CManager::boxChip(const std::string& text, double px, double wpx, double hpx) {
    const std::string key = "c" + std::to_string((int)wpx) + "x" + std::to_string((int)hpx) + "|" + text;
    if (const auto it = m_boxTex.find(key); it != m_boxTex.end())
        return it->second;
    const auto pal = boxPalette();
    const int  w = std::max(2, (int)std::lround(wpx)), h = std::max(2, (int)std::lround(hpx));
    auto*      surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*      cr   = cairo_create(surf);
    roundedPath(cr, 0, 0, w, h, h / 2.0);
    cairo_set_source_rgba(cr, pal.accent.r, pal.accent.g, pal.accent.b, 0.9);
    cairo_fill(cr);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, std::max(6.0, px));
    cairo_text_extents_t e;
    cairo_text_extents(cr, text.c_str(), &e);
    cairo_set_source_rgba(cr, pal.bg.r * 0.6, pal.bg.g * 0.6, pal.bg.b * 0.6, 1.0);
    cairo_move_to(cr, (w - e.x_advance) / 2, h / 2.0 + e.height / 2);
    cairo_show_text(cr, text.c_str());
    auto tex = finishTex(cr, surf);
    m_boxTex.emplace(key, tex);
    return tex;
}

// The tab on a slip's lip: its icon and title over a dark ground.
SP<Render::ITexture> CManager::boxSlip(const std::string& cls, const std::string& title, double wpx, double hpx) {
    const std::string key = "s" + std::to_string((int)wpx) + "x" + std::to_string((int)hpx) + "|" + cls + "|" + title;
    if (const auto it = m_boxTex.find(key); it != m_boxTex.end())
        return it->second;
    if (m_boxTex.size() > 80)
        m_boxTex.clear();
    const auto pal = boxPalette();
    const int  w = std::max(2, (int)std::lround(wpx)), h = std::max(2, (int)std::lround(hpx));
    auto*      surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*      cr   = cairo_create(surf);
    cairo_set_source_rgba(cr, pal.bg.r, pal.bg.g, pal.bg.b, 0.62);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);
    // accent along the very bottom edge: it is the edge of the paper
    cairo_set_source_rgba(cr, pal.accent.r, pal.accent.g, pal.accent.b, 0.85);
    cairo_rectangle(cr, 0, h - std::max(1.0, h * 0.14), w, std::max(1.0, h * 0.14));
    cairo_fill(cr);
    const double is = h * 0.72, pad = (h - is) / 2;
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, h * 0.56);
    const double tx = pad * 2 + is;
    const std::string t = ellipsize(cr, title.empty() ? cls : title, w - tx - pad);
    cairo_set_source_rgba(cr, 0.93, 0.95, 1.0, 0.95);
    cairo_move_to(cr, tx, h * 0.5 + h * 0.2);
    cairo_show_text(cr, t.c_str());
    auto tex = finishTex(cr, surf);
    m_boxTex.emplace(key, tex);
    return tex;
}

// The chip under a peek: the class in the accent colour, then the title.
SP<Render::ITexture> CManager::boxCaption(const std::string& cls, const std::string& title, double wpx, double hpx) {
    const std::string key = "p" + std::to_string((int)wpx) + "x" + std::to_string((int)hpx) + "|" + cls + "|" + title;
    if (const auto it = m_boxTex.find(key); it != m_boxTex.end())
        return it->second;
    if (m_boxTex.size() > 80)
        m_boxTex.clear();
    const auto pal = boxPalette();
    const int  w = std::max(2, (int)std::lround(wpx)), h = std::max(2, (int)std::lround(hpx));
    auto*      surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    auto*      cr   = cairo_create(surf);
    roundedPath(cr, 0.5, 0.5, w - 1, h - 1, h * 0.28);
    cairo_set_source_rgba(cr, pal.bg.r * 0.8, pal.bg.g * 0.8, pal.bg.b * 0.8, 0.92);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, pal.accent.r, pal.accent.g, pal.accent.b, 0.55);
    cairo_set_line_width(cr, std::max(1.0, h * 0.04));
    cairo_stroke(cr);
    const double px = h * 0.5;
    cairo_set_font_size(cr, px);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    const double pad = h * 0.35;
    const std::string c = ellipsize(cr, cls, w * 0.45);
    cairo_text_extents_t ce;
    cairo_text_extents(cr, c.c_str(), &ce);
    const double base = h / 2.0 + px * 0.35;
    cairo_set_source_rgba(cr, pal.accent.r, pal.accent.g, pal.accent.b, 1.0);
    cairo_move_to(cr, pad, base);
    cairo_show_text(cr, c.c_str());
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, px);
    const double tx = pad * 2 + ce.x_advance;
    const std::string t = ellipsize(cr, title, w - tx - pad);
    cairo_set_source_rgba(cr, 0.93, 0.95, 1.0, 0.95);
    cairo_move_to(cr, tx, base);
    cairo_show_text(cr, t.c_str());
    auto tex = finishTex(cr, surf);
    m_boxTex.emplace(key, tex);
    return tex;
}

// A 2x2 texture of one opaque colour: the transformer fills with it through the same mesh path as the window.
SP<Render::ITexture> CManager::boxSolid(const CHyprColor& c) {
    const std::string key = "f" + std::to_string((int)(c.r * 255)) + "," + std::to_string((int)(c.g * 255)) + "," + std::to_string((int)(c.b * 255));
    if (const auto it = m_boxTex.find(key); it != m_boxTex.end())
        return it->second;
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 2, 2);
    auto* cr   = cairo_create(surf);
    cairo_set_source_rgba(cr, c.r, c.g, c.b, 1.0);
    cairo_paint(cr);
    auto tex = finishTex(cr, surf);
    m_boxTex.emplace(key, tex);
    return tex;
}

// ---------------------------------------------------------------------------------------------
// Drawing, after the windows: the lip, the icons and tabs that do not belong to any window's box, the
// ghost of a drop. What goes under and over a card itself is drawn with it, by the transformer. With no gap to
// speak of (pip mode) the tabs sit on the bar's own bottom edge, so that part is drawn after the layers.

namespace {
    struct SPaint {
        Render::CRenderContext& ctx;
        PHLMONITOR              mon;
        double                  S;

        CBox px(CBox b) const {
            b.x -= mon->m_position.x;
            b.y -= mon->m_position.y;
            return b.scale(S);
        }
        void rect(CBox b, const CHyprColor& c, int round = 0) const {
            b = px(b);
            if (b.w < 1 || b.h < 1 || c.a < 0.003)
                return;
            Render::GL::g_pHyprOpenGL->scissor(ctx, b);
            Render::GL::g_pHyprOpenGL->renderRect(ctx, b, c, {.round = (int)(round * S)});
        }
        void tex(const SP<Render::ITexture>& t, CBox b, double a) const {
            if (!t || !t->ok() || a < 0.003)
                return;
            b = px(b);
            Render::GL::g_pHyprOpenGL->scissor(ctx, b);
            Render::GL::g_pHyprOpenGL->renderTexture(ctx, t, b, {.a = (float)a});
        }
    };

    class CBoxLateElement : public IPassElement {
      public:
        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (g_manager)
                g_manager->drawBoxLate(ctx);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            return CBox{0, 0, ctx.m_data.pMonitor->m_size.x, 64};
        }
        virtual bool requiresFullDamage(Render::CRenderContext&) override {
            return false;
        }
        virtual const char* passName() override {
            return "CVitroBoxLateElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }
    };

    CHyprColor accentOf(const SBoxPalette& pal, double a) {
        return CHyprColor(pal.accent.r, pal.accent.g, pal.accent.b, std::clamp(a, 0.0, 1.0));
    }

    // A dashed rectangle: where a dropped window would hang.
    void dashedBox(const SPaint& P, const CBox& gh, const CHyprColor& c) {
        const double dash = 4, gap = 3, t = 1;
        auto         line = [&](double ax, double ay, double bx, double by) {
            const double len = std::hypot(bx - ax, by - ay);
            if (len < 0.5)
                return;
            const double ux = (bx - ax) / len, uy = (by - ay) / len;
            for (double d = 0; d < len; d += dash + gap) {
                const double e = std::min(dash, len - d);
                P.rect(CBox{ax + ux * d, ay + uy * d, std::abs(ux) * e + (uy != 0 ? t : 0), std::abs(uy) * e + (ux != 0 ? t : 0)}, c);
            }
        };
        line(gh.x, gh.y, gh.x + gh.w, gh.y);
        line(gh.x, gh.y + gh.h - t, gh.x + gh.w, gh.y + gh.h - t);
        line(gh.x, gh.y, gh.x, gh.y + gh.h);
        line(gh.x + gh.w - t, gh.y, gh.x + gh.w - t, gh.y + gh.h);
    }
}

void vitro::addBoxLate(Render::CRenderContext& ctx) {
    if (g_manager && g_manager->boxNeeded())
        Render::IHyprRenderer::addPassElement(ctx, makeUnique<CBoxLateElement>());
}

void CManager::drawBoxFx(Render::CRenderContext& ctx, bool backdrop) {
    if (backdrop)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;
    const SPaint P{ctx, mon, mon->m_scale};
    const double S = P.S;

    const auto   pal  = boxPalette();
    const SBoxGeo G   = geoFor(mon);
    const double hint = std::clamp(boxHint.a.v, 0.0, 1.0);
    const auto   hm   = boxHint.mon.lock();

    // an item that peeks is drawn above its neighbours' icons: those fade where it covers them
    double pkMix = 0;
    CBox   pkBox;
    void*  pkKey = nullptr;
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || !s.boxed || s.dead || !s.boxSlot.valid || s.boxHover.v < 0.02 || w->m_monitor.lock() != mon)
            continue;
        if (s.boxHover.v > pkMix) {
            const Quad q = quadGlobal(s, w);
            pkMix = s.boxHover.v, pkBox = CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY}, pkKey = k;
        }
    }
    auto under = [&](const CBox& r, void* key) {
        if (!pkKey || key == pkKey || pkBox.intersection(r).empty())
            return 1.0;
        return 1.0 - pkMix;
    };

    // ---- the items
    double lipA = 0, x0 = 1e18, x1 = -1e18;
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || s.dead || s.boxA.v <= 0.001 || !s.boxSlot.valid || w->m_monitor.lock() != mon || s.swDraw)
            continue;
        const SBoxSlot& sl = s.boxSlot;
        const double    a  = s.boxA.v * s.boxRow.v;
        if (a < 0.003)
            continue;
        const auto   ev   = boxEval(s, w->getFullWindowBoundingBox(), {}, mon);
        const double rest = a * (1.0 - ev.mix) * ev.pf;
        const double dx   = s.boxPlaced ? s.boxSx.v - sl.left : 0;
        if (!sl.hidden) {
            lipA = std::max(lipA, a * ev.pf);
            x0   = std::min(x0, sl.left + dx - 8);
            x1   = std::max(x1, sl.left + dx + sl.slotW + 8);
        }
        if (sl.hidden || rest < 0.003 || sl.pip)
            continue;
        const std::string cls = nameOf(w);
        switch (sl.style) {
            case EBoxStyle::Slats: {
                const CBox r{sl.left + dx, sl.barBottom + 1 + (sl.h - sl.ih) / 2, sl.ih, sl.ih};
                P.tex(boxIcon(cls, sl.ih * S), r, rest * under(r, k));
                break;
            }
            case EBoxStyle::Slips: {
                const CBox   strip{sl.stripLeft + dx, sl.barBottom, sl.w, sl.h};
                const double u = under(strip, k);
                P.tex(boxSlip(cls, w->metadata().title(), sl.w * S, sl.h * S), strip, rest * u);
                const double is = sl.h * 0.72, pad = (sl.h - is) / 2;
                P.tex(boxIcon(cls, is * S), CBox{strip.x + pad, strip.y + pad, is, is}, rest * u);
                break;
            }
            default: {
                const CBox r{sl.left + dx + 3, sl.barBottom + 1, sl.ih, sl.ih};
                const double u = under(CBox{sl.left + dx, sl.barBottom, sl.slotW, sl.h + 2}, k);
                P.tex(boxIcon(cls, sl.ih * S), r, rest * u);
                P.rect(CBox{r.x - 1, r.y + sl.ih + 0.5, sl.ih + 2, 1.5}, accentOf(pal, 0.95 * rest * u));
            }
        }
    }
    // the "+N" chips
    for (auto& c : m_boxChips) {
        if (c.mon.lock() != mon || !mon->m_activeWorkspace || mon->m_activeWorkspace.get() != c.ws || G.pip)
            continue;
        const CBox r{c.left, c.top, c.w, c.h};
        P.tex(boxChip("+" + std::to_string(c.n), c.h * S * 0.8, c.w * S, c.h * S), r, under(r, nullptr));
        x1   = std::max(x1, c.left + c.w + 8);
        lipA = std::max(lipA, 1.0);
    }

    // ---- top-edge widget drop hint (shown in both normal and pip bar layouts)
    if (hm == mon && hint > 0.003 && boxHint.widgetMode) {
        const double lipY = G.barBottom <= G.monY + 0.5 ? G.monY : G.barBottom;
        P.rect(CBox{boxHint.x0, lipY, boxHint.x1 - boxHint.x0, 2.5}, accentOf(pal, hint));
        if (auto tex = uiTopHintPill(S); tex && tex->m_size.x > 0 && tex->m_size.y > 0) {
            const double pw = tex->m_size.x / S, ph = tex->m_size.y / S;
            const double px = G.monX + (G.monW - pw) * 0.5;
            const double py = lipY + 10.0;
            P.tex(tex, CBox{px, py, pw, ph}, hint);
        }
        if (boxHint.slot.w > 1 && boxHint.slot.h > 1) {
            P.rect(boxHint.slot, accentOf(pal, 0.06 * hint), 8);
            dashedBox(P, boxHint.slot, accentOf(pal, 0.55 * hint));
        }
    }

    if (G.pip)
        return; // drawn by drawBoxLate, over the bar

    // ---- the lip: where the box meets the bar
    if (hm == mon && hint > 0.003 && !boxHint.widgetMode) {
        x0 = std::min(x0 < 1e17 ? x0 : boxHint.x0 - 8, boxHint.x0 - 8);
        x1 = std::max(x1 > -1e17 ? x1 : boxHint.x1 + 8, boxHint.x1 + 8);
    }
    if (x1 > x0) {
        const double a     = lerp(0.35 * lipA, 1.0, boxHint.widgetMode ? 0.0 : hint);
        const double thick = lerp(1.0, 2.0, boxHint.widgetMode ? 0.0 : hint);
        if (G.barBottom <= G.monY + 0.5)
            P.rect(CBox{x0, G.monY, x1 - x0, 2}, accentOf(pal, std::max(a, 0.5 * lipA))); // no bar: the screen edge is the lip
        else
            P.rect(CBox{x0, G.barBottom, x1 - x0, thick}, accentOf(pal, a));
    }

    // ---- the drag hint: a dashed ghost where the window would hang
    if (hm == mon && hint > 0.003 && !boxHint.widgetMode) {
        P.rect(boxHint.slot, accentOf(pal, 0.12 * hint), 1);
        dashedBox(P, boxHint.slot, accentOf(pal, 0.95 * hint));
    }
}

// Pip mode (no gap): a tab per item on the bar's bottom edge, a rail along it, and the drop hint.
void CManager::drawBoxLate(Render::CRenderContext& ctx) {
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;
    const SBoxGeo G = geoFor(mon);
    if (!G.pip)
        return;
    const SPaint P{ctx, mon, mon->m_scale};
    const auto   pal  = boxPalette();
    const double hint = std::clamp(boxHint.a.v, 0.0, 1.0);
    const auto   hm   = boxHint.mon.lock();
    double       lipA = 0, x0 = 1e18, x1 = -1e18;
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        const auto w = s.window.lock();
        if (!w || s.dead || s.boxA.v <= 0.001 || !s.boxSlot.valid || w->m_monitor.lock() != mon || s.boxSlot.hidden)
            continue;
        const SBoxSlot& sl = s.boxSlot;
        const double    a  = s.boxA.v * s.boxRow.v;
        if (a < 0.003)
            continue;
        const double pf = boxEval(s, w->getFullWindowBoundingBox(), {}, mon).pf;
        const double dx = s.boxPlaced ? s.boxSx.v - sl.left : 0;
        const double al = a * pf;
        P.rect(CBox{sl.left + dx, sl.barBottom - PIP_H, PIP_W, PIP_H}, accentOf(pal, 0.9 * al), 1);
        lipA = std::max(lipA, al);
        x0   = std::min(x0, sl.left + dx - 6);
        x1   = std::max(x1, sl.left + dx + PIP_W + 6);
    }
    for (auto& c : m_boxChips) {
        if (c.mon.lock() != mon || !mon->m_activeWorkspace || mon->m_activeWorkspace.get() != c.ws)
            continue;
        const CBox r{c.left, G.barBottom - 5, c.w, 5};
        P.tex(boxChip("+" + std::to_string(c.n), 5 * P.S * 0.8, c.w * P.S, 5 * P.S), r, 1.0);
        x1   = std::max(x1, c.left + c.w + 6);
        lipA = 1.0;
    }
    if (hm == mon && hint > 0.003 && !boxHint.widgetMode) {
        x0 = std::min(x0 < 1e17 ? x0 : boxHint.x0 - 6, boxHint.x0 - 6);
        x1 = std::max(x1 > -1e17 ? x1 : boxHint.x1 + 6, boxHint.x1 + 6);
    }
    if (x1 > x0)
        P.rect(CBox{x0, G.barBottom - lerp(1.0, 2.0, boxHint.widgetMode ? 0.0 : hint), x1 - x0, lerp(1.0, 2.0, boxHint.widgetMode ? 0.0 : hint)},
               accentOf(pal, lerp(0.30 * lipA, 1.0, boxHint.widgetMode ? 0.0 : hint)));
    if (hm == mon && hint > 0.003 && !boxHint.widgetMode)
        dashedBox(P, CBox{boxHint.slot.x - 1, boxHint.slot.y - 3, boxHint.slot.w + 2, boxHint.slot.h + 6}, accentOf(pal, 0.95 * hint));
}

// Test driver: one line per box item on stderr, "[vitro] box title|hidden|slotLeft|slotW|quadMinX|quadMinY|quadMaxX|quadMaxY|peek".
void CManager::debugBox() {
    fprintf(stderr, "[vitro] boxdump\n");
    std::vector<SState*> list;
    for (auto& [k, sp] : m_states)
        if (sp->boxed && !sp->dead)
            list.push_back(sp.get());
    std::ranges::sort(list, [](SState* a, SState* b) { return a->boxSeq < b->boxSeq; });
    for (auto* s : list) {
        const auto w = s->window.lock();
        if (!w)
            continue;
        const Quad q = quadGlobal(*s, w);
        fprintf(stderr, "[vitro] box %s|%d|%.1f|%.1f|%.1f|%.1f|%.1f|%.1f|%.2f\n", w->metadata().title().c_str(), s->boxSlot.hidden ? 1 : 0, s->boxSlot.left, s->boxSlot.slotW, q.minX, q.minY, q.maxX, q.maxY, s->boxHover.v);
    }
    for (const auto& c : m_boxChips)
        fprintf(stderr, "[vitro] chip %d|%.1f|%.1f|%.1f|%.1f\n", c.n, c.left, c.top, c.w, c.h);
    fflush(stderr);
}
