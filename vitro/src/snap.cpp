#include "vitro.hpp"
#include "swutil.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/input/Keys.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <algorithm>
#include <cmath>
#include <string>

using namespace vitro;

// Magnetic window snapping & push-past-edge stretch preview (floating windows):
//   * Configurable via `snap_mode`:
//       - "super"  (default): free drag normally; hold SUPER while dragging to engage magnetic snap & edge stretch.
//       - "shift":            engage while holding SHIFT during drag.
//       - "always":           always active while dragging floating windows (no modifier needed).
//       - "off":              disabled.
//   * Stage 1 (magnetic snap): window edges snap cleanly to other floating windows (side-by-side with gaps_in or
//     flush-aligned) and to screen work-area edges (inset by gaps_out), showing crisp glowing alignment guide lines.
//   * Stage 2 (push-past-edge stretch): keeping pushing past a screen edge (beyond `snap_push` px) keeps the window
//     stickily anchored at the border and reveals a translucent preview rectangle + label indicating the full-edge
//     (Left/Right/Bottom Half, Corners, or Full Screen) geometry that will apply smoothly when the user releases.

namespace {
    struct SGaps {
        double top = 10, right = 10, bottom = 10, left = 10;
    };

    SGaps readCssGaps(const char* name, double fallback) {
        SGaps                                            out{fallback, fallback, fallback, fallback};
        CConfigValue<Config::IComplexConfigValue>        P(name);
        if (P.good()) {
            if (auto* d = P.ptr(); d && d->getDataType() == Config::CVD_TYPE_CSS_VALUE) {
                const auto* c = static_cast<Config::CCssGapData*>(d);
                out           = {(double)c->m_top, (double)c->m_right, (double)c->m_bottom, (double)c->m_left};
            }
        }
        return out;
    }

    double gapInPx() {
        const auto g = readCssGaps("general:gaps_in", 4.0);
        // Hyprland applies gaps_in to each side of a tiled seam (so total seam = 2 * gaps_in).
        return std::clamp((g.left + g.right), 0.0, 32.0);
    }

    SGaps gapOutPx() {
        return readCssGaps("general:gaps_out", 10.0);
    }

    // Visual outer box of a window (including hyprbars titlebar / reserved area).
    CBox outerBoxOf(const PHLWINDOW& w) {
        const auto t = w->layoutTarget();
        CBox       b = t ? t->position() : w->getFullWindowBoundingBox();
        if (t) {
            const auto res = w->getFullWindowReservedArea();
            b.x -= res.topLeft.x;
            b.y -= res.topLeft.y;
            b.w += res.topLeft.x + res.bottomRight.x;
            b.h += res.topLeft.y + res.bottomRight.y;
        }
        return b;
    }

    void placeOuterNow(const PHLWINDOW& w, double vx, double vy) {
        const auto t = w->layoutTarget();
        if (!t)
            return;
        const auto res = w->getFullWindowReservedArea();
        const CBox cur = t->position();
        t->setPositionGlobal(CBox{vx + res.topLeft.x, vy + res.topLeft.y, cur.w, cur.h}, Layout::TARGET_UPDATE_NO_CLIENT_CONFIGURE);
        t->warpPositionSize();
    }

    void applyOuterAnimated(const PHLWINDOW& w, const CBox& v) {
        const auto   res = w->getFullWindowReservedArea();
        const double cw  = std::max(120.0, v.w - res.topLeft.x - res.bottomRight.x);
        const double ch  = std::max(80.0, v.h - res.topLeft.y - res.bottomRight.y);
        const double cx  = v.x + res.topLeft.x;
        const double cy  = v.y + res.topLeft.y;
        (void)Config::Actions::resize(Vector2D{cw, ch}, false, w);
        (void)Config::Actions::move(Vector2D{cx, cy}, false, w);
    }

    constexpr uint32_t K_LSHIFT = 42, K_RSHIFT = 54, K_LMETA = 125, K_RMETA = 126;

    std::string snapModeStr() {
        std::string m = optStr("snap_mode");
        for (auto& c : m)
            c = (char)std::tolower((unsigned char)c);
        return m;
    }

    bool snapKeyMatchesMode(uint32_t code, const std::string& m) {
        if (m == "shift")
            return code == K_LSHIFT || code == K_RSHIFT;
        if (m == "off" || m == "none" || m == "always" || m == "on")
            return false;
        return code == K_LMETA || code == K_RMETA; // default: "super"
    }

    bool snapModifierActive(bool swallowedHeld) {
        const std::string m = snapModeStr();
        if (m == "off" || m == "none")
            return false;
        if (m == "always" || m == "on")
            return true;
        if (swallowedHeld)
            return true;
        const auto mods = g_pInputManager ? g_pInputManager->getModsFromAllKBs() : Input::HL_MODIFIER_NONE;
        if (m == "shift")
            return (mods & Input::HL_MODIFIER_SHIFT) != Input::HL_MODIFIER_NONE;
        // Default: "super" (hold SUPER while dragging)
        return (mods & Input::HL_MODIFIER_META) != Input::HL_MODIFIER_NONE;
    }

    bool hasNeighborMonitor(const PHLMONITOR& mon, int edge) {
        // edge: 0=left, 1=right, 2=top, 3=bottom
        const double x0 = mon->m_position.x, y0 = mon->m_position.y;
        const double x1 = x0 + mon->m_size.x, y1 = y0 + mon->m_size.y;
        for (const auto& o : State::monitorState()->monitors()) {
            if (!o || o == mon)
                continue;
            const double ox0 = o->m_position.x, oy0 = o->m_position.y;
            const double ox1 = ox0 + o->m_size.x, oy1 = oy0 + o->m_size.y;
            if (edge == 0 && ox1 <= x0 + 4 && oy0 < y1 && oy1 > y0)
                return true;
            if (edge == 1 && ox0 >= x1 - 4 && oy0 < y1 && oy1 > y0)
                return true;
            if (edge == 2 && oy1 <= y0 + 4 && ox0 < x1 && ox1 > x0)
                return true;
            if (edge == 3 && oy0 >= y1 - 4 && ox0 < x1 && ox1 > x0)
                return true;
        }
        return false;
    }

    PHLMONITOR monitorForPoint(Vec2 pt) {
        for (const auto& m : State::monitorState()->monitors()) {
            if (!m)
                continue;
            if (pt.x >= m->m_position.x && pt.x < m->m_position.x + m->m_size.x && pt.y >= m->m_position.y && pt.y < m->m_position.y + m->m_size.y)
                return m;
        }
        return nullptr;
    }

    const char* zoneLabel(CManager::SSnap::EZone z) {
        using Z = CManager::SSnap::EZone;
        switch (z) {
            case Z::Left: return "Left Half";
            case Z::Right: return "Right Half";
            case Z::Top: return "Full Screen";
            case Z::Bottom: return "Bottom Half";
            case Z::TopLeft: return "Top-Left";
            case Z::BottomLeft: return "Bottom-Left";
            case Z::TopRight: return "Top-Right";
            case Z::BottomRight: return "Bottom-Right";
            default: return "";
        }
    }
}

bool CManager::snapOnKey(uint32_t code, bool press) {
    // Always swallow the matching release of any snap modifier key we swallowed during a drag,
    // so Hyprland never sees an unmatched key release (or triggers a SUPER-release launcher).
    if (!press) {
        const auto it = std::ranges::find(m_snapSwallowed, code);
        if (it == m_snapSwallowed.end())
            return false;
        m_snapSwallowed.erase(it);
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        return true;
    }

    // While a floating window is being dragged (e.g. via hyprbars titlebar or CSD), swallow SUPER (or SHIFT)
    // so Hyprland's keybind manager does not cancel/drop the active drag when the user engages magnetic snap mid-drag.
    const std::string mode = snapModeStr();
    if (!snapKeyMatchesMode(code, mode))
        return false;

    bool draggingNow = snap.dragging;
    if (!draggingNow && g_layoutManager) {
        const auto& dc = g_layoutManager->dragController();
        if (dc && dc->mode() == MBIND_MOVE && !dc->draggingTiled() && dc->target()) {
            const auto w = dc->target()->window();
            if (w && w->isFloating())
                draggingNow = true;
        }
    }
    if (!draggingNow)
        return false;

    // If Hyprland already had this modifier down before the drag (e.g. SUPER+mouse drag), do NOT swallow it.
    const auto mods        = g_pInputManager ? g_pInputManager->getModsFromAllKBs() : Input::HL_MODIFIER_NONE;
    const auto mask        = (mode == "shift") ? Input::HL_MODIFIER_SHIFT : Input::HL_MODIFIER_META;
    const bool alreadyDown = (mods & mask) != Input::HL_MODIFIER_NONE;
    if (alreadyDown && std::ranges::find(m_snapSwallowed, code) == m_snapSwallowed.end())
        return false;

    if (std::ranges::find(m_snapSwallowed, code) == m_snapSwallowed.end())
        m_snapSwallowed.push_back(code);
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    return true;
}

bool CManager::snapNeeded() const {
    return snap.dragging || snap.previewA.running || snap.previewA.v > 0.003 || snap.guideA.running || snap.guideA.v > 0.003;
}

void CManager::forgetSnapSaved(void* key) {
    m_snapSaved.erase(key);
}

void CManager::snapCancel() {
    const auto mon = snap.mon.lock();
    snap           = SSnap{};
    if (mon) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::snapTrack(const PHLWINDOW& hand, bool draggingTiled) {
    const bool eligible = hand && !draggingTiled && hand->isFloating() && hand->mapped() && !Fullscreen::controller()->isFullscreen(hand) &&
                          !ov.active && !sw.active && !desk.active;
    const auto* hs      = eligible ? find(hand) : nullptr;
    const bool  ok      = eligible && !(hs && (hs->widget || hs->boxed || hs->parked || hs->dead));

    if (!ok) {
        if (!snap.dragging)
            return;
        // Drag just ended: if a push-to-edge stretch zone was active (and top-edge widget drop did not claim it), apply it!
        const auto         w       = snap.win.lock();
        const auto         mon     = snap.mon.lock();
        const auto         zone    = snap.zone;
        const CBox         target  = snap.target;
        const double       preW    = snap.winW;
        const double       preH    = snap.winH;
        const bool         apply   = snap.snapOn && zone != SSnap::EZone::None && !boxHint.on && w && w->mapped() && w->isFloating();
        snap.dragging              = false;
        snap.snapOn                = false;
        snap.key                   = nullptr;
        snap.win.reset();
        snap.hasGuideX             = false;
        snap.hasGuideY             = false;
        snap.zone                  = SSnap::EZone::None;
        snap.guideA.set(0.0, 100.0, !animationsOn());
        snap.previewA.set(0.0, 130.0, !animationsOn());
        if (apply) {
            auto it = m_snapSaved.find(w.get());
            if (it == m_snapSaved.end())
                m_snapSaved[w.get()] = {preW, preH, target.w, target.h};
            else {
                it->second.snapW = target.w;
                it->second.snapH = target.h;
            }
            applyOuterAnimated(w, target);
        }
        if (mon) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
        return;
    }

    const auto mp  = g_pInputManager->getMouseCoordsInternal();
    const Vec2 pt{mp.x, mp.y};
    auto       mon = monitorForPoint(pt);
    if (!mon)
        mon = hand->m_monitor.lock();
    if (!mon)
        return;

    CBox outer = outerBoxOf(hand);
    if (!snap.dragging || snap.key != hand.get()) {
        snap                 = SSnap{};
        snap.dragging        = true;
        snap.key             = hand.get();
        snap.win             = hand;
        snap.mon             = mon;
        snap.origWinTL       = {outer.x, outer.y};
        snap.origCursor      = pt;
        snap.dragStartCursor = pt;
        snap.winW            = outer.w;
        snap.winH            = outer.h;
        // If the user manually resized this window after snapping, forget the saved pre-snap size.
        if (const auto it = m_snapSaved.find(hand.get()); it != m_snapSaved.end()) {
            if (std::abs(outer.w - it->second.snapW) > 18.0 || std::abs(outer.h - it->second.snapH) > 18.0)
                m_snapSaved.erase(it);
        }
    }
    snap.mon = mon;

    // Pulling a stretched/snapped window away from the edge (>= 18 px) smoothly restores its original pre-snap size
    // anchored directly under the cursor so there is zero jump.
    if (const auto it = m_snapSaved.find(hand.get()); it != m_snapSaved.end()) {
        if (std::hypot(pt.x - snap.dragStartCursor.x, pt.y - snap.dragStartCursor.y) >= 18.0) {
            const SSnapSaved sv = it->second;
            m_snapSaved.erase(it);
            if (sv.origW >= 120.0 && sv.origH >= 80.0 && g_layoutManager) {
                if (const auto t = hand->layoutTarget()) {
                    const double fracX = std::clamp((pt.x - outer.x) / std::max(1.0, outer.w), 0.10, 0.90);
                    const double offY  = std::clamp(pt.y - outer.y, 4.0, std::max(4.0, sv.origH - 16.0));
                    const double newX  = pt.x - sv.origW * fracX;
                    const double newY  = pt.y - offY;
                    const auto   res   = hand->getFullWindowReservedArea();
                    const double cw    = std::max(120.0, sv.origW - res.topLeft.x - res.bottomRight.x);
                    const double ch    = std::max(80.0, sv.origH - res.topLeft.y - res.bottomRight.y);
                    const CBox   cbox{newX + res.topLeft.x, newY + res.topLeft.y, cw, ch};
                    g_layoutManager->endDragTarget();
                    g_layoutManager->setTargetGeom(cbox, t);
                    g_layoutManager->beginDragTarget(t, MBIND_MOVE);
                    outer           = {newX, newY, sv.origW, sv.origH};
                    snap.origWinTL  = {newX, newY};
                    snap.origCursor = pt;
                }
            }
        }
    }
    snap.winW = outer.w;
    snap.winH = outer.h;

    const bool wantSnap = snapModifierActive(!m_snapSwallowed.empty());
    if (!wantSnap) {
        if (snap.snapOn) {
            snap.snapOn    = false;
            snap.hasGuideX = false;
            snap.hasGuideY = false;
            snap.zone      = SSnap::EZone::None;
            snap.guideA.set(0.0, 100.0, !animationsOn());
            snap.previewA.set(0.0, 120.0, !animationsOn());
            g_pHyprRenderer->damageMonitor(mon);
        }
        return;
    }

    // Re-anchor smoothly at the exact moment SUPER/SHIFT is pressed mid-drag so the window never jumps.
    if (!snap.snapOn) {
        snap.snapOn     = true;
        snap.origWinTL  = {outer.x, outer.y};
        snap.origCursor = pt;
    }

    const double rawX = snap.origWinTL.x + (pt.x - snap.origCursor.x);
    const double rawY = snap.origWinTL.y + (pt.y - snap.origCursor.y);
    const double W    = snap.winW;
    const double H    = snap.winH;

    const CBox   wa   = swu::workArea(mon);
    const SGaps  go   = gapOutPx();
    const double gIn  = gapInPx();
    const double waL  = wa.x + go.left;
    const double waR  = wa.x + wa.w - go.right;
    const double waT  = wa.y + go.top;
    const double waB  = wa.y + wa.h - go.bottom;

    const double snapDist   = std::clamp(optNum("snap_distance"), 6.0, 48.0);
    const double pushThresh = std::clamp(optNum("snap_push"), 14.0, 96.0);

    // ---- Stage 1: Magnetic snapping to screen edges and sibling floating windows
    double sx = rawX, sy = rawY;
    double bestDx = snapDist + 1.0, bestDy = snapDist + 1.0;
    bool   gx = false, gy = false;
    double gxPos = 0, gxY0 = waT, gxY1 = waB;
    double gyPos = 0, gyX0 = waL, gyX1 = waR;

    auto tryX = [&](double targetX, double lineX, double y0, double y1, double bias = 0.0) {
        const double d = std::abs(rawX - targetX);
        if (d <= snapDist && (d + bias) < bestDx) {
            bestDx = d + bias;
            sx     = targetX;
            gx     = true;
            gxPos  = lineX;
            gxY0   = y0;
            gxY1   = y1;
        }
    };
    auto tryY = [&](double targetY, double lineY, double x0, double x1, double bias = 0.0) {
        const double d = std::abs(rawY - targetY);
        if (d <= snapDist && (d + bias) < bestDy) {
            bestDy = d + bias;
            sy     = targetY;
            gy     = true;
            gyPos  = lineY;
            gyX0   = x0;
            gyX1   = x1;
        }
    };

    // Screen work-area edges (slight priority via -1px bias)
    tryX(waL, waL, waT, waB, -1.0);
    tryX(waR - W, waR, waT, waB, -1.0);
    tryY(waT, waT, waL, waR, -1.0);
    tryY(waB - H, waB, waL, waR, -1.0);

    // Sibling floating windows on the same monitor & workspace
    for (const auto& o : Desktop::windowState()->windows()) {
        if (!o || o == hand || !o->mapped() || o->isHidden() || !o->isFloating())
            continue;
        if (o->m_monitor.lock() != mon || o->m_workspace != hand->m_workspace)
            continue;
        if (const auto* os = find(o); os && (os->widget || os->boxed || os->parked || os->dead))
            continue;
        const CBox ob = outerBoxOf(o);

        // Horizontal snap when vertically nearby
        if (rawY < ob.y + ob.h + 120.0 && rawY + H > ob.y - 120.0) {
            const double spanY0 = std::min(rawY, ob.y);
            const double spanY1 = std::max(rawY + H, ob.y + ob.h);
            tryX(ob.x + ob.w + gIn, ob.x + ob.w + gIn * 0.5, spanY0, spanY1); // snap to right of sibling
            tryX(ob.x - gIn - W, ob.x - gIn * 0.5, spanY0, spanY1);           // snap to left of sibling
            tryX(ob.x, ob.x, spanY0, spanY1, 0.5);                            // flush left edge
            tryX(ob.x + ob.w - W, ob.x + ob.w, spanY0, spanY1, 0.5);          // flush right edge
        }
        // Vertical snap when horizontally nearby
        if (rawX < ob.x + ob.w + 120.0 && rawX + W > ob.x - 120.0) {
            const double spanX0 = std::min(rawX, ob.x);
            const double spanX1 = std::max(rawX + W, ob.x + ob.w);
            tryY(ob.y + ob.h + gIn, ob.y + ob.h + gIn * 0.5, spanX0, spanX1); // snap below sibling
            tryY(ob.y - gIn - H, ob.y - gIn * 0.5, spanX0, spanX1);           // snap above sibling
            tryY(ob.y, ob.y, spanX0, spanX1, 0.5);                            // flush top edge
            tryY(ob.y + ob.h - H, ob.y + ob.h, spanX0, spanX1, 0.5);          // flush bottom edge
        }
    }

    // ---- Stage 2: Sticky resistance at screen border + push-past-edge stretch preview
    const double pushL = waL - rawX;
    const double pushR = (rawX + W) - waR;
    const double pushT = waT - rawY;
    const double pushB = (rawY + H) - waB;

    const bool freeL = hasNeighborMonitor(mon, 0) && pushL > pushThresh + 140.0;
    const bool freeR = hasNeighborMonitor(mon, 1) && pushR > pushThresh + 140.0;
    const bool freeT = hasNeighborMonitor(mon, 2) && pushT > pushThresh + 140.0;
    const bool freeB = hasNeighborMonitor(mon, 3) && pushB > pushThresh + 140.0;

    if (pushL > 0.0 && !freeL) {
        sx    = waL;
        gx    = true;
        gxPos = waL;
        gxY0  = waT;
        gxY1  = waB;
    } else if (pushR > 0.0 && !freeR) {
        sx    = waR - W;
        gx    = true;
        gxPos = waR;
        gxY0  = waT;
        gxY1  = waB;
    }
    if (pushT > 0.0 && !freeT && !boxHint.on) {
        sy    = waT;
        gy    = true;
        gyPos = waT;
        gyX0  = waL;
        gyX1  = waR;
    } else if (pushB > 0.0 && !freeB) {
        sy    = waB - H;
        gy    = true;
        gyPos = waB;
        gyX0  = waL;
        gyX1  = waR;
    }

    using Z = SSnap::EZone;
    Z    newZone = Z::None;
    CBox newTgt{};
    const double availW = std::max(200.0, waR - waL);
    const double availH = std::max(160.0, waB - waT);
    const double halfW  = (availW - gIn) * 0.5;
    const double halfH  = (availH - gIn) * 0.5;

    if (!boxHint.on) {
        if (pushL >= pushThresh && !freeL) {
            if ((pushT >= pushThresh * 0.5 && !freeT) || pt.y < waT + availH * 0.14) {
                newZone = Z::TopLeft;
                newTgt  = {waL, waT, halfW, halfH};
            } else if ((pushB >= pushThresh * 0.5 && !freeB) || pt.y > waB - availH * 0.14) {
                newZone = Z::BottomLeft;
                newTgt  = {waL, waT + halfH + gIn, halfW, halfH};
            } else {
                newZone = Z::Left;
                newTgt  = {waL, waT, halfW, availH};
            }
        } else if (pushR >= pushThresh && !freeR) {
            if ((pushT >= pushThresh * 0.5 && !freeT) || pt.y < waT + availH * 0.14) {
                newZone = Z::TopRight;
                newTgt  = {waL + halfW + gIn, waT, halfW, halfH};
            } else if ((pushB >= pushThresh * 0.5 && !freeB) || pt.y > waB - availH * 0.14) {
                newZone = Z::BottomRight;
                newTgt  = {waL + halfW + gIn, waT + halfH + gIn, halfW, halfH};
            } else {
                newZone = Z::Right;
                newTgt  = {waL + halfW + gIn, waT, halfW, availH};
            }
        } else if (pushB >= pushThresh && !freeB) {
            newZone = Z::Bottom;
            newTgt  = {waL, waT + halfH + gIn, availW, halfH};
        } else if (pushT >= pushThresh && !freeT) {
            newZone = Z::Top;
            newTgt  = {waL, waT, availW, availH};
        }
    }

    // Apply snapped position immediately so the window feels magnetically locked to edges/siblings.
    if (std::abs(sx - outer.x) > 0.25 || std::abs(sy - outer.y) > 0.25)
        placeOuterNow(hand, sx, sy);

    snap.hasGuideX = gx && newZone == Z::None;
    snap.guideX    = gxPos;
    snap.guideX0   = gxY0;
    snap.guideX1   = gxY1;
    snap.hasGuideY = gy && newZone == Z::None;
    snap.guideY    = gyPos;
    snap.guideY0   = gyX0;
    snap.guideY1   = gyX1;

    const double wantGuide = (snap.hasGuideX || snap.hasGuideY) ? 1.0 : 0.0;
    if (snap.guideA.to != wantGuide)
        snap.guideA.set(wantGuide, wantGuide > 0.5 ? 90.0 : 120.0, !animationsOn());

    if (newZone != snap.zone) {
        snap.zone   = newZone;
        snap.label  = zoneLabel(newZone);
        if (newZone != Z::None) {
            snap.target = newTgt;
            if (!snap.curValid || snap.previewA.v < 0.05) {
                snap.curBox   = outer;
                snap.curValid = true;
            }
            snap.previewA.set(1.0, 140.0 * slowmo(), !animationsOn());
        } else {
            snap.previewA.set(0.0, 130.0 * slowmo(), !animationsOn());
        }
        g_pHyprRenderer->damageMonitor(mon);
    } else if (newZone != Z::None) {
        snap.target = newTgt;
    }

    if (snap.hasGuideX || snap.hasGuideY || newZone != Z::None) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::snapTick(const Clock::time_point& now, double dt, bool& moving) {
    bool ch = false;
    ch |= snap.guideA.step(now);
    ch |= snap.previewA.step(now);

    if (snap.curValid && snap.zone != SSnap::EZone::None) {
        const double k = !animationsOn() ? 1.0 : (1.0 - std::exp(-dt * 20.0));
        auto         stepBox = [&](double& v, double t) {
            if (std::abs(v - t) > 0.4) {
                v += (t - v) * k;
                ch = true;
            } else {
                v = t;
            }
        };
        stepBox(snap.curBox.x, snap.target.x);
        stepBox(snap.curBox.y, snap.target.y);
        stepBox(snap.curBox.w, snap.target.w);
        stepBox(snap.curBox.h, snap.target.h);
    } else if (!snap.previewA.running && snap.previewA.v <= 0.003) {
        snap.curValid = false;
    }

    if (ch || snap.dragging) {
        if (ch)
            moving = true;
        if (const auto mon = snap.mon.lock(); mon && ch) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

void CManager::snapDrawOverlay(Render::CRenderContext& ctx) {
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != snap.mon.lock())
        return;

    const double S   = mon->m_scale;
    const auto   pal = boxPalette();
    auto         col = [&](double a) {
        return CHyprColor(pal.accent.r, pal.accent.g, pal.accent.b, (float)std::clamp(a, 0.0, 1.0));
    };
    auto toPx = [&](CBox b) {
        b.x -= mon->m_position.x;
        b.y -= mon->m_position.y;
        return b.scale(S);
    };
    auto drawRect = [&](CBox b, const CHyprColor& c, double round = 0.0) {
        b = toPx(b);
        if (b.w < 1.0 || b.h < 1.0)
            return;
        Render::GL::g_pHyprOpenGL->scissor(ctx, b);
        Render::GL::g_pHyprOpenGL->renderRect(ctx, b, c, {.round = (int)std::lround(round * S)});
    };

    // Stage 1: glowing magnetic alignment guide lines
    const double ga = std::clamp(snap.guideA.v, 0.0, 1.0);
    if (ga > 0.01) {
        if (snap.hasGuideX && snap.guideX1 > snap.guideX0) {
            drawRect(CBox{snap.guideX - 3.0, snap.guideX0, 6.0, snap.guideX1 - snap.guideX0}, col(0.22 * ga), 3.0);
            drawRect(CBox{snap.guideX - 1.0, snap.guideX0, 2.0, snap.guideX1 - snap.guideX0}, col(0.92 * ga), 1.0);
        }
        if (snap.hasGuideY && snap.guideY1 > snap.guideY0) {
            drawRect(CBox{snap.guideY0, snap.guideY - 3.0, snap.guideY1 - snap.guideY0, 6.0}, col(0.22 * ga), 3.0);
            drawRect(CBox{snap.guideY0, snap.guideY - 1.0, snap.guideY1 - snap.guideY0, 2.0}, col(0.92 * ga), 1.0);
        }
    }

    // Stage 2: translucent glass stretch preview box + centered action pill
    const double pa = std::clamp(snap.previewA.v, 0.0, 1.0);
    if (pa > 0.01 && snap.curValid && snap.curBox.w > 10.0 && snap.curBox.h > 10.0) {
        const CBox   b   = snap.curBox;
        const double r   = 12.0;
        const CBox   bPx = toPx(b);
        // Soft glass tint fill
        drawRect(b, col(0.14 * pa), r);
        drawRect(CBox{b.x + 2, b.y + 2, std::max(1.0, b.w - 4), std::max(1.0, b.h - 4)}, CHyprColor(1.0F, 1.0F, 1.0F, (float)(0.04 * pa)), std::max(0.0, r - 2.0));
        // Seamless native rounded accent border
        CBox sc = bPx;
        sc.expand(std::ceil(4.0 * S));
        Render::GL::g_pHyprOpenGL->scissor(ctx, sc);
        Render::GL::g_pHyprOpenGL->renderBorder(ctx, bPx, Config::CGradientValueData{col(1.0)},
                                                {.round = (int)std::lround(r * S), .borderSize = std::max(1, (int)std::lround(2.5 * S)), .a = (float)(0.88 * pa)});

        // Centered frosted caption indicating what releasing will apply
        if (!snap.label.empty()) {
            if (auto tex = uiCaption(snap.label, S); tex && tex->m_size.x > 0 && tex->m_size.y > 0) {
                const double tw = tex->m_size.x / S, th = tex->m_size.y / S;
                const CBox   lb = toPx(CBox{b.x + (b.w - tw) * 0.5, b.y + (b.h - th) * 0.5, tw, th});
                Render::GL::g_pHyprOpenGL->scissor(ctx, lb);
                Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, lb, {.a = (float)(0.96 * pa)});
            }
        }
    }

    Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
}
