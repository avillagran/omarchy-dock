// Sliding layer-shell surfaces (the dock) off their screen edge while the ALT+TAB switcher or the overview is up.
//
// Moving the layer off its screen edge via its position animation slides it cleanly out of view (following the swipe in the
// overview, eased in the switcher). Once fully off-screen it is parked far outside the monitor with alpha 0 so Hyprland's
// hit test cannot reach it; when the session ends or the plugin unloads it slides back to its resting geometry.
#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace vitro;

namespace {
    // "dock, bar-ghost" -> {"dock", "bar-ghost"}
    std::vector<std::string> tokens(const SP<Config::Values::CStringValue>& v, const char* fallback) {
        const std::string        s = v ? v->value() : fallback;
        std::vector<std::string> out;
        size_t                   i = 0;
        while (i <= s.size()) {
            size_t j = s.find(',', i);
            if (j == std::string::npos)
                j = s.size();
            std::string t = s.substr(i, j - i);
            const auto  a = t.find_first_not_of(" \t");
            const auto  b = t.find_last_not_of(" \t");
            if (a != std::string::npos)
                out.push_back(t.substr(a, b - a + 1));
            i = j + 1;
        }
        return out;
    }

    bool matches(const std::string& ns, const std::vector<std::string>& toks) {
        return std::ranges::any_of(toks, [&](const std::string& t) { return ns.contains(t); });
    }

    // Off-screen slide vector in logical px for a layer anchored to one of the monitor's four edges.
    // Tall transparent layer surfaces (like omarchy-dock's preview room) clamp travel to 160 px so the visible dock
    // glides smoothly across the full animation rather than vanishing in the first 30%.
    Vector2D slideVectorFor(const CBox& geom, const PHLMONITOR& m) {
        const double dL = geom.x - m->m_position.x;
        const double dR = (m->m_position.x + m->m_size.x) - (geom.x + geom.w);
        const double dT = geom.y - m->m_position.y;
        const double dB = (m->m_position.y + m->m_size.y) - (geom.y + geom.h);
        if (geom.w >= geom.h) {
            const bool   bottom   = dB <= dT;
            const double edgeDist = bottom ? (m->m_position.y + m->m_size.y - geom.y) : (geom.y + geom.h - m->m_position.y);
            const double travel   = std::clamp(edgeDist + 16.0, 64.0, 160.0);
            return bottom ? Vector2D{0.0, travel} : Vector2D{0.0, -travel};
        }
        const bool   right    = dR <= dL;
        const double edgeDist = right ? (m->m_position.x + m->m_size.x - geom.x) : (geom.x + geom.w - m->m_position.x);
        const double travel   = std::clamp(edgeDist + 16.0, 64.0, 160.0);
        return right ? Vector2D{travel, 0.0} : Vector2D{-travel, 0.0};
    }
}

// How hidden the layers of the switcher's list (0 shown .. 1 hidden) and of the overview's are right now.
void CManager::layerHideTick(const Clock::time_point& now, bool& moving) {
    // the switcher: after its delay gate it is `shown`; a quick tap never gets there, so the dock never flickers
    const bool   swWant = sw.active && sw.shown && !sw.leaving && swEnabled();
    const double swTo   = swWant ? 1.0 : 0.0;
    if (lh.sw.to != swTo)
        lh.sw.set(swTo, (swWant ? 180.0 : 220.0) * slowmo(), !animationsOn());
    moving |= lh.sw.step(now);

    // the overview follows its own progress: slid cleanly off by the time the view is 40% open
    const double ovHide = ov.active ? std::clamp(ov.p.v * 2.5, 0.0, 1.0) : 0.0;

    const bool any = lh.sw.v > 1e-3 || ovHide > 1e-3 || !lh.held.empty();
    if (!any)
        return;

    // Fast path: everything we hold is already parked off-screen and neither view is transitioning.
    if (!lh.sw.running && (!ov.active || !ov.p.running) && (lh.sw.v >= 0.98 || ovHide >= 0.98) && !lh.held.empty()) {
        const bool allAway = std::ranges::all_of(lh.held, [](const SLayerHide::SHeld& h) { return h.away && h.ref.lock(); });
        if (allAway)
            return;
    }

    auto cachedTokens = [](const SP<Config::Values::CStringValue>& v, const char* fallback, std::string& rawCache, std::vector<std::string>& tokCache, bool& init) -> const std::vector<std::string>& {
        const std::string cur = v ? v->value() : fallback;
        if (!init || cur != rawCache) {
            rawCache = cur;
            tokCache = tokens(v, fallback);
            init     = true;
        }
        return tokCache;
    };
    const auto& swToks = cachedTokens(g_config.switcherHideLayers, "dock", lh.swTokRaw, lh.swToks, lh.swTokInit);
    const auto& ovToks = cachedTokens(g_config.overviewHideLayers, "dock", lh.ovTokRaw, lh.ovToks, lh.ovTokInit);

    bool                    focusMoved = false;
    std::vector<PHLMONITOR> schedMons;
    auto                    damageArea = [&](const PHLMONITOR& m, const CBox& a, const CBox& b) {
        if (!m)
            return;
        auto addBox = [&](const CBox& r) {
            if (r.w > 0 && r.h > 0 && r.x > -40000.0 && r.y > -40000.0)
                g_pHyprRenderer->damageBox(CBox{r}.expand(12.0));
        };
        addBox(a);
        addBox(b);
        if (std::ranges::find(schedMons, m) == schedMons.end())
            schedMons.push_back(m);
    };

    for (auto& m : State::monitorState()->monitors()) {
        if (!m)
            continue;
        for (auto& list : m->m_layerSurfaceLayers) {
            for (auto& ref : list) {
                const auto ls = ref.lock();
                if (!ls || !ls->mapped())
                    continue;
                double hide = 0.0;
                if (lh.sw.v > 1e-3 && matches(ls->m_namespace, swToks))
                    hide = std::max(hide, lh.sw.v);
                if (ovHide > 1e-3 && matches(ls->m_namespace, ovToks))
                    hide = std::max(hide, ovHide);
                auto held = std::ranges::find_if(lh.held, [&](const SLayerHide::SHeld& h) { return h.ref.lock() == ls; });
                if (hide < 1e-3 && held == lh.held.end())
                    continue;
                if (held == lh.held.end()) {
                    const Vector2D sl = slideVectorFor(ls->m_geometry, m);
                    lh.held.push_back({ref, ls->positionAnimation()->value(), ls->m_geometry, ls->m_position, sl, false});
                    held = std::prev(lh.held.end());
                }
                auto& v   = ls->alpha()[Desktop::View::LS_ALPHA_FADE];
                auto& pos = ls->positionAnimation();
                if (!v || !pos)
                    continue;

                const CBox prevGeom = ls->m_geometry;
                if (hide < 1e-3) {
                    // fully back: restore exact resting geometry and alpha
                    pos->setValueAndWarp(held->pos);
                    ls->m_geometry = held->geometry;
                    ls->m_position = held->position;
                    v->setValueAndWarp(1.F);
                    held->away = false;
                    focusMoved = true;
                    g_pHyprRenderer->arrangeLayersForMonitor(m->m_id);
                    damageArea(m, prevGeom, ls->m_geometry);
                    held->ref = PHLLSREF{}; // restored: forgotten below
                    continue;
                }

                // Keep alpha solid while sliding out so the hide reads as motion; taper only in the final 15%
                // so tall transparent layer surfaces never leave a stray edge before being parked.
                bool        changed = false;
                const float a       = hide >= 0.98 ? 0.F : (hide <= 0.85 ? 1.F : (float)(1.0 - (hide - 0.85) / 0.13));
                if (std::abs(v->value() - a) > 1e-4) {
                    v->setValueAndWarp(a);
                    changed = true;
                }

                if (hide >= 0.98) {
                    if (!held->away) {
                        held->away = true;
                        focusMoved = true;
                    }
                    if (pos->value().x > -40000.0) {
                        pos->setValueAndWarp(Vector2D{-50000.0, -50000.0});
                        changed = true;
                    }
                    ls->m_geometry.x = ls->m_geometry.y = -50000.0;
                    ls->m_position                      = Vector2D{-50000.0, -50000.0};
                } else {
                    if (held->away) {
                        held->away = false;
                        focusMoved = true;
                    }
                    const Vector2D off       = held->slide * hide;
                    const Vector2D targetPos = held->pos + off;
                    if (std::hypot(pos->value().x - targetPos.x, pos->value().y - targetPos.y) > 0.2) {
                        pos->setValueAndWarp(targetPos);
                        changed = true;
                    }
                    ls->m_geometry.x = held->geometry.x + off.x;
                    ls->m_geometry.y = held->geometry.y + off.y;
                    ls->m_position   = held->position + off;
                }
                if (changed)
                    damageArea(m, prevGeom, ls->m_geometry);
            }
        }
    }
    std::erase_if(lh.held, [](const SLayerHide::SHeld& h) { return !h.ref.lock(); });
    for (auto& m : schedMons)
        m->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    if (focusMoved && g_pInputManager)
        g_pInputManager->refocusPointer(); // pointer focus only: a simulated move would let follow_mouse take keyboard focus
    moving |= lh.sw.running;
}

// Everything hidden comes back at once (plugin unload, reset).
void CManager::layerHideRelease() {
    for (auto& h : lh.held) {
        if (const auto ls = h.ref.lock()) {
            auto& v = ls->alpha()[Desktop::View::LS_ALPHA_FADE];
            if (v)
                v->setValueAndWarp(1.F);
            if (auto& pos = ls->positionAnimation())
                pos->setValueAndWarp(h.pos);
            ls->m_geometry = h.geometry;
            ls->m_position = h.position;
            if (const auto m = ls->m_monitor.lock())
                g_pHyprRenderer->arrangeLayersForMonitor(m->m_id);
        }
    }
    lh.held.clear();
    lh.sw = {};
    if (g_pInputManager)
        g_pInputManager->refocusPointer(); // pointer focus only: a simulated move would let follow_mouse take keyboard focus
    g_pHyprRenderer->damageBox(CBox{-50000, -50000, 100000, 100000});
}
