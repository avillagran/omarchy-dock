#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/LayerState.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/LayerShell.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>

#include <algorithm>
#include <set>
#include <format>
#include <cstdio>

using namespace vitro;

// Input policy for iteration 1.
//
// A displaced window (parked, flipped or tilted by the user) is drawn somewhere other than the box
// Hyprland believes it occupies, and its surface cannot be addressed through the projection yet. So:
//   * displaced windows get the no_focus window property (see CManager::syncInputBlock), which makes
//     Hyprland's hit test skip them: pointer focus and clicks over their old, now empty, area reach
//     whatever is really drawn there. (Hooking the hit test itself is not an option: Hyprland's
//     function-hook system is x86-only.)
//   * a button press inside a displaced window's projected quad is swallowed and restores that window
//     (unpark, unflip, level) and focuses it, unless a normal window is drawn above it at that point.

namespace {
    std::set<uint32_t>  g_sideTaken;
    uint32_t            g_swallowed  = 0xFFFFFFFF; // button whose release must be swallowed too
    bool                g_swallowing = false;
    CHyprSignalListener g_buttonListener;

    // Topmost displaced window whose projected quad holds the point, together with its stacking index.
    PHLWINDOW displacedAt(const Vector2D& pt, int* order) {
        const auto& all = Desktop::windowState()->windows();
        PHLWINDOW   best;
        int         bestIdx = -1;
        for (auto& [k, s] : g_manager->states()) {
            if (!s->userActive() || s->dead || s->boxed || s->deskItem)
                continue; // minimized items and Show Desktop parted windows have their own hit tests
            const auto w = s->window.lock();
            if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || !w->m_workspace->visible())
                continue;
            if (!contains(g_manager->quadGlobal(*s, w), {pt.x, pt.y}))
                continue;
            const auto it  = std::ranges::find(all, w);
            const int  idx = it == all.end() ? 0 : (int)(it - all.begin());
            if (idx > bestIdx) {
                bestIdx = idx;
                best    = w;
            }
        }
        if (order)
            *order = bestIdx;
        return best;
    }

    void onButton(IPointer::SButtonEvent e, Event::SCallbackInfo& info) {
        if (!g_manager)
            return;

        if (e.state != WL_POINTER_BUTTON_STATE_PRESSED)
            g_manager->onPointerRelease();

        // the mouse's side buttons, when they are the switcher's (the release of a taken press is taken too)
        {
            const bool press = e.state == WL_POINTER_BUTTON_STATE_PRESSED;
            if (press && g_manager->swMouseButton(true, e.button)) {
                g_sideTaken.insert(e.button);
                info.cancelled = true;
                return;
            }
            if (!press && g_sideTaken.erase(e.button)) {
                info.cancelled = true;
                return;
            }
        }

        // the switcher's settings panel takes the clicks that land on it
        {
            const auto p = g_pInputManager->getMouseCoordsInternal();
            if (g_manager->swOnButton(e.state == WL_POINTER_BUTTON_STATE_PRESSED, e.button, {p.x, p.y})) {
                info.cancelled = true;
                return;
            }
        }

        // the glass view owns the pointer while it is up
        if (g_manager->ovActive()) {
            const auto p = g_pInputManager->getMouseCoordsInternal();
            if (g_manager->ovOnButton(e.state == WL_POINTER_BUTTON_STATE_PRESSED, e.button, {p.x, p.y}))
                info.cancelled = true;
            return;
        }

        if (e.state != WL_POINTER_BUTTON_STATE_PRESSED) {
            if (g_swallowing && e.button == g_swallowed) {
                g_swallowing = false;
                info.cancelled = true;
            }
            return;
        }

        const auto pt = g_pInputManager->getMouseCoordsInternal();

        // Clicking a parted window during Show Desktop smoothly restores all windows and focuses the clicked one.
        if (g_manager->deskActive() && g_manager->deskOnButton(true, e.button, {pt.x, pt.y})) {
            info.cancelled = true;
            g_swallowing   = true;
            g_swallowed    = e.button;
            return;
        }

        // external floating toolbar [ ↑ Lift | Pin ] outside a hovered desktop widget
        if (e.button == 272) {
            int part = 0;
            if (const auto targetW = g_manager->widgetBtnHitAt({pt.x, pt.y}, &part)) {
                const auto mon = targetW->m_monitor.lock();
                bool       covered = false;
                if (mon) {
                    Desktop::CViewHitTester ht{*Desktop::viewState()};
                    PHLLS    foundLayer = nullptr;
                    Vector2D layerCoords;
                    ht.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP], &layerCoords, &foundLayer);
                    if (!foundLayer)
                        ht.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], &layerCoords, &foundLayer);
                    if (foundLayer)
                        covered = true;
                    else {
                        const auto hit = ht.windowAt(pt, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
                        if (hit && hit != targetW) {
                            const auto* hs = g_manager->find(hit);
                            if (!(hs && hs->widget))
                                covered = true;
                        }
                    }
                }
                if (!covered) {
                    info.cancelled = true;
                    g_swallowing   = true;
                    g_swallowed    = e.button;
                    if (part == 1) {
                        g_manager->widgetGripStart(targetW, {pt.x, pt.y});
                    } else if (part == 3) {
                        g_manager->toggleWidgetPin(targetW);
                    } else {
                        g_manager->unWidget(targetW);
                        Desktop::focusState()->fullWindowFocus(targetW, Desktop::FOCUS_REASON_CLICK);
                        g_manager->raiseWindow(targetW);
                    }
                    return;
                }
            }
            // Clicking outside a momentarily lifted desktop widget smoothly dissolves it back to the background.
            g_manager->onDesktopClick({pt.x, pt.y});
        }

        // an item of the minimized row (its slat, its peek or a card of the fan) brings its window back
        {
            bool       viaPeek = false;
            const auto boxed   = g_manager->boxHitAt({pt.x, pt.y}, &viaPeek);
            if (boxed) {
                Desktop::CViewHitTester ht{*Desktop::viewState()};
                // a peek is drawn above everything; the strip at rest only wins where no window is drawn over it
                if (viaPeek || !ht.windowAt(pt, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING)) {
                    info.cancelled = true;
                    g_swallowing   = true;
                    g_swallowed    = e.button;
                    g_manager->restore(boxed);
                    Desktop::focusState()->fullWindowFocus(boxed, Desktop::FOCUS_REASON_CLICK);
                    g_manager->raiseWindow(boxed);
                    return;
                }
            }
        }

        int        order = -1;
        const auto target = displacedAt(pt, &order);
        if (!target)
            return;

        // Anything drawn above the displaced window wins the click: layer surfaces such as a bar or dock,
        // and normal windows stacked over it.
        const auto mon = Desktop::focusState()->monitor();
        if (!mon)
            return;

        Desktop::CViewHitTester hitTester{*Desktop::viewState()};

        PHLLS    foundLayer = nullptr;
        Vector2D layerCoords;
        hitTester.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP], &layerCoords, &foundLayer);
        if (foundLayer)
            return;
        hitTester.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], &layerCoords, &foundLayer);
        if (foundLayer)
            return;

        // Goes through the hit-test hook, so displaced windows do not answer.
        const auto normal = hitTester.windowAt(pt, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
        if (normal && normal != target) {
            const auto& all = Desktop::windowState()->windows();
            const auto  it  = std::ranges::find(all, normal);
            if (it != all.end() && (int)(it - all.begin()) > order)
                return;
        }

        info.cancelled = true;
        g_swallowing   = true;
        g_swallowed    = e.button;

        g_manager->restore(target);
        Desktop::focusState()->fullWindowFocus(target, Desktop::FOCUS_REASON_CLICK);
        g_manager->raiseWindow(target);
    }
}

PHLWINDOW vitro::activeWindow() {
    return Desktop::focusState()->window();
}

PHLWINDOW vitro::windowByAddress(const std::string& addr) {
    for (auto& w : Desktop::windowState()->windows()) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%lx", (unsigned long)w.get());
        if (addr == buf)
            return w;
    }
    return nullptr;
}

void vitro::initInput() {
    g_buttonListener = Event::bus()->m_events.input.mouse.button.listen([](IPointer::SButtonEvent e, Event::SCallbackInfo& info) { onButton(e, info); });
}

void vitro::exitInput() {
    g_buttonListener.reset();
}
