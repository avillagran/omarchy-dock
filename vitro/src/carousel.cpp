#include "vitro.hpp"
#include "swutil.hpp"

#define protected public
#include <hyprland/src/render/Renderer.hpp>
#undef protected
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/WindowRenderPresentation.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <algorithm>
#include <array>
#include <cmath>

using namespace vitro;
using namespace vitro::swu;

// The carousel styles of the ALT+TAB switcher: Noria (a horizon wheel), Reel (a vertical drum tied to the ladder) and
// Cradle (windows hanging from a rail). See docs/design/switcher-styles.md.
//
// One continuous wheel position `phi` (in windows; a damped spring chasing the integer `tgt`) places every window at
// an offset d = i - phi. Each style turns d into a pose; the windows are drawn by the switcher with their own
// transformer exactly as Sounding draws a summoned window, above a dark vignette scrim. A tile that travels to the
// carousel has its normal draw swallowed; the home outline marks where it lives and where it lands on release.

namespace {
    enum { NORIA = 1, REEL = 2, CRADLE = 3 };

    constexpr double CLOSE_MS = 190, SLIDE_MS = 230, ENTER_MS = 180, COMMIT_MS = 130, ESC_MS = 120, SCRIM_IN = 140, SCRIM_OUT = 160, GLIDE_MS = 200, CAP_IN = 140, CAP_OUT = 70, HOME_MS = 160;
    constexpr double W0 = 28.0, ZETA = 0.72; // the wheel's spring: about 4% overshoot, settled in ~220 ms
    constexpr double LADDER_X = 18, ROW_W = 300, ROW_H = 32, ROW_PITCH = 36;

    double sstep(double x) {
        x = std::clamp(x, 0.0, 1.0);
        return x * x * (3 - 2 * x);
    }

    // The offset of window i from the wheel: the shortest way round. With two windows the other one always sits in
    // the next slot and the two swap places; the offset is a triangle wave so it never goes negative.
    double offsetOf(int i, int n, double phi) {
        if (n == 2) {
            double x = std::fmod(phi - i, 2.0);
            if (x < 0)
                x += 2;
            return x <= 1 ? x : 2 - x;
        }
        double r = std::fmod(i - phi + n / 2.0, (double)n);
        if (r < 0)
            r += n;
        return r - n / 2.0;
    }

    CBox homeOf(const PHLWINDOW& w) {
        if (const auto t = w->layoutTarget())
            return t->position();
        return w->logicalBox().value_or(w->getFullWindowBoundingBox());
    }

    CBox centreBox(const CBox& b) {
        return CBox{b.x + b.w / 2, b.y + b.h / 2, 0, 0};
    }

    struct SLay {
        Pose   pose;
        double fog = 0, shade = 1, label = 0;
        Vec2   apex;
        bool   hang = false;
    };

    // The pose of a window of size bw x bh at offset d of the wheel, relative to the work area (W x H).
    SLay layout(int style, double d, double W, double H, double bw, double bh, const SState* s, double noriaPitch, int n, bool target, double lift, double tk) {
        SLay         L;
        const double ad = std::abs(d);
        const double t  = sstep(std::min(ad, 1.0));
        double       cx = W / 2, cy = H / 2, fw = 0.5 * W, fh = 0.5 * H;
        Pose&        p  = L.pose;
        switch (style) {
            case NORIA: {
                const double ang = 40.0 * DEG * std::clamp(d, -2.6, 2.6);
                cx               = W / 2 + 0.575 * W * std::sin(ang);
                cy               = 1.44 * H - 1.02 * H * std::cos(ang);
                fw               = vitro::lerp(0.52 * W, 0.20 * W * tk, t);
                fh               = vitro::lerp(0.56 * H, 0.22 * H * tk, t);
                p.alpha          = ad <= 1 ? 1.0 : 1.0 - sstep((ad - 1) / 0.5);
                L.fog            = 0.18 * t;
                L.shade          = vitro::lerp(1.0, 0.3, t);
                break;
            }
            case REEL: {
                const double th   = 42.0 * DEG * std::clamp(d, -2.0, 2.0);
                const double norm = std::sin(th) / std::sin(42.0 * DEG);
                cx                = 0.60 * W;
                cy                = 0.45 * H + (d < 0 ? 0.35 : 0.40) * H * norm;
                fw                = vitro::lerp(0.54 * W, 0.17 * W * tk, t);
                fh                = vitro::lerp(0.49 * H, 0.15 * H * tk, t);
                p.pitch           = -28.0 * std::clamp(d, -1.3, 1.3);
                p.alpha           = ad <= 1 ? 1.0 : 1.0 - sstep((ad - 1) / 0.55);
                L.fog             = 0.15 * t;
                L.shade           = vitro::lerp(1.0, 0.35, t);
                break;
            }
            default: { // CRADLE
                cx      = W / 2 + 0.375 * W * std::clamp(d, -2.0, 2.0);
                fw      = vitro::lerp(0.50 * W, 0.22 * W * tk, t);
                fh      = vitro::lerp(0.55 * H, 0.26 * H * tk, t);
                p.alpha = ad <= 1 ? 1.0 : 1.0 - sstep((ad - 1) / 0.5);
                L.fog   = 0.15 * t;
                L.shade = vitro::lerp(1.0, 0.4, t);
                break;
            }
        }
        const double sc = std::min({1.0, fw / std::max(1.0, bw), fh / std::max(1.0, bh)});
        const double ph = bh * sc;
        p.scale         = sc * (1.0 + 0.05 * lift * (1.0 - t)); // the lift effect: the selection rises towards you
        L.fog += 0.20 * lift * t;                               // and the others sink a little deeper into the dark
        L.label         = t;

        if (style == NORIA) {
            // the gondolas pivot about their top edge: the centre drops a little and the window is pulled back
            p.pitch    = noriaPitch;
            p.centre.x = cx;
            p.centre.y = cy - (ph / 2) * (1 - std::cos(p.pitch * DEG));
            p.z        = (ph / 2) * std::sin(p.pitch * DEG);
        } else if (style == CRADLE) {
            const double rail = 0.035 * H, top = 0.13 * H;
            const double a    = s ? s->penA : 0.0;
            const double lim  = vitro::lerp(8.0, 20.0, t);
            const double ang  = std::clamp(a * vitro::lerp(0.4, 1.0, t), -lim, lim);
            const double len  = (top - rail) + ph / 2;
            L.apex            = {cx, rail};
            L.hang            = true;
            p.centre          = {cx + len * std::sin(ang * DEG), rail + len * std::cos(ang * DEG)};
            p.roll            = -ang;
            p.yaw             = -0.5 * ang; // a little out of the plane, so the swing has depth
        } else {
            p.centre = {cx, cy};
        }
        if (n == 2) { // the two windows cross: the arriving one rises, the other dips
            const double k = std::sin(3.14159265 * std::min(ad, 1.0)) * H * (target ? -0.035 : 0.045);
            p.centre.y += k;
        }
        return L;
    }

    // A thin line (or any quad) of one solid colour through the mesh path, in monitor-local pixels.
    void meshQuad(Render::CRenderContext& c, const SP<Render::ITexture>& solid, const std::array<Vec2, 4>& pts, float a) {
        if (!solid || !solid->ok() || a < 0.003F)
            return;
        double x0 = pts[0].x, x1 = pts[0].x, y0 = pts[0].y, y1 = pts[0].y;
        for (const auto& p : pts) {
            x0 = std::min(x0, p.x);
            x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y);
            y1 = std::max(y1, p.y);
        }
        const CBox box{x0 - 1, y0 - 1, (x1 - x0) + 2, (y1 - y0) + 2};
        auto       V = [&](const Vec2& p) {
            SMeshRenderVertex v;
            v.x = (float)((p.x - box.x) / box.w);
            v.y = (float)((p.y - box.y) / box.h);
            v.u = v.v = 0.5F;
            return v;
        };
        std::vector<SMeshRenderVertex> verts = {V(pts[0]), V(pts[3]), V(pts[1]), V(pts[1]), V(pts[3]), V(pts[2])};
        Render::GL::g_pHyprOpenGL->scissor(c, box);
        Render::GL::g_pHyprOpenGL->renderTextureMesh(c, solid, box, verts, {.damage = &c.m_data.damage, .a = a, .allowCustomUV = true});
    }

    std::array<Vec2, 4> lineQuad(Vec2 a, Vec2 b, double w) {
        const double dx = b.x - a.x, dy = b.y - a.y, len = std::max(1e-6, std::hypot(dx, dy));
        const double nx = -dy / len * w / 2, ny = dx / len * w / 2;
        return {{{a.x + nx, a.y + ny}, {b.x + nx, b.y + ny}, {b.x - nx, b.y - ny}, {a.x - nx, a.y - ny}}};
    }
}

// ---------------------------------------------------------------------------------------------

int CManager::carStyleFromConfig() const {
    const std::string v = effSwitcherStyle();
    if (v == "sounding")
        return 0;
    if (v == "reel")
        return REEL;
    if (v == "cradle")
        return CRADLE;
    return NORIA;
}

SSwRow& CManager::swRowOf(const PHLWINDOW& w, int origin, int ws, double S) {
    if (m_swRows.size() > 64)
        m_swRows.clear();
    auto&             row   = m_swRows[w.get()];
    const std::string cls   = w->metadata().appID();
    const std::string title = w->metadata().title();
    if (row.title != title || row.cls != cls || row.origin != origin || row.ws != ws || row.scale != S) {
        row        = SSwRow{};
        row.title  = title;
        row.cls    = cls;
        row.origin = origin;
        row.ws     = ws;
        row.scale  = S;
    }
    return row;
}

// Where a window comes from when the carousel opens, and where it goes when it ends without being picked.
Pose CManager::carOrigin(const PHLWINDOW& w, SState& s, const Pose& car, int origin, int slot, double* fog) const {
    const auto mon = w->m_monitor.lock();
    Pose       p   = car;
    *fog           = 0;
    if (!mon)
        return p;
    const CBox wa = workArea(mon);
    if (origin == 0) { // a tile on the surface: from its own rectangle
        const CBox b = w->getFullWindowBoundingBox();
        p            = Pose{};
        p.centre     = {b.x + b.w / 2, b.y + b.h / 2};
        return p;
    }
    if (slot != 0) { // a neighbour that was out of sight rises from under its corner
        p.centre.x = wa.x + wa.w * (slot > 0 ? 0.97 : 0.03);
        p.centre.y = wa.y + wa.h * 1.12;
        p.scale *= 0.6;
        p.z     = -300;
        p.alpha = 0;
        *fog    = 0.5;
        return p;
    }
    if (origin == 3) { // another workspace: from its side, turning to face the centre (lower ids from the left)
        const int curWs = wsNum(sw.ws.lock());
        const int ws    = wsNum(w->m_workspace);
        const int side  = ws < curWs ? -1 : 1;
        p.centre.x += side * 0.25 * wa.w;
        p.z     = -300;
        p.yaw   = -side * 35.0;
        p.alpha = 0;
    } else if (origin == 2) { // minimized: from its slat, slip or bead
        p = boxStartPose(s, w);
    } else {
        p.alpha = 0;
    }
    return p;
}

Pose CManager::carAway(const PHLWINDOW& w, SState& s, const Pose& car, int origin) const {
    const auto mon = w->m_monitor.lock();
    Pose       p   = car;
    if (!mon)
        return p;
    const CBox wa = workArea(mon);
    double     fog = 0;
    if (origin == 0)
        return carOrigin(w, s, car, 0, 0, &fog);
    if (sw.idx >= 0 && sw.idx < (int)sw.order.size() && sw.order[sw.idx].lock() == w) // the selection goes back where it was fetched from
        return carOrigin(w, s, car, origin, 0, &fog);
    p.centre.y += 0.5 * wa.h; // the others sink with the wheel's hub
    p.alpha = 0;
    return p;
}

// ---------------------------------------------------------------------------------------------
// The session

void CManager::carShow(double dim0, bool follow) {
    sw.carInit = false;
    sw.items.clear();
    sw.phi      = (double)sw.tgt;
    sw.vel      = sw.acc = 0;
    sw.carT     = Clock::now();
    sw.leaving  = false;
    sw.escaped  = false;
    sw.homeNow  = sw.homePrev = CBox{0, 0, -1, -1};
    sw.homeIdx  = -1;
    sw.capIdx   = -1;
    sw.capA     = {};
    sw.homeA    = {};
    sw.dim      = {};
    sw.dim.v    = dim0;
    if (!follow) // a swipe that follows the fingers sets the scrim itself
        sw.dim.set(1.0, SCRIM_IN * slowmo(), !animationsOn());
    for (const auto& r : sw.order)
        if (const auto w = windowOf(r); w && Fullscreen::controller()->isFullscreen(w)) {
            auto& s  = ensure(w);
            s.swHold = true;
            attachTransformer(w);
        }
    carBuild();
    carHome();
    swBuildWings();
    if (follow) {
        // at progress 0 every window is still where it lives; the caption comes once the swipe has let go
        for (auto* k : sw.drawn)
            if (auto* s = findByKey(k); s && s->swCar) {
                s->swIn.running = false;
                s->swIn.v = s->swIn.to = 0;
            }
        sw.capIdx = -1;
    } else {
        sw.capIdx = sw.idx;
        sw.capA.set(1.0, (CAP_IN + ENTER_MS * 0.5) * slowmo(), !animationsOn());
    }
    swDamage();
}

void CManager::carStep(int dir, bool rapid) {
    sw.dirLast = dir;
    if (rapid)
        sw.lastRapid = Clock::now();
    sw.spinning = rapid || (sw.spinning && Clock::now() - sw.lastRapid < std::chrono::milliseconds(200));
    sw.capA.set(0.0, CAP_OUT * slowmo(), !animationsOn());
    sw.capIdx = -1;
    if (sw.style == CRADLE && !rapid) {
        // the window that leaves the middle is flung out like the ball of a Newton's cradle
        const int n = (int)sw.order.size();
        if (const auto w = windowOf(sw.order[((sw.idx - dir) % n + n) % n]))
            if (auto* s = find(w))
                s->penW += -dir * 170.0;
    }
    if (!animationsOn()) {
        sw.phi = (double)sw.tgt;
        sw.vel = sw.acc = 0;
    }
    swDamage();
}

void CManager::carCancel() {
    // Esc: the carousel sinks, the scrim goes, focus is untouched
    sw.leaving = true;
    sw.escaped = true;
    sw.selKey  = nullptr;
    sw.leaveA  = {};
    sw.leaveA.set(1.0, ESC_MS * slowmo(), !animationsOn());
    sw.dim.set(0.0, SCRIM_OUT * slowmo(), !animationsOn());
    swDamage();
}

void CManager::carCommit(const PHLWINDOW& w) {
    auto&      st    = ensure(w);
    const bool inCar = st.swDraw && st.swCar;
    const Pose from  = inCar ? st.swCur : Pose{};
    const bool boxed = st.boxed;

    sw.leaving = true;
    sw.escaped = false;
    sw.selKey  = inCar ? w.get() : nullptr;
    if (inCar) {
        // from here the normal poses take over (they follow the window's own glide), drawn above everything until the scrim is gone
        st.swKind      = 0;
        st.swLeaving   = true;
        st.swShadeFrom = st.swShade;
        st.swFog = 0;
    }
    if (boxed)
        unminimize(w, inCar);
    focusRevealed(w);

    if (inCar && animationsOn()) {
        if (auto* ns = find(w)) {
            ns->morphFrom  = from.centre;
            ns->morphScale = from.scale;
            ns->morphDip   = 0;
            ns->morph.v = 0;
            ns->morph.set(1.0, GLIDE_MS * slowmo(), false);
            ns->morphing = ns->morph.running;
            kick(*ns);
        }
    }
    sw.leaveA = {};
    sw.leaveA.set(1.0, COMMIT_MS * slowmo(), !animationsOn());
    sw.dim.set(0.0, SCRIM_OUT * slowmo(), !animationsOn());
    swDamage();
}

// The outline of where the selection lands, once the wheel rests.
void CManager::carHome() {
    const auto mon = sw.mon.lock();
    if (!mon || sw.idx < 0 || sw.idx >= (int)sw.order.size())
        return;
    const auto w = windowOf(sw.order[sw.idx]);
    if (!w)
        return;
    int       ws     = 0;
    const int origin = swOriginOf(w, mon, &ws);
    CBox      b{0, 0, -1, -1};
    int       kind = 0;
    if (origin == 3) {
        kind = ws < wsNum(sw.ws.lock()) ? 1 : 2;
    } else {
        b = homeOf(w);
    }
    sw.homePrev        = sw.homeNow;
    sw.homeKindPrev    = sw.homeKindNow;
    sw.homeWsPrev      = sw.homeWsNow;
    sw.homeRound[1]    = sw.homeRound[0];
    sw.homeNow         = b;
    sw.homeKindNow     = kind;
    sw.homeWsNow       = ws;
    sw.homeRound[0]    = w->presentation().rounding();
    sw.homeIdx         = sw.idx;
    sw.homeA           = {};
    sw.homeA.set(1.0, HOME_MS * slowmo(), !animationsOn());
}

// ---------------------------------------------------------------------------------------------
// Laying the carousel out: one pose per window for this frame.

void CManager::carBuild() {
    const auto mon = sw.mon.lock();
    if (!mon)
        return;
    const int n = (int)sw.order.size();
    if (n < 2)
        return;
    const CBox   wa = workArea(mon);
    const double W = wa.w, H = wa.h;

    struct SCand {
        int    i;
        double d;
    };
    std::vector<SCand> cands;
    const double       range = sw.style == REEL ? 1.6 : 1.5;
    bool               sliding = false;
    for (int i = 0; i < n; ++i) {
        double     d  = offsetOf(i, n, sw.phi);
        const auto w0 = windowOf(sw.order[i]);
        if (const auto* s0 = w0 ? find(w0) : nullptr; s0 && s0->swSlide != 0) {
            const double sl = swSlideOf(*s0); // still sliding to its new slot after the order changed
            d += sl;
            sliding |= sl != 0;
        }
        if (std::abs(d) < range)
            cands.push_back({i, d});
    }
    sw.slideLive = sliding;
    if (sw.spinning && cands.size() > 3) { // a held key spins the wheel: only the three nearest windows are drawn
        std::ranges::sort(cands, [](const SCand& a, const SCand& b) { return std::abs(a.d) < std::abs(b.d); });
        cands.resize(3);
    }

    // the gondolas lean back while the wheel runs and swing forward at the overshoot; a held key keeps them at 6 degrees
    double noriaPitch = 0;
    if (sw.style == NORIA) {
        const double along = sw.vel * sw.dirLast; // slots per second, towards the target
        noriaPitch         = sw.spinning && std::abs(sw.vel) > 1.0 ? -6.0 : std::clamp(-0.045 * 40.0 * along, -9.0, 9.0);
    }

    const bool opening = !sw.carInit;
    const bool instant = !animationsOn();
    sw.items.clear();
    std::vector<void*> seen;

    for (const auto& c : cands) {
        const auto w = windowOf(sw.order[c.i]);
        if (!w || w->m_monitor.lock() != mon)
            continue;
        int       ws     = 0;
        const int origin = swOriginOf(w, mon, &ws);
        const bool placard = origin == 4 || (origin != 0 && origin != 3 && origin != 5 && Fullscreen::controller()->hasFullscreen(mon->m_activeWorkspace) && !Fullscreen::controller()->isFullscreen(w));
        SState*    s       = nullptr;
        const bool target  = c.i == sw.idx;
        if (!placard) {
            if (sw.leaving && (!find(w) || !find(w)->swDraw))
                continue; // nothing new joins a carousel that is going home
            s = &ensure(w);
            if (!s->swDraw) {
                    s->swDraw    = true;
                s->swKind    = 2;
                s->swCar     = true;
                s->swLeaving = false;
                s->swOrigin  = origin;
                s->swWs      = ws;
                s->swCur     = Pose{};
                s->swFog = s->swShade = 0;
                s->penA = s->penW = 0;
                s->swIn = {};
                s->swIn.v = s->swIn.to = 1.0;
                if (std::ranges::find(sw.drawn, (void*)w.get()) == sw.drawn.end()) {
                    sw.drawn.push_back(w.get());
                    m_blurDirty = true;
                }
                attachTransformer(w);
                attachSwitcherTransformer(w);
                s->swKind = 2;
                if (opening) {
                    // the opening: every window travels from where it lives
                    const CBox box = w->getFullWindowBoundingBox();
                    const SLay L   = layout(sw.style, c.d, W, H, box.w, box.h, s, 0, n, target, sw.liftA.v, sw.thumbA.v);
                    Pose       car = L.pose;
                    car.centre.x += wa.x;
                    car.centre.y += wa.y;
                    double fog = 0;
                    s->swOrig    = carOrigin(w, *s, car, origin, target ? 0 : (c.d < 0 ? -1 : 1), &fog);
                    s->swOrigFog = fog;
                    s->swIn      = {};
                    s->swIn.set(1.0, ENTER_MS * slowmo(), instant);
                }
            }
            // The switcher's own transformer instance is only active inside the switcher's draw and has been seen missing
            // at the start of a frame (the ordinary one stays); it is put back here and just before it is drawn.
            attachTransformer(w);
            attachSwitcherTransformer(w);
            s->swOrigin = origin;
            s->swWs     = ws;
            seen.push_back(w.get());
        }

        const CBox box = w->getFullWindowBoundingBox();
        SLay       L   = layout(sw.style, c.d, W, H, box.w, box.h, s, noriaPitch, n, target, sw.liftA.v, sw.thumbA.v);
        Pose       pose = L.pose;
        pose.centre.x += wa.x;
        pose.centre.y += wa.y;
        if (L.hang) {
            L.apex.x += wa.x;
            L.apex.y += wa.y;
        }
        double fog = L.fog, shade = L.shade;

        if (s && s->swRe && s->swIn.v >= 0.999)
            s->swRe = false;
        if (s && s->swIn.v < 0.999) {
            const double e = s->swIn.v;
            pose           = lerpPose(s->swOrig, pose, e);
            fog            = vitro::lerp(s->swOrigFog, fog, e);
            shade          = s->swRe ? vitro::lerp(s->swReShade, shade, e) : shade * e;
        }
        if (sw.leaving && !(s && s->key == sw.selKey)) {
            const double lv = std::clamp(sw.leaveA.v, 0.0, 1.0);
            if (lv > 0) {
                if (s && (origin == 0 || (sw.escaped && target))) {
                    const Pose away = carOrigin(w, *s, pose, origin, 0, &fog);
                    pose            = lerpPose(pose, away, lv);
                } else {
                    Pose down = pose;
                    down.centre.y += 0.5 * H;
                    down.alpha = 0;
                    pose       = lerpPose(pose, down, lv);
                }
                shade *= 1 - lv;
            }
        }
        if (s && s->key == sw.selKey) {
            s->swShade = s->swShadeFrom * (1.0 - std::clamp(sw.leaveA.v, 0.0, 1.0));
            // posed by the normal path from here on (its glide), but still drawn here, above the fading scrim
            SSwitcher::SItem sel;
            sel.w      = w;
            sel.key    = s->key;
            sel.idx    = c.i;
            sel.d      = 0;
            sel.pose   = Pose{};
            sel.shade  = s->swShade;
            sel.origin = origin;
            sel.ws     = ws;
            sw.items.push_back(sel);
            continue;
        }

        SSwitcher::SItem it;
        it.w       = w;
        it.key     = s ? s->key : nullptr;
        it.idx     = c.i;
        it.d       = c.d;
        it.pose    = pose;
        it.fog     = fog;
        it.shade   = shade;
        it.label   = L.label;
        it.origin  = origin;
        it.ws      = ws;
        it.placard = placard;
        it.apex    = L.apex;
        it.hang    = L.hang;
        if (s) {
            s->swCur  = pose;
            s->swFog  = fog;
            s->swShade = shade;
        }
        sw.items.push_back(it);
    }

    // windows closed from the switcher: a ghost shrinks and fades where the window was
    {
        const auto now = Clock::now();
        for (const auto& dd : sw.dying) {
            auto* s = findByKey(dd.key);
            if (!s || !s->swDraw || !s->swCar)
                continue;
            seen.push_back(dd.key); // kept (invisible once faded) until the window is really gone, so its normal draw stays swallowed
            const double t = std::chrono::duration<double, std::milli>(now - dd.t0).count() / (CLOSE_MS * slowmo());
            if (t >= 1.0 && animationsOn())
                continue;
            const double e = animationsOn() ? 1.0 - std::pow(1.0 - std::clamp(t, 0.0, 1.0), 3.0) : 1.0;
            Pose p  = dd.pose;
            p.alpha *= 1.0 - e;
            p.scale *= 1.0 - 0.16 * e;
            SSwitcher::SItem it;
            it.w      = dd.w;
            it.key    = dd.key;
            it.idx    = -1;
            it.d      = dd.d;
            it.pose   = p;
            it.fog    = dd.fog;
            it.shade  = dd.shade * (1.0 - e);
            it.origin = dd.origin;
            it.ws     = dd.ws;
            it.dying  = true;
            s->swCur   = p;
            s->swShade = it.shade;
            s->swFog   = it.fog;
            sw.items.push_back(it);
        }
    }

    // windows that left the range
    const auto drawn = sw.drawn;
    for (auto* k : drawn) {
        if (k == sw.selKey)
            continue;
        if (std::ranges::find(seen, k) == seen.end())
            swRelease(k);
    }
    sw.carInit = true;
}

// ---------------------------------------------------------------------------------------------
// The frame tick: the wheel's spring, the swings, the fades.

void CManager::carTick(const Clock::time_point& now, bool& moving) {
    const auto mon = sw.mon.lock();
    if (!mon) {
        swFinish();
        return;
    }
    const int n = (int)sw.order.size();

    bool       anim = sw.dim.step(now);
    anim |= sw.kA.step(now);
    anim |= sw.styleXf.step(now);
    anim |= sw.scrimIn.step(now);
    anim |= sw.leaveA.step(now);
    anim |= sw.capA.step(now);
    anim |= sw.homeA.step(now);
    anim |= sw.thumbA.step(now);
    anim |= sw.liftA.step(now);

    for (auto* k : sw.drawn)
        if (auto* s = findByKey(k); s && s->swCar)
            anim |= s->swIn.step(now);
    if (sw.gesOpen) {
        // the opening swipe is on the pad: the fingers set the scrim and how far every window has travelled
        sw.dim.running = false;
        sw.dim.v = sw.dim.to = sw.gesP;
        for (auto* k : sw.drawn)
            if (auto* s = findByKey(k); s && s->swCar) {
                s->swIn.running = false;
                s->swIn.v = s->swIn.to = sw.gesP;
            }
        anim = true;
    }

    double dt = std::chrono::duration<double>(now - sw.carT).count();
    sw.carT   = now;
    dt        = std::clamp(dt, 0.0, 0.05) / slowmo();

    bool rest = true;
    if (!sw.leaving && n >= 2) {
        const double err = (double)sw.tgt - sw.phi;
        if (sw.gesTrack) { // a stepping swipe is on the pad: the wheel is where the fingers put it
            sw.phi = (double)sw.tgt + sw.gesX;
            sw.vel = sw.gesV;
            sw.acc = 0;
            rest   = false;
        } else if (!animationsOn()) {
            sw.phi = (double)sw.tgt;
            sw.vel = sw.acc = 0;
        } else if (std::abs(err) > 0.003 || std::abs(sw.vel) > 0.04) {
            const int    steps = std::clamp((int)std::ceil(dt / 0.004), 1, 16);
            const double h     = dt / steps;
            const double v0    = sw.vel;
            for (int i = 0; i < steps; ++i) {
                const double a = W0 * W0 * ((double)sw.tgt - sw.phi) - 2 * ZETA * W0 * sw.vel;
                sw.vel += a * h;
                sw.phi += sw.vel * h;
            }
            sw.acc = dt > 1e-6 ? (sw.vel - v0) / dt : 0;
            rest   = false;
            if (std::abs((double)sw.tgt - sw.phi) <= 0.003 && std::abs(sw.vel) <= 0.04) {
                sw.phi = (double)sw.tgt;
                sw.vel = sw.acc = 0;
                rest            = true;
            }
        } else {
            sw.phi = (double)sw.tgt;
            sw.vel = sw.acc = 0;
        }
        if (sw.spinning && now - sw.lastRapid > std::chrono::milliseconds(200) && rest)
            sw.spinning = false;
        if (rest && sw.shown && !sw.tabHeld && !sw.gesOpen && sw.capIdx != sw.idx) {
            sw.spinning = false;
            sw.capIdx   = sw.idx;
            sw.capA.set(1.0, CAP_IN * slowmo(), !animationsOn());
            carHome();
            anim = true;
        }
        if (sw.shown && !rest)
            anim = true;
    }

    // the swings of Cradle: every window is a pendulum hung from the rail, driven by the rail's own acceleration
    if (sw.style == CRADLE && dt > 0) {
        const double H = workArea(mon).h, W = workArea(mon).w;
        for (const auto& it : sw.items) {
            if (it.placard || !it.key)
                continue;
            auto* s = findByKey(it.key);
            if (!s)
                continue;
            const double t    = sstep(std::min(std::abs(it.d), 1.0));
            const double len  = H * (0.095 + vitro::lerp(0.28, 0.13, t));
            const double zeta = it.idx == sw.idx && rest ? 0.9 : (it.idx == sw.idx ? 0.55 : 0.30);
            const double wp   = 10.0;
            const double drive = 0.05 * (0.375 * W * sw.acc / len) * (180.0 / 3.14159265);
            const int    steps = std::clamp((int)std::ceil(dt / 0.004), 1, 16);
            const double h     = dt / steps;
            for (int i = 0; i < steps; ++i) {
                const double a = drive - wp * wp * s->penA - 2 * zeta * wp * s->penW;
                s->penW += a * h;
                s->penA = std::clamp(s->penA + s->penW * h, -40.0, 40.0);
            }
            if (std::abs(s->penA) < 0.04 && std::abs(s->penW) < 0.8)
                s->penA = s->penW = 0;
            else
                anim = true;
        }
    }

    const bool leaveDone = sw.leaving && !sw.leaveA.running && sw.leaveA.v >= 0.999;
    if (sw.shown && n >= 2 && !leaveDone) {
        carBuild();
        anim |= sw.slideLive || !sw.dying.empty();
        if (sw.active && !sw.leaving && sw.pointerKnown) {
            const auto mon      = sw.mon.lock();
            const auto oldBadge = swToolBadge(mon);
            const int  at       = swPanelOn() ? swPanelAt(sw.pointer) : -1;
            const auto clw      = at == -1 ? swCloseAt(sw.pointer) : nullptr;
            void*      cl       = clw ? (void*)clw.get() : nullptr;
            void*      nh       = nullptr;
            void*      tKey     = nullptr;
            int        tk       = 0;
            if (at == -1) {
                if (cl) {
                    nh = cl;
                } else {
                    bool       onBridge = false;
                    const auto tw       = swToolAt(sw.pointer, &tk, &onBridge);
                    if (tw) {
                        nh   = tw.get();
                        tKey = tk ? tw.get() : nullptr;
                    } else if (const auto cw = swCardAt(sw.pointer)) {
                        nh = cw.get();
                    }
                }
            }
            if (cl != sw.closeHover) {
                void* const prevCl = sw.closeHover;
                sw.closeHover      = cl;
                swDamageCloseBtn(prevCl);
                swDamageCloseBtn(cl);
            }
            if (nh != sw.hoverKey || tKey != sw.toolHoverKey || tk != sw.toolHoverKind) {
                if (oldBadge)
                    swDamageBox(CBox{oldBadge->box}.expand(12.0));
                sw.hoverKey      = nh;
                sw.toolHoverKey  = tKey;
                sw.toolHoverKind = tk;
                if (const auto newBadge = swToolBadge(mon))
                    swDamageBox(CBox{newBadge->box}.expand(12.0));
            }
        }
    }

    if (sw.leaving) {
        const bool dimGone = !sw.dim.running && sw.dim.v <= 0.001 && !sw.dim.to;
        if (leaveDone) {
            const auto drawn = sw.drawn;
            for (auto* k : drawn)
                if (k != sw.selKey)
                    swRelease(k);
            // Keep sw.selKey in sw.items until dimGone releases it, otherwise neither carDraw nor the normal pass renders it.
            std::erase_if(sw.items, [&](const SSwitcher::SItem& it) { return it.key != sw.selKey; });
        }
        if (dimGone && sw.selKey) {
            swRelease(sw.selKey);
            sw.selKey = nullptr;
            sw.items.clear();
        }
    }

    if (sw.dirty || anim) {
        sw.dirty = false;
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    moving |= anim;
    if (sw.active && sw.shown && !rest)
        moving = true;
    if (!sw.active) {
        const bool dimGone = !sw.dim.running && sw.dim.v <= 0.001 && !sw.dim.to;
        if (sw.drawn.empty() && dimGone)
            swFinish();
    }
}

// ---------------------------------------------------------------------------------------------
// Drawing, at the post-windows stage: the scrim, the home outline, the rail, the windows with their shadows,
// tags and labels, then the caption and the strip (or the reel's ladder).

// The vignette, scaled by the backdrop setting: below 1 the texture is drawn fainter, above 1 a second pass deepens it.
void CManager::swScrim(Render::CRenderContext& ctx, double ui, const CBox& full) {
    if (!sw.scrimTex || sw.scrimW != full.w || sw.scrimH != full.h) {
        sw.scrimTex = uiScrim(full.w, full.h);
        sw.scrimW   = full.w;
        sw.scrimH   = full.h;
    }
    const auto   tex = sw.scrimTex;
    const double k   = std::clamp(sw.kA.v, 0.3, 1.5);
    const double a1  = ui * std::min(k, 1.0);
    const double a2  = k > 1.0 ? ui * std::clamp((1.0 - (1.0 - k * 0.7) / 0.3) / 0.7, 0.0, 1.0) : 0.0;
    queue(
        ctx,
        [full, a1, a2, tex](Render::CRenderContext& c) {
            if (!tex || !tex->ok())
                return;
            Render::GL::g_pHyprOpenGL->scissor(c, full);
            Render::GL::g_pHyprOpenGL->renderTexture(c, tex, full, {.a = (float)a1});
            if (a2 > 0.003)
                Render::GL::g_pHyprOpenGL->renderTexture(c, tex, full, {.a = (float)a2});
        },
        full);
}

void CManager::carDraw(Render::CRenderContext& ctx) {
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != sw.mon.lock())
        return;

    const double S = mon->m_scale;
    auto         px = [&](CBox b) {
        b.x -= mon->m_position.x;
        b.y -= mon->m_position.y;
        return b.scale(S);
    };
    const double ui   = std::clamp(sw.dim.v, 0.0, 1.0);
    const CBox   full = CBox{0, 0, mon->m_size.x * S, mon->m_size.y * S};
    const CBox   wa   = workArea(mon);
    const double W = wa.w, H = wa.h;
    const int    n = (int)sw.order.size();
    VDBG("carDraw ui=%.2f items=%zu dim.v=%.2f\n", ui, sw.items.size(), sw.dim.v);

    // the scrim: a vignette, darker toward the corners; the bar above it stays lit
    if (ui > 0.003) {
        swScrim(ctx, ui * (1.0 - std::clamp(sw.scrimIn.v, 0.0, 1.0)), full);
        swDrawWings(ctx, ui);
    }

    // where the selection lands
    if (ui > 0.003 && !sw.leaving) {
        for (int k = 0; k < 2; ++k) {
            const CBox   b    = k == 0 ? sw.homeNow : sw.homePrev;
            const int    kind = k == 0 ? sw.homeKindNow : sw.homeKindPrev;
            const int    ws   = k == 0 ? sw.homeWsNow : sw.homeWsPrev;
            const double a    = ui * (k == 0 ? sw.homeA.v : 1.0 - sw.homeA.v);
            if (a < 0.01)
                continue;
            if (kind != 0) {
                // Skip the small edge chevron when the side-workspace wing visualizer is already showing this workspace.
                if (std::ranges::any_of(sw.wings, [&](const SSwitcher::SWingItem& wi) { return wi.ws == ws; }))
                    continue;
                const auto tex = uiChevron(kind == 1, ws, S, m_fxSw.cur);
                if (!tex || !tex->ok())
                    continue;
                const double bw = tex->m_size.x / S, bh = tex->m_size.y / S;
                const CBox   cb = px(CBox{kind == 1 ? wa.x + 8 : wa.x + wa.w - 8 - bw, wa.y + wa.h * 0.5 - bh / 2, bw, bh});
                queue(
                    ctx,
                    [tex, cb, a](Render::CRenderContext& c) {
                        Render::GL::g_pHyprOpenGL->scissor(c, cb);
                        Render::GL::g_pHyprOpenGL->renderTexture(c, tex, cb, {.a = (float)a});
                    },
                    cb);
                continue;
            }
            if (b.w <= 0 || b.h <= 0)
                continue;
            hlHome(ctx, m_fxSw.cur, px(b), sw.homeRound[k] * S, a, S);
        }
    }

    // Cradle's rail (it fades with the style when the style is changed live)
    auto rail = [&](double ra) {
        if (ra <= 0.003)
            return;
        const double ry = wa.y + 0.035 * H;
        const CBox   rb = px(CBox{wa.x + 0.03 * W, ry - 1, 0.94 * W, 2});
        const CBox   bb = px(CBox{wa.x + 0.03 * W, ry - 6, 0.94 * W, 12});
        const double a  = 0.42 * ra;
        queue(
            ctx,
            [rb, bb, a](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, bb);
                Render::GL::g_pHyprOpenGL->renderRect(c, rb, CHyprColor(0.62, 0.78, 1.0, a), {.round = (int)(rb.h / 2)});
            },
            bb);
    };
    const double xf = std::clamp(sw.styleXf.v, 0.0, 1.0); // 1: the old style's furniture is still there
    if (sw.style == CRADLE)
        rail(ui * (1.0 - xf));
    if (sw.prevStyle == CRADLE && xf > 0.003)
        rail(ui * xf);

    struct SCap {
        SP<Render::ITexture> tex;
        CBox                 box;
        double               a;
    };
    std::vector<SCap> overlay;

    m_swDrawing = true;
    std::vector<const SSwitcher::SItem*> order;
    for (const auto& it : sw.items)
        order.push_back(&it);
    std::ranges::stable_sort(order, [&](const SSwitcher::SItem* a, const SSwitcher::SItem* b) {
        const double ka = std::abs(a->d) - (a->idx == sw.idx ? 0.001 : 0), kb = std::abs(b->d) - (b->idx == sw.idx ? 0.001 : 0);
        return ka > kb;
    });

    double selBottom = -1, selCx = 0;
    int    selIdx = -1;
    double selAlpha = 0;
    double selLeft = 0, selMidY = 0;
    for (const auto* itp : order) {
        const auto& it = *itp;
        const auto  w  = it.w.lock();
        if (!w || !w->mapped())
            continue;
        const double alpha = std::clamp(it.pose.alpha, 0.0, 1.0);
        if (alpha < 0.01)
            continue;
        auto*      sp = it.placard ? nullptr : findByKey(it.key);
        const CBox box = w->getFullWindowBoundingBox();
        const Quad q   = sp ? quadGlobal(*sp, w) : projectQuad(it.pose, cameraFor(mon, {}), box.w, box.h);
        const double round = w->presentation().rounding() * S;
        // the rectangle that lies inside the (maybe rotated or tilted) quad
        const double ix0 = std::max(q.p[0].x, q.p[3].x), ix1 = std::min(q.p[1].x, q.p[2].x);
        const double iy0 = std::max(q.p[0].y, q.p[1].y), iy1 = std::min(q.p[2].y, q.p[3].y);
        if (ix1 <= ix0 || iy1 <= iy0)
            continue;
        const CBox inner = px(CBox{ix0, iy0, ix1 - ix0, iy1 - iy0});
        const CBox qb    = px(CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY});

        // Cradle: two threads from the rail to the top corners
        if (it.hang && ui > 0.003) {
            const Vec2   apex{(it.apex.x - mon->m_position.x) * S, (it.apex.y - mon->m_position.y) * S};
            const double inset = 0.14;
            const Vec2   a{(q.p[0].x + (q.p[1].x - q.p[0].x) * inset - mon->m_position.x) * S, (q.p[0].y + (q.p[1].y - q.p[0].y) * inset - mon->m_position.y) * S};
            const Vec2   b{(q.p[1].x + (q.p[0].x - q.p[1].x) * inset - mon->m_position.x) * S, (q.p[1].y + (q.p[0].y - q.p[1].y) * inset - mon->m_position.y) * S};
            const auto   solid = boxSolid(CHyprColor(0.62, 0.78, 1.0, 1.0));
            const double ta    = 0.55 * ui * alpha * (1.0 - xf);
            const double lw    = std::max(1.0, 1.4 * S);
            const auto   l1 = lineQuad(apex, a, lw), l2 = lineQuad(apex, b, lw);
            const CBox   tb = px(CBox{std::min({it.apex.x, q.minX}) - 4, it.apex.y - 4, std::max(q.maxX - q.minX, 8.0) + 8, q.p[0].y - it.apex.y + 10});
            queue(
                ctx,
                [solid, l1, l2, ta, tb](Render::CRenderContext& c) {
                    meshQuad(c, solid, l1, (float)ta);
                    meshQuad(c, solid, l2, (float)ta);
                },
                tb);
        }

        // the shadow: stacked translucent rounded rects, deeper for the selection
        const double selW  = it.dying ? 0.0 : 1.0 - sstep(std::min(std::abs(it.d), 1.0)); // how much of the selection this window is
        const double lk    = sw.liftA.v * selW;
        const double shade = std::clamp(it.shade, 0.0, 1.0) * alpha * ui;
        if (shade > 0.01) {
            const CBox   wide   = CBox{inner}.expand((50 + 30 * lk) * S);
            const int    layers = it.idx == sw.idx ? 6 + (int)(2 * lk) : 4;
            const double step   = (it.idx == sw.idx ? 5.0 : 4.5) * S;
            queue(
                ctx,
                [inner, wide, shade, round, S, layers, step, lk](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, wide);
                    for (int i = layers; i >= 1; --i) {
                        CBox l = inner;
                        l.expand(i * step);
                        l.y += (7 + 9 * lk) * S;
                        const double la = shade * 0.082 * (1.0 + 1.1 * lk) * (1.0 - (i - 1.0) / layers);
                        Render::GL::g_pHyprOpenGL->renderRect(c, l, CHyprColor(0.0, 0.01, 0.05, la), {.round = (int)(round + i * step)});
                    }
                },
                wide);
        }

        const bool fxSel = !it.dying && !sw.leaving && selW > 0.02;
        const Vec2 shift{-mon->m_position.x, -mon->m_position.y};
        SHlPlane   plane;
        if (fxSel) {
            if (sp) {
                CBox localBox = box;
                localBox.x += shift.x;
                localBox.y += shift.y;
                plane = {poseFor(*sp, localBox, shift, mon), cameraOf(*sp, localBox, shift, mon), box.w, box.h};
            } else {
                Pose p = it.pose;
                p.centre.x += shift.x;
                p.centre.y += shift.y;
                plane = {p, cameraFor(mon, shift), box.w, box.h};
            }
            hlDraw(ctx, m_fxSw, inner, round, alpha * ui * selW, S, true, &plane);
        }

        const CBox fullBox = full;
        if (it.placard) {
            const int og  = it.origin == 4 ? 0 : it.origin;
            auto&     row = swRowOf(w, og, it.ws, S);
            const double aspect = box.w / std::max(1.0, box.h);
            if (!row.texPlacard || std::abs(row.placardAspect - aspect) > 0.02) {
                row.texPlacard    = uiPlacard(w->metadata().appID(), w->metadata().title(), aspect, S);
                row.placardAspect = aspect;
            }
            const auto tex = row.texPlacard;
            const CBox pbx = px(CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY});
            queue(
                ctx,
                [tex, pbx, alpha](Render::CRenderContext& c) {
                    if (!tex || !tex->ok())
                        return;
                    Render::GL::g_pHyprOpenGL->scissor(c, pbx);
                    Render::GL::g_pHyprOpenGL->renderTexture(c, tex, pbx, {.a = (float)alpha});
                },
                pbx);
        } else if (sp && sp->swDraw) {
            const bool decorated = !sp->widget || (g_config.widgetDecorations && g_config.widgetDecorations->value());
            attachSwitcherTransformer(w);
            queue(ctx, [](Render::CRenderContext&) { g_manager->m_swPhase = true; }, fullBox, true);
            g_pHyprRenderer->renderWindow(ctx, w, mon, swPresentation(w), Time::steadyNow(), decorated, Render::RENDER_PASS_ALL);
            queue(ctx, [](Render::CRenderContext&) { g_manager->m_swPhase = false; }, fullBox, true);
        }

        if (fxSel) {
            hlDraw(ctx, m_fxSw, inner, round, alpha * ui * selW, S, false, &plane);
            if (selW > 0.5) {
                sw.fxBox = CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY};
            }
        }

        // the origin badge, top left ("Front", "Minimized", "Workspace 3")
        if (!it.dying) {
            const int  og  = it.origin == 4 ? 0 : it.origin;
            auto&      row = swRowOf(w, og, it.ws, S);
            if (!row.texTag && m_opt.badges)
                row.texTag = uiBadge(og, it.ws, S, false);
            if (row.texTag && row.texTag->ok() && m_opt.badges) {
                const double tw = row.texTag->m_size.x / S, th = row.texTag->m_size.y / S;
                if (q.p[1].x - q.p[0].x > tw + 44) // a thumbnail too small for it gets none
                    overlay.push_back({row.texTag, px(CBox{std::max(q.p[0].x + 8, wa.x + 6), std::max(q.p[0].y + 8, wa.y + 6), tw, th}), 0.97 * alpha * alpha * ui});
            }
            // under a thumbnail: the class and its key
            if (it.label > 0.3 && n >= 2 && ui > 0.003 && m_opt.captions) {
                const bool left = it.d < 0;
                auto&      tex  = left ? row.texLabL : row.texLabR;
                if (!tex)
                    tex = uiThumbLabel(w->metadata().appID(), left ? "⇧Tab" : "Tab", left, S);
                if (tex && tex->ok()) {
                    const double lw = tex->m_size.x / S, lh = tex->m_size.y / S;
                    overlay.push_back({tex, px(CBox{(q.p[3].x + q.p[2].x) / 2 - lw / 2, q.maxY + 7, lw, lh}), alpha * alpha * ui * std::clamp((it.label - 0.3) / 0.7, 0.0, 1.0)});
                }
            }
        }

        if (it.idx == sw.idx) {
            selBottom = q.maxY;
            selCx     = (q.p[3].x + q.p[2].x) / 2;
            selIdx    = it.idx;
            selAlpha  = alpha;
            selLeft   = q.minX;
            selMidY   = (q.minY + q.maxY) / 2;
        }
    }
    m_swDrawing = false;

    // the caption of the selection, once the wheel rests
    if (selIdx >= 0 && !sw.leaving && sw.capA.v > 0.01 && m_opt.captions) {
        if (const auto w = windowOf(sw.order[selIdx])) {
            int       ws     = 0;
            const int origin = swOriginOf(w, mon, &ws);
            auto&     row    = swRowOf(w, origin == 4 ? 0 : origin, ws, S);
            const double maxW = std::min(0.62 * W, 720.0) * S;
            if (!row.texCap || std::abs(row.capW - maxW) > 1) {
                row.texCap = uiCarCaption(w->metadata().appID(), w->metadata().title(), origin == 4 ? 0 : origin, ws, origin == 4 ? "behind the fullscreen window" : "", maxW, S, m_opt.badges);
                row.capW   = maxW;
            }
            if (row.texCap && row.texCap->ok()) {
                const double cw = row.texCap->m_size.x / S, ch = row.texCap->m_size.y / S;
                const double cy = std::min(selBottom + 12, wa.y + H * 0.905 - ch);
                overlay.push_back({row.texCap, px(CBox{selCx - cw / 2, cy, cw, ch}), sw.capA.v * selAlpha * ui});
            }
        }
    }

    // the (x) on every window, hover-only Desktop|Pin capsule badge, and the key hint at the bottom
    if (!sw.leaving) {
        for (const auto& b : swCloseButtons(mon))
            overlay.push_back({uiClose(b.key == sw.closeHover, S), px(CBox{b.c.x - b.r, b.c.y - b.r, 2 * b.r, 2 * b.r}), b.a});
        if (const auto b = swToolBadge(mon)) {
            const int hov = (b->key == sw.toolHoverKey && (sw.toolHoverKind == 1 || sw.toolHoverKind == 2)) ? sw.toolHoverKind : 0;
            overlay.push_back({uiWinToolBadge(S, hov, b->isWidget, b->pinned), px(b->box), b->a});
        }
    }
    if (!sw.leaving && ui > 0.003 && m_opt.hints) {
        const auto hint = uiLegend(swHintItems(), S);
        if (hint && hint->ok()) {
            const double hw = hint->m_size.x / S, hh = hint->m_size.y / S;
            overlay.push_back({hint, px(CBox{wa.x + W / 2 - hw / 2, wa.y + H - 8 - hh, hw, hh}), 0.9 * ui});
        }
    }

    for (const auto& c : overlay) {
        if (c.a < 0.01)
            continue;
        queue(
            ctx,
            [c](Render::CRenderContext& cx) {
                Render::GL::g_pHyprOpenGL->scissor(cx, c.box);
                Render::GL::g_pHyprOpenGL->renderTexture(cx, c.tex, c.box, {.a = (float)c.a});
            },
            c.box);
    }

    if (n < 2 || ui <= 0.003 || !m_opt.strip)
        return;

    // the ladder of Reel or the strip of the others; during a live change of style both are up, one fading out
    auto furniture = [&](int style, double ui) {
    if (ui <= 0.003)
        return;
    if (style == REEL) {
        // the ladder is the edge of the drum: its rows turn with the windows
        struct SRowDraw {
            SP<Render::ITexture> tex;
            CBox                 box;
            double               a;
        };
        std::vector<SRowDraw> draws;
        const double          R = ROW_PITCH / (20.0 * DEG);
        const double          cy = wa.y + 0.45 * H;
        double                nearestD = 99;
        for (int i = 0; i < n; ++i) {
            const double d = offsetOf(i, n, sw.phi);
            if (std::abs(d) > 4.4 || (n == 2 && i != sw.idx && std::abs(d) > 1.01))
                continue;
            const auto w = windowOf(sw.order[i]);
            if (!w)
                continue;
            int       ws     = 0;
            const int origin = swOriginOf(w, mon, &ws);
            auto&     row    = swRowOf(w, origin == 4 ? 0 : origin, ws, S);
            const bool selected = std::abs(d) < 0.5;
            auto&      tex      = selected ? row.texSel : row.tex;
            if (!tex)
                tex = uiSwRow(w->metadata().appID(), w->metadata().title(), origin == 4 ? 0 : origin, ws, selected, S);
            if (!tex || !tex->ok())
                continue;
            const double th = std::min(std::abs(d) * 20.0, 86.0) * DEG * (d < 0 ? -1 : 1);
            const double cs = std::cos(th);
            const double rh = ROW_H * cs, rw = ROW_W + (selected ? 8 : 0);
            const double yc = cy + R * std::sin(th);
            draws.push_back({tex, px(CBox{mon->m_position.x + LADDER_X, yc - rh / 2, rw, rh}), ui * std::pow(cs, 1.6)});
            nearestD = std::min(nearestD, std::abs(d));
        }
        const CBox bounds = px(CBox{wa.x, wa.y, LADDER_X + ROW_W + 20, wa.h});
        queue(
            ctx,
            [draws, bounds](Render::CRenderContext& c) {
                for (const auto& d : draws) {
                    Render::GL::g_pHyprOpenGL->scissor(c, d.box);
                    Render::GL::g_pHyprOpenGL->renderTexture(c, d.tex, d.box, {.a = (float)d.a});
                }
            },
            bounds);
        // the selected row inflates into the window: a thread of light between them
        if (selIdx >= 0 && !sw.leaving) {
            const double x0 = LADDER_X + ROW_W + 10, x1 = selLeft - 8;
            const double a  = ui * selAlpha * (1.0 - sstep(nearestD / 0.5));
            if (x1 > x0 + 4 && a > 0.01) {
                const CBox lb = px(CBox{x0, selMidY - 1, x1 - x0, 2});
                queue(
                    ctx,
                    [lb, a](Render::CRenderContext& c) {
                        Render::GL::g_pHyprOpenGL->scissor(c, lb);
                        Render::GL::g_pHyprOpenGL->renderRect(c, lb, CHyprColor(0.62, 0.78, 1.0, 0.7 * a), {});
                    },
                    lb);
            }
        }
        if (n > 9) {
            const auto more = text(std::to_string(sw.idx + 1) + " / " + std::to_string(n), (int)(12 * S), false);
            if (more && more->ok()) {
                const CBox mb{(LADDER_X + 8) * S, (wa.y - mon->m_position.y + wa.h * 0.45 + 5.2 * ROW_PITCH) * S, more->m_size.x, more->m_size.y};
                queue(
                    ctx,
                    [more, mb, ui](Render::CRenderContext& c) {
                        Render::GL::g_pHyprOpenGL->scissor(c, mb);
                        Render::GL::g_pHyprOpenGL->renderTexture(c, more, mb, {.a = (float)(0.7 * ui)});
                    },
                    mb);
            }
        }
        return;
    }

    // the horizon strip: one glyph per window sliding with the wheel, or a counter when there are many
    const double sy = wa.y + 0.925 * H;
    if (n > 15) {
        const auto more = text(std::to_string(sw.idx + 1) + " / " + std::to_string(n), (int)(14 * S), true);
        if (more && more->ok()) {
            const CBox mb = px(CBox{wa.x + W / 2 - more->m_size.x / S / 2, sy - more->m_size.y / S / 2, more->m_size.x / S, more->m_size.y / S});
            queue(
                ctx,
                [more, mb, ui](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, mb);
                    Render::GL::g_pHyprOpenGL->renderTexture(c, more, mb, {.a = (float)(0.85 * ui)});
                },
                mb);
        }
        return;
    }
    struct SGlyph {
        CBox   box;
        double a, r, g, b;
    };
    std::vector<SGlyph> glyphs;
    const double        pitch = 18;
    for (int i = 0; i < n; ++i) {
        const double d = n == 2 ? (i == sw.idx ? 0.0 : 1.0) : offsetOf(i, n, sw.phi);
        const double sel = 1.0 - sstep(std::min(std::abs(n == 2 ? offsetOf(i, n, sw.phi) : d), 1.0));
        const double gx  = wa.x + W / 2 + (n == 2 ? offsetOf(i, n, sw.phi) : d) * pitch;
        const double gw  = vitro::lerp(6.0, 22.0, sel);
        const double fade = 1.0 - sstep((std::abs(d) - 5.0) / 3.0);
        const double a   = ui * fade * vitro::lerp(0.38, 1.0, sel);
        if (a < 0.02)
            continue;
        glyphs.push_back({px(CBox{gx - gw / 2, sy - 3, gw, 6}), a, vitro::lerp(0.8, 0.62, sel), vitro::lerp(0.86, 0.78, sel), vitro::lerp(0.96, 1.0, sel)});
    }
    const CBox sb = px(CBox{wa.x + W / 2 - 200, sy - 8, 400, 16});
    queue(
        ctx,
        [glyphs, sb](Render::CRenderContext& c) {
            for (const auto& g : glyphs) {
                Render::GL::g_pHyprOpenGL->scissor(c, sb);
                Render::GL::g_pHyprOpenGL->renderRect(c, g.box, CHyprColor(g.r, g.g, g.b, g.a), {.round = (int)(g.box.h / 2)});
            }
        },
        sb);
    };
    if (xf > 0.003 && sw.prevStyle != 0 && sw.prevStyle != sw.style)
        furniture(sw.prevStyle, ui * xf);
    furniture(sw.style, ui * (1.0 - xf));
}

// A fullscreen window alone on its monitor is rendered by itself, with no overlays; the carousel is an overlay, so
// while it is up that window is not treated as solitary (decided just before the frame is rendered).
void CManager::swPreRender() {
    if (!swSessionOn())
        return;
    if (const auto mon = sw.mon.lock(); mon && mon->m_solitaryClient)
        mon->m_solitaryClient.reset();
    // Modal mouse.move cancellation can make Hyprland deduplicate a return to the pre-modal coordinate; keep hover synced.
    if (sw.active && sw.shown && !sw.leaving && sw.pointerKnown && g_pInputManager) {
        const auto cur = g_pInputManager->getMouseCoordsInternal();
        if (std::abs(cur.x - sw.pointer.x) > 0.5 || std::abs(cur.y - sw.pointer.y) > 0.5)
            swOnMove({cur.x, cur.y});
    }
}

// ---------------------------------------------------------------------------------------------
// A live change of style, from the settings panel. The selection, the order and the wheel are kept; every window
// travels from where it is drawn now to its place in the new style, with the same blend the opening uses.

namespace {
    constexpr double RESTYLE_MS = 260, XFADE_MS = 200;
}

void CManager::swRestyle(int style) {
    if (style == sw.style || !sw.active || !sw.shown || sw.leaving)
        return;
    const bool instant = !animationsOn();
    const int  old     = sw.style;
    const auto sel     = sw.idx >= 0 && sw.idx < (int)sw.order.size() ? windowOf(sw.order[sw.idx]) : nullptr;

    if (old != 0 && style != 0) {
        // carousel to carousel: every drawn window blends from its current pose to its new one
        for (const auto& it : sw.items) {
            if (!it.key)
                continue;
            auto* s = findByKey(it.key);
            if (!s || !s->swDraw || !s->swCar)
                continue;
            s->swOrig     = s->swCur;
            s->swOrigFog  = s->swFog;
            s->swReShade  = s->swShade;
            s->swRe       = true;
            s->swIn       = {};
            s->swIn.set(1.0, RESTYLE_MS * slowmo(), instant);
            s->penA = s->penW = 0;
        }
        sw.prevStyle = old;
        sw.styleXf   = {};
        sw.styleXf.v = 1.0;
        sw.styleXf.set(0.0, XFADE_MS * slowmo(), instant);
        sw.style      = style;
        sw.spinning   = false;
        swBuildWings();
        swDamage();
        return;
    }

    if (style == 0) {
        // to Sounding: the selection becomes the candidate and settles at its rest pose, the others leave
        const auto drawn = sw.drawn;
        for (auto* k : drawn) {
            auto* s = findByKey(k);
            if (!s)
                continue;
            s->swCar = false;
            s->swRe  = false;
            s->swIn  = {};
            s->swOrig = {};
            s->swOrigFog = s->penA = s->penW = 0;
            if (sel && k == (void*)sel.get())
                continue;
            s->swLeaving = true;
            if (s->swOrigin == 0 || s->swOrigin == 5) {
                s->swKind = 1;
                swGo(*s, Pose{}, 0, 0, 160, instant);
            } else {
                s->swKind = 2;
                Pose to   = s->swCur;
                to.centre.y += 0.12 * (sw.mon.lock() ? workArea(sw.mon.lock()).h : 400);
                to.alpha = 0;
                swGo(*s, to, s->swFog, 0, 160, instant);
            }
        }
        sw.items.clear();
        sw.style      = 0;
        sw.cand       = nullptr;
        sw.scrimFade  = {};
        sw.scrimFade.v = 1.0;
        sw.scrimFade.set(0.0, XFADE_MS * slowmo(), instant);
        swEnter();
        swBuildWings();
        if (auto* s = findByKey(sw.cand)) { // a longer glide than the lift's own, from where the carousel left it
            s->swA.v       = 0;
            s->swA.running = false;
            s->swA.set(1.0, 240 * slowmo(), instant);
        }
        swDamage();
        return;
    }

    // from Sounding to a carousel: the candidate is the first window of it, the rest travel from where they live
    {
        const auto drawn = sw.drawn;
        for (auto* k : drawn)
            if (k != sw.cand)
                swRelease(k);
        if (auto* s = findByKey(sw.cand); s && s->swDraw) {
            s->swCar       = true;
            s->swKind      = 2;
            s->swLeaving   = false;
            s->swOrig      = s->swCur;
            s->swOrigFog   = s->swFog;
            s->swReShade   = s->swShade;
            s->swRe        = true;
            s->swIn        = {};
            s->swIn.set(1.0, RESTYLE_MS * slowmo(), instant);
        }
        sw.cand         = nullptr;
        sw.pendingEnter = false;
        sw.ladderOnly   = false;
        sw.style        = style;
        sw.prevStyle    = 0;
        sw.styleXf      = {};
        carShow(1.0);
        sw.scrimIn   = {};
        sw.scrimIn.v = 0.7; // the scrim comes up from about where Sounding's dim was
        sw.scrimIn.set(0.0, 200 * slowmo(), instant);
    }
}

// ---------------------------------------------------------------------------------------------
// Closing a window from the switcher: the (x) on every window drawn by it, and Alt+X for the selected one.
//
// The window leaves the order at once, so the wheel closes up and the selection moves to the window that followed it
// (after the last one, the first). The windows that change slot do not jump: each keeps an offset it slides off in
// SLIDE_MS (swSlide). A ghost of the closed window shrinks and fades where it was; the close request itself (Hyprland's
// polite close, not a kill) goes to the app 55% of the way through, so a fast app cannot make the card vanish half way.
// If the app has not closed after about a second (it asked "save changes?"), the window is put back into the order.

double CManager::swSlideOf(const SState& s) const {
    if (s.swSlide == 0)
        return 0;
    const double t = std::chrono::duration<double, std::milli>(Clock::now() - s.swSlideT).count() / (SLIDE_MS * slowmo());
    if (t >= 1.0 || !animationsOn())
        return 0;
    return s.swSlide * std::pow(1.0 - t, 3.0);
}

// Runs `mutate` (which changes sw.order, idx, tgt and phi) and gives every drawn window the offset that keeps it where
// it was on screen, to slide off.
void CManager::swReorder(const std::function<void()>& mutate) {
    const int                             n = (int)sw.order.size();
    std::vector<std::pair<void*, double>> before;
    for (int i = 0; i < n; ++i)
        if (const auto w = windowOf(sw.order[i])) {
            const auto* s = find(w);
            before.push_back({w.get(), offsetOf(i, n, sw.phi) + (s ? swSlideOf(*s) : 0.0)});
        }
    mutate();
    const int n2 = (int)sw.order.size();
    if (n2 < 2)
        return;
    const auto now = Clock::now();
    for (int i = 0; i < n2; ++i) {
        const auto w = windowOf(sw.order[i]);
        auto*      s = w ? find(w) : nullptr;
        if (!s)
            continue;
        const auto it = std::ranges::find_if(before, [&](const auto& b) { return b.first == (void*)w.get(); });
        if (it == before.end())
            continue;
        const double sl = it->second - offsetOf(i, n2, sw.phi);
        if (std::abs(sl) < 0.02 || std::abs(sl) > 3.0) {
            s->swSlide = 0;
            continue;
        }
        s->swSlide  = sl;
        s->swSlideT = now;
    }
}

// Removes order[i]; the selection moves to the window that followed it, and the wheel keeps its turn count. Call it
// from inside swReorder.
void CManager::swDropAt(int i) {
    const double err = (double)sw.tgt - sw.phi;
    sw.order.erase(sw.order.begin() + i);
    const int n2 = (int)sw.order.size();
    if (i < sw.idx) {
        --sw.idx;
        --sw.tgt;
    } else if (i == sw.idx && sw.idx >= n2)
        sw.idx = 0;
    if (n2 >= 2) {
        const long l = n2;
        sw.tgt       = sw.tgt - (((sw.tgt % l) + l) % l) + sw.idx;
        sw.phi       = (double)sw.tgt - err;
    }
}

std::vector<CManager::SCloseBtn> CManager::swCloseButtons(const PHLMONITOR& mon) const {
    std::vector<SCloseBtn> out;
    if (!mon || !sw.active || !sw.shown || sw.leaving || mon != sw.mon.lock() || !m_opt.close)
        return out;
    auto*        self = const_cast<CManager*>(this);
    const double ui   = std::clamp(sw.dim.v, 0.0, 1.0);
    const CBox   wa   = workArea(mon);
    auto         add  = [&](void* key, const PHLWINDOW& w, const Quad& q, double alpha) {
        const double a = alpha * ui;
        if (a < 0.45 || q.maxX - q.minX < 70)
            return;
        SCloseBtn b;
        b.key = key;
        b.w   = w;
        b.a   = a;
        const Vec2 corner = q.back ? q.p[0] : q.p[1]; // the top-right corner of the projected quad
        b.c               = {std::clamp(corner.x - 6, wa.x + b.r + 4, wa.x + wa.w - b.r - 4), std::clamp(corner.y + 6, wa.y + b.r + 4, wa.y + wa.h - b.r - 4)};
        if (self->swPanelOn()) { // the settings panel (or its gear button) sits above the windows at the top right: the (x) steps out of its way
            CBox pb = self->panelAreaBox(mon);
            if (self->m_panelOpen && (self->m_panelPage == 1 || self->m_panelPage == 3))
                pb.h += 130; // the preview card under it
            pb.expand(b.r + 3);
            if (pb.containsPoint(Vector2D{b.c.x, b.c.y}))
                b.c.x = self->panelAreaBox(mon).x - b.r - 8;
        }
        out.push_back(b);
    };
    if (sw.style) {
        for (const auto& it : sw.items) {
            if (it.dying)
                continue;
            const auto w = it.w.lock();
            if (!w || !w->mapped())
                continue;
            const auto* sp  = it.placard ? nullptr : self->findByKey(it.key);
            const CBox  box = w->getFullWindowBoundingBox();
            const Quad  q   = sp ? self->quadGlobal(*sp, w) : projectQuad(it.pose, self->cameraFor(mon, {}), box.w, box.h);
            add(w.get(), w, q, std::clamp(it.pose.alpha, 0.0, 1.0));
        }
    } else {
        for (auto* key : sw.drawn) {
            auto* s = self->findByKey(key);
            if (!s || !s->swDraw || s->swLeaving || s->dead)
                continue;
            const auto w = s->window.lock();
            if (!w || !w->mapped() || w->m_monitor.lock() != mon)
                continue;
            add(key, w, self->quadGlobal(*s, w), s->swKind == 2 ? std::clamp(s->swCur.alpha, 0.0, 1.0) : 1.0);
        }
    }
    return out;
}

PHLWINDOW CManager::swCloseAt(Vec2 pos) const {
    const auto mon = sw.mon.lock();
    PHLWINDOW  best;
    double     bd = 1e9;
    for (const auto& b : swCloseButtons(mon)) {
        const double d = std::hypot(pos.x - b.c.x, pos.y - b.c.y);
        if (d <= b.r + 2 && d < bd) {
            bd   = d;
            best = b.w.lock();
        }
    }
    return best;
}

PHLWINDOW CManager::swCardAt(Vec2 pos) const {
    const auto mon = sw.mon.lock();
    if (!mon || !sw.active || !sw.shown || sw.leaving)
        return nullptr;
    auto* self = const_cast<CManager*>(this);
    if (sw.style) {
        PHLWINDOW best;
        double    bestScore = 1e9;
        for (const auto& it : sw.items) {
            if (it.dying || it.pose.alpha < 0.45)
                continue;
            const auto w = it.w.lock();
            if (!w || !w->mapped())
                continue;
            const auto* sp  = it.placard ? nullptr : self->findByKey(it.key);
            const CBox  box = w->getFullWindowBoundingBox();
            const Quad  q   = sp ? self->quadGlobal(*sp, w) : projectQuad(it.pose, self->cameraFor(mon, {}), box.w, box.h);
            if (!contains(q, pos))
                continue;
            const double score = std::abs(it.d) - (it.idx == sw.idx ? 0.001 : 0.0);
            if (score < bestScore) {
                bestScore = score;
                best      = w;
            }
        }
        return best;
    }
    for (auto it = sw.drawn.rbegin(); it != sw.drawn.rend(); ++it) {
        auto* s = self->findByKey(*it);
        if (!s || !s->swDraw || s->swLeaving || s->dead)
            continue;
        const auto w = s->window.lock();
        if (!w || !w->mapped() || w->m_monitor.lock() != mon)
            continue;
        if (contains(self->quadGlobal(*s, w), pos))
            return w;
    }
    return nullptr;
}

std::optional<CManager::SToolBadge> CManager::swToolBadge(const PHLMONITOR& mon) const {
    if (!mon || !sw.active || !sw.shown || sw.leaving || !sw.hoverKey || mon != sw.mon.lock())
        return std::nullopt;
    auto*        self = const_cast<CManager*>(this);
    const double ui   = std::clamp(sw.dim.v, 0.0, 1.0);
    const CBox   wa   = workArea(mon);

    auto build = [&](const PHLWINDOW& w, const Quad& q, double alpha) -> std::optional<SToolBadge> {
        const double a = alpha * ui;
        if (a < 0.45 || q.maxX - q.minX < 84)
            return std::nullopt;
        constexpr double BW = 120.0, BH = 26.0, GAP = 8.0;
        double           bx    = std::clamp((q.minX + q.maxX - BW) * 0.5, wa.x + 6.0, std::max(wa.x + 6.0, wa.x + wa.w - BW - 6.0));
        const bool       above = q.minY - BH - GAP >= wa.y + 4.0;
        double           by    = above ? (q.minY - BH - GAP) : (q.minY + 10.0);
        if (self->swPanelOn()) {
            CBox pb = self->panelAreaBox(mon);
            if (self->m_panelOpen && (self->m_panelPage == 1 || self->m_panelPage == 3))
                pb.h += 130;
            pb.expand(4.0);
            if (pb.overlaps(CBox{bx, by, BW, BH}))
                bx = std::max(wa.x + 6.0, self->panelAreaBox(mon).x - BW - 8.0);
        }
        const auto* st = self->find(w);
        SToolBadge  b;
        b.key      = w.get();
        b.w        = w;
        b.box      = {bx, by, BW, BH};
        b.bridge   = above ? CBox{bx - 8.0, by - 4.0, BW + 16.0, BH + GAP + 14.0} : CBox{bx - 6.0, by - 6.0, BW + 12.0, BH + 12.0};
        b.deskW    = 86.0;
        b.a        = a;
        b.isWidget = st && st->widget;
        b.pinned   = bool(w->m_state & Desktop::View::WINDOW_STATE_PINNED);
        return b;
    };

    if (sw.style) {
        for (const auto& it : sw.items) {
            if (it.dying || it.key != sw.hoverKey)
                continue;
            const auto w = it.w.lock();
            if (!w || !w->mapped())
                continue;
            const auto* sp  = it.placard ? nullptr : self->findByKey(it.key);
            const CBox  box = w->getFullWindowBoundingBox();
            const Quad  q   = sp ? self->quadGlobal(*sp, w) : projectQuad(it.pose, self->cameraFor(mon, {}), box.w, box.h);
            return build(w, q, std::clamp(it.pose.alpha, 0.0, 1.0));
        }
    } else {
        for (auto* key : sw.drawn) {
            if (key != sw.hoverKey)
                continue;
            auto* s = self->findByKey(key);
            if (!s || !s->swDraw || s->swLeaving || s->dead)
                continue;
            const auto w = s->window.lock();
            if (!w || !w->mapped() || w->m_monitor.lock() != mon)
                continue;
            return build(w, self->quadGlobal(*s, w), s->swKind == 2 ? std::clamp(s->swCur.alpha, 0.0, 1.0) : 1.0);
        }
    }
    return std::nullopt;
}

PHLWINDOW CManager::swToolAt(Vec2 pos, int* kindOut, bool* onBridgeOut) const {
    if (onBridgeOut)
        *onBridgeOut = false;
    if (kindOut)
        *kindOut = 0;
    const auto mon = sw.mon.lock();
    if (const auto b = swToolBadge(mon)) {
        if (b->box.containsPoint(Vector2D{pos.x, pos.y})) {
            if (kindOut)
                *kindOut = pos.x < b->box.x + b->deskW ? 1 : 2;
            return b->w.lock();
        }
        if (onBridgeOut && b->bridge.containsPoint(Vector2D{pos.x, pos.y})) {
            *onBridgeOut = true;
            return b->w.lock();
        }
    }
    return nullptr;
}

void CManager::swCloseSelected() {
    if (!sw.active || !sw.shown || sw.leaving || sw.idx < 0 || sw.idx >= (int)sw.order.size())
        return;
    if (const auto w = windowOf(sw.order[sw.idx]))
        swCloseWindow(w);
}

void CManager::swCloseWindow(const PHLWINDOW& w) {
    if (!w || !sw.active || !sw.shown || sw.leaving)
        return;
    int i = -1;
    for (size_t k = 0; k < sw.order.size(); ++k)
        if (sw.order[k].lock() == w) {
            i = (int)k;
            break;
        }
    if (i < 0)
        return;

    SSwitcher::SDying dd;
    dd.key    = w.get();
    dd.w      = w;
    dd.t0     = Clock::now();
    dd.oldIdx = i;
    const auto mon = sw.mon.lock();
    if (mon)
        dd.origin = swOriginOf(w, mon, &dd.ws);
    auto* s = find(w);
    if (sw.style) {
        for (const auto& it : sw.items)
            if (it.key == (void*)w.get() && !it.dying) {
                dd.pose = it.pose;
                dd.fog  = it.fog;
                dd.shade = it.shade;
                dd.d    = it.d;
                break;
            }
    } else if (s && s->swDraw && sw.cand == (void*)w.get()) {
        // Sounding: the candidate shrinks and fades where it stands
        sw.cand = nullptr;
        Pose from;
        if (s->swKind == 1) {
            const CBox b = w->getFullWindowBoundingBox();
            from.centre  = {b.x + b.w / 2, b.y + b.h / 2};
            from.z       = s->swCur.z;
        } else
            from = s->swCur;
        s->swKind    = 2;
        s->swCur     = from;
        s->swLeaving = true;
        Pose to      = from;
        to.alpha     = 0;
        to.scale *= 0.88;
        swGo(*s, to, s->swFog, 0, CLOSE_MS * 0.9, !animationsOn());
    }
    sw.dying.push_back(dd);
    if (!animationsOn())
        swFlushClose();

    swReorder([&] { swDropAt(i); });
    sw.closeHover    = nullptr;
    sw.hoverKey      = nullptr;
    sw.toolHoverKey  = nullptr;
    sw.toolHoverKind = 0;
    if (sw.order.size() < 2) {
        swCancel(); // nothing left to switch to: the session ends the way Esc ends it
        return;
    }
    sw.capIdx = -1;
    sw.capA.set(0.0, CAP_OUT * slowmo(), !animationsOn());
    swBuildWings();
    if (!sw.style) {
        sw.pendingEnter = false;
        swEnter(); // Sounding: the next window comes in
    }
    swDamage();
}

// Sends the close requests that are still waiting (the session is ending).
void CManager::swFlushClose() {
    for (auto& dd : sw.dying) {
        if (dd.closed)
            continue;
        dd.closed = true;
        if (const auto w = windowOf(dd.w))
            (void)Config::Actions::closeWindow(w);
    }
}

// The close request, then: ghosts that are done, and a window that would not close coming back.
void CManager::swDyingTick(const Clock::time_point& now) {
    for (auto it = sw.dying.begin(); it != sw.dying.end();) {
        auto&        dd = *it;
        const double ms = std::chrono::duration<double, std::milli>(now - dd.t0).count();
        if (!dd.closed && ms >= 0.55 * CLOSE_MS * slowmo()) {
            dd.closed = true;
            if (const auto w = windowOf(dd.w))
                (void)Config::Actions::closeWindow(w);
        }
        const auto w = windowOf(dd.w);
        if (!w) { // gone: the ghost's state goes with it
            if (auto* s = findByKey(dd.key); s && s->swDraw)
                swRelease(dd.key);
            it = sw.dying.erase(it);
            continue;
        }
        if (dd.closed && ms > 1100 * slowmo()) { // it did not close (it is asking something): back into the carousel
            const PHLWINDOWREF ref = dd.w;
            const int          at  = std::min(dd.oldIdx, (int)sw.order.size());
            it = sw.dying.erase(it);
            swReorder([&] {
                const double err = (double)sw.tgt - sw.phi;
                sw.order.insert(sw.order.begin() + at, ref);
                if (at <= sw.idx) {
                    ++sw.idx;
                    ++sw.tgt;
                }
                const long l = (long)sw.order.size();
                sw.tgt       = sw.tgt - (((sw.tgt % l) + l) % l) + sw.idx;
                sw.phi       = (double)sw.tgt - err;
            });
            sw.capIdx = -1;
            swDamage();
            continue;
        }
        ++it;
    }
}
