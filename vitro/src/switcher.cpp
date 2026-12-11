#include "vitro.hpp"
#include "swutil.hpp"

#define protected public
#include <hyprland/src/render/Renderer.hpp>
#undef protected
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/input/Keys.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/WindowRenderPresentation.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>
#include <map>

using namespace vitro;

// The window switcher (ALT+TAB), design "Sounding".
//
// Principle: the switcher never moves a window you can already see; it only fetches the ones you cannot.
//
//   * The order is pure recency across the monitor, frozen when Alt+Tab starts; index 0 is the current window.
//   * A visible tile of this workspace is only *lifted*: its real geometry, a little towards the camera, with a
//     deeper shadow. A hidden window (a minimized card, a window of another workspace) is
//     *summoned*: it rises to centre stage, flat, a little smaller than the work area, over a 25% dim. Nothing
//     else is transformed.
//   * Both are drawn by the switcher at the post-windows stage with the window's own transformer, the way a
//     desktop widget is drawn before the windows: their normal draw is swallowed.
//   * A ladder of up to nine rows at the left edge names the windows; the quick tap shows nothing at all.
//   * Releasing Alt commits: a tile is focused, a minimized card is restored, a window of
//     another workspace is brought there. Esc leaves everything as it was.

namespace {
    constexpr uint32_t K_ESC = 1, K_TAB = 15, K_W = 17, K_P = 25, K_D = 32, K_X = 45, K_ALT_L = 56, K_ALT_R = 100;
    // the backdrop setting: the scale of the scrim's (and Sounding's dim) alpha
    double darkK() {
        const std::string v = effSwitcherDarkness();
        return v == "light" ? 0.6 : v == "dark" ? 1.25 : 1.0;
    }
    constexpr double   ENTER_MS = 180, EXIT_MS = 120, LIFT_MS = 90, DIM_MS = 120, GLIDE_MS = 200;
    constexpr int      LADDER_ROWS = 9;
    constexpr double   LADDER_X = 18, ROW_PITCH = 36, ROW_W = 300, ROW_H = 32;

    class CSwElement : public IPassElement {
      public:
        CSwElement(std::function<void(Render::CRenderContext&)> fn, CBox box, bool undiscardable = false)
            : m_fn(std::move(fn)), m_box(box), m_undiscardable(undiscardable) {}

        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            m_fn(ctx);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                undiscardable(Render::CRenderContext&) override {
            return m_undiscardable;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            if (m_undiscardable || m_box.empty())
                return std::nullopt;
            // Hyprland's CRenderPass::simplify() scales boundingBox() by pMonitor->m_scale, while callers pass
            // monitor-local physical pixels; convert back to monitor-local logical coords so partial damage hits cleanly.
            const double s = ctx.m_data.pMonitor ? std::max(0.01, (double)ctx.m_data.pMonitor->m_scale) : 1.0;
            return CBox{m_box.x / s - 2.0, m_box.y / s - 2.0, m_box.w / s + 4.0, m_box.h / s + 4.0};
        }
        virtual bool requiresFullDamage(Render::CRenderContext&) override {
            return false;
        }
        virtual const char* passName() override {
            return "CVitroSwitcherElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        std::function<void(Render::CRenderContext&)> m_fn;
        CBox                                         m_box;
        bool                                         m_undiscardable = false;
    };

}

namespace vitro::swu {
    void queue(Render::CRenderContext& ctx, std::function<void(Render::CRenderContext&)> fn, CBox box, bool undiscardable) {
        Render::IHyprRenderer::addPassElement(ctx, makeUnique<CSwElement>(std::move(fn), box, undiscardable));
    }

    Input::ModifierMask mods() {
        return g_pInputManager->getModsFromAllKBs();
    }
    bool altHeld() {
        return ((uint32_t)mods() & (uint32_t)Input::HL_MODIFIER_ALT) != 0;
    }
    bool shiftHeld() {
        return ((uint32_t)mods() & (uint32_t)Input::HL_MODIFIER_SHIFT) != 0;
    }

    int wsNum(const PHLWORKSPACE& ws) {
        return ws ? (int)ws->numberedID().value_or(0) : 0;
    }

    CBox workArea(const PHLMONITOR& mon) {
        const auto& r = mon->m_reservedArea;
        return CBox{mon->m_position.x + r.left(), mon->m_position.y + r.top(), mon->m_size.x - r.left() - r.right(), mon->m_size.y - r.top() - r.bottom()};
    }

    Pose lerpPose(const Pose& a, const Pose& b, double t) {
        Pose p;
        p.alpha  = vitro::lerp(a.alpha, b.alpha, t);
        p.yaw    = vitro::lerp(a.yaw, b.yaw, t);
        p.pitch  = vitro::lerp(a.pitch, b.pitch, t);
        p.roll   = vitro::lerp(a.roll, b.roll, t);
        p.z      = vitro::lerp(a.z, b.z, t);
        p.scale  = vitro::lerp(a.scale, b.scale, t);
        p.centre.x = vitro::lerp(a.centre.x, b.centre.x, t);
        p.centre.y = vitro::lerp(a.centre.y, b.centre.y, t);
        return p;
    }

    PHLWINDOW windowOf(const PHLWINDOWREF& r) {
        const auto w = r.lock();
        return w && w->mapped() ? w : nullptr;
    }

    Render::SWindowRenderPresentation swPresentation(const PHLWINDOW& w) {
        auto pres                     = w->presentation().renderPresentation();
        pres.workspaceOffset          = {};
        pres.workspaceOffsetAnimating = false;
        pres.workspaceAlpha           = 1.F;
        pres.fadeAlpha                = 1.F;
        pres.alphaVisible             = true;
        return pres;
    }
}

using namespace vitro::swu;

bool CManager::swEnabled() const {
    return !g_config.switcher || g_config.switcher->value();
}

// ---------------------------------------------------------------------------------------------
// Geometry

// Where a hidden window rests on centre stage: a little above the middle of the work area, flat, scaled to
// fit (at most 72% of its width and 78% of its height).
Pose CManager::swRest(const PHLWINDOW& w, const PHLMONITOR& mon) const {
    const CBox   wa  = workArea(mon);
    const CBox   box = w->getFullWindowBoundingBox();
    Pose         p;
    p.scale  = std::min({1.0, 0.72 * wa.w / std::max(1.0, box.w), 0.78 * wa.h / std::max(1.0, box.h)});
    p.centre = {wa.x + wa.w / 2, wa.y + wa.h / 2 - 0.02 * wa.h};
    return p;
}

// 0 surface (a visible tile of the workspace being looked at), 2 minimized, 3 another workspace, 4 a tile hidden behind a
// fullscreen window, 5 desktop widget (1 is unused).
int CManager::swOriginOf(const PHLWINDOW& w, const PHLMONITOR& mon, int* wsOut) const {
    const auto* s      = const_cast<CManager*>(this)->find(w);
    const bool  pinned = bool(w->m_state & Desktop::View::WINDOW_STATE_PINNED);
    if (wsOut)
        *wsOut = wsNum(w->m_workspace);
    if (!pinned && w->m_workspace != mon->m_activeWorkspace)
        return 3;
    if (s && s->widget)
        return 5;
    if (s && s->boxed)
        return 2;
    // a tile covered by the fullscreen window of this workspace cannot be seen either: it is fetched like a minimized one
    if (Fullscreen::controller()->hasFullscreen(w->m_workspace) && !Fullscreen::controller()->isFullscreen(w))
        return 4;
    return 0;
}

void CManager::swDamage() {
    sw.dirty = true;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (sw.style && sw.shown)
        if (const auto mon = sw.mon.lock()) { // a fullscreen window alone on the monitor draws no frame by itself
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
}

void CManager::swDamageBox(const CBox& box) {
    if (const auto mon = sw.mon.lock()) {
        g_pHyprRenderer->damageBox(box);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
}

void CManager::swDamageCloseBtn(void* key) {
    if (!key)
        return;
    const auto mon = sw.mon.lock();
    if (!mon)
        return;
    for (const auto& b : swCloseButtons(mon)) {
        if (b.key == key) {
            const double pad = b.r + 10.0;
            swDamageBox(CBox{b.c.x - pad, b.c.y - pad, 2 * pad, 2 * pad});
            return;
        }
    }
}

void CManager::swDamageToolBadge(void* key) {
    if (!key)
        return;
    const auto mon = sw.mon.lock();
    if (!mon)
        return;
    if (const auto b = swToolBadge(mon); b && b->key == key)
        swDamageBox(CBox{b->box}.expand(12.0));
}

// ---------------------------------------------------------------------------------------------
// One window's pose animation

void CManager::swGo(SState& s, const Pose& to, double fog, double shade, double ms, bool instant) {
    s.swFrom      = s.swCur;
    s.swFogFrom   = s.swFog;
    s.swShadeFrom = s.swShade;
    s.swTo        = to;
    s.swFogTo     = fog;
    s.swShadeTo   = shade;
    s.swA.v       = 0;
    s.swA.running = false;
    s.swA.set(1.0, ms * slowmo(), instant);
    if (instant) {
        s.swCur   = to;
        s.swFog   = fog;
        s.swShade = shade;
    }
}

// The previewed window comes in: a lift for a visible tile, the summoned entry for a hidden window.
void CManager::swEnter() {
    const auto mon = sw.mon.lock();
    if (!mon || sw.idx < 0 || sw.idx >= (int)sw.order.size())
        return;
    const auto w = windowOf(sw.order[sw.idx]);
    if (!w)
        return;

    int       ws     = 0;
    const int origin = swOriginOf(w, mon, &ws);
    sw.ladderOnly    = origin == 4;
    if (origin == 4) {
        // Hyprland draws nothing but the fullscreen window of a workspace that has one: only the ladder is shown
        sw.cand = nullptr;
        swDamage();
        return;
    }
    auto&      s       = ensure(w);
    const bool instant = !animationsOn();
    const bool was     = s.swDraw;

    s.swOrigin  = origin;
    s.swWs      = ws;
    s.swDraw    = true;
    s.swLeaving = false;
    sw.cand     = w.get();
    if (std::ranges::find(sw.drawn, (void*)w.get()) == sw.drawn.end()) {
        sw.drawn.push_back(w.get());
        m_blurDirty = true;
    }
    attachTransformer(w);
    attachSwitcherTransformer(w);

    if (origin == 0 || origin == 5) {
        s.swKind = 1;
        if (!was)
            s.swCur = Pose{}, s.swFog = 0, s.swShade = 0;
        Pose to;
        to.z = 0.03 * cameraFor(mon, {}).dist;
        swGo(s, to, 0, 1.0, LIFT_MS, instant);
    } else {
        s.swKind = 2;
        const CBox wa   = workArea(mon);
        const Pose rest = swRest(w, mon);
        if (!was) {
            Pose start = rest;
            double fog = 0;
            if (origin == 3) {
                // lower ids come from the left, like the overview; the window turns to face the centre
                const int curWs = wsNum(sw.ws.lock());
                const int side  = ws < curWs ? -1 : 1;
                start.centre.x += side * 0.25 * wa.w;
                start.z     = -300;
                start.yaw   = -side * 35.0;
                start.alpha = 0;
            } else {
                start = boxStartPose(s, w); // from the item as it is drawn
            }
            s.swCur   = start;
            s.swFog   = fog;
            s.swShade = 0;
        }
        swGo(s, rest, 0, 1.0, ENTER_MS, instant);
    }
    swDamage();
}

// The previewed window goes: the reverse of its entry, shortened.
void CManager::swLeave(bool instant) {
    void* key = sw.cand;
    sw.cand   = nullptr;
    if (!key)
        return;
    auto* s = findByKey(key);
    if (!s || !s->swDraw)
        return;
    if (instant || !animationsOn()) {
        swRelease(key);
        return;
    }
    const auto w   = s->window.lock();
    const auto mon = sw.mon.lock();
    s->swLeaving   = true;
    if (!w || !mon || s->swKind != 2) {
        Pose to;
        swGo(*s, to, 0, 0, LIFT_MS, false);
    } else {
        const CBox wa = workArea(mon);
        Pose       to = swRest(w, mon);
        double     fog = 0;
        if (s->swOrigin == 3) {
            const int curWs = wsNum(sw.ws.lock());
            const int side  = s->swWs < curWs ? -1 : 1;
            to.centre.x += side * 0.15 * wa.w;
            to.z     = -400;
            to.yaw   = -side * 25.0;
            to.alpha = 0;
        } else {
            to = boxStartPose(*s, w);
        }
        swGo(*s, to, fog, 0, EXIT_MS, false);
    }
    swDamage();
}

void CManager::swRelease(void* key, bool deferBlur) {
    std::erase(sw.drawn, key);
    auto* s = findByKey(key);
    if (!s)
        return;
    s->swDraw    = false;
    s->swKind    = 0;
    s->swLeaving = false;
    s->swA       = {};
    s->swCur     = {};
    s->swFog = s->swShade = 0;
    s->swCar     = false;
    s->swRe      = false;
    s->swIn      = {};
    s->swOrig    = {};
    s->swOrigFog = s->penA = s->penW = 0;
    s->swSlide   = 0;
    m_blurDirty  = true;
    if (!deferBlur && (s->noBlurSet || s->noShadowSet))
        syncBlur();
    const auto w = s->window.lock();
    if (s->settled())
        forget(key);
    if (w)
        g_pHyprRenderer->damageWindow(w);
}

// Everything is over: nothing is drawn, nothing is held.
void CManager::swFinish() {
    swFlushClose(); // a close that was asked for still goes out
    swClearWings();
    const auto mon   = sw.mon.lock();
    const auto keep  = sw.swallowed;
    const auto drawn = sw.drawn;
    sw.blurOff       = false;
    m_blurDirty      = true;
    for (auto* k : drawn)
        swRelease(k, true);
    syncBlur();
    {
        std::vector<void*> held;
        for (auto& [k, st] : m_states)
            if (st->swHold)
                held.push_back(k);
        for (auto* k : held)
            if (auto* st = findByKey(k)) {
                st->swHold = false;
                if (st->settled())
                    forget(k);
            }
    }
    sw           = SSwitcher{};
    sw.swallowed = keep;
    if (mon) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    warmArm();
}

// ---------------------------------------------------------------------------------------------
// Session

void CManager::swShow() {
    sw.shown   = true;
    sw.visual  = true;
    sw.dim.v   = 0;
    sw.blurOff = true;
    swWarmUi();
    if (sw.style) {
        carShow();
        m_blurDirty = true;
        syncBlur();
        return;
    }
    sw.dim.set(1.0, DIM_MS * slowmo(), !animationsOn());
    swBuildWings();
    swEnter();
    m_blurDirty = true;
    syncBlur();
    swDamage();
}

void CManager::swSwitch(int dir) {
    if (!swEnabled())
        return;
    if (sw.active)
        swStep(dir);
    else
        swOpen(dir);
}

// Opening is only bookkeeping: the recency list is copied and nothing is drawn until the gate passes. A sticky session
// (swsticky.cpp) does not wait for Alt: it ends with a commit or a cancel of its own.
bool CManager::swOpen(int dir, bool sticky) {
    if (ov.active)
        return false;
    deskClose(nullptr, true);
    lowerAllRaised(true);
    const auto mon = Desktop::focusState()->monitor();
    if (!mon || !mon->m_activeWorkspace)
        return false;
    if (sw.visual)
        swFinish(); // a previous session is still fading out

    m_opt.swWorkspaces = optBool("switcher_workspaces");
    std::vector<PHLWINDOW> list;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || w->onSpecialWorkspace() || w->m_monitor.lock() != mon)
            continue;
        if (!m_opt.swWorkspaces && w->m_workspace != mon->m_activeWorkspace && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED))
            continue;
        if (const auto* s = find(w); s && s->dead)
            continue;
        list.push_back(w);
    }
    if (list.size() < 2)
        return false; // nothing to switch to
    std::ranges::stable_sort(list, [&](const PHLWINDOW& a, const PHLWINDOW& b) { return recencyOf(a.get()) > recencyOf(b.get()); });
    if (const auto cur = Desktop::focusState()->window()) {
        if (const auto it = std::ranges::find(list, cur); it != list.end())
            std::rotate(list.begin(), it, it + 1); // the current window is index 0
    }

    const auto keep = sw.swallowed;
    sw              = SSwitcher{};
    sw.swallowed    = keep;
    sw.mon          = mon;
    sw.ws           = mon->m_activeWorkspace;
    for (const auto& w : list)
        sw.order.emplace_back(w);
    const int n = (int)list.size();
    // ALT+TAB is already one step on when it opens; a sticky session opens on the current window, so leaving it
    // without stepping (a commit, Esc, a click on the scrim) keeps focus where it was
    sw.idx = sticky ? 0 : (dir > 0 ? 1 : n - 1);
    sw.style    = carStyleFromConfig();
    sw.kA.v = sw.kA.to = darkK();
    hlRefresh(false);
    sw.thumbA.v = sw.thumbA.to = thumbTarget();
    sw.liftA.v = sw.liftA.to = (m_fxSw.cur.mask & fxBit(FX_LIFT)) ? 1.0 : 0.0;
    sw.tgt      = sw.idx;
    sw.phi      = (double)sw.idx;
    sw.dirLast  = dir;
    sw.active   = true;
    sw.sticky   = sticky;
    sw.openedAt = Clock::now();
    sw.lastStep = sw.openedAt - std::chrono::seconds(1);
    if (m_tabDown && !sticky) {
        sw.tabHeld    = K_TAB;
        sw.tabDownAt  = sw.openedAt;
        sw.nextRepeat = sw.openedAt + std::chrono::milliseconds(420);
        sw.repeatDir  = dir;
    }
    if (!sticky && !altHeld()) {
        swCommit(); // Alt is already up (a script, or a very quick tap): go straight there
        return true;
    }
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    return true;
}

// Rebuilds sw.order live when switcher_workspaces is toggled while a session is open.
void CManager::swRefreshOrder() {
    if (!sw.active || !sw.shown || sw.leaving)
        return;
    const auto mon = sw.mon.lock();
    const auto ws  = sw.ws.lock();
    if (!mon || !ws)
        return;
    const bool allWs = m_opt.swWorkspaces;
    std::vector<PHLWINDOW> list;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || w->onSpecialWorkspace() || w->m_monitor.lock() != mon)
            continue;
        if (!allWs && w->m_workspace != ws && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED))
            continue;
        if (const auto* s = find(w); s && s->dead)
            continue;
        list.push_back(w);
    }
    if (list.size() < 2) {
        swCancel();
        return;
    }
    std::ranges::stable_sort(list, [&](const PHLWINDOW& a, const PHLWINDOW& b) { return recencyOf(a.get()) > recencyOf(b.get()); });
    const auto selCur = (sw.idx >= 0 && sw.idx < (int)sw.order.size()) ? sw.order[sw.idx].lock() : nullptr;
    if (const auto cur = Desktop::focusState()->window()) {
        if (const auto it = std::ranges::find(list, cur); it != list.end())
            std::rotate(list.begin(), it, it + 1);
    }
    bool same = list.size() == sw.order.size();
    for (size_t i = 0; same && i < list.size(); ++i)
        same = sw.order[i].lock() == list[i];
    if (same) {
        swBuildWings();
        return;
    }

    swReorder([&] {
        sw.order.clear();
        for (const auto& w : list)
            sw.order.emplace_back(w);
    });
    int nextIdx = 0;
    if (selCur) {
        for (int i = 0; i < (int)sw.order.size(); ++i)
            if (sw.order[i].lock() == selCur) {
                nextIdx = i;
                break;
            }
    }
    sw.idx    = nextIdx;
    sw.tgt    = nextIdx;
    sw.phi    = (double)nextIdx;
    sw.vel    = 0;
    sw.capIdx = -1;
    swBuildWings();
    if (sw.style)
        carHome();
    else {
        sw.cand = nullptr;
        swEnter();
    }
    swDamage();
}

void CManager::swStep(int dir) {
    const int n = (int)sw.order.size();
    if (!sw.active || n < 2)
        return;
    sw.idx = ((sw.idx + dir) % n + n) % n;
    sw.tgt += dir;

    const auto now = Clock::now();
    const bool rapid = sw.shown && now - sw.lastStep < std::chrono::milliseconds(80);
    sw.lastStep = now;
    if (!sw.shown) {
        swShow(); // a second Tab opens the UI at once; the first candidate was never shown
        return;
    }
    if (sw.style) {
        carStep(dir, rapid);
        return;
    }
    if (rapid) {
        // holding the key: poses snap, only the ladder moves; the preview plays once the selection rests
        swLeave(true);
        sw.pendingEnter = true;
    } else {
        swLeave(false);
        sw.pendingEnter = false;
        swEnter();
    }
    swDamage();
}

void CManager::swCancel() {
    if (!sw.active)
        return;
    sw.active  = false;
    sw.tabHeld = 0;
    if (!sw.shown) {
        swFinish();
        return;
    }
    if (sw.style) {
        carCancel();
        return;
    }
    swLeave(false);
    sw.dim.set(0.0, DIM_MS * slowmo(), !animationsOn());
    swDamage();
}

void CManager::swCommit() {
    if (!sw.active)
        return;
    sw.active  = false;
    sw.tabHeld = 0;
    const auto mon   = sw.mon.lock();
    const bool shown = sw.shown;
    const auto w     = sw.idx >= 0 && sw.idx < (int)sw.order.size() ? windowOf(sw.order[sw.idx]) : nullptr;
    if (!w || !mon) {
        if (shown) {
            swLeave(false);
            sw.dim.set(0.0, DIM_MS * slowmo(), !animationsOn());
            swDamage();
        } else
            swFinish();
        return;
    }

    if (shown && sw.style) {
        carCommit(w);
        return;
    }
    auto&      st     = ensure(w);
    const bool hidden = shown && st.swDraw && st.swKind == 2;
    const bool lifted = shown && st.swDraw && st.swKind == 1;
    const Pose from   = hidden ? st.swCur : Pose{};
    const bool boxed  = st.boxed;
    sw.cand           = nullptr;

    if (hidden) {
        // From here the normal poses take over (they follow the window's own glide), drawn above everything until the dim is gone.
        st.swKind    = 0;
        st.swLeaving = true;
        swGo(st, st.swCur, 0, 0, DIM_MS, !animationsOn()); // the shadow fades; the pose is no longer ours
    }
    if (boxed)
        unminimize(w, hidden); // a quick tap restores it the way a click on its card does
    focusRevealed(w); // focused, and visible on top whatever covered it (floating windows, a group tab, a fullscreen window)

    if (hidden && animationsOn()) {
        // the window glides from centre stage to where it lives
        auto* ns = find(w);
        if (ns) {
            ns->morphFrom  = from.centre;
            ns->morphScale = from.scale;
            ns->morphDip = 0;
            ns->morph.v = 0;
            ns->morph.set(1.0, GLIDE_MS * slowmo(), false);
            ns->morphing = ns->morph.running;
            kick(*ns);
        }
    }
    if (lifted) {
        Pose to;
        swGo(st, to, 0, 0, LIFT_MS, !animationsOn());
        st.swLeaving = true;
    }

    if (!shown) {
        swFinish();
        return;
    }
    sw.dim.set(0.0, DIM_MS * slowmo(), !animationsOn());
    swDamage();
}

// ---------------------------------------------------------------------------------------------
// Keys: while Alt is held only Tab, Shift+Tab, Esc, Alt+X and the panel's four letters are taken; a sticky session also takes
// the arrows, Enter and Space, and those letters and X without Alt. Everything else passes.

bool CManager::swOnKey(uint32_t code, bool press) {
    if (code == K_TAB)
        m_tabDown = press;

    if (!press) {
        if (code == sw.tabHeld)
            sw.tabHeld = 0;
        if (const auto it = std::ranges::find(sw.swallowed, code); it != sw.swallowed.end()) {
            sw.swallowed.erase(it);
            return true; // the release of a press that was taken
        }
        if (sw.active && !sw.sticky && (code == K_ALT_L || code == K_ALT_R))
            swCommit();
        return false;
    }
    if (!sw.active)
        return false;
    if (code != K_TAB && !sw.sticky && !altHeld() && Clock::now() - sw.openedAt > std::chrono::milliseconds(300)) {
        swCommit(); // Alt was released where we could not see it
        return false;
    }

    if (code == K_TAB) {
        if (!sw.sticky && !altHeld()) {
            swCommit();
            return false;
        }
        sw.swallowed.push_back(code);
        const int dir = shiftHeld() ? -1 : 1;
        sw.tabHeld    = K_TAB;
        sw.tabDownAt  = Clock::now();
        sw.nextRepeat = sw.tabDownAt + std::chrono::milliseconds(420);
        sw.repeatDir  = dir;
        swStep(dir);
        return true;
    }
    if (code == K_ESC) {
        sw.swallowed.push_back(code);
        swCancel();
        return true;
    }
    // a sticky session has no Alt held, so its keys also work plain; Ctrl and Super combinations always pass through
    const uint32_t bare = (uint32_t)mods() & ((uint32_t)Input::HL_MODIFIER_CTRL | (uint32_t)Input::HL_MODIFIER_META);
    const bool     keys = altHeld() || (sw.sticky && !bare);
    if (code == K_X && keys && sw.shown && !sw.leaving) { // X closes the selected window; only while the switcher shows
        sw.swallowed.push_back(code);
        swCloseSelected();
        return true;
    }
    if (code == K_W && keys && sw.shown && !sw.leaving) { // W toggles other-workspace windows + side visualizer live
        sw.swallowed.push_back(code);
        swSetOpt("switcher_workspaces", m_opt.swWorkspaces ? "false" : "true");
        return true;
    }
    if (code == K_P && keys && sw.shown && !sw.leaving) { // P pins/unpins the selected window across workspaces
        sw.swallowed.push_back(code);
        if (sw.idx >= 0 && sw.idx < (int)sw.order.size())
            if (const auto w = windowOf(sw.order[sw.idx]))
                toggleWindowPin(w);
        return true;
    }
    if (code == K_D && keys && sw.shown && !sw.leaving && !m_panelOpen) { // D toggles sending the selected window to Desktop
        sw.swallowed.push_back(code);
        if (sw.idx >= 0 && sw.idx < (int)sw.order.size())
            if (const auto w = windowOf(sw.order[sw.idx]))
                toggleWindowDesktop(w);
        return true;
    }
    if (keys && swPanelKey(code, shiftHeld())) { // S, B, M or D change a setting of the panel
        sw.swallowed.push_back(code);
        return true;
    }
    if (sw.sticky && !bare && swStickyKey(code, shiftHeld())) {
        sw.swallowed.push_back(code);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Frame tick

void CManager::swTick(const Clock::time_point& now, bool& moving) {
    swModalTick();
    if (!sw.active && !sw.visual)
        return;
    const auto mon = sw.mon.lock();
    if (!mon) {
        swFinish();
        return;
    }

    if (sw.active && !sw.sticky) {
        // Alt was released somewhere we did not see (focus change, a lost event)
        if (now - sw.openedAt > std::chrono::milliseconds(300) && !altHeld()) {
            swCommit();
        }
    }
    if (sw.active) {
        // windows that closed meanwhile are dropped and the wheel closes up: the selection moves to the window after it
        bool anyGone = false;
        for (const auto& r : sw.order)
            anyGone |= !windowOf(r);
        if (anyGone) {
            const int  idx0 = sw.idx;
            const auto sel0 = idx0 >= 0 && idx0 < (int)sw.order.size() ? sw.order[idx0].lock() : nullptr;
            swReorder([&] {
                for (int i = (int)sw.order.size() - 1; i >= 0; --i)
                    if (!windowOf(sw.order[i]))
                        swDropAt(i);
            });
            const bool candGone = !sel0 || !sel0->mapped();
            if (sw.order.size() < 2) {
                swCancel();
            } else {
                sw.idx = std::clamp(sw.idx, 0, (int)sw.order.size() - 1);
                swBuildWings();
                if (sw.style) {
                    if (candGone)
                        sw.capIdx = -1;
                } else if (candGone && sw.shown) {
                    sw.cand = nullptr;
                    swEnter();
                }
            }
        }
    }
    if (sw.active) {
        const int delay = effSwitcherDelay();
        if (!sw.shown && !sw.gesOpen && now - sw.openedAt >= std::chrono::milliseconds(std::max(0, delay)))
            swShow();
        if (sw.pendingEnter && now - sw.lastStep >= std::chrono::milliseconds(80)) {
            sw.pendingEnter = false;
            swEnter();
        }
        if (sw.tabHeld && now >= sw.nextRepeat) {
            sw.nextRepeat = now + std::chrono::milliseconds(60);
            swStep(sw.repeatDir);
        }
        // ticks are only needed to pass the gate, to repeat a held Tab and to play the preview after a snap; a
        // resting selection costs nothing
        moving |= !sw.shown || sw.tabHeld || sw.pendingEnter;
    }

    swDyingTick(now);
    if (!sw.dying.empty())
        moving = true;
    {
        // the blend of a live change of highlight, and the effects that move on their own (shimmer, pulse): the selection's
        // box is damaged on its own, not the whole monitor
        bool fxAnim = m_fxSw.xf.step(now);
        if (!sw.style) {
            fxAnim |= sw.thumbA.step(now);
            fxAnim |= sw.liftA.step(now);
        }
        if (fxAnim) {
            sw.dirty = true;
            moving   = true;
        }
        if (sw.shown && !sw.leaving) {
            const bool selAnim  = hlAnimated(m_fxSw) && sw.fxBox.w > 0;
            const bool prevAnim = swPanelOn() && m_panelOpen && ((m_panelPage == 1 && hlAnimated(m_fxSw)) || (m_panelPage == 3 && hlAnimated(m_fxOv)));
            if (selAnim)
                g_pHyprRenderer->damageBox(CBox{sw.fxBox}.expand(120));
            if (prevAnim) {
                CBox pb = swPanelBox(mon);
                g_pHyprRenderer->damageBox(CBox{pb.x - 20, pb.y + pb.h, pb.w + 40, 140});
            }
            if (selAnim || prevAnim) {
                moving = true;
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
        }
    }
    if (sw.style) {
        carTick(now, moving);
        return;
    }
    bool anim = sw.dim.step(now);
    anim |= sw.kA.step(now);
    anim |= sw.scrimFade.step(now);
    const auto drawn = sw.drawn;
    const bool dimGone = !sw.dim.running && sw.dim.v <= 0.001 && !sw.dim.to;
    for (auto* key : drawn) {
        auto* s = findByKey(key);
        if (!s) {
            std::erase(sw.drawn, key);
            continue;
        }
        anim |= s->swA.step(now);
        if (const auto w = s->window.lock(); w && s->swDraw)
            attachSwitcherTransformer(w); // see carBuild
        const double e = s->swA.v;
        s->swCur    = lerpPose(s->swFrom, s->swTo, e);
        s->swFog    = vitro::lerp(s->swFogFrom, s->swFogTo, e);
        s->swShade  = vitro::lerp(s->swShadeFrom, s->swShadeTo, e);
        if (s->swLeaving && !s->swA.running && (sw.active || dimGone))
            swRelease(key);
    }
    if (sw.dirty || anim) {
        sw.dirty = false;
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    moving |= anim;
    if (!sw.active && sw.drawn.empty() && dimGone)
        swFinish();
}

// ---------------------------------------------------------------------------------------------
// Drawing, at the post-windows stage: the dim, the shadow, the window (through its own transformer), the
// fog, the caption, then the ladder.

void CManager::drawSwitcher(Render::CRenderContext& ctx) {
    if (!sw.shown || ov.p.v > 0.0)
        return;
    if (sw.style)
        carDraw(ctx);
    else
        swDrawSounding(ctx);
    swPanelDraw(ctx); // above everything the switcher drew
}

void CManager::swDrawSounding(Render::CRenderContext& ctx) {
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != sw.mon.lock())
        return;

    const double S = mon->m_scale;
    auto         px = [&](CBox b) {
        b.x -= mon->m_position.x;
        b.y -= mon->m_position.y;
        return b.scale(S);
    };

    const double dim  = std::clamp(sw.dim.v, 0.0, 1.0);
    const CBox   full = CBox{0, 0, mon->m_size.x * S, mon->m_size.y * S};
    const double fade = std::clamp(sw.scrimFade.v, 0.0, 1.0); // the carousel's scrim, still leaving after a live change of style
    if (fade > 0.003)
        swScrim(ctx, dim * fade, full);
    const double dimA = std::min(0.9, 0.25 * dim * std::clamp(sw.kA.v, 0.3, 1.5) * (1.0 - fade));
    if (dimA > 0.003 && !sw.ladderOnly) {
        queue(
            ctx,
            [full, dimA](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, full);
                Render::GL::g_pHyprOpenGL->renderRect(c, full, CHyprColor(0.0, 0.0, 0.0, dimA), {});
            },
            full);
    }

    if (dim > 0.003)
        swDrawWings(ctx, dim);

    struct SCaption {
        SP<Render::ITexture> tex;
        CBox                 box;
        double               a;
    };
    std::vector<SCaption> captions;

    m_swDrawing = true;
    // under to over: windows on their way out first
    std::vector<void*> order = sw.drawn;
    std::ranges::stable_sort(order, [&](void* a, void* b) {
        const auto* sa = findByKey(a);
        const auto* sb = findByKey(b);
        return (sa && sa->swLeaving) > (sb && sb->swLeaving);
    });
    for (auto* key : order) {
        auto* sp = findByKey(key);
        if (!sp || !sp->swDraw || sp->dead)
            continue;
        auto&      s = *sp;
        const auto w = s.window.lock();
        if (!w || !w->mapped() || w->m_monitor.lock() != mon)
            continue;

        const Quad   q     = quadGlobal(s, w);
        const double alpha = s.swKind == 2 ? std::clamp(s.swCur.alpha, 0.0, 1.0) : 1.0;
        const double round = w->presentation().rounding() * S;
        const CBox   qb    = px(CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY});

        // Drop shadow under lifted/summoned window: single feathered rounded-box pass instead of 6 stacked rects.
        const double shade = std::clamp(s.swShade, 0.0, 1.0) * alpha;
        if (shade > 0.01) {
            if (const auto shTex = dragRampTex(4); shTex && shTex->ok()) {
                const double padX = std::clamp(qb.w * 0.14, 24.0 * S, 64.0 * S);
                const double padY = std::clamp(qb.h * 0.14, 24.0 * S, 64.0 * S);
                const CBox   sb{qb.x - padX, qb.y - padY + 8.0 * S, qb.w + 2.0 * padX, qb.h + 2.0 * padY};
                const float  sa = (float)std::clamp(shade * 0.85, 0.0, 1.0);
                queue(
                    ctx,
                    [shTex, sb, sa](Render::CRenderContext& c) {
                        Render::GL::g_pHyprOpenGL->scissor(c, sb);
                        Render::GL::g_pHyprOpenGL->renderTexture(c, shTex, sb, {.a = sa});
                    },
                    sb);
            }
        }

        const bool fxSel = key == sw.cand && !s.swLeaving && !sw.leaving;
        const Vec2 shift{-mon->m_position.x, -mon->m_position.y};
        CBox       localBox = w->getFullWindowBoundingBox();
        localBox.x += shift.x;
        localBox.y += shift.y;
        const SHlPlane plane{poseFor(s, localBox, shift, mon), cameraOf(s, localBox, shift, mon), localBox.w, localBox.h};
        if (fxSel)
            hlDraw(ctx, m_fxSw, qb, round, alpha * dim, S, true, &plane);
        const bool decorated = !s.widget || (g_config.widgetDecorations && g_config.widgetDecorations->value());
        attachSwitcherTransformer(w);
        queue(ctx, [](Render::CRenderContext&) { g_manager->m_swPhase = true; }, full, true);
        g_pHyprRenderer->renderWindow(ctx, w, mon, swPresentation(w), Time::steadyNow(), decorated, Render::RENDER_PASS_ALL);
        queue(ctx, [](Render::CRenderContext&) { g_manager->m_swPhase = false; }, full, true);
        if (fxSel) {
            hlDraw(ctx, m_fxSw, qb, round, alpha * dim, S, false, &plane);
            sw.fxBox = CBox{qb.x / S + mon->m_position.x, qb.y / S + mon->m_position.y, qb.w / S, qb.h / S};
        }

        // fog while it arrives: a cool tint over the quad
        const double fog = std::clamp(s.swFog, 0.0, 1.0) * alpha;
        if (fog > 0.01) {
            CBox inner = qb;
            inner.expand(-std::min(inner.w, inner.h) * 0.02);
            queue(
                ctx,
                [inner, fog, round](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, inner);
                    Render::GL::g_pHyprOpenGL->renderRect(c, inner, CHyprColor(0.05, 0.09, 0.2, 0.85 * fog), {.round = (int)round});
                },
                inner);
        }

        // the origin badge at the window's top left, and for a summoned window the same badge, larger, under it
        if (!s.swLeaving && m_opt.badges) {
            const int og = s.swOrigin == 4 ? 0 : s.swOrigin;
            if (const auto tag = uiBadge(og, s.swWs, S, false); tag && tag->ok()) {
                const double tw = tag->m_size.x / S, th = tag->m_size.y / S;
                if (q.p[1].x - q.p[0].x > tw + 44)
                    captions.push_back({tag, px(CBox{std::max(q.p[0].x + 8, workArea(mon).x + 6), std::max(q.p[0].y + 8, workArea(mon).y + 6), tw, th}), 0.97 * alpha * dim});
            }
            if (s.swKind == 2) {
                const auto tex = uiBadge(og, s.swWs, S, true);
                if (tex && tex->ok()) {
                    const double a = std::clamp(s.swA.v, 0.0, 1.0);
                    CBox         b{(q.minX + q.maxX) / 2 - tex->m_size.x / S / 2, q.maxY + 14, tex->m_size.x / S, tex->m_size.y / S};
                    captions.push_back({tex, px(b), a});
                }
            }
        }
    }
    m_swDrawing = false;

    // the (x) on every window, hover-only Desktop|Pin capsule badge, and the key hint at the bottom
    if (const auto wa = workArea(mon); !sw.leaving) {
        for (const auto& b : swCloseButtons(mon))
            captions.push_back({uiClose(b.key == sw.closeHover, S), px(CBox{b.c.x - b.r, b.c.y - b.r, 2 * b.r, 2 * b.r}), b.a});
        if (const auto b = swToolBadge(mon)) {
            const int hov = (b->key == sw.toolHoverKey && (sw.toolHoverKind == 1 || sw.toolHoverKind == 2)) ? sw.toolHoverKind : 0;
            captions.push_back({uiWinToolBadge(S, hov, b->isWidget, b->pinned), px(b->box), b->a});
        }
        if (dim > 0.003 && m_opt.hints) {
            const auto hint = uiLegend(swHintItems(), S);
            if (hint && hint->ok()) {
                const double hw = hint->m_size.x / S, hh = hint->m_size.y / S;
                captions.push_back({hint, px(CBox{wa.x + wa.w / 2 - hw / 2, wa.y + wa.h - 8 - hh, hw, hh}), 0.9 * dim});
            }
        }
    }

    for (const auto& c : captions) {
        const CBox full = c.box;
        queue(
            ctx,
            [c](Render::CRenderContext& cx) {
                Render::GL::g_pHyprOpenGL->scissor(cx, c.box);
                Render::GL::g_pHyprOpenGL->renderTexture(cx, c.tex, c.box, {.a = (float)c.a});
            },
            full);
    }

    // the ladder: up to nine rows centred on the selection
    const int n = (int)sw.order.size();
    if (n < 2 || dim <= 0.003 || !m_opt.strip)
        return;
    const int    rows  = std::min(LADDER_ROWS, n);
    const int    first = std::clamp(sw.idx - rows / 2, 0, n - rows);
    const CBox   wa    = workArea(mon);
    const double top   = wa.y - mon->m_position.y + wa.h / 2 - (rows * ROW_PITCH - (ROW_PITCH - ROW_H)) / 2;

    struct SRowDraw {
        SP<Render::ITexture> tex;
        CBox                 box;
    };
    std::vector<SRowDraw> draws;
    for (int i = 0; i < rows; ++i) {
        const int  k = first + i;
        const auto w = windowOf(sw.order[k]);
        if (!w)
            continue;
        const bool selected = k == sw.idx;
        int        ws       = 0;
        const int  origin   = swOriginOf(w, mon, &ws);
        std::string cls     = w->metadata().appID();
        std::string title   = w->metadata().title();
        if (m_swRows.size() > 64)
            m_swRows.clear();
        auto& row = m_swRows[w.get()];
        if (row.title != title || row.cls != cls || row.origin != origin || row.ws != ws || row.scale != S) {
            row        = SSwRow{};
            row.title  = title;
            row.cls    = cls;
            row.origin = origin;
            row.ws     = ws;
            row.scale  = S;
        }
        auto& tex = selected ? row.texSel : row.tex;
        if (!tex)
            tex = uiSwRow(cls, title, origin == 4 ? 0 : origin, ws, selected, S);
        if (!tex || !tex->ok())
            continue;
        CBox b{LADDER_X, top + i * ROW_PITCH, ROW_W + (selected ? 8 : 0), ROW_H};
        draws.push_back({tex, b.scale(S)});
    }
    SP<Render::ITexture> more;
    CBox                 moreBox;
    if (n > rows) {
        more = text(std::to_string(sw.idx + 1) + " / " + std::to_string(n), (int)(12 * S), false);
        if (more && more->ok())
            moreBox = CBox{LADDER_X * S + 8 * S, (top + rows * ROW_PITCH + 4) * S, more->m_size.x, more->m_size.y};
    }
    const CBox bounds{0, 0, (LADDER_X + ROW_W + 20) * S, mon->m_size.y * S};
    queue(
        ctx,
        [draws, dim, more, moreBox](Render::CRenderContext& c) {
            for (const auto& d : draws) {
                Render::GL::g_pHyprOpenGL->scissor(c, d.box);
                Render::GL::g_pHyprOpenGL->renderTexture(c, d.tex, d.box, {.a = (float)dim});
            }
            if (more && more->ok()) {
                Render::GL::g_pHyprOpenGL->scissor(c, moreBox);
                Render::GL::g_pHyprOpenGL->renderTexture(c, more, moreBox, {.a = (float)(0.7 * dim)});
            }
        },
        bounds);
}

// ---------------------------------------------------------------------------------------------
// Side-workspace wing visualizer in Switcher (shown when switcher_workspaces is enabled)

void CManager::swClearWings() {
    for (const auto& it : sw.wings) {
        auto* s = findByKey(it.key);
        if (!s)
            continue;
        s->swWing = false;
        if (!ov.active) {
            if (s->snap && s->snapOK && s->snap->isAllocated())
                m_snapCache[it.key] = {std::move(s->snap), s->snapBox, s->snapDirty, std::move(s->snapListener), Clock::now()};
            else if (s->snap)
                parkSnap(std::move(s->snap));
            s->snap.reset();
            s->snapOK    = false;
            s->snapDirty = true;
            s->snapListener.reset();
        }
        if (s->settled())
            forget(it.key);
    }
    sw.wings.clear();
    sw.wingLabels.clear();
    sw.wingHover = nullptr;
}

void CManager::swBuildWings() {
    swClearWings();
    if (!sw.active || !m_opt.swWorkspaces)
        return;
    const auto mon   = sw.mon.lock();
    const auto curWs = sw.ws.lock();
    if (!mon || !curWs)
        return;
    const int curId = wsNum(curWs);

    std::map<int, std::vector<PHLWINDOW>> groups;
    for (const auto& r : sw.order) {
        const auto w = windowOf(r);
        if (!w || !w->m_workspace || w->onSpecialWorkspace() || w->m_monitor.lock() != mon || (w->m_state & Desktop::View::WINDOW_STATE_PINNED))
            continue;
        const int wid = wsNum(w->m_workspace);
        if (wid == curId)
            continue;
        groups[wid].push_back(w);
    }
    if (groups.empty())
        return;

    std::vector<int> lows, highs;
    for (const auto& [ws, list] : groups) {
        if (list.empty())
            continue;
        if (ws > 0 && ws < curId)
            lows.push_back(ws);
        else
            highs.push_back(ws);
    }
    std::ranges::sort(lows);
    std::ranges::sort(highs, [](int a, int b) { return (a == 0 ? INT_MAX : a) < (b == 0 ? INT_MAX : b); });

    // In Reel / Sounding when the left ladder is shown, stack all workspace wings on the right so they never clash with the ladder.
    const bool leftLadder = (sw.style == 0 || sw.style == 2) && m_opt.strip;
    if (leftLadder && !lows.empty()) {
        highs.insert(highs.begin(), lows.begin(), lows.end());
        lows.clear();
    }

    const CBox   wa = workArea(mon);
    const double X = wa.x, Y = wa.y, W = wa.w, H = wa.h;
    const int    perSide = std::max<int>(1, (int)std::max(lows.size(), highs.size()));

    auto laySide = [&](const std::vector<int>& ids, bool left) {
        double yTop = Y + H * 0.10, availH = H * 0.44, maxSlot = H * 0.24;
        if (sw.style == 1) { // Noria: stay above the lower prev/next thumbnails (which sit at ~0.55..0.77 H)
            yTop    = left ? (Y + H * 0.08) : (Y + std::max(H * 0.10, 56.0));
            availH  = left ? H * 0.44 : H * 0.42;
            maxSlot = H * 0.23;
        } else if (sw.style == 3) { // Cradle: sit neatly below the hanging cards
            yTop    = Y + H * 0.48;
            availH  = H * 0.40;
            maxSlot = H * 0.22;
        } else { // Reel / Sounding: right edge is wide open
            yTop    = left ? (Y + H * 0.08) : (Y + std::max(H * 0.10, 56.0));
            availH  = H * 0.72;
            maxSlot = H * 0.26;
        }
        const double slotH = std::min(maxSlot, availH / perSide);
        const double yaw   = left ? 58.0 : -58.0;
        const double cs    = std::max(0.35, std::cos(yaw * DEG));

        for (size_t k = 0; k < ids.size(); ++k) {
            const int    ws   = ids[k];
            const auto&  list = groups[ws];
            const int    n    = (int)list.size();
            const CBox   region{left ? X + W * 0.01 : X + W * 0.855, yTop + k * slotH, W * 0.135, slotH * 0.84};
            const int    cols = std::clamp((int)std::ceil(std::sqrt(n * region.w / std::max(1.0, region.h) * 0.7)), 1, n);
            const int    rows = (n + cols - 1) / cols;
            const double cw = region.w / cols, ch = region.h / rows;
            double       cxSum = 0, topY = 1e9;

            for (int i = 0; i < n; ++i) {
                const auto& w     = list[i];
                const int   r     = i / cols, c = i % cols;
                const int   inRow = std::min(cols, n - r * cols);
                const Vec2  centre{region.x + (c + 0.5 + (cols - inRow) / 2.0) * cw, region.y + (r + 0.5) * ch};
                const CBox  wb    = w->getFullWindowBoundingBox();
                const Vec2  sz{std::max(1.0, wb.w), std::max(1.0, wb.h)};
                Pose        p;
                p.centre = centre;
                p.yaw    = yaw;
                p.z      = -140.0;
                p.scale  = std::min({0.5, 0.9 * cw / (sz.x * cs), 0.9 * ch / sz.y});
                p.alpha  = 1.0;

                void* key = w.get();
                auto& s   = ensure(w);
                s.swWing  = true;
                if (!s.snapOK) {
                    if (auto it = m_snapCache.find(key); it != m_snapCache.end()) {
                        if (!it->second.dirty && it->second.fb && it->second.fb->isAllocated() &&
                            std::abs(it->second.box.x - wb.w) <= 1.0 && std::abs(it->second.box.y - wb.h) <= 1.0) {
                            s.snap         = std::move(it->second.fb);
                            s.snapBox      = it->second.box;
                            s.snapOK       = true;
                            s.snapDirty    = false;
                            s.snapListener = std::move(it->second.listener);
                        } else if (it->second.fb) {
                            parkSnap(std::move(it->second.fb));
                        }
                        m_snapCache.erase(it);
                    }
                }
                if (!s.snapListener && w->wlSurface() && w->wlSurface()->resource()) {
                    s.snapListener = w->wlSurface()->resource()->m_events.commit.listen([this, key] {
                        if (auto* st = findByKey(key))
                            st->snapDirty = true;
                        if (auto it = m_snapCache.find(key); it != m_snapCache.end())
                            it->second.dirty = true;
                    });
                }

                sw.wings.push_back({w, key, ws, p, sz});
                cxSum += centre.x;
                topY = std::min(topY, centre.y - sz.y * p.scale / 2);
            }
            sw.wingLabels.push_back({ws, {cxSum / n, topY - 10}});
        }
    };

    laySide(lows, true);
    laySide(highs, false);
}

void* CManager::swWingAt(Vec2 pos) const {
    if (!m_opt.swWorkspaces || sw.wings.empty())
        return nullptr;
    const auto mon = sw.mon.lock();
    if (!mon)
        return nullptr;
    const Camera cam = cameraFor(mon, {});
    for (const auto& it : sw.wings) {
        const Quad q = projectQuad(it.pose, cam, it.boxSz.x, it.boxSz.y);
        if (!q.back && contains(q, pos))
            return it.key;
    }
    return nullptr;
}

void CManager::swDamageWing(void* key) {
    if (!key)
        return;
    const auto mon = sw.mon.lock();
    if (!mon)
        return;
    const Camera cam = cameraFor(mon, {});
    for (const auto& it : sw.wings) {
        if (it.key != key)
            continue;
        const Quad q = projectQuad(it.pose, cam, it.boxSz.x, it.boxSz.y);
        swDamageBox(CBox{q.minX - 28, q.minY - 28, (q.maxX - q.minX) + 56, (q.maxY - q.minY) + 64});
        return;
    }
}

void CManager::swDrawWings(Render::CRenderContext& ctx, double ui) {
    if (!m_opt.swWorkspaces || sw.wings.empty() || ui <= 0.003)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || mon != sw.mon.lock())
        return;

    const double S = mon->m_scale;
    const Vec2   shift{-mon->m_position.x, -mon->m_position.y};
    const CBox   full{0, 0, mon->m_size.x * S, mon->m_size.y * S};

    // Capture up to 2 uncached wing windows per frame through the switcher transformer (emitting nothing onto screen).
    // Windows that are already live carousel cards (s->swDraw) capture their own snapshot for free during carDraw.
    int  capBudget   = 2;
    bool morePending = false;
    for (const auto& it : sw.wings) {
        auto* s = findByKey(it.key);
        const auto w = it.w.lock();
        if (!s || !w || !w->mapped() || s->dead)
            continue;
        const CBox wb = w->getFullWindowBoundingBox();
        const bool need = !s->snapOK || s->snapDirty || std::abs(s->snapBox.x - wb.w) > 1.0 || std::abs(s->snapBox.y - wb.h) > 1.0;
        if (!need)
            continue;
        if (s->swDraw) {
            if (!s->snapOK)
                morePending = true; // will be captured by its carousel draw later this frame; repaint next frame
            continue;
        }
        if (capBudget <= 0) {
            morePending = true;
            continue;
        }
        --capBudget;
        attachSwitcherTransformer(w);
        m_swDrawing = true;
        m_swWingCap = true;
        queue(
            ctx,
            [](Render::CRenderContext&) {
                if (g_manager) {
                    g_manager->m_swPhase   = true;
                    g_manager->m_swWingCap = true;
                }
            },
            full, true);
        g_pHyprRenderer->renderWindow(ctx, w, mon, swPresentation(w), Time::steadyNow(), true, Render::RENDER_PASS_ALL);
        queue(
            ctx,
            [](Render::CRenderContext&) {
                if (g_manager) {
                    g_manager->m_swPhase   = false;
                    g_manager->m_swWingCap = false;
                }
            },
            full, true);
        m_swWingCap = false;
        m_swDrawing = false;
    }
    if (morePending && sw.active && !sw.leaving) {
        sw.dirty = true;
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }

    void* const selKey = (sw.idx >= 0 && sw.idx < (int)sw.order.size()) ? (void*)sw.order[sw.idx].lock().get() : nullptr;
    int         selWs  = -1;
    int         hovWs  = -1;
    for (const auto& it : sw.wings) {
        if (it.key == selKey)
            selWs = it.ws;
        if (it.key == sw.wingHover)
            hovWs = it.ws;
    }

    struct SWingDraw {
        void*                key = nullptr;
        Pose                 pose; // monitor-local logical
        Camera               cam;
        Vec2                 sz;
        double               round = 0;
        bool                 sel   = false;
        bool                 hov   = false;
        SP<Render::ITexture> titleTex;
        CBox                 titleBox;
    };
    struct SLabelDraw {
        SP<Render::ITexture> tex;
        CBox                 box;
        double               a = 1;
    };

    const Camera           cam = cameraFor(mon, shift);
    std::vector<SWingDraw> draws;
    draws.reserve(sw.wings.size());
    for (const auto& it : sw.wings) {
        const auto w = it.w.lock();
        if (!w || !w->mapped())
            continue;
        Pose lp = it.pose;
        lp.centre.x += shift.x;
        lp.centre.y += shift.y;
        const bool isSel = !sw.leaving && it.key == selKey;
        const bool isHov = !sw.leaving && it.key == sw.wingHover;
        SWingDraw  d;
        d.key   = it.key;
        d.pose  = lp;
        d.cam   = cam;
        d.sz    = it.boxSz;
        d.round = w->presentation().rounding() * S * lp.scale;
        d.sel   = isSel;
        d.hov   = isHov;
        if (isHov) {
            std::string t = w->metadata().title();
            if (t.empty())
                t = w->metadata().appID();
            if (t.size() > 26)
                t = t.substr(0, 24) + "...";
            d.titleTex = text(t, (int)(11.5 * S), false);
            if (d.titleTex && d.titleTex->ok()) {
                const Quad q = projectQuad(lp, cam, d.sz.x, d.sz.y);
                const double tw = d.titleTex->m_size.x / S, th = d.titleTex->m_size.y / S;
                const double cx = std::clamp((q.minX + q.maxX) / 2, 8.0 + tw / 2, mon->m_size.x - 8.0 - tw / 2);
                d.titleBox      = CBox{cx - tw / 2, q.maxY + 6, tw, th}.scale(S);
            }
        }
        draws.push_back(std::move(d));
    }

    std::vector<SLabelDraw> labels;
    labels.reserve(sw.wingLabels.size());
    for (const auto& l : sw.wingLabels) {
        const auto tex = text(std::to_string(l.ws), (int)(22 * S), true);
        if (!tex || !tex->ok())
            continue;
        const double lw = tex->m_size.x / S, lh = tex->m_size.y / S;
        const double lx = l.anchor.x + shift.x - lw / 2;
        const double ly = l.anchor.y + shift.y - lh / 2;
        const bool   hi = !sw.leaving && (l.ws == selWs || l.ws == hovWs);
        labels.push_back({tex, CBox{lx, ly, lw, lh}.scale(S), (hi ? 0.98 : 0.72) * ui});
    }

    SHlStyle wingHl = m_fxSw.cur;
    wingHl.mask     = fxBit(FX_OUTLINE) | fxBit(FX_GLOW);
    wingHl.thick    = 2.0;
    wingHl.gap      = 1.0;
    wingHl.glow     = 12.0;

    queue(
        ctx,
        [draws = std::move(draws), labels = std::move(labels), ui, S, wingHl](Render::CRenderContext& c) {
            if (!g_manager)
                return;
            auto& rd = c.m_data;
            for (const auto& d : draws) {
                auto* s = g_manager->findByKey(d.key);
                if (!s || !s->snapOK || !s->snap || s->dead)
                    continue;
                const auto tex = s->snap->getTexture();
                if (!tex || !tex->ok())
                    continue;
                const Quad q = projectQuad(d.pose, d.cam, d.sz.x, d.sz.y);
                if (q.back)
                    continue;
                const CBox     EXT{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY};
                const CBox     PX = CBox{EXT}.scale(S);
                const SHlPlane plane{d.pose, d.cam, d.sz.x, d.sz.y};
                if (d.sel || d.hov) {
                    SHlStyle st = wingHl;
                    st.opacity  = d.sel ? 0.85 : 0.55;
                    g_manager->m_hlImmediate = true;
                    g_manager->hlDrawOne(c, st, PX, d.round, ui, S, true, &plane);
                    g_manager->m_hlImmediate = false;
                }
                constexpr int                  GRID = 6;
                std::vector<SMeshRenderVertex> verts;
                verts.reserve(GRID * GRID * 6);
                auto vertex = [&](int ix, int iy) {
                    const double      u = (double)ix / GRID, v = (double)iy / GRID;
                    const Vec2        P = project(d.pose, d.cam, (u - 0.5) * d.sz.x, (v - 0.5) * d.sz.y);
                    SMeshRenderVertex o;
                    o.x = (float)((P.x - EXT.x) / std::max(1e-3, EXT.w));
                    o.y = (float)((P.y - EXT.y) / std::max(1e-3, EXT.h));
                    o.u = (float)u;
                    o.v = (float)v;
                    return o;
                };
                for (int iy = 0; iy < GRID; ++iy)
                    for (int ix = 0; ix < GRID; ++ix) {
                        verts.push_back(vertex(ix, iy));
                        verts.push_back(vertex(ix, iy + 1));
                        verts.push_back(vertex(ix + 1, iy));
                        verts.push_back(vertex(ix + 1, iy));
                        verts.push_back(vertex(ix, iy + 1));
                        verts.push_back(vertex(ix + 1, iy + 1));
                    }
                const double a = (d.sel || d.hov ? 0.96 : 0.72) * ui;
                Render::GL::g_pHyprOpenGL->scissor(c, PX);
                Render::GL::g_pHyprOpenGL->renderTextureMesh(c, tex, PX, verts, {.damage = &rd.damage, .a = (float)a, .allowCustomUV = true});
                if (d.sel || d.hov) {
                    SHlStyle st = wingHl;
                    st.opacity  = d.sel ? 0.85 : 0.55;
                    g_manager->m_hlImmediate = true;
                    g_manager->hlDrawOne(c, st, PX, d.round, ui, S, false, &plane);
                    g_manager->m_hlImmediate = false;
                }
                if (d.titleTex && d.titleTex->ok()) {
                    Render::GL::g_pHyprOpenGL->scissor(c, d.titleBox);
                    Render::GL::g_pHyprOpenGL->renderTexture(c, d.titleTex, d.titleBox, {.a = (float)(0.92 * ui)});
                }
            }
            for (const auto& l : labels) {
                Render::GL::g_pHyprOpenGL->scissor(c, l.box);
                Render::GL::g_pHyprOpenGL->renderTexture(c, l.tex, l.box, {.a = (float)l.a});
            }
            Render::GL::g_pHyprOpenGL->scissor(c, CBox{});
        },
        full);
}

// Test driver: prints the session state and the order, for the lab scenarios.
void CManager::debugSwitcher() {
    fprintf(stderr, "[vitro] switcher active=%d shown=%d visual=%d idx=%d n=%zu drawn=%zu order=", sw.active, sw.shown, sw.visual, sw.idx, sw.order.size(), sw.drawn.size());
    for (const auto& r : sw.order)
        if (const auto w = r.lock())
            fprintf(stderr, "%s,", w->metadata().title().c_str());
    fprintf(stderr, "\n");
    fprintf(stderr, "[vitro] switcher-sticky sticky=%d gesOpen=%d p=%.3f phi=%.3f tgt=%ld track=%d\n", sw.sticky, sw.gesOpen, sw.gesP, sw.phi, sw.tgt, sw.gesTrack);
    debugPanel();
    if (const auto mon = sw.mon.lock()) {
        for (const auto& b : swCloseButtons(mon))
            if (const auto w = b.w.lock())
                fprintf(stderr, "[vitro] swclose %s|%.0f|%.0f|%.2f|%d\n", w->metadata().title().c_str(), b.c.x, b.c.y, b.a, b.key == sw.closeHover);
        if (const auto b = swToolBadge(mon))
            if (const auto w = b->w.lock()) {
                const int hov = (b->key == sw.toolHoverKey && (sw.toolHoverKind == 1 || sw.toolHoverKind == 2)) ? sw.toolHoverKind : 0;
                fprintf(stderr, "[vitro] swbadge %s|%.0f|%.0f|%.0f|%.0f|%d|%d|%d\n", w->metadata().title().c_str(), b->box.x, b->box.y, b->box.w, b->box.h, (int)b->isWidget, (int)b->pinned, hov);
            }
        for (const auto& it : sw.items)
            if (!it.dying && it.pose.alpha >= 0.45)
                if (const auto w = it.w.lock())
                    fprintf(stderr, "[vitro] swcard %s|%.0f|%.0f\n", w->metadata().title().c_str(), it.pose.centre.x, it.pose.centre.y);
        const Camera cam = cameraFor(mon, {});
        for (const auto& it : sw.wings)
            if (const auto w = it.w.lock()) {
                const Quad q = projectQuad(it.pose, cam, it.boxSz.x, it.boxSz.y);
                const auto* s = findByKey(it.key);
                fprintf(stderr, "[vitro] swwing %s|%d|%.0f|%.0f|%d\n", w->metadata().title().c_str(), it.ws, (q.minX + q.maxX) / 2, (q.minY + q.maxY) / 2, (s && s->snapOK) ? 1 : 0);
            }
    }
    if (const auto mon = ov.mon.lock(); ov.active && mon) {
        if (const auto b = ovToolBadge(mon))
            if (const auto w = b->w.lock()) {
                const int hov = (b->key == ov.toolHoverKey && (ov.toolHoverKind == 1 || ov.toolHoverKind == 2)) ? ov.toolHoverKind : 0;
                fprintf(stderr, "[vitro] ovbadge %s|%.0f|%.0f|%.0f|%.0f|%d|%d|%d\n", w->metadata().title().c_str(), b->box.x, b->box.y, b->box.w, b->box.h, (int)b->isWidget, (int)b->pinned, hov);
            }
        if (const auto cb = ovCloseBtn(mon))
            if (const auto w = cb->w.lock())
                fprintf(stderr, "[vitro] ovclose %s|%.0f|%.0f|%d\n", w->metadata().title().c_str(), cb->c.x, cb->c.y, (int)(cb->key == ov.toolHoverKey && ov.toolHoverKind == 3));
        for (auto* key : ov.items)
            if (const auto* s = findByKey(key); s && s->ovGroup == ov.curWs)
                if (const auto w = s->window.lock())
                    fprintf(stderr, "[vitro] ovcard %s|%.0f|%.0f\n", w->metadata().title().c_str(), s->ovCur.centre.x, s->ovCur.centre.y);
    }
    fprintf(stderr, "[vitro] switcher-dying n=%zu\n", sw.dying.size());
    {
        int leaked = 0, held = 0;
        for (auto& [k, st] : m_states) {
            leaked += st->swDraw && std::ranges::find(sw.drawn, k) == sw.drawn.end();
            held += st->swHold;
        }
        fprintf(stderr, "[vitro] switcher-leak swDraw-not-drawn=%d hold=%d states=%zu swPhase=%d swDrawing=%d\n", leaked, held, m_states.size(), (int)m_swPhase, (int)m_swDrawing);
        for (auto& [k, st] : m_states) {
            const auto w = st->window.lock();
            fprintf(stderr, "[vitro] switcher-state %s swDraw=%d kind=%d leaving=%d car=%d re=%d boxed=%d dead=%d settled=%d tr=%d/%d\n", w ? w->metadata().title().c_str() : "?", st->swDraw, st->swKind, st->swLeaving,
                    st->swCar, st->swRe, st->boxed, st->dead, st->settled(), w ? transformerMask(w) : -1, 0);
        }
    }
    if (sw.style)
        fprintf(stderr, "[vitro] switcher-car style=%d phi=%.3f tgt=%ld vel=%.3f items=%zu leaving=%d\n", sw.style, sw.phi, sw.tgt, sw.vel, sw.items.size(), sw.leaving);
    fflush(stderr);
}
