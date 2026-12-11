#include "vitro.hpp"
#include "prof.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <algorithm>
#include <cmath>

using namespace vitro;

// ---------------------------------------------------------------------------------------------
// Animation primitives

void SAnim::set(double target, double dur, bool instant) {
    from = v;
    to   = target;
    if (instant || dur <= 0 || std::abs(to - from) < 1e-6) {
        v       = to;
        running = false;
        return;
    }
    t0       = Clock::now();
    durMs    = dur;
    running  = true;
    fresh    = true;
    startVel = 0;
}

bool SAnim::step(Clock::time_point now) {
    if (!running)
        return false;

    const double t = std::chrono::duration<double, std::milli>(now - t0).count() / durMs;
    if (t >= 1.0) {
        v       = to;
        running = false;
        return false;
    }

    if (startVel != 0) {
        // a released swipe: cubic Hermite from where the finger was, at the finger's speed (never more than the ease-out's own
        // opening speed), to the target at rest, so the speed does not jump at the moment of release
        const double dir = to > from ? 1.0 : -1.0;
        const double m0  = std::clamp(startVel * dir, 0.0, 3.0 * std::abs(to - from) / (durMs / 1000.0)) * dir * (durMs / 1000.0);
        const double s2 = t * t, s3 = s2 * t;
        v = (2 * s3 - 3 * s2 + 1) * from + (s3 - 2 * s2 + t) * m0 + (-2 * s3 + 3 * s2) * to;
        return true;
    }
    const double inv = 1.0 - t;
    const double e   = 1.0 - inv * inv * inv; // ease-out cubic
    v                = from + (to - from) * e;
    return true;
}

void SSpring::step(double dt, double stiffness, double damping) {
    // Sub-stepped semi-implicit Euler keeps the spring stable at low frame rates.
    int n = std::max(1, (int)std::ceil(dt / 0.004));
    n     = std::min(n, 32);
    const double h = dt / n;
    for (int i = 0; i < n; ++i) {
        const double acc = stiffness * (target - v) - damping * vel;
        vel += acc * h;
        v += vel * h;
    }
}

bool SSpring::settled(double eps) const {
    return std::abs(v - target) < eps && std::abs(vel) < eps * 5;
}

bool SState::userActive() const {
    return parked || flipped || boxed || std::abs(tiltYaw.to) > 1e-3 || std::abs(tiltPitch.to) > 1e-3;
}

bool SState::settled() const {
    if (parked || flipped || boxed || boxA.running || boxA.v > 1e-3 || dragging || dfx.active || swDraw || swKind || swHold || swWing || widget || glance || ovItem || deskItem || morphing || raised || raisedBlock)
        return false;
    if (tiltYaw.running || tiltPitch.running || flip.running || park.running || dragDim.running || dragDim.v > 1e-3 || dragDim.to > 1e-3 || boxHover.running || boxHover.v > 1e-3)
        return false;
    if (std::abs(tiltYaw.v) > 1e-3 || std::abs(tiltPitch.v) > 1e-3 || std::abs(flip.v) > 1e-3 || std::abs(park.v) > 1e-3)
        return false;
    return dragYaw.settled() && dragPitch.settled() && dragRoll.settled() && dragLift.settled(0.1) && dragScale.settled(1e-3) &&
           dragLagX.settled(0.25) && dragLagY.settled(0.25) &&
           std::abs(dragYaw.target) < 1e-6 && std::abs(dragPitch.target) < 1e-6 && std::abs(dragRoll.target) < 1e-6 &&
           std::abs(dragScale.target) < 1e-6 && std::abs(dragLagX.target) < 1e-6 && std::abs(dragLagY.target) < 1e-6;
}

// ---------------------------------------------------------------------------------------------
// Manager

static double cfgF(const SP<Config::Values::CFloatValue>& v, double fallback) {
    return v ? v->value() : fallback;
}

bool CManager::animationsOn() const {
    static auto PANIM = CConfigValue<Config::INTEGER>("animations:enabled");
    return *PANIM != 0;
}

double CManager::durationMs() const {
    return std::clamp<double>((g_config.duration ? g_config.duration->value() : 280) * g_speedK, 0, 450);
}

SState* CManager::find(const PHLWINDOW& w) {
    return w ? findByKey(w.get()) : nullptr;
}

SState* CManager::findByKey(void* key) {
    const auto it = m_states.find(key);
    return it == m_states.end() ? nullptr : it->second.get();
}

SState& CManager::ensure(const PHLWINDOW& w) {
    if (auto s = find(w))
        return *s;

    auto s    = makeUnique<SState>();
    s->window = w;
    s->key    = w.get();
    s->dragYaw.target = s->dragPitch.target = s->dragLift.target = 0;
    auto& ref = *s;
    m_states.emplace(w.get(), std::move(s));
    return ref;
}

void CManager::damage(const PHLWINDOW& w) {
    if (w && g_pHyprRenderer)
        g_pHyprRenderer->damageWindow(w);
}

// Damages a window's old and new place, but only when its pose or box differ from the last time it was
// drawn. Ticks that move nothing (a pointer move over the overview, an idle spring) then cost no repaint.
void CManager::damageIfMoved(SState& s, const PHLWINDOW& w) {
    const auto mon = w->m_monitor.lock();
    if (!mon)
        return damage(w);

    const CBox  box  = w->getFullWindowBoundingBox();
    const Pose  pose = poseFor(s, box, {}, mon);
    const Camera cam = cameraOf(s, box, {}, mon);
    const auto  same = [](const Pose& a, const Pose& b) {
        return a.alpha == b.alpha && a.yaw == b.yaw && a.pitch == b.pitch && a.roll == b.roll && a.z == b.z && a.scale == b.scale && a.centre.x == b.centre.x && a.centre.y == b.centre.y;
    };
    const Vec2 dfxPad       = dragFxPadding(s);
    const bool deformActive = dfxPad.x > 0.1 || dfxPad.y > 0.1;
    if (!deformActive && s.poseKnown && same(pose, s.lastPose) && cam.dist == s.lastCam.dist && cam.vanish.x == s.lastCam.vanish.x && cam.vanish.y == s.lastCam.vanish.y && box.x == s.lastBox.x && box.y == s.lastBox.y && box.w == s.lastBox.w && box.h == s.lastBox.h)
        return;

    const double deformPadX = deformActive ? dfxPad.x + 16.0 : 4.0;
    const double deformPadY = deformActive ? dfxPad.y + 16.0 : 4.0;
    if (!s.poseKnown)
        g_pHyprRenderer->damageBox(CBox{box}.expand(std::max(deformPadX, deformPadY)));
    else {
        const Quad q = projectQuad(s.lastPose, s.lastCam, s.lastBox.w, s.lastBox.h);
        g_pHyprRenderer->damageBox(CBox{q.minX - deformPadX, q.minY - deformPadY, (q.maxX - q.minX) + 2 * deformPadX, (q.maxY - q.minY) + 2 * deformPadY});
        if (s.boxA.v > 0.0 || s.boxed)
            g_pHyprRenderer->damageBox(CBox{q.minX - 30, q.minY - 30, q.maxX - q.minX + 60, q.maxY - q.minY + 96});
    }
    damage(w);
    if (deformActive) {
        const Quad q = projectQuad(pose, cam, box.w, box.h);
        g_pHyprRenderer->damageBox(CBox{q.minX - deformPadX, q.minY - deformPadY, (q.maxX - q.minX) + 2 * deformPadX, (q.maxY - q.minY) + 2 * deformPadY});
    }
    if (s.boxA.v > 0.0 || s.boxed) {
        // the card's shadow and the box face around it are drawn outside the quad
        const Quad q = projectQuad(pose, cam, box.w, box.h);
        g_pHyprRenderer->damageBox(CBox{q.minX - 30, q.minY - 30, q.maxX - q.minX + 60, q.maxY - q.minY + 96});
    }
    s.lastPose  = pose;
    s.lastCam   = cam;
    s.lastBox   = box;
    s.poseKnown = true;
}

// Displaced windows must not take pointer focus at their old position: mark them no_focus so the
// compositor's hit test passes through them, and clear it when they are back to normal.
void CManager::syncInputBlock(SState& s) {
    const auto w = s.window.lock();
    if (!w)
        return;

    const bool want = s.inputWanted() && !s.dead;
    if (want == s.inputBlocked)
        return;

    (void)Config::Actions::setProp("no_focus", want ? "true" : "unset", w);
    s.inputBlocked = want;
}

void CManager::attach(SState& s) {
    if (const auto w = s.window.lock())
        attachTransformer(w);
}

void CManager::kick(SState& s) {
    const auto w = s.window.lock();
    if (!w)
        return;

    syncInputBlock(s);
    damage(w);
    attach(s);
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = w->m_monitor.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::tilt(PHLWINDOW w, double yaw, double pitch) {
    if (!w)
        return;
    auto&      s       = ensure(w);
    const bool instant = !animationsOn();
    s.tiltYaw.set(yaw, durationMs(), instant);
    s.tiltPitch.set(pitch, durationMs(), instant);
    kick(s);
}

void CManager::flip(PHLWINDOW w) {
    if (!w)
        return;
    auto& s   = ensure(w);
    s.flipped = !s.flipped;
    s.flip.set(s.flipped ? 1.0 : 0.0, durationMs() * 1.4 > 300 ? 300 : durationMs() * 1.4, !animationsOn());
    kick(s);
}

// A big window would make a big spine. Shrink the configured scale until the spine fits a modest
// strip of the screen (at most 14% of its width and half of its height).
double CManager::fitParkScale(const CBox& box, const PHLMONITOR& mon, int side, double yaw, double z) const {
    const double maxW = mon->m_size.x * 0.14;
    const double maxH = mon->m_size.y * 0.5;
    double       scale = std::min(cfgF(g_config.parkScale, 0.55), maxH / std::max(1.0, box.h));
    const Camera cam   = cameraFor(mon, {});

    for (int i = 0; i < 4; ++i) {
        Pose p;
        p.yaw    = yaw;
        p.z      = z;
        p.scale  = scale;
        p.centre = {side < 0 ? mon->m_position.x + maxW / 2 : mon->m_position.x + mon->m_size.x - maxW / 2, mon->m_position.y + mon->m_size.y / 2};
        const Quad q = projectQuad(p, cam, box.w, box.h);
        const double w = q.maxX - q.minX;
        if (w <= maxW)
            break;
        scale *= maxW / w;
    }
    return std::max(0.08, scale);
}

void CManager::park(PHLWINDOW w) {
    if (!w || w->isHidden() || Fullscreen::controller()->isFullscreen(w))
        return;

    const auto mon = w->m_monitor.lock();
    if (!mon)
        return;

    auto& s = ensure(w);
    if (s.parked)
        return;

    const CBox box = w->getFullWindowBoundingBox();
    s.side         = (box.x + box.w / 2) < (mon->m_position.x + mon->m_size.x / 2) ? -1 : 1;
    // A left spine recedes towards the screen centre, a right one the opposite way.
    s.parkYaw      = cfgF(g_config.parkAngle, 78) * (s.side < 0 ? 1 : -1);
    s.parkScaleV   = fitParkScale(box, mon, s.side, s.parkYaw, -cfgF(g_config.parkDepth, 160));
    s.parkZ        = -cfgF(g_config.parkDepth, 160);
    s.seq          = ++m_seq;
    s.parked       = true;

    // A tiled window keeps its slot in the layout; floating it lets its neighbours close the gap and
    // keeps the spine above them.
    if (g_config.parkFloat && g_config.parkFloat->value() && !w->isFloating()) {
        const CBox before = w->layoutTarget() ? w->layoutTarget()->position() : w->logicalBox().value_or(w->getFullWindowBoundingBox());
        (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, w);
        // Hyprland floats it at some remembered size; keep it where and as large as it was tiled.
        (void)Config::Actions::resize(before.size(), false, w);
        (void)Config::Actions::move(before.pos(), false, w);
        s.floatedByPark = true;
    }
    if (w->isFloating())
        (void)Config::Actions::alterZOrder("top", w);

    layoutSpines(w);
    s.park.set(1.0, durationMs(), !animationsOn());
    kick(s);
}

void CManager::unpark(PHLWINDOW w) {
    auto s = find(w);
    if (!s || !s->parked)
        return;

    s->parked = false;
    s->park.set(0.0, durationMs(), !animationsOn());
    if (s->floatedByPark) {
        s->floatedByPark = false;
        if (w->isFloating())
            (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_DISABLE, w);
    }
    layoutSpines(w);
    kick(*s);
}

void CManager::togglePark(PHLWINDOW w) {
    auto s = find(w);
    if (s && s->parked)
        unpark(w);
    else
        park(w);
}

void CManager::restore(PHLWINDOW w) {
    reset(w, false);
}

void CManager::reset(PHLWINDOW w, bool instant) {
    auto s = find(w);
    if (!s)
        return;

    const bool inst = instant || !animationsOn();
    s->tiltYaw.set(0, durationMs(), inst);
    s->tiltPitch.set(0, durationMs(), inst);
    s->flipped = false;
    s->flip.set(0, durationMs(), inst);
    if (s->parked) {
        s->parked = false;
        s->park.set(0, durationMs(), inst);
        if (s->floatedByPark) {
            s->floatedByPark = false;
            if (w->isFloating())
                (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_DISABLE, w);
        }
        layoutSpines(w);
    }
    if (inst) {
        s->dragYaw = s->dragPitch = s->dragRoll = s->dragLift = s->dragScale = s->dragLagX = s->dragLagY = {};
        dragFxReset(*s);
    }
    s->dragDim = {};
    applyDragAlpha(*s, w, true);
    if (s->boxed)
        unminimize(w, inst);
    kick(*s);
}

void CManager::resetAll(bool instant) {
    swFinish();
    cancelFloatFade();
    snapCancel();
    for (auto& [k, st] : m_states) {
        st->raised        = false;
        st->raisedLeaving = false;
        st->raisedA       = {};
    }
    raisedCover({-1e9, -1e9});
    if (desk.active)
        deskClose(nullptr, true);
    if (ov.active) {
        ovClose(true);
        ov.p.v = 0;
        ovEnd();
    }
    {
        std::vector<PHLWINDOW> widgets;
        for (auto& [k, st] : m_states) {
            if (st->widget)
                if (const auto w = st->window.lock())
                    widgets.push_back(w);
        }
        for (auto& w : widgets)
            unWidget(w);
    }
    std::vector<PHLWINDOW> ws;
    for (auto& [k, s] : m_states) {
        if (const auto w = s->window.lock())
            ws.push_back(w);
    }
    for (auto& w : ws)
        reset(w, instant);
    tick();
}

void CManager::forget(void* key) {
    const auto it = m_states.find(key);
    if (it == m_states.end())
        return;

    const auto w = it->second->window.lock();
    it->second->dead = true;
    if (w && w->mapped()) {
        if (it->second->noBlurSet) {
            w->m_ruleApplicator->noBlur().unset(Desktop::Types::PRIORITY_LAYOUT);
            it->second->noBlurSet = false;
        }
        if (it->second->noShadowSet) {
            w->m_ruleApplicator->noShadow().unset(Desktop::Types::PRIORITY_LAYOUT);
            it->second->noShadowSet = false;
        }
        applyDragAlpha(*it->second, w, true);
        syncInputBlock(*it->second);
        damage(w);
        detachTransformer(w);
    }
    if (m_boxPeek == it->second->key)
        m_boxPeek = nullptr;
    if (!w || !w->mapped())
        forgetSnap(key);
    if (it->second->boxed && Animation::mgr())
        Animation::mgr()->requestTick(); // the row closes the gap
    m_states.erase(it);
    if (w && w->mapped())
        damage(w);
}

// ---------------------------------------------------------------------------------------------
// Geometry

Camera CManager::cameraFor(const PHLMONITOR& mon, const Vec2& shift) const {
    Camera cam;
    cam.vanish = {mon->m_position.x + mon->m_size.x / 2 + shift.x, mon->m_position.y + mon->m_size.y / 2 + shift.y};
    cam.dist   = mon->m_size.x / std::max(0.2, cfgF(g_config.perspective, 1.0));
    return cam;
}

Pose CManager::poseFor(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const {
    const double a = s.park.v;

    Pose p;
    const Vec2 own{box.x + box.w / 2, box.y + box.h / 2};
    const Vec2 slot{s.slot.x + shift.x, s.slot.y + shift.y};
    p.centre = {lerp(own.x, slot.x, a), lerp(own.y, slot.y, a)};
    p.yaw    = s.tiltYaw.v + 180.0 * s.flip.v + a * s.parkYaw + s.dragYaw.v;
    p.pitch  = s.tiltPitch.v + s.dragPitch.v;
    p.roll   = s.dragRoll.v;
    p.z      = a * s.parkZ + s.dragLift.v;
    p.scale  = lerp(1.0, s.parkScaleV, a) * (1.0 + s.dragScale.v);

    // Minimized into the box: an item of the row under the bar (see box.cpp).
    if (s.boxA.v > 0.0 && s.boxSlot.valid && s.swKind != 2) {
        const auto e = boxEval(s, box, shift, mon);
        p.centre = e.pose.centre;
        p.scale *= e.pose.scale;
        p.pitch += e.pose.pitch;
        p.alpha = e.pose.alpha;
    }

    // Becoming a widget pushes the window back into the desktop; leaving one lets it rise.
    if (s.morphing) {
        const double e = s.morph.v;
        p.centre = {lerp(s.morphFrom.x + shift.x, p.centre.x, e), lerp(s.morphFrom.y + shift.y, p.centre.y, e)};
        p.scale *= lerp(s.morphScale, 1.0, e);
        p.z += s.morphDip * std::sin(3.14159265 * e);
    }

    // The glass view blends from wherever the window is to the pose it gives it.
    const double k = s.ovItem ? ov.p.v : 0.0;
    if (k > 0.0) {
        SOvPose      o = s.ovCur;
        const double h = s.hoverA.v;
        const double lift = m_liftOv.v; // the lift effect: the hovered window rises further and the others sink into the glass
        o.scale *= 1.0 + (0.07 + 0.06 * lift) * h;
        o.z += (50.0 + 45.0 * lift) * h;
        o.alpha *= 1.0 - 0.32 * lift * (1.0 - h) * (ov.sel ? 1.0 : 0.0);
        p.centre = {lerp(p.centre.x, o.centre.x + shift.x, k), lerp(p.centre.y, o.centre.y + shift.y, k)};
        p.yaw    = lerp(p.yaw, o.yaw, k);
        p.pitch  = lerp(p.pitch, 0.0, k);
        p.z      = lerp(p.z, o.z, k);
        p.scale  = lerp(p.scale, o.scale, k);
        p.alpha  = lerp(1.0, o.alpha, k);
    }

    // Show desktop (reveal): part normal windows cleanly to the nearest screen edge (thumbs or edge peek).
    if (s.deskItem && desk.active && desk.p.v > 0.0) {
        const double d = std::clamp(desk.p.v, 0.0, 1.0);
        const double h = s.deskHover.v;
        Pose         t = s.deskPose;
        if (h > 0.001) {
            if (desk.style == 0) {
                // Swing open smoothly like a door hinged at the monitor edge so the window becomes readable without clipping.
                t.scale *= 1.0 + 0.24 * h;
                if (s.deskEdge == 0)
                    t.yaw = lerp(t.yaw, 32.0, h);
                else if (s.deskEdge == 1)
                    t.yaw = lerp(t.yaw, -32.0, h);
                else if (s.deskEdge == 2)
                    t.pitch = lerp(t.pitch, -32.0, h);
                else
                    t.pitch = lerp(t.pitch, 32.0, h);
                t.z += 90.0 * h;
                const Camera cam    = cameraFor(mon, {});
                const double margin = 12.0;
                const double edgeX0 = mon->m_position.x + mon->m_reservedArea.left() + margin;
                const double edgeX1 = mon->m_position.x + mon->m_size.x - mon->m_reservedArea.right() - margin;
                const double edgeY0 = mon->m_position.y + mon->m_reservedArea.top() + margin;
                const double edgeY1 = mon->m_position.y + mon->m_size.y - mon->m_reservedArea.bottom() - margin;
                for (int iter = 0; iter < 2; ++iter) {
                    const Quad q = projectQuad(t, cam, box.w, box.h);
                    if (s.deskEdge == 0)
                        t.centre.x += edgeX0 - q.minX;
                    else if (s.deskEdge == 1)
                        t.centre.x += edgeX1 - q.maxX;
                    else if (s.deskEdge == 2)
                        t.centre.y += edgeY0 - q.minY;
                    else
                        t.centre.y += edgeY1 - q.maxY;
                }
            } else {
                const double push = 22.0 * h;
                if (s.deskEdge == 0)
                    t.centre.x += push;
                else if (s.deskEdge == 1)
                    t.centre.x -= push;
                else if (s.deskEdge == 2)
                    t.centre.y += push;
                else
                    t.centre.y -= push;
            }
            t.alpha = lerp(t.alpha, 1.0, h);
        }
        p.centre = {lerp(p.centre.x, t.centre.x + shift.x, d), lerp(p.centre.y, t.centre.y + shift.y, d)};
        p.yaw    = lerp(p.yaw, t.yaw, d);
        p.pitch  = lerp(p.pitch, t.pitch, d);
        p.z      = lerp(p.z, t.z, d);
        p.scale  = lerp(p.scale, t.scale, d);
        p.alpha  = lerp(p.alpha, t.alpha, d);
    }

    // The window switcher: a lifted tile only rises towards the camera; a summoned window is posed outright.
    if (s.swKind == 1)
        p.z += s.swCur.z;
    else if (s.swKind == 2) {
        p = s.swCur;
        p.centre = {p.centre.x + shift.x, p.centre.y + shift.y};
    }
    return p;
}

// The dim goes through the window's own alpha (one of Hyprland's multiplied alpha variables, driven by our
// ease with no animation of its own), so every way Hyprland draws the window honours it, transformer or not.
void CManager::applyDragAlpha(SState& s, const PHLWINDOW& w, bool restore) {
    const double op = std::clamp(cfgF(g_config.dragOpacity, 0.85), 0.05, 1.0);
    const float  a  = restore ? 1.F : (float)(1.0 - (1.0 - op) * std::clamp(s.dragDim.v, 0.0, 1.0));
    auto&        v  = w->alpha()[Desktop::View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE];
    if (v && std::abs(v->value() - a) > 1e-4) {
        v->setValueAndWarp(a);
        damage(w);
    }
}

Quad CManager::quadFor(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const {
    return projectQuad(poseFor(s, box, shift, mon), cameraOf(s, box, shift, mon), box.w, box.h);
}

Quad CManager::quadGlobal(const SState& s, const PHLWINDOW& w) const {
    const auto mon = w->m_monitor.lock();
    return quadFor(s, w->getFullWindowBoundingBox(), {}, mon);
}

// Spines: parked windows of one workspace stack from their screen side inwards, each as wide as its own
// projection so they sit edge to edge.
void CManager::layoutSpines(const PHLWINDOW& ref) {
    const auto mon = ref->m_monitor.lock();
    if (!mon)
        return;

    std::vector<SState*> list;
    for (auto& [k, s] : m_states) {
        const auto w = s->window.lock();
        if (!w || !s->parked || w->m_monitor.lock() != mon || w->m_workspace != ref->m_workspace)
            continue;
        list.push_back(s.get());
    }
    std::ranges::sort(list, [](SState* a, SState* b) { return a->seq < b->seq; });

    const double margin = g_config.parkMargin ? g_config.parkMargin->value() : 14;
    const double gap    = 6;
    double       cursor[2] = {margin, margin}; // [0] left, [1] right
    const Camera cam       = cameraFor(mon, {});
    const double cy        = mon->m_position.y + mon->m_size.y / 2;

    for (auto* s : list) {
        const auto w = s->window.lock();
        CBox       box = w->getFullWindowBoundingBox();

        Pose p;
        p.yaw   = s->parkYaw;
        p.z     = s->parkZ;
        p.scale = s->parkScaleV;

        const int    i      = s->side < 0 ? 0 : 1;
        const double target = s->side < 0 ? mon->m_position.x + cursor[i] : mon->m_position.x + mon->m_size.x - cursor[i];

        p.centre = {target, cy};
        for (int iter = 0; iter < 3; ++iter) {
            const Quad q = projectQuad(p, cam, box.w, box.h);
            p.centre.x += s->side < 0 ? target - q.minX : target - q.maxX;
        }
        const Quad q = projectQuad(p, cam, box.w, box.h);
        s->slot      = p.centre;
        cursor[i] += (q.maxX - q.minX) + gap;
    }
}

// ---------------------------------------------------------------------------------------------
// Frame tick

// Hyprland only ticks while something animates. A drag moves the window without any animation, so
// pointer motion during a move drag asks for ticks, which in turn pick the drag up.
void CManager::onPointerMove() {
    if (!g_layoutManager)
        return;

    const auto& dc = g_layoutManager->dragController();
    if (dc && dc->mode() == MBIND_MOVE && Animation::mgr())
        Animation::mgr()->requestTick();
}

// A drag ends on the button release, which moves nothing; one more tick notices it.
void CManager::onPointerRelease() {
    widgetGripEnd();
    if ((m_dragWidget || m_dimming || snap.dragging) && Animation::mgr())
        Animation::mgr()->requestTick();
}

void CManager::tick() {
    const auto now = Clock::now();
    const double dt = std::clamp(std::chrono::duration<double>(now - m_last).count(), 0.0005, 0.05);
    m_last = now;

    // The window being dragged, if the drag tilt applies to it.
    PHLWINDOW dragged;
    {
        // a widget being moved by hand: remember it so its drop can be resolved when it ends
        PHLWINDOW anyDragged;
        if (g_layoutManager) {
            const auto& dc = g_layoutManager->dragController();
            if (dc && dc->mode() == MBIND_MOVE && dc->dragThresholdReached() && !dc->draggingTiled())
                if (const auto t = dc->target())
                    anyDragged = t->window();
        }
        const auto* as = anyDragged ? find(anyDragged) : nullptr;
        if (as && as->widget)
            m_dragWidget = anyDragged.get();
        else if (m_dragWidget) {
            const auto key = m_dragWidget;
            m_dragWidget   = nullptr;
            if (auto* ds = findByKey(key); ds && ds->widget)
                if (const auto dw = ds->window.lock())
                    widgetDrop(dw);
        }
    }
    int dragFx = m_opt.dragEffect;
    if (g_layoutManager) {
        const auto& dc = g_layoutManager->dragController();
        if (dc && dc->mode() == MBIND_MOVE && dc->dragThresholdReached() && !dc->draggingTiled()) {
            if (dragFx > 0) {
                if (const auto t = dc->target()) {
                    const auto w = t->window();
                    const auto* ws = find(w);
                    if (w && w->isFloating() && !Fullscreen::controller()->isFullscreen(w) && !(ws && ws->widget))
                        dragged = w;
                }
            }
        }
    }
    if (dragged)
        ensure(dragged);

    // Any window in a move drag (floating, tiled, widget) dims by drag_opacity. This needs no
    // tilt: the transformer only carries the alpha.
    PHLWINDOW inHand;
    bool      handTiled = false;
    if (g_layoutManager) {
        const auto& dc = g_layoutManager->dragController();
        if (dc && dc->mode() == MBIND_MOVE && dc->dragThresholdReached())
            if (const auto t = dc->target()) {
                inHand    = t->window();
                handTiled = dc->draggingTiled();
            }
    }
    boxTrack(inHand, handTiled);
    snapTrack(inHand, handTiled);
    {
        bool bm = false;
        boxTick(now, dt, bm); // the row: layout, peeks, the cross-fade between workspaces
        if (bm)
            m_boxBusy = true;
    }
    const bool dimOn = cfgF(g_config.dragOpacity, 0.85) < 0.999;
    if (inHand && dimOn && !Fullscreen::controller()->isFullscreen(inHand))
        ensure(inHand);
    else
        inHand = nullptr;
    m_dimming = inHand != nullptr || m_handKey != nullptr;

    const double maxTilt = m_opt.dragTiltMax;

    bool any = m_boxBusy;
    m_boxBusy = false;
    {
        bool sm = false;
        swTick(now, sm);
        layerHideTick(now, sm);
        any |= sm;
    }
    {
        bool spm = false;
        snapTick(now, dt, spm);
        any |= spm;
    }
    {
        bool fm = false;
        floatFadeTick(now, fm);
        any |= fm;
    }
    bool ovMoving = false;
    bool ovFxOnly = false;
    if (ov.active) {
        if (!ov.gesture)
            ovMoving |= ov.p.step(now);
        else
            ovMoving = true;
        ovTickItems(dt, ovMoving, ovFxOnly);
        any |= ovMoving || ovFxOnly;
    }
    {
        bool dm = false;
        deskTick(now, dm);
        any |= dm;
    }
    {
        bool rm = false;
        raisedTick(rm);
        any |= rm;
    }
    {
        bool wm = false;
        widgetTick(dt, wm);
        any |= wm;
    }
    m_tickKeys.clear();
    m_tickKeys.reserve(m_states.size());
    for (auto& [k, s] : m_states)
        m_tickKeys.push_back(k);

    for (auto* key : m_tickKeys) {
        auto* s = findByKey(key);
        if (!s)
            continue;

        const auto w = s->window.lock();
        if (!w || !w->mapped()) {
            forget(key);
            continue;
        }

        // Grab/drag window physics: 1=Tilt, 2=Glass, 3=Cloth, 4=Accordion, 5=Echoes, 6=Emulsion, 7=Deck, 8=Peel, 9=Threads
        const bool isDragged = dragged == w;
        const CBox box       = w->getFullWindowBoundingBox();
        if (isDragged) {
            attach(*s);
            s->dragging = true;
            if (!s->haveLast) {
                const auto mp = g_pInputManager ? g_pInputManager->getMouseCoordsInternal() : Vector2D{box.x + box.w * 0.5, box.y + box.h * 0.15};
                s->dragGrab   = {
                    std::clamp((mp.x - box.x) / std::max(1.0, box.w) - 0.5, -0.45, 0.45),
                    std::clamp((mp.y - box.y) / std::max(1.0, box.h) - 0.5, -0.45, 0.45)
                };
            } else {
                const double rx    = (box.x - s->lastPos.x) / dt, ry = (box.y - s->lastPos.y) / dt;
                const double alpha = 1.0 - std::exp(-dt / 0.05);
                s->velX += (rx - s->velX) * alpha;
                s->velY += (ry - s->velY) * alpha;
            }
            s->lastPos  = {box.x, box.y};
            s->haveLast = true;
        } else {
            s->dragging       = false;
            s->haveLast       = false;
        }

        if ((isDragged && dragFx >= 2) || (s->dfx.active && s->dragFxMode >= 2)) {
            if (!animationsOn() && !isDragged) {
                s->dragYaw = s->dragPitch = s->dragRoll = s->dragLift = s->dragScale = s->dragLagX = s->dragLagY = {};
                dragFxReset(*s);
            } else {
                dragFxTick(*s, w, box, isDragged, dragFx, maxTilt, dt);
            }
            if (!isDragged)
                s->velX = s->velY = 0;
        } else {
            if (isDragged) {
                s->dragFxMode       = 1;
                s->dragYaw.target   = -maxTilt * std::tanh(s->velX / 900.0);
                s->dragPitch.target = maxTilt * 0.7 * std::tanh(s->velY / 900.0);
                s->dragLift.target  = 36.0;
                s->dragRoll.target = s->dragScale.target = s->dragLagX.target = s->dragLagY.target = 0;
            } else {
                s->velX = s->velY = 0;
                s->dragYaw.target = s->dragPitch.target = s->dragRoll.target = s->dragLift.target = s->dragScale.target = s->dragLagX.target = s->dragLagY.target = 0;
            }
            if (!animationsOn() && !isDragged) {
                s->dragYaw = s->dragPitch = s->dragRoll = s->dragLift = s->dragScale = s->dragLagX = s->dragLagY = {};
                s->dragFxMode = 0;
            } else {
                s->dragYaw.step(dt, 230, 21);
                s->dragPitch.step(dt, 230, 21);
                s->dragRoll.step(dt, 230, 21);
                s->dragLift.step(dt, 260, 26);
                s->dragScale.step(dt, 240, 24);
                s->dragLagX.step(dt, 240, 24);
                s->dragLagY.step(dt, 240, 24);
            }
        }

        bool running = false;
        {
            const double want = (inHand && inHand == w) ? 1.0 : 0.0;
            if (s->dragDim.to != want)
                s->dragDim.set(want, durationMs(), !animationsOn());
            running |= s->dragDim.step(now);
            applyDragAlpha(*s, w, false);
            m_dimming |= want > 0 || s->dragDim.v > 1e-3;
        }
        if (s->morphing) {
            running |= s->morph.step(now);
            if (!running)
                s->morphing = false;
        }
        if (s->boxed || s->boxA.running)
            running |= s->boxA.step(now);
        running |= s->tiltYaw.step(now);
        running |= s->tiltPitch.step(now);
        running |= s->flip.step(now);
        running |= s->park.step(now);

        if (s->parked || s->park.running)
            layoutSpines(w);

        const bool springs = !s->dragYaw.settled() || !s->dragPitch.settled() || !s->dragRoll.settled() ||
                             !s->dragLift.settled(0.1) || !s->dragScale.settled(1e-3) ||
                             !s->dragLagX.settled(0.25) || !s->dragLagY.settled(0.25) ||
                             s->dfx.active || isDragged;

        if (s->settled()) {
            // All back to flat: drop the transformer so the window renders the normal way again.
            forget(key);
            continue;
        }

        damageIfMoved(*s, w);
        if (running || springs)
            any = true;
        if (const auto mon = w->m_monitor.lock(); mon && (running || springs))
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }

    if (boxHint.on || boxHint.a.running || boxHint.a.v > 0.001) {
        any |= boxHint.a.step(now);
        if (const auto mon = boxHint.mon.lock()) {
            // the glow and the ghost are drawn by the overlay: repaint the strip they live in
            g_pHyprRenderer->damageBox(CBox{mon->m_position.x, boxEdgeY(mon) - 8, mon->m_size.x, (boxHint.slot.y + boxHint.slot.h - boxEdgeY(mon)) + 24});
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
        any |= boxHint.on;
    }

    if (ov.active) {
        if (const auto mon = ov.mon.lock()) {
            if (ovMoving) {
                g_pHyprRenderer->damageMonitor(mon);
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            } else if (ovFxOnly) {
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
        }
        if (!ov.gesture && !ov.p.running && ov.p.v <= 0.0001 && !ov.open)
            ovEnd();
    }

    if (prof::on()) {
        ++prof::g.ticks;
        prof::g.ticksBusy += any;
    }
    if (any && Animation::mgr())
        Animation::mgr()->requestTick();
}
