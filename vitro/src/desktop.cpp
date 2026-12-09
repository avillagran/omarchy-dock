#include "vitro.hpp"
#include "swutil.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/LayerShell.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <algorithm>
#include <cmath>
#include <format>

using namespace vitro;

// Show Desktop (reveal): parts normal windows on the active workspace out to their nearest monitor edge so
// the desktop and all desktop widgets are unobstructed and directly interactive.
//
// Two configurable visual styles:
//   * 0 ("thumbs"): live 3D miniature thumbnails tucked neatly along the nearest monitor edge (default for 4-finger pinch).
//   * 1 ("edges"):  macOS-style perimeter peek where windows slide almost off-screen leaving a live translucent edge (default for 4-finger up/down).

namespace {
    constexpr uint32_t BTN_LEFT_CODE = 272;
    constexpr uint32_t KEY_ESC_CODE  = 1;

    std::string lowerStr(std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    }

    int parseStyleStr(const std::string& raw) {
        const std::string v = lowerStr(raw);
        if (v == "off" || v == "none")
            return -2;
        if (v == "edges" || v == "edge")
            return 1;
        if (v == "thumbs" || v == "thumb" || v == "mini")
            return 0;
        return -1;
    }

    int defaultStyle() {
        return lowerStr(optStr("desktop_style")) == "edges" ? 1 : 0;
    }

    int resolveGestureStyle(const std::string& mode, bool isPinch) {
        const std::string m = lowerStr(mode);
        if (m == "thumbs" || m == "thumb")
            return 0;
        if (m == "edges" || m == "edge")
            return 1;
        if (m == "pinch" || (m.empty() && isPinch)) {
            const int s = parseStyleStr(optStr("desktop_pinch_style"));
            return s == -1 ? 0 : s;
        }
        const int s = parseStyleStr(optStr("desktop_swipe_style"));
        return s == -1 ? 1 : s;
    }
}

void CManager::deskBegin(int style) {
    if (desk.active) {
        if (style >= 0 && style != desk.style) {
            desk.style = style;
            deskLayout();
        }
        return;
    }
    if (ov.active)
        ovEnd();
    if (sw.active || sw.visual)
        swFinish();
    lowerAllRaised(true);

    const auto mon = Desktop::focusState()->monitor();
    const auto ws  = mon ? mon->m_activeWorkspace : nullptr;
    if (!mon || !ws)
        return;

    std::vector<PHLWINDOW> list;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || w->onSpecialWorkspace())
            continue;
        if (w->m_monitor.lock() != mon || w->m_workspace != ws)
            continue;
        if (w->m_state & Desktop::View::WINDOW_STATE_PINNED)
            continue;
        if (const auto* s = find(w); s && (s->widget || s->boxed || s->dead))
            continue;
        list.push_back(w);
    }
    if (list.empty())
        return;

    desk         = SDesktop{};
    desk.active  = true;
    desk.open    = false;
    desk.style   = style >= 0 ? style : defaultStyle();
    desk.mon     = mon;
    desk.ws      = ws;
    desk.p.v     = 0.0;
    desk.p.to    = 0.0;

    for (const auto& w : list) {
        auto& s         = ensure(w);
        s.deskItem      = true;
        s.deskUnblocked = false;
        s.deskHover     = {};
        desk.items.push_back(w.get());
        syncInputBlock(s);
        attach(s);
    }

    deskLayout();

    // Release focus from any parted window so typing does not go into an off-screen window while using the desktop.
    if (const auto cur = Desktop::focusState()->window()) {
        if (const auto* cs = find(cur); cs && cs->deskItem)
            Desktop::focusState()->fullWindowFocus(nullptr, Desktop::FOCUS_REASON_CLICK);
    }
}

void CManager::deskLayout() {
    const auto mon = desk.mon.lock();
    if (!mon || desk.items.empty())
        return;

    const CBox   wa = swu::workArea(mon);
    const double cx = wa.x + wa.w * 0.5, cy = wa.y + wa.h * 0.5;

    struct SEntry {
        SState* s;
        CBox    box;
        Vec2    centre;
    };
    std::vector<SEntry> byEdge[4]; // 0=left, 1=right, 2=top, 3=bottom

    for (auto* key : desk.items) {
        auto* s = findByKey(key);
        if (!s || !s->deskItem)
            continue;
        const auto w = s->window.lock();
        if (!w)
            continue;
        const CBox   b  = w->getFullWindowBoundingBox();
        const Vec2   wc = {b.x + b.w * 0.5, b.y + b.h * 0.5};
        const double nx = (wc.x - cx) / std::max(1.0, wa.w);
        const double ny = (wc.y - cy) / std::max(1.0, wa.h);

        int edge = 1; // dead-center single window defaults neatly to the right edge
        if (std::abs(nx) < 0.02 && std::abs(ny) < 0.02) {
            edge = 1;
        } else if (std::abs(nx) >= std::abs(ny)) {
            edge = nx < 0.0 ? 0 : 1;
        } else {
            edge = ny < 0.0 ? 2 : 3;
        }
        s->deskEdge = edge;
        byEdge[edge].push_back({s, b, wc});
    }

    if (desk.style == 0) {
        // Mode A ("thumbs"): sleek, near-perpendicular live 3D spines hugging the nearest screen border.
        // Because the perspective camera sits at screen centre, a panel at the left/right border is already viewed
        // along a ray angled `thetaCam` off-axis (~24 deg). Adding `thetaCam * 0.92` to the requested apparent angle
        // makes the panel truly ~80 deg perpendicular to the viewer's eye while staying safely front-facing (q.back == false).
        const double gap    = 12.0;
        const double margin = 8.0;
        const double angle  = std::clamp(optNum("desktop_angle"), 45.0, 85.0);
        const double zDepth = -180.0;
        const Camera cam    = cameraFor(mon, {});

        for (int e = 0; e < 4; ++e) {
            auto& grp = byEdge[e];
            if (grp.empty())
                continue;
            const bool vertical = (e == 0 || e == 1);
            std::ranges::sort(grp, [&](const SEntry& a, const SEntry& b) {
                return vertical ? (a.centre.y < b.centre.y) : (a.centre.x < b.centre.x);
            });

            const double halfAxis = vertical ? (wa.w * 0.5) : (wa.h * 0.5);
            const double thetaCam = std::atan2(halfAxis, std::max(1.0, cam.dist - zDepth)) / DEG;
            const double worldAng = std::min(89.0 + thetaCam - 6.0, angle + thetaCam * 0.92);

            const int    k        = (int)grp.size();
            const double maxSpan  = vertical ? (wa.h * 0.72) : (wa.w * 0.70);
            const double slotLim  = std::min(vertical ? (wa.h * 0.30) : (wa.w * 0.26), std::max(64.0, (maxSpan - gap * (k - 1)) / k));
            const double maxDepth = vertical ? (wa.w * 0.052) : (wa.h * 0.065);

            // First fit each window's scale using exact perspective projection so no blade can ever intrude on the desktop.
            std::vector<double> scales(k), spans(k);
            double              total = gap * (k - 1);
            for (int i = 0; i < k; ++i) {
                const double bw = std::max(1.0, grp[i].box.w), bh = std::max(1.0, grp[i].box.h);
                double       sc = std::clamp(std::min(slotLim / (vertical ? bh : bw), 0.34), 0.12, 0.34);

                Pose probe;
                probe.z     = zDepth;
                probe.yaw   = (e == 0) ? worldAng : (e == 1 ? -worldAng : 0.0);
                probe.pitch = (e == 2) ? -worldAng : (e == 3 ? worldAng : 0.0);
                for (int iter = 0; iter < 4; ++iter) {
                    probe.scale  = sc;
                    probe.centre = (e == 0) ? Vec2{wa.x + margin + maxDepth * 0.5, cy}
                                 : (e == 1) ? Vec2{wa.x + wa.w - margin - maxDepth * 0.5, cy}
                                 : (e == 2) ? Vec2{cx, wa.y + margin + maxDepth * 0.5}
                                            : Vec2{cx, wa.y + wa.h - margin - maxDepth * 0.5};
                    for (int a = 0; a < 2; ++a) {
                        const Quad q = projectQuad(probe, cam, bw, bh);
                        if (e == 0)
                            probe.centre.x += (wa.x + margin) - q.minX;
                        else if (e == 1)
                            probe.centre.x += (wa.x + wa.w - margin) - q.maxX;
                        else if (e == 2)
                            probe.centre.y += (wa.y + margin) - q.minY;
                        else
                            probe.centre.y += (wa.y + wa.h - margin) - q.maxY;
                    }
                    const Quad   q     = projectQuad(probe, cam, bw, bh);
                    const double projD = vertical ? (q.maxX - q.minX) : (q.maxY - q.minY);
                    const double projS = vertical ? (q.maxY - q.minY) : (q.maxX - q.minX);
                    double       ratio = 1.0;
                    if (projD > maxDepth && projD > 1.0)
                        ratio = std::min(ratio, maxDepth / projD);
                    if (projS > slotLim && projS > 1.0)
                        ratio = std::min(ratio, slotLim / projS);
                    if (ratio >= 0.995)
                        break;
                    sc = std::clamp(sc * ratio, 0.10, 0.34);
                }

                probe.scale  = sc;
                const Quad q = projectQuad(probe, cam, bw, bh);
                scales[i]    = sc;
                spans[i]     = std::max(40.0, vertical ? (q.maxY - q.minY) : (q.maxX - q.minX));
                total += spans[i];
            }

            double cur = (vertical ? cy : cx) - total * 0.5;
            for (int i = 0; i < k; ++i) {
                const double bw = grp[i].box.w, bh = grp[i].box.h;
                Pose         p;
                p.scale = scales[i];
                p.z     = zDepth;
                p.alpha = 0.96;
                if (e == 0) {
                    p.yaw    = worldAng;
                    p.centre = {wa.x + margin + maxDepth * 0.5, cur + spans[i] * 0.5};
                } else if (e == 1) {
                    p.yaw    = -worldAng;
                    p.centre = {wa.x + wa.w - margin - maxDepth * 0.5, cur + spans[i] * 0.5};
                } else if (e == 2) {
                    p.pitch  = -worldAng;
                    p.centre = {cur + spans[i] * 0.5, wa.y + margin + maxDepth * 0.5};
                } else {
                    p.pitch  = worldAng;
                    p.centre = {cur + spans[i] * 0.5, wa.y + wa.h - margin - maxDepth * 0.5};
                }
                // Align the exact perspective-projected outer edge flush against the screen border.
                for (int iter = 0; iter < 4; ++iter) {
                    const Quad q = projectQuad(p, cam, bw, bh);
                    if (e == 0)
                        p.centre.x += (wa.x + margin) - q.minX;
                    else if (e == 1)
                        p.centre.x += (wa.x + wa.w - margin) - q.maxX;
                    else if (e == 2)
                        p.centre.y += (wa.y + margin) - q.minY;
                    else
                        p.centre.y += (wa.y + wa.h - margin) - q.maxY;
                }
                grp[i].s->deskPose = p;
                cur += spans[i] + gap;
            }
        }
    } else {
        // Mode B ("edges"): macOS-style perimeter edge peek.
        const double peek  = std::clamp(optNum("desktop_peek"), 18.0, 120.0);
        const double scale = 0.96;
        for (int e = 0; e < 4; ++e) {
            for (auto& it : byEdge[e]) {
                const double tw = it.box.w * scale, th = it.box.h * scale;
                Pose         p;
                p.scale = scale;
                p.alpha = 0.88;
                p.z     = -10.0;
                if (e == 0)
                    p.centre = {wa.x + peek - tw * 0.5, it.centre.y};
                else if (e == 1)
                    p.centre = {wa.x + wa.w - peek + tw * 0.5, it.centre.y};
                else if (e == 2)
                    p.centre = {it.centre.x, wa.y + peek - th * 0.5};
                else
                    p.centre = {it.centre.x, wa.y + wa.h - peek + th * 0.5};
                it.s->deskPose = p;
            }
        }
    }
}

void CManager::deskOpen(int style) {
    if (!desk.active)
        deskBegin(style);
    else if (style >= 0 && style != desk.style) {
        desk.style = style;
        deskLayout();
    }
    if (!desk.active)
        return;
    desk.open    = true;
    desk.gesture = false;
    if (animationsOn()) {
        desk.blurOff = true;
        syncBlur(); // avoid double-pass blur + Kawase stall on opening frame 1
    }
    const double ms = std::min(220.0, durationMs() * 0.78) * slowmo();
    desk.p.set(1.0, ms, !animationsOn());
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = desk.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::deskClose(PHLWINDOW focusTarget, bool instant) {
    if (!desk.active)
        return;
    desk.open    = false;
    desk.gesture = false;
    desk.hovered = nullptr;
    if (focusTarget)
        desk.focusOnEnd = focusTarget;
    else if (instant)
        desk.focusOnEnd.reset();
    for (auto* key : desk.items) {
        if (auto* s = findByKey(key)) {
            s->deskHover.set(0.0, 100, true);
            s->deskUnblocked = true;
            syncInputBlock(*s);
        }
    }
    if (instant || !animationsOn()) {
        deskEnd(focusTarget);
        return;
    }
    const double ms = std::min(220.0, durationMs() * 0.78) * slowmo();
    desk.p.set(0.0, ms, false);
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = desk.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::deskToggle(int style) {
    if (desk.active && desk.open) {
        if (style >= 0 && style != desk.style) {
            desk.style = style;
            deskLayout();
            if (Animation::mgr())
                Animation::mgr()->requestTick();
            if (const auto mon = desk.mon.lock()) {
                g_pHyprRenderer->damageMonitor(mon);
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
            return;
        }
        deskClose();
    } else {
        deskOpen(style);
    }
}

void CManager::deskEnd(PHLWINDOW focusTarget) {
    const auto mon = desk.mon.lock();
    const auto tgt = focusTarget ? focusTarget : desk.focusOnEnd.lock();
    desk.blurOff   = false;
    syncBlur();
    for (auto* key : desk.items) {
        if (auto* s = findByKey(key)) {
            s->deskItem      = false;
            s->deskUnblocked = false;
            s->deskHover     = {};
            syncInputBlock(*s);
            if (const auto w = s->window.lock())
                damage(w);
            if (s->settled())
                forget(key);
        }
    }
    desk = SDesktop{};
    if (tgt && tgt->mapped()) {
        (void)Config::Actions::focus(tgt);
        if (tgt->isFloating())
            (void)Config::Actions::alterZOrder("top", tgt);
    }
    if (mon) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::deskTick(const Clock::time_point& now, bool& moving) {
    if (!desk.active)
        return;

    const bool pChanged = !desk.gesture && desk.p.step(now);
    bool       hChanged = false;
    auto       damageBlade = [&](SState* s) {
        const auto w = s ? s->window.lock() : nullptr;
        if (!s || !w)
            return;
        const Quad q = quadGlobal(*s, w);
        // Generous box covering both the hovered blade swing and its caption pill below/above.
        g_pHyprRenderer->damageBox(CBox{q.minX - 140.0, q.minY - 64.0, (q.maxX - q.minX) + 280.0, (q.maxY - q.minY) + 128.0});
        damageIfMoved(*s, w);
    };

    for (auto* key : desk.items) {
        auto* s = findByKey(key);
        if (!s || !s->deskItem)
            continue;
        const double want = (desk.open && desk.hovered == key) ? 1.0 : 0.0;
        if (s->deskHover.to != want)
            s->deskHover.set(want, 120 * slowmo(), !animationsOn());
        if (s->deskHover.step(now)) {
            hChanged = true;
            if (!pChanged)
                damageBlade(s);
        }
    }

    if (pChanged || hChanged) {
        moving = true;
        if (const auto mon = desk.mon.lock()) {
            if (pChanged)
                g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }

    if (!desk.gesture && !desk.p.running && desk.p.v <= 0.001 && !desk.open)
        deskEnd();
}

void CManager::deskOnMove(Vec2 pos) {
    if (!desk.active || !desk.open || desk.p.v < 0.35) {
        desk.hovered = nullptr;
        return;
    }
    void* hit = nullptr;
    for (auto it = desk.items.rbegin(); it != desk.items.rend(); ++it) {
        auto* s = findByKey(*it);
        if (!s || !s->deskItem || s->dead)
            continue;
        const auto w = s->window.lock();
        if (!w || !w->mapped())
            continue;
        if (contains(quadGlobal(*s, w), pos)) {
            hit = *it;
            break;
        }
    }
    if (hit != desk.hovered) {
        void* const prev = desk.hovered;
        desk.hovered     = hit;
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        if (const auto mon = desk.mon.lock()) {
            auto damageKey = [&](void* k) {
                auto* s = findByKey(k);
                const auto w = s ? s->window.lock() : nullptr;
                if (!s || !w)
                    return;
                const Quad q = quadGlobal(*s, w);
                g_pHyprRenderer->damageBox(CBox{q.minX - 140.0, q.minY - 64.0, (q.maxX - q.minX) + 280.0, (q.maxY - q.minY) + 128.0});
            };
            damageKey(prev);
            damageKey(hit);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

bool CManager::deskOnButton(bool press, uint32_t button, Vec2 pos) {
    if (!desk.active || !desk.open || desk.p.v < 0.35 || button != BTN_LEFT_CODE)
        return false;
    const auto mon = desk.mon.lock();
    if (!mon)
        return false;

    // Top/overlay layers (bar, dock, menus) always keep their clicks.
    Desktop::CViewHitTester ht{*Desktop::viewState()};
    PHLLS                   foundLayer = nullptr;
    Vector2D                layerCoords;
    ht.layerSurfaceAt(Vector2D{pos.x, pos.y}, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP], &layerCoords, &foundLayer);
    if (!foundLayer)
        ht.layerSurfaceAt(Vector2D{pos.x, pos.y}, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], &layerCoords, &foundLayer);
    if (foundLayer)
        return false;

    PHLWINDOW hitWin;
    for (auto it = desk.items.rbegin(); it != desk.items.rend(); ++it) {
        auto* s = findByKey(*it);
        if (!s || !s->deskItem || s->dead)
            continue;
        const auto w = s->window.lock();
        if (!w || !w->mapped())
            continue;
        if (contains(quadGlobal(*s, w), pos)) {
            hitWin = w;
            break;
        }
    }
    if (!hitWin)
        return false;

    if (press)
        deskClose(hitWin, false);
    return true;
}

bool CManager::deskOnKey(uint32_t code, bool press) {
    if (!desk.active || !desk.open || code != KEY_ESC_CODE)
        return false;
    // Never steal Esc from a desktop widget the user is actively typing in (e.g. nvim / btop).
    if (const auto cur = Desktop::focusState()->window()) {
        if (const auto* s = find(cur); s && s->widget)
            return false;
    }
    if (press)
        deskClose();
    return true;
}

void CManager::deskDrawOverlay(Render::CRenderContext& ctx) {
    if (!desk.active || desk.p.v <= 0.25 || !desk.hovered)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != desk.mon.lock())
        return;
    auto* s = findByKey(desk.hovered);
    if (!s || !s->deskItem)
        return;
    const auto w = s->window.lock();
    if (!w || !w->mapped())
        return;

    const double S = mon->m_scale;
    const double a = std::clamp(desk.p.v * s->deskHover.v, 0.0, 1.0);
    if (a <= 0.01)
        return;

    const Quad q  = quadGlobal(*s, w);
    CBox       qb = {q.minX - mon->m_position.x, q.minY - mon->m_position.y, q.maxX - q.minX, q.maxY - q.minY};
    const CBox px = qb.copy().scale(S);

    // In edges mode (flat peeking borders), draw a sleek accent line along the inner peeking edge.
    if (desk.style == 1) {
        const double     bw = 2.5 * S;
        const CHyprColor col(0.62F, 0.80F, 1.0F, (float)(0.90 * a));
        CBox             line = px;
        if (s->deskEdge == 0)
            line = {px.x + px.w - bw, px.y, bw, px.h};
        else if (s->deskEdge == 1)
            line = {px.x, px.y, bw, px.h};
        else if (s->deskEdge == 2)
            line = {px.x, px.y + px.h - bw, px.w, bw};
        else
            line = {px.x, px.y, px.w, bw};
        Render::GL::g_pHyprOpenGL->scissor(ctx, line);
        Render::GL::g_pHyprOpenGL->renderRect(ctx, line, col, {});
    }

    // In thumbs mode, show a clean frosted title pill right under the hovered 3D panel (no boxy frame fighting perspective).
    if (desk.style == 0) {
        const std::string title = w->metadata().title();
        if (!title.empty()) {
            auto tex = uiCaption(title, S);
            if (tex && tex->m_size.x > 0 && tex->m_size.y > 0) {
                const double tw = tex->m_size.x / S, th = tex->m_size.y / S;
                const CBox   wa = swu::workArea(mon);
                double       lx = std::clamp(q.minX + (q.maxX - q.minX - tw) * 0.5, wa.x + 8.0, std::max(wa.x + 8.0, wa.x + wa.w - tw - 8.0));
                double       ly = q.maxY + 6.0;
                if (ly + th > wa.y + wa.h - 6.0)
                    ly = q.minY - th - 6.0;
                CBox lb = {lx - mon->m_position.x, ly - mon->m_position.y, tw, th};
                lb.scale(S);
                Render::GL::g_pHyprOpenGL->scissor(ctx, lb);
                Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, lb, {.a = (float)(0.95 * a)});
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// 1-to-1 gestures: 4-finger pinch (spread out / pinch in) and 4-finger vertical swipe (up / down)

bool CManager::deskGestureStart(const std::string& mode, bool isPinch, const std::string& dir, double dy, double scale) {
    const int style = resolveGestureStyle(mode, isPinch);
    if (style == -2)
        return false; // disabled via config/settings

    if (!desk.active) {
        const bool opening = isPinch ? (dir == "PINCH_OUT" || scale > 1.0) : (dir == "UP" || dy < -0.5);
        if (!opening)
            return false;
        deskBegin(style);
        if (!desk.active)
            return false;
    } else if (desk.open && style != desk.style) {
        const bool opening = isPinch ? (dir == "PINCH_OUT" || scale > 1.0) : (dir == "UP" || dy < -0.5);
        if (opening) {
            desk.style = style;
            deskLayout();
        }
    }

    desk.gesture  = true;
    desk.isPinch  = isPinch;
    desk.gesStart = desk.p.v;
    desk.gesAcc   = 0.0;
    desk.gesVel   = 0.0;
    desk.gesT     = Clock::now();
    desk.p.running = false;
    vlog(std::format("desktop gesture start mode={} isPinch={} dir={} dy={:.2f} scale={:.3f} style={} startP={:.3f}", mode, isPinch, dir, dy, scale, desk.style, desk.gesStart));
    deskGestureUpdate(dy, scale);
    return true;
}

void CManager::deskGestureUpdate(double dy, double scale) {
    if (!desk.active || !desk.gesture)
        return;

    const auto   now = Clock::now();
    const double dt  = std::max(0.012, std::chrono::duration<double>(now - desk.gesT).count());
    desk.gesT        = now;

    double nextP = desk.p.v;
    if (desk.isPinch) {
        const double dp = std::log(std::max(0.1, scale)) / 0.48;
        nextP           = std::clamp(desk.gesStart + dp, 0.0, 1.0);
    } else {
        const double dist = std::max(110.0, optNum("gesture_distance") * 0.85);
        desk.gesAcc += -dy; // swipe up (negative dy) reveals desktop; swipe down brings windows back
        nextP = std::clamp(desk.gesStart + desk.gesAcc / dist, 0.0, 1.0);
    }

    desk.gesVel += (((nextP - desk.p.v) / dt) - desk.gesVel) * 0.45;
    desk.p.v  = nextP;
    desk.p.to = nextP;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = desk.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::deskGestureEnd(bool cancelled) {
    if (!desk.active || !desk.gesture)
        return;
    desk.gesture = false;
    const double vel = std::chrono::duration<double>(Clock::now() - desk.gesT).count() > 0.12 ? 0.0 : desk.gesVel;
    bool         wantOpen = desk.gesStart >= 0.5;
    if (!cancelled) {
        if (std::abs(vel) > 1.1)
            wantOpen = vel > 0.0;
        else
            wantOpen = desk.p.v > (desk.gesStart < 0.5 ? 0.35 : 0.65);
    }
    vlog(std::format("desktop gesture end cancelled={} p={:.3f} vel={:.2f} -> open={}", cancelled, desk.p.v, vel, wantOpen));
    if (wantOpen)
        deskOpen(desk.style);
    else
        deskClose();
}

void CManager::deskSetProgress(double p, int style) {
    if (!desk.active)
        deskBegin(style);
    else if (style >= 0 && style != desk.style) {
        desk.style = style;
        deskLayout();
    }
    if (!desk.active)
        return;
    desk.gesture   = true;
    desk.open      = p > 0.5;
    desk.p.v       = std::clamp(p, 0.0, 1.0);
    desk.p.to      = desk.p.v;
    desk.p.running = false;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = desk.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}
