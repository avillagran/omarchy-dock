#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <algorithm>
#include <cmath>
#include <map>

using namespace vitro;

// Focus recency, which orders the ALT+TAB switcher, and glance: a floating window's small remembered size.

namespace {
    std::map<std::string, Vec2> g_glance; // remembered glance size per app class

    CBox boxOf(const PHLWINDOW& w) {
        if (const auto t = w->layoutTarget())
            return t->position();
        return w->logicalBox().value_or(w->getFullWindowBoundingBox());
    }
}

// ---------------------------------------------------------------------------------------------
// Recency

void CManager::onActive(PHLWINDOW w) {
    if (!w)
        return;
    m_recency[w.get()] = ++m_focusSeq;
    // a window in front must have its titlebar: a hide that outlived the state that asked for it is taken off here
    if (auto* s = find(w); s && !s->widget && s->noBarInjected)
        syncDecor(*s);
}

uint64_t CManager::recencyOf(void* key) const {
    const auto it = m_recency.find(key);
    return it == m_recency.end() ? 0 : it->second;
}

void CManager::forgetRecency(void* key) {
    m_recency.erase(key);
}

// ---------------------------------------------------------------------------------------------
// Glance

// A small remembered size per app class and back; clamped to what the app can shrink to.
void CManager::toggleGlance(PHLWINDOW w) {
    if (!w || !w->mapped())
        return;
    const auto t = w->layoutTarget();
    if (!t)
        return;

    // Tiles cannot be sized freely (a tiling layout owns their size); glance applies to floating windows.
    if (!w->isFloating())
        return;

    auto&       s   = ensure(w);
    const CBox  box = boxOf(w);
    const std::string cls = w->metadata().appID();
    const Vector2D minSize = t->minSize().value_or(Vector2D{120, 80});

    if (!s.glance) {
        s.fullSize = {box.w, box.h};
        Vec2 g     = g_glance.contains(cls) ? g_glance[cls] : Vec2{box.w * 0.5, box.h * 0.5};
        g.x        = std::max(g.x, minSize.x);
        g.y        = std::max(g.y, minSize.y);
        s.glance   = true;
        (void)Config::Actions::resize(Vector2D{g.x, g.y}, false, w);
        // keep the centre where it was
        if (w->isFloating())
            (void)Config::Actions::move(Vector2D{box.x + (box.w - g.x) / 2, box.y + (box.h - g.y) / 2}, false, w);
    } else {
        g_glance[cls] = {box.w, box.h}; // whatever size it was left at becomes this app's glance size
        s.glance      = false;
        const Vec2 f  = s.fullSize.x > 1 ? s.fullSize : Vec2{box.w * 2, box.h * 2};
        (void)Config::Actions::resize(Vector2D{f.x, f.y}, false, w);
        if (w->isFloating())
            (void)Config::Actions::move(Vector2D{box.x + (box.w - f.x) / 2, box.y + (box.h - f.y) / 2}, false, w);
        if (s.settled())
            forget(w.get());
    }
    if (const auto mon = w->m_monitor.lock())
        g_pHyprRenderer->damageMonitor(mon);
}
