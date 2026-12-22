#include "vitro.hpp"
#include "prof.hpp"
#include "swutil.hpp"

#define protected public
#include <hyprland/src/render/Renderer.hpp>
#undef protected
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowGroupMembership.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/desktop/rule/windowRule/WindowRuleEffectContainer.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/config/shared/complex/ComplexDataTypes.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/input/Keys.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/LayerShell.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/WindowRenderPresentation.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <algorithm>
#include <climits>
#include <functional>
#include <cmath>
#include <map>

using namespace vitro;

// The glass view and the desktop widgets. See the README for the design.

namespace {
    constexpr uint32_t BTN_LEFT_CODE = 272, BTN_MIDDLE_CODE = 274;
    constexpr double   DRAG_THRESHOLD = 8;

    // Pass element that draws the overview's own pieces: the dim backdrop before the windows, the strip,
    // labels and highlight after them.
    class COverlayElement : public IPassElement {
      public:
        explicit COverlayElement(bool backdrop) : m_backdrop(backdrop) {}

        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            const prof::SStageScope ps(prof::ST_OVERLAY);
            if (g_manager)
                g_manager->drawOverlay(ctx, m_backdrop);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            return CBox{0, 0, ctx.m_data.pMonitor->m_size.x, ctx.m_data.pMonitor->m_size.y};
        }
        // Everything the overlay draws changes together with an explicit damage of the monitor, and the
        // draw calls clip themselves to the damage: a small damage elsewhere (a clock ticking in a
        // terminal) must not repaint, and re-project, every window of the view.
        virtual bool requiresFullDamage(Render::CRenderContext&) override {
            return false;
        }
        virtual const char* passName() override {
            return "CVitroOverlayElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        bool m_backdrop;
    };

    // The depth cues of a widget: a soft shadow under it and a cool tint over it (fog).
    class CWidgetFxElement : public IPassElement {
      public:
        CWidgetFxElement(int kind, CBox box, double round, double a) : m_kind(kind), m_box(box), m_round(round), m_a(a) {}

        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (g_manager)
                g_manager->drawWidgetFx(ctx, m_kind, m_box, m_round, m_a);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            const double s = ctx.m_data.pMonitor ? std::max(0.01, (double)ctx.m_data.pMonitor->m_scale) : 1.0;
            CBox         b = m_box;
            if (m_kind == 0)
                b.expand(60 * s);
            return CBox{b.x / s, b.y / s, b.w / s, b.h / s};
        }
        virtual const char* passName() override {
            return "CVitroWidgetFxElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        int    m_kind;
        CBox   m_box;
        double m_round, m_a;
    };

    // Floating external toolbar [ ↑ Lift | Pin ] drawn outside a hovered desktop widget (in the desktop pass, below normal windows).
    class CWidgetBtnElement : public IPassElement {
      public:
        CWidgetBtnElement(CBox box, int hover, bool pinned, double a) : m_box(box), m_hover(hover), m_pinned(pinned), m_a(a) {}

        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (g_manager)
                g_manager->drawWidgetBtn(ctx, m_box, m_hover, m_pinned, m_a);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext& ctx) override {
            const double s = ctx.m_data.pMonitor ? std::max(0.01, (double)ctx.m_data.pMonitor->m_scale) : 1.0;
            CBox         b = m_box;
            b.expand(4 * s);
            return CBox{b.x / s, b.y / s, b.w / s, b.h / s};
        }
        virtual const char* passName() override {
            return "CVitroWidgetBtnElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        CBox   m_box;
        int    m_hover  = 0;
        bool   m_pinned = false;
        double m_a      = 1.0;
    };

    // Pass-time marker that brackets transformed widget draws in preDrawWidgets so CVitroTransformer runs
    // (for Overview 3D poses and sink morph) while Hyprland's later floating/pinned pass still swallows them.
    class CPrePhaseElement : public IPassElement {
      public:
        explicit CPrePhaseElement(bool on) : m_on(on) {}
        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext&) override {
            if (g_manager)
                g_manager->setPreWidgetXform(m_on);
            return {};
        }
        virtual bool                needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool                needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            return std::nullopt;
        }
        virtual bool                undiscardable(Render::CRenderContext&) override {
            return true;
        }
        virtual const char* passName() override {
            return "CVitroPrePhaseElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        bool m_on;
    };

    // Pass-time damage clip used by floating focus cross-dissolve so the previous window only dissolves inside the
    // overlap with the newly focused window (excluding any pinned windows rendered above normal floats).
    class CClipPhaseElement : public IPassElement {
      public:
        static inline std::vector<CRegion> s_stack;
        CClipPhaseElement(bool push, CRegion clipPx = {}) : m_push(push), m_clip(std::move(clipPx)) {}
        virtual std::vector<UP<IPassElement>> draw(Render::CRenderContext& ctx) override {
            if (m_push) {
                s_stack.push_back(ctx.m_data.damage.copy());
                ctx.m_data.damage.intersect(m_clip);
            } else if (!s_stack.empty()) {
                ctx.m_data.damage = s_stack.back().copy();
                s_stack.pop_back();
            }
            return {};
        }
        virtual bool needsLiveBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual bool needsPrecomputeBlur(Render::CRenderContext&) override {
            return false;
        }
        virtual std::optional<CBox> boundingBox(Render::CRenderContext&) override {
            return std::nullopt;
        }
        virtual bool undiscardable(Render::CRenderContext&) override {
            return true;
        }
        virtual const char* passName() override {
            return "CVitroClipPhaseElement";
        }
        virtual ePassElementType type() override {
            return EK_CUSTOM;
        }

      private:
        bool    m_push;
        CRegion m_clip;
    };

    bool isTrueFullscreen(const PHLWINDOW& w) {
        return w && Fullscreen::controller()->getFullscreenModes(w).internal == Fullscreen::FSMODE_FULLSCREEN;
    }

    bool wsHasTrueFullscreen(const PHLWORKSPACE& ws) {
        return ws && Fullscreen::controller()->getFullscreenModes(ws).internal == Fullscreen::FSMODE_FULLSCREEN;
    }

    bool eligible(const PHLWINDOW& w, const PHLMONITOR& mon) {
        if (!w || !w->mapped() || w->isHidden() || !w->m_workspace || w->onSpecialWorkspace() || w->m_monitor.lock() != mon)
            return false;
        // Never include windows from a workspace with a true fullscreen window: forcing that workspace to render
        // for off-workspace snapshots would paint the untransformed fullscreen window behind Overview.
        if (isTrueFullscreen(w) || wsHasTrueFullscreen(w->m_workspace))
            return false;
        // When a workspace has a maximized window (FSMODE_MAXIMIZED), Hyprland's renderWorkspaceWindowsFullscreen
        // renders the maximized window (and floating windows above it), skipping windows covered beneath it.
        if (const auto fsWin = Fullscreen::controller()->getFullscreenWindow(w->m_workspace); fsWin && fsWin != w) {
            if (!w->isFloating())
                return false;
            const auto& all  = Desktop::windowState()->windows();
            const auto  itFs = std::ranges::find(all, fsWin);
            const auto  itW  = std::ranges::find(all, w);
            if (itFs == all.end() || itW == all.end() || itW < itFs)
                return false;
        }
        return true;
    }

    int wsNum(const PHLWORKSPACE& ws) {
        return ws ? (int)ws->numberedID().value_or(0) : 0;
    }

    bool widgetIsPinned(const PHLWINDOW& w) {
        return w && bool(w->m_state & Desktop::View::WINDOW_STATE_PINNED);
    }

    // Pinned widgets show on every workspace; unpinned widgets live only on their own workspace.
    bool widgetVisibleOn(const PHLWINDOW& w, const PHLMONITOR& mon) {
        if (!w || !w->mapped() || w->isHidden())
            return false;
        if (mon && w->m_monitor.lock() != mon)
            return false;
        if (widgetIsPinned(w))
            return true;
        return w->m_workspace && w->m_workspace->visible();
    }

    bool ovInCurrent(const SState& s, int curWs) {
        if (s.ovGroup == curWs)
            return true;
        const auto w = s.window.lock();
        return widgetIsPinned(w);
    }

    double cfgF(const SP<Config::Values::CFloatValue>& v, double fallback) {
        return v ? v->value() : fallback;
    }
}

// ---------------------------------------------------------------------------------------------
// Overview lifecycle

void CManager::ovBegin() {
    hlRefresh(false);
    if (ov.active || sw.active)
        return;
    deskClose(nullptr, true);
    lowerAllRaised(true);
    widgetGripEnd();

    const auto mon = Desktop::focusState()->monitor();
    if (!mon || !mon->m_activeWorkspace || wsHasTrueFullscreen(mon->m_activeWorkspace))
        return;

    ov.mon       = mon;
    ov.active    = true;
    ov.curWs     = wsNum(mon->m_activeWorkspace);
    ov.sel       = nullptr;
    ov.pressed   = ov.drag = nullptr;
    ov.hoverCardWs = 0;
    ov.hasStrip    = false;
    ov.dropStrip   = false;
    ov.cardCur.clear();
    ov.cardTgt.clear();
    ov.panelHover = -1;
    ov.panelPressed = false;
    ov.scrollAcc = 0;
    ov.swallowedKeys.clear();
    ov.p.v = 0;
    ov.p.running = false;

    ovRefresh();
    ovArmTimer();
    if (!prof::baseline())
        ovWarmText();

    if (const auto focused = Desktop::focusState()->window(); focused && findByKey(focused.get()) && findByKey(focused.get())->ovItem)
        ov.sel = focused.get();
    else if (!ov.items.empty())
        ov.sel = ov.items.front();
}

// Rebuild the item list from the windows of the monitor and lay it out again.
void CManager::ovRefresh() {
    const auto mon = ov.mon.lock();
    if (!mon)
        return;
    m_opt.ovWorkspaces = optBool("overview_workspaces");

    std::vector<void*> now;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!eligible(w, mon))
            continue;
        if (!m_opt.ovWorkspaces && wsNum(w->m_workspace) != ov.curWs && !widgetIsPinned(w))
            continue;
        auto& s   = ensure(w);
        void* key = w.get();
        s.ovItem  = true;
        s.ovGroup = wsNum(w->m_workspace);
        s.snapMisses = 0;
        now.push_back(key);
        attachTransformer(w);
        syncInputBlock(s);
        if (!s.snapOK && !prof::baseline()) {
            if (auto it = m_snapCache.find(key); it != m_snapCache.end()) {
                const CBox b = w->getFullWindowBoundingBox();
                if (!it->second.dirty && it->second.fb && it->second.fb->isAllocated() &&
                    std::abs(it->second.box.x - b.w) <= 1.0 && std::abs(it->second.box.y - b.h) <= 1.0) {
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
    }

    for (auto* key : ov.items) {
        if (std::ranges::find(now, key) == now.end()) {
            if (auto* s = findByKey(key)) {
                s->ovItem   = false;
                s->ovInit   = false;
                s->ovPicked = false;
                s->hoverA   = {};
                if (!prof::baseline() && s->snap && s->snapOK && s->snap->isAllocated())
                    m_snapCache[key] = {std::move(s->snap), s->snapBox, s->snapDirty, std::move(s->snapListener), Clock::now()};
                s->snap.reset();
                s->snapOK    = false;
                s->snapDirty = true;
                s->snapListener.reset();
                if (const auto w = s->window.lock())
                    syncInputBlock(*s);
                if (s->settled())
                    forget(key);
            }
        }
    }
    ov.items = now;

    // Windows of workspaces that are not showing are drawn from snapshots; ovFrameBegin forces such a workspace to
    // render only for the frames that retake them.
    ovReleaseForced();
    ov.others.clear();
    for (auto* key : ov.items) {
        const auto w = findByKey(key)->window.lock();
        if (!w || !w->m_workspace || w->m_workspace == mon->m_activeWorkspace || widgetIsPinned(w))
            continue;
        const bool known = std::ranges::any_of(ov.others, [&](const PHLWORKSPACEREF& r) { return r.lock() == w->m_workspace; });
        if (!known)
            ov.others.push_back(w->m_workspace);
    }
    m_blurDirty = true;
    if (ov.blurOff)
        ovSetBlurOff(true); // the override follows the item list

    ovLayout();
}

void CManager::ovEnd() {
    if (!ov.active)
        return;
    help = false;

    ovReleaseForced();
    ov.others.clear();
    ov.refreshWs.reset();
    if (ov.timer) {
        ov.timer->cancel();
        if (g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(ov.timer);
        ov.timer.reset();
    }
    releaseBlur();

    const auto keys = ov.items;
    ov.items.clear();
    ov.active = ov.open = ov.gesture = false;
    ov.p      = {};
    ov.sel = ov.pressed = ov.drag = nullptr;
    ov.hoverCardWs   = 0;
    ov.hasStrip      = false;
    ov.dropStrip     = false;
    ov.cardCur.clear();
    ov.cardTgt.clear();
    ov.panelHover    = -1;
    ov.panelPressed  = false;
    ov.hoverKey      = nullptr;
    ov.toolHoverKey  = nullptr;
    ov.toolHoverKind = 0;
    ov.toolPressed   = false;

    for (auto* key : keys) {
        auto* s = findByKey(key);
        if (!s)
            continue;
        s->ovItem = false;
        s->ovInit = false;
        s->ovPicked = false;
        s->hoverA = {};
        if (!prof::baseline() && s->snap && s->snapOK && s->snap->isAllocated()) {
            m_snapCache[key] = {std::move(s->snap), s->snapBox, s->snapDirty, std::move(s->snapListener), Clock::now()};
        } else if (!prof::baseline()) {
            parkSnap(std::move(s->snap)); // kept for a while: allocating it again is a DRM ioctl in the opening frame
        }
        s->snap.reset();
        s->snapOK = false;
        s->snapDirty = true;
        s->snapListener.reset();
        syncInputBlock(*s);
        if (s->settled())
            forget(key);
    }
    m_blurDirty = true;

    if (const auto mon = ov.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    warmArm();
}

void CManager::ovOpen() {
    deskClose(nullptr, true);
    lowerAllRaised(true);
    ovBegin();
    if (!ov.active)
        return;
    ov.open = true;
    ov.p.set(1.0, durationMs(), !animationsOn());
    ov.blurOff  = true;
    m_blurDirty = true;
    syncBlur(); // avoid double-pass blur + Kawase stall on opening frame 1
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = ov.mon.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::ovClose(bool instant) {
    if (!ov.active)
        return;
    ov.open    = false;
    ov.gesture = false;
    ov.pressed = ov.drag = nullptr;
    ov.hoverCardWs       = 0;
    ov.dropStrip         = false;
    ov.hoverKey          = nullptr;
    ov.toolHoverKey      = nullptr;
    ov.toolHoverKind     = 0;
    ov.toolPressed       = false;
    // Release no_focus immediately once closing begins so workspace switches or focus changes during
    // the closing animation never hit stale no_focus windows and drop focus.
    for (auto* key : ov.items) {
        if (auto* s = findByKey(key)) {
            s->ovPicked = true;
            syncInputBlock(*s);
        }
    }
    ov.p.set(0.0, durationMs(), instant || !animationsOn());
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = ov.mon.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::ovToggle() {
    if (ov.active && ov.open)
        ovClose();
    else if (sw.active || sw.visual)
        swToOverview();
    else
        ovOpen();
}

void CManager::swToOverview() {
    const auto mon = Desktop::focusState()->monitor();
    if (!mon || !mon->m_activeWorkspace || wsHasTrueFullscreen(mon->m_activeWorkspace)) {
        swCancel();
        return;
    }
    // Capture current 3D switcher poses before tearing down the switcher so windows glide straight into Overview.
    std::map<void*, SOvPose> from;
    for (const auto& it : sw.items) {
        if (!it.key || it.dying)
            continue;
        if (const auto* s = findByKey(it.key)) {
            Pose p = s->swKind == 2 ? s->swCur : it.pose;
            if (p.scale <= 0.01) {
                if (const auto w = s->window.lock()) {
                    const CBox b = w->getFullWindowBoundingBox();
                    p.centre     = {b.x + b.w / 2, b.y + b.h / 2};
                    p.scale      = 1.0;
                }
            }
            from[it.key] = {p.centre, p.scale, p.yaw, p.z, std::clamp(p.alpha, 0.25, 1.0)};
        }
    }
    swFinish();
    ovBegin();
    if (!ov.active)
        return;
    ov.open      = true;
    ov.p.v       = 1.0;
    ov.p.to      = 1.0;
    ov.p.running = false;
    ov.blurOff   = true;
    m_blurDirty  = true;
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s)
            continue;
        if (const auto it = from.find(key); it != from.end()) {
            s->ovCur  = it->second;
            s->ovInit = true;
        } else if (const auto w = s->window.lock()) {
            if (w->m_workspace == mon->m_activeWorkspace) {
                const CBox b = w->getFullWindowBoundingBox();
                s->ovCur     = {{b.x + b.w / 2, b.y + b.h / 2}, 1.0, 0.0, 0.0, 1.0};
            } else {
                s->ovCur        = s->ovTgt;
                s->ovCur.z     -= 180.0;
                s->ovCur.scale *= 0.82;
                s->ovCur.alpha  = 0.0;
            }
            s->ovInit = true;
        }
    }
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    g_pHyprRenderer->damageMonitor(mon);
    mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::ovToSwitcher() {
    if (!swEnabled()) {
        ovClose();
        return;
    }
    // Capture current 3D overview poses before closing Overview so carousel cards fly in from where they stood.
    std::map<void*, Pose> from;
    for (auto* key : ov.items) {
        if (const auto* s = findByKey(key)) {
            Pose p;
            p.centre  = s->ovCur.centre;
            p.scale   = s->ovCur.scale;
            p.yaw     = s->ovCur.yaw;
            p.z       = s->ovCur.z;
            p.alpha   = std::clamp(s->ovCur.alpha, 0.25, 1.0);
            from[key] = p;
        }
    }
    const bool hadDockHidden = !lh.held.empty();
    ovEnd();
    if (!swStickyOpen(false))
        return;
    sw.dim.v       = 1.0;
    sw.dim.to      = 1.0;
    sw.dim.running = false;
    sw.blurOff     = true;
    m_blurDirty    = true;
    if (hadDockHidden) {
        lh.sw.v       = 1.0;
        lh.sw.to      = 1.0;
        lh.sw.running = false;
    }
    for (auto* k : sw.drawn) {
        if (auto* s = findByKey(k); s && s->swCar) {
            if (const auto it = from.find(k); it != from.end()) {
                s->swOrig = it->second;
                s->swIn   = {};
                s->swIn.set(1.0, 220.0 * slowmo(), !animationsOn());
            }
        }
    }
    if (sw.style)
        carBuild();
    swDamage();
}

void CManager::ovSetProgress(double p) {
    ovBegin();
    if (!ov.active)
        return;
    ov.gesture   = true;
    ov.gestureLive = false;
    ov.p.v       = std::clamp(p, 0.0, 1.0);
    ov.gestureP  = ov.p.v;
    ov.p.running = false;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = ov.mon.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

// ---------------------------------------------------------------------------------------------
// What the view costs per frame
//
// A window that is not at rest in the view is rendered, in full resolution, into a work buffer and drawn again from it:
// with blur on, twice (the second time as the matte that shapes the blur). On a 2x display that is megapixels per window
// per frame, and the view shows every window of every workspace. Two savings, both documented in the README:
//
//  * While the view is more than a trace open, its windows are told not to blur (`noBlur`, our own priority, put back
//    when it closes). They are drawn over a dimmed backdrop, where a frosted background is barely visible.
//  * A window of a workspace that is not showing is drawn from a downscaled snapshot, in the plugin's own pass, and
//    its workspace is forced to render only for the frames that retake snapshots: at first, and then one workspace at
//    a time on a timer, so those windows still move, a few times a second.

void CManager::syncBlur() {
    for (auto& [k, sp] : m_states) {
        auto&      s = *sp;
        const auto w = s.window.lock();
        if (!w)
            continue;
        const bool wantOff = (ov.blurOff && s.ovItem) || (sw.blurOff && s.swDraw) || (desk.blurOff && s.deskItem) || (s.dragFxMode >= 2 && s.dfx.active);
        if (wantOff && !s.noBlurSet) {
            if (!w->m_ruleApplicator->noBlur().valueOrDefault()) {
                w->m_ruleApplicator->noBlur().set(true, Desktop::Types::PRIORITY_LAYOUT);
                s.noBlurSet = true;
            }
        } else if (!wantOff && s.noBlurSet) {
            w->m_ruleApplicator->noBlur().unset(Desktop::Types::PRIORITY_LAYOUT);
            s.noBlurSet = false;
        }
        // Also suppress Hyprland's floating drop shadow while Overview, Switcher, Desktop, or custom DragFx
        // renders the window (Switcher and DragFx draw their own shadow, and Overview shrinks onto a dark scrim).
        if (wantOff && !s.noShadowSet) {
            if (!w->m_ruleApplicator->noShadow().valueOrDefault()) {
                w->m_ruleApplicator->noShadow().set(true, Desktop::Types::PRIORITY_LAYOUT);
                s.noShadowSet = true;
            }
        } else if (!wantOff && s.noShadowSet) {
            w->m_ruleApplicator->noShadow().unset(Desktop::Types::PRIORITY_LAYOUT);
            s.noShadowSet = false;
        }
    }
    m_blurDirty = false;
}

void CManager::ovSetBlurOff(bool off) {
    ov.blurOff = off;
    syncBlur();
}

// Every window we told not to blur/shadow gets it back (the view closing, or the plugin unloading).
void CManager::releaseBlur() {
    ov.blurOff   = false;
    sw.blurOff   = false;
    desk.blurOff = false;
    for (auto& [k, s] : m_states) {
        if (s->noBlurSet) {
            if (const auto w = s->window.lock())
                w->m_ruleApplicator->noBlur().unset(Desktop::Types::PRIORITY_LAYOUT);
            s->noBlurSet = false;
        }
        if (s->noShadowSet) {
            if (const auto w = s->window.lock())
                w->m_ruleApplicator->noShadow().unset(Desktop::Types::PRIORITY_LAYOUT);
            s->noShadowSet = false;
        }
    }
}

bool CManager::wantsSnap(const SState& s, const PHLWINDOW& w, const PHLMONITOR& mon) const {
    static const bool NOOPT = getenv("VITRO_NOOPT") != nullptr;
    if (NOOPT)
        return false;
    if (!ov.active || !s.ovItem || s.dead || !mon || !w || !w->mapped() || w->isHidden() || !w->m_workspace || !mon->m_activeWorkspace)
        return false;
    if (widgetIsPinned(w) || w->m_workspace == mon->m_activeWorkspace || w->m_workspace->visible())
        return false; // pinned, active or currently sliding workspace is rendered live by Hyprland
    return ov.mon.lock() == mon;
}

void CManager::ovReleaseForced() {
    for (auto& fw : ov.forced) {
        if (const auto ws = fw.ws.lock()) {
            ws->m_forceRendering = false;
            if (fw.saved) {
                if (ws->m_alpha)
                    ws->m_alpha->value() = fw.alpha;
                if (ws->m_renderOffset)
                    ws->m_renderOffset->value() = fw.offset;
            }
        }
    }
    ov.forced.clear();
}

// Just before a frame is built.
void CManager::ovFrameBegin() {
    ++m_frameNo;
    auto forceWs = [&](const PHLWORKSPACEREF& ref, const PHLWORKSPACE& ws) {
        SOverview::SForcedWs fw{ref};
        if (ws->m_alpha && ws->m_renderOffset) {
            fw.alpha                    = ws->m_alpha->value();
            fw.offset                   = ws->m_renderOffset->value();
            fw.saved                    = true;
            ws->m_alpha->value()        = 1.F;
            ws->m_renderOffset->value() = {};
        }
        ws->m_forceRendering = true;
        ov.forced.push_back(fw);
    };
    static const bool NOOPT = getenv("VITRO_NOOPT") != nullptr; // lab A/B: the view as it was, blur on and every workspace rendered every frame
    if (NOOPT) {
        ovReleaseForced();
        for (auto& ref : ov.others)
            if (const auto ws = ref.lock())
                forceWs(ref, ws);
        return;
    }
    // blur is off from Frame 1 once Overview, Switcher or Show Desktop begins opening, and restored before landing back
    const bool wantOvOff   = ov.active && (ov.p.v > 0.02 || (ov.open && ov.p.running) || (ov.gesture && !ov.gestureClosing));
    const bool wantSwOff   = (sw.active || sw.visual) && sw.shown && (sw.dim.v > 0.02 || sw.dim.to > 0.5);
    const bool wantDeskOff = desk.active && (desk.p.v > 0.05 || (desk.open && desk.p.running));
    if (wantOvOff != ov.blurOff || wantSwOff != sw.blurOff || wantDeskOff != desk.blurOff || m_blurDirty) {
        ov.blurOff   = wantOvOff;
        sw.blurOff   = wantSwOff;
        desk.blurOff = wantDeskOff;
        syncBlur();
    }
    if (!ov.active)
        return;
    const auto mon = ov.mon.lock();
    if (!mon)
        return;

    // While the fingers move, events arrive less often than frames (and in bursts): the frame shows where the finger is going
    // to be a moment from now, which keeps the view in step with the fingers instead of one event behind.
    if (ov.gesture && ov.gestureLive && !prof::baseline()) {
        const double since = std::chrono::duration<double>(Clock::now() - ov.gestureT).count();
        const double lead  = since < 0.045 ? std::min(since, 0.016) : 0.0; // a stalled finger is not extrapolated
        ov.p.v             = std::clamp(ov.gestureP + ov.gestureVel * lead, 0.0, 1.0);
    }

    ovReleaseForced();
    ov.takePending = false;
    if (!ov.open && !ov.gesture)
        return; // closing: never force background workspaces or overwrite an active workspace transition
    // On opening Frame 1 (ov.p.fresh), active-workspace windows already rasterize into source FBOs and
    // claim output FBOs; defer off-workspace snapshot capture to Frame 2 (~8ms later while side cards fade in).
    int firstTakes = ov.p.fresh ? 0 : 1; // at most one background workspace captured per frame to keep opening frames under budget
    for (auto& ref : ov.others) {
        const auto ws = ref.lock();
        if (!ws || ws == mon->m_activeWorkspace || ws->visible() || wsHasTrueFullscreen(ws))
            continue;
        bool need = ov.refreshWs.lock() == ws;
        for (auto* key : ov.items) {
            if (need)
                break;
            const auto* s = findByKey(key);
            const auto  w = s ? s->window.lock() : nullptr;
            if (!w || w->m_workspace != ws || s->snapMisses >= 2)
                continue;
            const CBox b = w->getFullWindowBoundingBox();
            if (!s->snapOK || std::abs(s->snapBox.x - b.w) > 1.0 || std::abs(s->snapBox.y - b.h) > 1.0)
                need = true;
        }
        if (need && ov.refreshWs.lock() != ws && --firstTakes < 0) {
            need = false;
            ov.takePending = true;
        }
        if (need)
            forceWs(ref, ws);
        else
            ws->m_forceRendering = false;
    }
}

// After it: nothing stays forced between frames, so a workspace that is not showing costs nothing.
void CManager::ovFrameEnd() {
    // an animation's clock starts when its first frame has been drawn, so a long first frame (buffers allocated, a snapshot
    // taken) does not eat the opening of the motion and make the next frame jump
    const auto now = Clock::now();
    if (ov.p.fresh) {
        ov.p.fresh = false;
        if (ov.p.running && !prof::baseline())
            ov.p.t0 = now;
    }
    if (sw.shown) {
        if (sw.dim.fresh) {
            sw.dim.fresh = false;
            if (sw.dim.running && !prof::baseline())
                sw.dim.t0 = now;
        }
        for (auto* k : sw.drawn) {
            if (auto* s = findByKey(k)) {
                if (s->swIn.fresh) {
                    s->swIn.fresh = false;
                    if (s->swIn.running && !prof::baseline())
                        s->swIn.t0 = now;
                }
                if (s->swA.fresh) {
                    s->swA.fresh = false;
                    if (s->swA.running && !prof::baseline())
                        s->swA.t0 = now;
                }
            }
        }
    }
    // Any window on a forced background workspace that Hyprland still skipped this frame gets a miss counter so
    // an unrenderable window can never trap Overview in an infinite force-render loop.
    for (const auto& fw : ov.forced) {
        const auto ws = fw.ws.lock();
        if (!ws)
            continue;
        for (auto* key : ov.items) {
            auto*      s = findByKey(key);
            const auto w = s ? s->window.lock() : nullptr;
            if (!s || !w || w->m_workspace != ws)
                continue;
            const CBox b = w->getFullWindowBoundingBox();
            const bool ok = s->snapOK && std::abs(s->snapBox.x - b.w) <= 1.0 && std::abs(s->snapBox.y - b.h) <= 1.0;
            if (ok)
                s->snapMisses = 0;
            else if (s->snapMisses < 2)
                ++s->snapMisses;
        }
    }
    ovReleaseForced();
    ov.refreshWs.reset();
    if (ov.takePending && ov.active) { // some workspace still waits for its first snapshot: damage only waiting quads
        if (const auto mon = ov.mon.lock()) {
            bool damagedAny = false;
            for (auto* key : ov.items) {
                const auto* s = findByKey(key);
                const auto  w = s ? s->window.lock() : nullptr;
                if (!w || !w->m_workspace || w->m_workspace == mon->m_activeWorkspace || s->snapMisses >= 2)
                    continue;
                const CBox b = w->getFullWindowBoundingBox();
                if (!s->snapOK || std::abs(s->snapBox.x - b.w) > 1.0 || std::abs(s->snapBox.y - b.h) > 1.0) {
                    ovDamageItem(key);
                    damagedAny = true;
                }
            }
            if (!damagedAny)
                g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

// A slow clock while the view is up: every tick one other workspace is retaken (damaged, so its windows draw live for
// one frame and are captured), round robin.
void CManager::ovArmTimer() {
    if (!g_pEventLoopManager || ov.timer)
        return;
    ov.timer = makeShared<CEventLoopTimer>(
        std::chrono::milliseconds(250),
        [this](SP<CEventLoopTimer> self, void*) {
            if (g_manager.get() != this)
                return; // the plugin was unloaded under the timer
            if (ov.active)
                ovRefreshTick();
            if (ov.timer == self && ov.active)
                self->updateTimeout(std::chrono::milliseconds(250));
        },
        nullptr);
    g_pEventLoopManager->addTimer(ov.timer);
}

void CManager::ovRefreshTick() {
    const auto mon = ov.mon.lock();
    if (!mon || ov.gesture || ov.p.running || ov.p.v < 0.99 || ov.others.empty())
        return;
    for (size_t n = 0; n < ov.others.size(); ++n) {
        const auto ws = ov.others[(ov.refreshNext + n) % ov.others.size()].lock();
        if (!ws)
            continue;
        const bool dirty = std::ranges::any_of(ov.items, [&](void* key) {
            const auto* s = findByKey(key);
            const auto  w = s ? s->window.lock() : nullptr;
            return w && w->m_workspace == ws && s->snapDirty;
        });
        if (!dirty)
            continue; // nothing in it has changed since it was drawn: no frame, no power
        ov.refreshNext = (ov.refreshNext + n + 1) % ov.others.size();
        ov.refreshWs   = ws;
        // damage where its windows are drawn, so they are rendered (and captured) in the next frame
        for (auto* key : ov.items) {
            const auto* s = findByKey(key);
            const auto  w = s ? s->window.lock() : nullptr;
            if (!w || w->m_workspace != ws)
                continue;
            const Quad q = quadGlobal(*s, w);
            g_pHyprRenderer->damageBox(CBox{q.minX - 4, q.minY - 4, q.maxX - q.minX + 8, q.maxY - q.minY + 8});
        }
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        return;
    }
}

// ---------------------------------------------------------------------------------------------
// Gesture

void CManager::ovGestureStart(bool closing) {
    if (closing ? !(ov.active && ov.open) : (ov.active && ov.open))
        return; // nothing to open or close

    if (!closing) {
        ovBegin();
        if (ov.active) {
            ov.blurOff  = true;
            m_blurDirty = true;
            syncBlur();
        }
    }
    if (!ov.active)
        return;

    ov.gesture        = true;
    ov.gestureClosing = closing;
    ov.gestureT       = Clock::now();
    ov.gestureVel     = 0;
    ov.gestureLive    = false;
    ov.p.running      = false;
    ov.p.v            = closing ? 1.0 : 0.0;
    ov.gestureP       = ov.p.v;
}

void CManager::ovGestureUpdate(double dy) {
    if (!ov.active || !ov.gesture)
        return;

    const double dist = std::max(100.0, optNum("gesture_distance"));
    const auto   now  = Clock::now();
    const double dt   = std::max(0.012, std::chrono::duration<double>(now - ov.gestureT).count());
    ov.gestureT       = now;

    const double before = ov.gestureP;
    ov.gestureP         = std::clamp(ov.gestureP - dy / dist, 0.0, 1.0); // finger up (negative dy) opens
    ov.p.v              = ov.gestureP;
    ov.gestureLive      = true;
    const double v      = (ov.gestureP - before) / dt;
    ov.gestureVel += (v - ov.gestureVel) * 0.4;

    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = ov.mon.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::ovGestureEnd(bool cancelled) {
    if (!ov.active || !ov.gesture)
        return;

    ov.gesture = false;
    if (ov.gestureLive)
        ov.p.v = ov.gestureP; // the frame may have shown a prediction; the decision and the ease start from the finger
    ov.gestureLive = false;
    // a swipe that stopped before the fingers lifted has no momentum left
    if (std::chrono::duration<double>(Clock::now() - ov.gestureT).count() > 0.1)
        ov.gestureVel = 0;
    bool commitOpen;
    if (cancelled)
        commitOpen = ov.gestureClosing;
    else if (std::abs(ov.gestureVel) > 1.4)
        commitOpen = ov.gestureVel > 0;
    else
        commitOpen = ov.p.v > 0.4;

    const double releaseVel = ov.gestureVel;
    if (commitOpen) {
        ov.open = true;
        ov.p.set(1.0, durationMs(), !animationsOn());
        ov.p.startVel = prof::baseline() ? 0 : releaseVel; // towards 1
    } else {
        ovClose();
        ov.p.startVel = prof::baseline() ? 0 : -releaseVel; // towards 0
    }

    if (Animation::mgr())
        Animation::mgr()->requestTick();
}

// ---------------------------------------------------------------------------------------------
// Layout

void CManager::ovLayout() {
    const auto mon = ov.mon.lock();
    if (!mon)
        return;

    const double X = mon->m_position.x, Y = mon->m_position.y, W = mon->m_size.x, H = mon->m_size.y;
    const double cxMon = X + W / 2;
    const CBox   wa    = swu::workArea(mon);

    ov.cards.clear();
    ov.cardTgt.clear();

    std::map<int, std::vector<SState*>> groups;
    std::vector<SState*>                stripWidgets;
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s)
            continue;
        const auto w      = s->window.lock();
        const bool pinned = widgetIsPinned(w);
        if (s->widget) {
            // Desktop-anchored windows for the currently viewed workspace (and any pinned desktop widget)
            // live in the dedicated Desktop Bar at the bottom of Overview.
            if (pinned || s->ovGroup == ov.curWs)
                stripWidgets.push_back(s);
            else
                groups[s->ovGroup].push_back(s);
        } else if (pinned) {
            groups[ov.curWs].push_back(s);
        } else {
            groups[s->ovGroup].push_back(s);
        }
    }

    const double stripBot = Y + H - (m_opt.hints ? 62.0 : 20.0);
    const double stripH   = std::clamp(H * 0.15, 102.0, 166.0);
    ov.strip              = {X + W * 0.17, stripBot - stripH, W * 0.66, stripH};
    ov.hasStrip           = !stripWidgets.empty();

    if (ov.hasStrip) {
        const double mainTop = std::max(Y + H * 0.09, wa.y + 42.0);
        const double mainH   = std::max(140.0, (ov.strip.y - 24.0) - mainTop);
        ov.mainRegion        = {X + W * 0.17, mainTop, W * 0.66, mainH};
    } else {
        ov.mainRegion = {X + W * 0.17, Y + H * 0.20, W * 0.66, H * 0.70};
    }

    auto sizeOf = [&](SState* s) {
        const auto w = s->window.lock();
        const CBox b = w->getFullWindowBoundingBox();
        const Vec2 sz{std::max(1.0, b.w), std::max(1.0, b.h)};
        s->ovBoxSz = sz;
        return sz;
    };

    // Lay a list out in rows inside a region. `yawFor` and `zFor` give each window's turn and depth.
    auto grid = [&](std::vector<SState*>& list, const CBox& region, double maxScale, auto yawFor, auto zFor) {
        const int n = (int)list.size();
        if (n == 0)
            return;
        int cols = std::clamp((int)std::ceil(std::sqrt(n * region.w / region.h * 0.7)), 1, n);
        const int rows = (n + cols - 1) / cols;
        const double cw = region.w / cols, ch = region.h / rows;
        for (int i = 0; i < n; ++i) {
            const int r = i / cols, c = i % cols;
            const int inRow = std::min(cols, n - r * cols);
            const Vec2 centre{region.x + (c + 0.5 + (cols - inRow) / 2.0) * cw, region.y + (r + 0.5) * ch};
            const Vec2 sz  = sizeOf(list[i]);
            const double yaw = yawFor(centre);
            const double cs  = std::max(0.35, std::cos(yaw * DEG));
            SOvPose p;
            p.centre = centre;
            p.yaw    = yaw;
            p.z      = zFor(centre);
            p.scale  = std::min({maxScale, 0.9 * cw / (sz.x * cs), 0.9 * ch / sz.y});
            list[i]->ovTgt = p;
        }
    };

    ov.labels.clear();
    auto labelForMain = [&](int ws, std::vector<SState*>& list) {
        if (list.empty()) {
            ov.labels.push_back({ws, {ov.mainRegion.x + ov.mainRegion.w * 0.5, ov.mainRegion.y + ov.mainRegion.h * 0.5}, false, true});
            return;
        }
        double cx = 0, top = 1e9;
        for (auto* s : list) {
            const Vec2 sz = sizeOf(s);
            cx += s->ovTgt.centre.x;
            top = std::min(top, s->ovTgt.centre.y - sz.y * s->ovTgt.scale / 2);
        }
        ov.labels.push_back({ws, {cx / list.size(), std::max(wa.y + 18.0, top - 10.0)}, false, false});
    };

    // the current workspace, in front: a gently curved wall facing the viewer
    auto& cur = groups[ov.curWs];
    ov.cards.push_back({ov.curWs, ov.mainRegion, cur.empty(), false});
    grid(
        cur, ov.mainRegion, 0.92, [&](Vec2 c) { return 11.0 * std::clamp((cxMon - c.x) / (W / 2), -1.0, 1.0); },
        [&](Vec2 c) { return -80.0 * std::abs((c.x - cxMon) / (W / 2)); });
    labelForMain(ov.curWs, cur);

    // Bottom Desktop Bar: lay out desktop-anchored windows for the active preview (plus pinned widgets) in a clean centered row.
    if (ov.hasStrip) {
        std::ranges::sort(stripWidgets, [&](SState* a, SState* b) { return widgetRect(*a).x < widgetRect(*b).x; });
        const int    n        = (int)stripWidgets.size();
        const double padX     = 20.0;
        const double gapX     = 16.0;
        const double innerW   = std::max(40.0, ov.strip.w - 2.0 * padX);
        const double maxSlotW = std::min(220.0, (innerW - gapX * std::max(0, n - 1)) / std::max(1, n));
        const double maxSlotH = std::max(44.0, ov.strip.h - (m_opt.ovTitles ? 42.0 : 28.0));
        const double rowY     = ov.strip.y + 18.0 + maxSlotH * 0.5;

        std::vector<double> scales(n), widths(n);
        double              totalW = 0.0;
        for (int i = 0; i < n; ++i) {
            const Vec2 sz = sizeOf(stripWidgets[i]);
            scales[i]     = std::min({0.42, maxSlotW / sz.x, maxSlotH / sz.y});
            widths[i]     = sz.x * scales[i];
            totalW += widths[i] + (i > 0 ? gapX : 0.0);
        }
        double curX = ov.strip.x + (ov.strip.w - totalW) * 0.5;
        for (int i = 0; i < n; ++i) {
            SOvPose p;
            p.centre              = {curX + widths[i] * 0.5, rowY};
            p.yaw                 = 0.0;
            p.z                   = -20.0;
            p.scale               = scales[i];
            p.alpha               = 1.0;
            stripWidgets[i]->ovTgt = p;
            curX += widths[i] + gapX;
        }
    }

    // Other workspaces recede at both sides in the user's numbering: lower ids on the left, higher ids on
    // the right, each column ascending from the top. Includes empty numbered workspaces up to a max of 10
    // total workspaces so windows can be dragged directly into empty desktops.
    constexpr int    OV_MAX_WORKSPACES = 10;
    std::vector<int> lows, highs;
    if (m_opt.ovWorkspaces) {
        std::vector<int> allWs;
        allWs.push_back(ov.curWs);
        for (auto& [ws, list] : groups) {
            if (!list.empty() && std::ranges::find(allWs, ws) == allWs.end())
                allWs.push_back(ws);
        }
        for (int id = 1; id <= OV_MAX_WORKSPACES && (int)allWs.size() < OV_MAX_WORKSPACES; ++id) {
            if (std::ranges::find(allWs, id) == allWs.end())
                allWs.push_back(id);
        }
        for (int ws : allWs) {
            if (ws == ov.curWs)
                continue;
            if (ws > 0 && ws < ov.curWs)
                lows.push_back(ws);
            else
                highs.push_back(ws);
        }
    }
    std::ranges::sort(lows);
    std::ranges::sort(highs, [](int a, int b) { return (a == 0 ? INT_MAX : a) < (b == 0 ? INT_MAX : b); });

    const double topY    = std::max(Y + H * 0.06, wa.y + 54.0);
    const double botY    = Y + H - (m_opt.hints ? 64.0 : 28.0);
    const double availH  = std::max(120.0, botY - topY);
    const int    perSide = std::max<int>(1, (int)std::max(lows.size(), highs.size()));
    const double slotH   = std::min(H * 0.24, availH / perSide);
    auto         side    = [&](const std::vector<int>& ids, bool left) {
        const double colH   = (double)ids.size() * slotH;
        const double startY = topY + (availH - colH) * 0.5;
        for (size_t k = 0; k < ids.size(); ++k) {
            const int    ws    = ids[k];
            const CBox   region{left ? X + W * 0.01 : X + W * 0.855, startY + k * slotH + slotH * 0.08, W * 0.135, slotH * 0.84};
            auto&        list  = groups[ws];
            const bool   empty = list.empty();
            ov.cards.push_back({ws, region, empty, left});
            if (!empty) {
                const double yaw = left ? 58.0 : -58.0;
                grid(list, region, 0.5, [&](Vec2) { return yaw; }, [&](Vec2) { return -140.0; });
                ov.labels.push_back({ws, {region.x + region.w * 0.5, region.y + 12.0}, true, false});
            } else {
                ov.labels.push_back({ws, {region.x + region.w * 0.5, region.y + region.h * 0.5}, true, true});
            }
        }
    };
    side(lows, true);
    side(highs, false);

    // Build smooth 3D animation targets for every workspace card (center + sides) so scrolling between
    // empty and occupied workspaces glides just as fluidly as windows.
    const double ar = W / std::max(1.0, H);
    for (const auto& c : ov.cards) {
        SOverview::SCardAnim t;
        t.init = true;
        if (c.ws == ov.curWs) {
            const double mh = std::min(ov.mainRegion.h * 0.72, ov.mainRegion.w * 0.72 / ar);
            const double mw = mh * ar;
            t.centre        = {ov.mainRegion.x + ov.mainRegion.w * 0.5, ov.mainRegion.y + ov.mainRegion.h * 0.5};
            t.size          = {mw, mh};
            t.yaw           = 0.0;
            t.z             = -20.0;
            t.scale         = 1.0;
            t.alpha         = c.empty ? 0.58 : 0.0;
        } else {
            const double yaw = c.left ? 58.0 : -58.0;
            const double cs  = std::max(0.35, std::cos(yaw * DEG));
            const double ch  = std::min(c.region.h * 0.90, (c.region.w * 0.90) / (ar * cs));
            const double cw  = std::min(c.region.w * 0.88 / cs, std::max(ch * ar, ch * 1.85));
            t.centre         = {c.region.x + c.region.w * 0.5, c.region.y + c.region.h * 0.5};
            t.size           = {cw, ch};
            t.yaw            = yaw;
            t.z              = -140.0;
            t.scale          = 1.0;
            t.alpha          = c.empty ? 1.0 : 0.0;
        }
        ov.cardTgt[c.ws] = t;
        auto& curA       = ov.cardCur[c.ws];
        if (!curA.init)
            curA = t;
    }
    for (auto it = ov.cardCur.begin(); it != ov.cardCur.end();) {
        if (!ov.cardTgt.contains(it->first))
            it = ov.cardCur.erase(it);
        else
            ++it;
    }

    // a dragged window is sized for the pointer
    if (ov.drag) {
        if (auto* s = findByKey(ov.drag)) {
            const Vec2 sz = sizeOf(s);
            s->ovTgt.scale = std::min(s->ovTgt.scale, 0.2 * W / sz.x);
        }
    }

    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (s && !s->ovInit) {
            s->ovCur  = s->ovTgt;
            s->ovInit = true;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Per-frame item smoothing

void CManager::ovDamageItem(void* key) {
    if (!key)
        return;
    const auto* s = findByKey(key);
    if (!s)
        return;
    const auto w = s->window.lock();
    if (!w)
        return;
    const Quad   q    = quadGlobal(*s, w);
    const double qw   = q.maxX - q.minX;
    const double qh   = q.maxY - q.minY;
    const double fxPad = (m_fxOv.cur.mask & fxBit(FX_SPOTLIGHT)) ? 210.0 : std::max(80.0, m_fxOv.cur.glow + 48.0);
    const double padX = fxPad + qw * 0.12;
    const double padY = fxPad + qh * 0.12;
    g_pHyprRenderer->damageBox(CBox{q.minX - padX, q.minY - padY, qw + 2 * padX, qh + 2 * padY + 48.0});
}

void CManager::ovDamageCard(int ws) {
    if (ws == 0)
        return;
    for (const auto& c : ov.cards) {
        if (c.ws == ws) {
            CBox b = c.region;
            b.expand(18.0);
            g_pHyprRenderer->damageBox(b);
            return;
        }
    }
}

int CManager::ovCardAt(Vec2 pos) const {
    for (const auto& c : ov.cards) {
        if (c.ws == ov.curWs)
            continue;
        if (pos.x >= c.region.x && pos.x <= c.region.x + c.region.w && pos.y >= c.region.y && pos.y <= c.region.y + c.region.h)
            return c.ws;
    }
    return 0;
}

void CManager::ovTickItems(double dt, bool& moving, bool& fxOnly) {
    const double f = 1.0 - std::exp(-dt / 0.075);
    const auto   now = Clock::now();

    if (ov.open && !ov.drag) {
        bool resized = false;
        for (auto* key : ov.items) {
            const auto* s = findByKey(key);
            const auto  w = s ? s->window.lock() : nullptr;
            if (!s || !w)
                continue;
            const CBox b = w->getFullWindowBoundingBox();
            if (std::abs(b.w - s->ovBoxSz.x) > 1.5 || std::abs(b.h - s->ovBoxSz.y) > 1.5) {
                resized = true;
                break;
            }
        }
        if (resized) {
            ovLayout();
            moving = true;
        }
    }

    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s)
            continue;

        auto& c = s->ovCur;
        auto& t = s->ovTgt;

        if (ov.drag == key) {
            c.centre = {ov.pointer.x - ov.dragOff.x, ov.pointer.y - ov.dragOff.y};
            c.scale += (t.scale - c.scale) * f;
            c.z += (90 - c.z) * f;
            c.yaw += (0 - c.yaw) * f;
            moving = true;
        } else {
            const double d = std::abs(t.centre.x - c.centre.x) + std::abs(t.centre.y - c.centre.y) + std::abs(t.scale - c.scale) * 500 + std::abs(t.yaw - c.yaw) +
                std::abs(t.z - c.z) + std::abs(t.alpha - c.alpha) * 200;
            if (d > 0.4) {
                c.centre.x += (t.centre.x - c.centre.x) * f;
                c.centre.y += (t.centre.y - c.centre.y) * f;
                c.scale += (t.scale - c.scale) * f;
                c.yaw += (t.yaw - c.yaw) * f;
                c.z += (t.z - c.z) * f;
                c.alpha += (t.alpha - c.alpha) * f;
                moving = true;
            } else
                c = t;
        }

        const double want = ov.sel == key ? 1.0 : 0.0;
        if (s->hoverA.to != want)
            s->hoverA.set(want, 140, !animationsOn());
        if (s->hoverA.step(now)) {
            ovDamageItem(key);
            fxOnly = true;
        }
    }
    // Smoothly animate workspace cards (empty and occupied) in lockstep with windows during workspace switches.
    for (const auto& [ws, t] : ov.cardTgt) {
        auto& c = ov.cardCur[ws];
        if (!c.init) {
            c = t;
            continue;
        }
        const double d = std::abs(t.centre.x - c.centre.x) + std::abs(t.centre.y - c.centre.y) +
                         std::abs(t.size.x - c.size.x) + std::abs(t.size.y - c.size.y) +
                         std::abs(t.yaw - c.yaw) + std::abs(t.z - c.z) +
                         std::abs(t.scale - c.scale) * 400.0 + std::abs(t.alpha - c.alpha) * 200.0;
        if (d > 0.4) {
            c.centre.x += (t.centre.x - c.centre.x) * f;
            c.centre.y += (t.centre.y - c.centre.y) * f;
            c.size.x   += (t.size.x - c.size.x) * f;
            c.size.y   += (t.size.y - c.size.y) * f;
            c.yaw      += (t.yaw - c.yaw) * f;
            c.z        += (t.z - c.z) * f;
            c.scale    += (t.scale - c.scale) * f;
            c.alpha    += (t.alpha - c.alpha) * f;
            moving = true;
        } else {
            c = t;
        }
    }
    if (m_fxOv.xf.step(now) | m_liftOv.step(now) | (m_panelOpen && m_panelPage == 1 && m_fxSw.xf.step(now)))
        moving = true;
    if (hlAnimated(m_fxOv)) {
        if (ov.sel)
            ovDamageItem(ov.sel);
        fxOnly = true;
    }
    if (swPanelOn() && m_panelOpen && ((m_panelPage == 1 && hlAnimated(m_fxSw)) || (m_panelPage == 3 && hlAnimated(m_fxOv)))) {
        if (const auto mon = ov.mon.lock()) {
            CBox pb = swPanelBox(mon);
            g_pHyprRenderer->damageBox(CBox{pb.x - 20, pb.y + pb.h, pb.w + 40, 140});
        }
        fxOnly = true;
    }
}

// ---------------------------------------------------------------------------------------------
// Input in the overview

SState* CManager::ovHit(Vec2 pos) {
    SState* best = nullptr;
    double  bestScore = -1e18;
    for (auto* key : ov.items) {
        if (key == ov.drag)
            continue;
        auto* s = findByKey(key);
        if (!s)
            continue;
        const auto w = s->window.lock();
        if (!w)
            continue;
        if (!contains(quadGlobal(*s, w), pos))
            continue;
        const double score = (ovInCurrent(*s, ov.curWs) ? 100000.0 : 0.0) + s->ovCur.z;
        if (score > bestScore) {
            bestScore = score;
            best      = s;
        }
    }
    return best;
}

void CManager::ovSelect(void* key) {
    ov.sel = key;
}

void CManager::ovMoveSel(int dx, int dy) {
    auto* from = findByKey(ov.sel);
    if (!from) {
        for (auto* key : ov.items) {
            auto* s = findByKey(key);
            if (s && ovInCurrent(*s, ov.curWs)) {
                ov.sel = key;
                return;
            }
        }
        return;
    }

    void*  best  = nullptr;
    double score = 1e18;
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s || key == ov.sel || !ovInCurrent(*s, ov.curWs))
            continue;
        const double ddx = s->ovTgt.centre.x - from->ovTgt.centre.x, ddy = s->ovTgt.centre.y - from->ovTgt.centre.y;
        const double primary = dx ? ddx * dx : ddy * dy;
        if (primary <= 1)
            continue;
        const double secondary = dx ? std::abs(ddy) : std::abs(ddx);
        const double sc        = primary + 2.5 * secondary;
        if (sc < score) {
            score = sc;
            best  = key;
        }
    }
    if (best)
        ov.sel = best;
}

void CManager::ovPick(SState* s) {
    if (!s)
        return;
    const auto w = s->window.lock();
    s->ovPicked = true;
    syncInputBlock(*s); // focusing a no_focus window would be refused
    ovClose();
    if (w) {
        focusRevealed(w);
    }
}

// Focuses a picked window and makes sure it can be seen: the group tab is selected first, then Hyprland focuses it (its own
// misc:on_focus_under_fullscreen may take over the fullscreen window, or ignore the request), and whatever still covers it is
// moved out of the way (raiseWindow). If a covering fullscreen window made Hyprland ignore the focus, it is asked again.
void CManager::focusRevealed(const PHLWINDOW& w) {
    if (!w)
        return;
    // Clear coverBlocked before focusing: a background widget covered by another window has no_focus set,
    // which would make Hyprland ignore the focus request from Switcher or Overview.
    if (auto* s = find(w); s && s->widget) {
        s->coverBlocked = false;
        s->raisedLeaving = false;
        syncInputBlock(*s);
    }
    if (const auto& g = w->grouping().group(); g && g->current() != w)
        g->setCurrent(w);
    (void)Config::Actions::focus(w);
    raiseWindow(w);
    if (w->mapped() && Desktop::focusState()->window() != w)
        (void)Config::Actions::focus(w);
}

// A picked window (overview, switcher) must end up visible, on top and focused. In order:
//   * a grouped window that is not the visible tab becomes the tab;
//   * a window of this workspace that is fullscreen or maximized (and not the pick) leaves that state, since it covers the pick;
//   * a floating pick goes to the top of Hyprland's stacking (a pinned window still draws above it: pinned means above everything);
//   * a tiled pick or a widget is always drawn under floating windows, so when floating windows cover it it is drawn again above all
//     windows (and its normal draw is swallowed) until focus moves on; a widget dissolves smoothly back to the background when dismissed.
void CManager::raiseWindow(PHLWINDOW w) {
    if (!w || !w->mapped())
        return;
    if (const auto& g = w->grouping().group(); g && g->current() != w)
        g->setCurrent(w);
    uncoverWindow(w);
    if (w->isHidden() || (!w->isFloating() && Fullscreen::controller()->isFullscreen(w)))
        return; // nothing is drawn over a fullscreen window
    auto* s = find(w);
    if (w->isFloating() && !(s && s->widget)) {
        (void)Config::Actions::alterZOrder("top", w);
        return;
    }
    if (!(s && s->widget) && !coveredByFloating(w))
        return;

    // Any other currently raised widget smoothly dissolves back to the desktop background.
    for (auto& [k, sp] : m_states) {
        if (sp->raised && !sp->raisedLeaving && k != (void*)w.get())
            lowerRaised(*sp, false);
    }

    auto& st         = ensure(w);
    st.raised        = true;
    st.raisedLeaving = false;
    st.coverBlocked  = false;
    if (st.widget) {
        // Seamless handoff when coming straight from Overview or Switcher; gentle fade-in otherwise.
        const bool fromOverlay = ov.p.v > 0.0 || st.swDraw || sw.visual;
        if (fromOverlay || !animationsOn()) {
            st.raisedA.v       = 1.0;
            st.raisedA.to      = 1.0;
            st.raisedA.running = false;
        } else {
            st.raisedA.set(1.0, 170 * slowmo(), false);
        }
        st.riseA.v       = 1.0;
        st.riseA.to      = 1.0;
        st.riseA.running = false;
    } else {
        st.raisedA.v       = 1.0;
        st.raisedA.to      = 1.0;
        st.raisedA.running = false;
    }
    syncInputBlock(st);
    kick(st);
    if (const auto mon = w->m_monitor.lock())
        g_pHyprRenderer->damageMonitor(mon);
}

void CManager::lowerRaised(SState& s, bool instant) {
    if (!s.raised)
        return;
    const auto w = s.window.lock();
    if (instant || !s.widget || !animationsOn()) {
        s.raised        = false;
        s.raisedLeaving = false;
        s.raisedA       = {};
        if (w)
            g_pHyprRenderer->damageBox(CBox{widgetRect(s)}.expand(80));
    } else if (!s.raisedLeaving) {
        s.raisedLeaving = true;
        s.raisedA.set(0.0, 260 * slowmo(), false);
        s.riseA.set(0.0, 260 * slowmo(), false);
        if (w) {
            g_pHyprRenderer->damageBox(CBox{widgetRect(s)}.expand(80));
            if (const auto mon = w->m_monitor.lock())
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
        if (Animation::mgr())
            Animation::mgr()->requestTick();
    }

    bool anyActive = false;
    for (auto& [k, sp] : m_states)
        anyActive |= sp->raised && !sp->raisedLeaving;
    if (!anyActive && !m_raisedBlocked.empty())
        raisedCover({-1e9, -1e9});
}

void CManager::lowerAllRaised(bool instant) {
    for (auto& [k, sp] : m_states)
        if (sp->raised)
            lowerRaised(*sp, instant);
}

void CManager::onDesktopClick(Vec2 pos) {
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.widget || !s.raised || s.raisedLeaving || s.dead)
            continue;
        const auto w = s.window.lock();
        if (!w)
            continue;
        const CBox box = w->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);
        if (box.containsPoint(Vector2D{pos.x, pos.y}))
            continue;
        lowerRaised(s, false);
        // Clicking empty desktop does not clear Hyprland focus on its own; release focus if nothing normal is under the click.
        if (Desktop::focusState()->window() == w) {
            Desktop::CViewHitTester ht{*Desktop::viewState()};
            const auto              hit = ht.windowAt(Vector2D{pos.x, pos.y}, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
            if (!hit || hit == w)
                Desktop::focusState()->fullWindowFocus(nullptr, Desktop::FOCUS_REASON_CLICK);
        }
    }
}

// Takes fullscreen or maximized off the other windows of the pick's workspace: they would hide it.
void CManager::uncoverWindow(const PHLWINDOW& w) {
    if (!w->m_workspace || w->onSpecialWorkspace())
        return;
    std::vector<PHLWINDOW> covering;
    for (const auto& o : Desktop::windowState()->windows()) {
        if (!o || o == w || !o->mapped() || o->m_workspace != w->m_workspace)
            continue;
        const auto modes = Fullscreen::controller()->getFullscreenModes(o);
        if (modes.internal != Fullscreen::FSMODE_NONE)
            covering.push_back(o);
    }
    if (covering.empty() || Fullscreen::controller()->isFullscreen(w))
        return;
    for (const auto& o : covering)
        Fullscreen::controller()->setFullscreenMode(o, Fullscreen::FSMODE_NONE, Fullscreen::FSMODE_NONE);
}

// Whether a (non-pinned) floating window of the same workspace overlaps the window's box.
bool CManager::coveredByFloating(const PHLWINDOW& w) {
    const CBox mine = w->getFullWindowBoundingBox();
    for (const auto& o : Desktop::windowState()->windows()) {
        if (!o || o == w || !o->mapped() || o->isHidden() || !o->isFloating() || o->m_workspace != w->m_workspace)
            continue;
        if (o->m_state & Desktop::View::WINDOW_STATE_PINNED)
            continue;
        if (const auto* os = find(o); os && (os->boxed || os->widget))
            continue;
        const CBox b = o->getFullWindowBoundingBox();
        if (b.x < mine.x + mine.w && mine.x < b.x + b.w && b.y < mine.y + mine.h && mine.y < b.y + b.h)
            return true;
    }
    return false;
}

void CManager::raisedTick(bool& moving) {
    const auto now     = Clock::now();
    const auto focused = Desktop::focusState()->window();
    std::vector<void*> toLower;
    for (auto& [k, sp] : m_states) {
        if (sp->raised && !sp->raisedLeaving && (sp->window.lock() != focused || sp->dead))
            toLower.push_back(k);
    }
    for (auto* k : toLower) {
        if (auto* s = findByKey(k))
            lowerRaised(*s, s->dead || !s->widget);
    }

    bool anyActive = false;
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.raised)
            continue;
        if (!s.raisedLeaving) {
            anyActive = true;
            if (s.raisedA.running) {
                s.raisedA.step(now);
                moving = true;
                if (const auto w = s.window.lock()) {
                    g_pHyprRenderer->damageBox(CBox{widgetRect(s)}.expand(80));
                    if (const auto mon = w->m_monitor.lock())
                        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
                }
            }
            continue;
        }
        // Smooth dissolve back into the desktop background.
        const bool step = s.raisedA.step(now);
        const auto w    = s.window.lock();
        if (w) {
            g_pHyprRenderer->damageBox(CBox{widgetRect(s)}.expand(80));
            if (const auto mon = w->m_monitor.lock())
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
        if (step && s.raisedA.v > 0.003) {
            moving = true;
        } else {
            s.raised        = false;
            s.raisedLeaving = false;
            s.raisedA       = {};
        }
    }
    if (!anyActive && !m_raisedBlocked.empty())
        raisedCover({-1e9, -1e9}); // lets go of everything it was holding back
}

// Pointer focus under a raised window: whatever Hyprland would hit above it is put out of the way.
void CManager::raisedCover(Vec2 pos) {
    SState* raised = nullptr;
    for (auto& [k, sp] : m_states) {
        if (sp->raised && !sp->raisedLeaving && !sp->dead) {
            raised = sp.get();
            break;
        }
    }

    auto release = [&] {
        for (auto* k : m_raisedBlocked) {
            if (auto* s = findByKey(k)) {
                s->raisedBlock = false;
                syncInputBlock(*s);
                if (s->settled())
                    forget(k);
            }
        }
        m_raisedBlocked.clear();
    };

    const auto rw = raised ? raised->window.lock() : nullptr;
    if (!raised || !rw || ov.active) {
        release();
        return;
    }

    const CBox box = rw->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);
    if (!box.containsPoint(Vector2D{pos.x, pos.y})) {
        release();
        return;
    }

    Desktop::CViewHitTester hitTester{*Desktop::viewState()};
    for (int i = 0; i < 12; ++i) {
        const auto hit = hitTester.windowAt(Vector2D{pos.x, pos.y}, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
        if (!hit || hit == rw)
            break;
        auto& hs = ensure(hit);
        if (hs.raisedBlock)
            break;
        hs.raisedBlock = true;
        syncInputBlock(hs);
        m_raisedBlocked.push_back(hit.get());
    }
}

static CBox floatVisualBox(const PHLWINDOW& w) {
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

void CManager::cancelFloatFade() {
    if (!m_floatFade.active)
        return;
    const auto prevs = std::move(m_floatFade.prevs);
    const auto cur   = m_floatFade.cur.lock();
    m_floatFade      = {};
    for (const auto& pr : prevs)
        if (const auto p = pr.lock())
            damage(p);
    if (cur)
        damage(cur);
}

void CManager::floatFadeSyncZOrder() {
    if (!m_opt.floatFocusAnim) {
        if (!m_floatOrder.empty())
            m_floatOrder.clear();
        m_floatWs  = nullptr;
        m_floatMon = nullptr;
        return;
    }
    const auto mon = Desktop::focusState()->monitor();
    const auto ws  = mon ? mon->m_activeWorkspace : nullptr;
    if (!mon || !ws || !animationsOn()) {
        m_floatOrder.clear();
        m_floatWs  = nullptr;
        m_floatMon = nullptr;
        return;
    }

    auto normalFloat = [&](const PHLWINDOW& w) -> bool {
        if (!w || !w->mapped() || w->isHidden() || !w->isFloating() || w->m_monitor.lock() != mon || w->m_workspace != ws)
            return false;
        if (widgetIsPinned(w))
            return false; // pinned windows always render above normal floating windows
        if (Fullscreen::controller()->isFullscreen(w))
            return false;
        if (const auto* s = find(w); s && (s->widget || s->boxed || s->deskItem || s->parked || s->dead))
            return false;
        return true;
    };

    auto& curOrder = m_floatCurOrder;
    auto& curWins  = m_floatCurWins;
    curOrder.clear();
    curWins.clear();
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!normalFloat(w))
            continue;
        curOrder.push_back(w.get());
        curWins.push_back(w);
    }

    const bool suppress = mon.get() != m_floatMon || ws.get() != m_floatWs || ov.active || ov.p.v > 0.0 || sw.active || sw.visual || desk.active || snap.dragging;
    if (suppress) {
        m_floatMon = mon.get();
        m_floatWs  = ws.get();
        m_floatOrder.swap(curOrder);
        curWins.clear();
        return;
    }

    if (!curOrder.empty() && !m_floatOrder.empty() && curOrder.back() != m_floatOrder.back()) {
        void* const topKey = curOrder.back();
        const auto  itOld  = std::ranges::find(m_floatOrder, topKey);
        if (itOld != m_floatOrder.end()) {
            const PHLWINDOW           curW = curWins.back();
            const CBox                curB = floatVisualBox(curW);
            std::vector<PHLWINDOWREF> prevs;
            for (auto it = itOld + 1; it != m_floatOrder.end(); ++it) {
                for (size_t i = 0; i + 1 < curOrder.size(); ++i) {
                    if (curOrder[i] != *it)
                        continue;
                    if (!floatVisualBox(curWins[i]).intersection(curB).empty())
                        prevs.push_back(curWins[i]);
                    break;
                }
            }
            if (!prevs.empty()) {
                m_floatFade.prevs  = std::move(prevs);
                m_floatFade.cur    = curW;
                m_floatFade.active = true;
                m_floatFade.a.v    = 1.0;
                m_floatFade.a.set(0.0, 180.0 * slowmo(), false);
                g_pHyprRenderer->damageBox(CBox{curB}.expand(16));
                if (Animation::mgr())
                    Animation::mgr()->requestTick();
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
        }
    }

    m_floatOrder.swap(curOrder);
    curWins.clear();
}

void CManager::floatFadeTick(const Clock::time_point& now, bool& moving) {
    floatFadeSyncZOrder();
    if (!m_floatFade.active)
        return;
    const auto cur = m_floatFade.cur.lock();
    if (!cur || !cur->mapped() || ov.active || sw.active || desk.active || snap.dragging || !cur->isFloating()) {
        cancelFloatFade();
        return;
    }
    const bool step = m_floatFade.a.step(now);
    const CBox curB = floatVisualBox(cur);
    bool       anyOv = false;
    for (const auto& pr : m_floatFade.prevs) {
        const auto p = pr.lock();
        if (!p || !p->mapped() || p->m_workspace != cur->m_workspace)
            continue;
        const CBox ovB = floatVisualBox(p).intersection(curB);
        if (!ovB.empty()) {
            anyOv = true;
            g_pHyprRenderer->damageBox(CBox{ovB}.expand(16));
        }
    }
    if (anyOv) {
        if (const auto mon = cur->m_monitor.lock())
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    if (step && m_floatFade.a.v > 0.004 && anyOv) {
        moving = true;
    } else {
        m_floatFade = {};
    }
}

void CManager::drawFloatFade(Render::CRenderContext& ctx) {
    if (!m_floatFade.active || ov.p.v > 0.0 || sw.shown || desk.active || snap.dragging)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    const auto cur = m_floatFade.cur.lock();
    if (!mon || !cur || cur->m_monitor.lock() != mon || !cur->mapped() || cur->isHidden() || cur->m_workspace != mon->m_activeWorkspace ||
        widgetIsPinned(cur))
        return;
    const double a = std::clamp(m_floatFade.a.v, 0.0, 1.0);
    if (a <= 0.004)
        return;

    const auto& all  = Desktop::windowState()->windows();
    const auto  itC  = std::ranges::find(all, cur);
    if (itC == all.end())
        return;
    const CBox curB = floatVisualBox(cur);

    m_preDrawing = true;
    for (const auto& pr : m_floatFade.prevs) {
        const auto prev = pr.lock();
        if (!prev || prev == cur || !prev->mapped() || prev->isHidden() || prev->m_monitor.lock() != mon || prev->m_workspace != cur->m_workspace ||
            widgetIsPinned(prev))
            continue;
        const auto itP = std::ranges::find(all, prev);
        if (itP == all.end() || itC <= itP)
            continue;

        const CBox ovB = floatVisualBox(prev).intersection(curB);
        if (ovB.empty())
            continue;
        CBox clipPx = ovB;
        clipPx.x -= mon->m_position.x;
        clipPx.y -= mon->m_position.y;
        clipPx.scale(mon->m_scale);
        clipPx.expand(3.0 * mon->m_scale);

        // Subtract any visible pinned windows on this monitor so the post-windows dissolve never bleeds over pinned windows.
        CRegion clipReg{clipPx};
        for (const auto& pw : all) {
            if (!pw || !pw->mapped() || pw->isHidden() || pw->m_monitor.lock() != mon || !widgetIsPinned(pw))
                continue;
            if (const auto* ps = find(pw); ps && (ps->widget || ps->boxed || ps->dead))
                continue;
            CBox pb = floatVisualBox(pw);
            pb.x -= mon->m_position.x;
            pb.y -= mon->m_position.y;
            pb.scale(mon->m_scale);
            clipReg.subtract(CRegion{pb});
        }
        if (clipReg.empty())
            continue;

        auto pres = prev->presentation().renderPresentation();
        pres.fadeAlpha *= (float)a;

        // Suppress prev's blur & shadow during the overlap cross-fade: with
        // blur enabled (especially blur.xray = true), rendering prev at
        // fadeAlpha < 1 otherwise composites wallpaper blur over cur in the
        // overlap rect, causing a visible flash on every floating focus switch.
        const bool hadNoBlur   = prev->m_ruleApplicator->noBlur().valueOrDefault();
        const bool hadNoShadow = prev->m_ruleApplicator->noShadow().valueOrDefault();
        if (!hadNoBlur)
            prev->m_ruleApplicator->noBlur().set(true, Desktop::Types::PRIORITY_LAYOUT);
        if (!hadNoShadow)
            prev->m_ruleApplicator->noShadow().set(true, Desktop::Types::PRIORITY_LAYOUT);

        Render::IHyprRenderer::addPassElement(ctx, makeUnique<CClipPhaseElement>(true, std::move(clipReg)));
        g_pHyprRenderer->renderWindow(ctx, prev, mon, pres, Time::steadyNow(), true, Render::RENDER_PASS_ALL);
        Render::IHyprRenderer::addPassElement(ctx, makeUnique<CClipPhaseElement>(false));

        if (!hadNoShadow)
            prev->m_ruleApplicator->noShadow().unset(Desktop::Types::PRIORITY_LAYOUT);
        if (!hadNoBlur)
            prev->m_ruleApplicator->noBlur().unset(Desktop::Types::PRIORITY_LAYOUT);
    }
    m_preDrawing = false;
}

void CManager::drawRaised(Render::CRenderContext& ctx) {
    if (ov.p.v > 0.0 || m_states.empty())
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;
    const double depth = std::clamp(cfgF(g_config.widgetDepth, 1.0), 0.0, 1.0);
    m_preDrawing       = true;
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.raised || s.dead || s.morphing || s.swDraw)
            continue;
        const auto w = s.window.lock();
        if (!w || !w->mapped() || w->isHidden() || w->m_monitor.lock() != mon)
            continue;
        if (s.widget && !widgetVisibleOn(w, mon))
            continue;
        const double a = s.widget ? std::clamp(s.raisedA.v, 0.0, 1.0) : 1.0;
        if (a <= 0.003)
            continue;

        const bool decorated = !s.widget || (g_config.widgetDecorations && g_config.widgetDecorations->value());
        if (s.widget && depth > 0) {
            CBox px = widgetRect(s);
            px.x -= mon->m_position.x;
            px.y -= mon->m_position.y;
            px.scale(mon->m_scale);
            const double round = w->presentation().rounding() * mon->m_scale;
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CWidgetFxElement>(0, px, round, 0.95 * depth * a));
        }

        auto pres = w->presentation().renderPresentation();
        if (s.widget && a < 0.999)
            pres.fadeAlpha *= (float)a;
        g_pHyprRenderer->renderWindow(ctx, w, mon, pres, Time::steadyNow(), decorated, Render::RENDER_PASS_ALL);
    }
    m_preDrawing = false;
}

void CManager::ovOnMove(Vec2 pos) {
    if (!ov.active)
        return;

    ov.pointer = pos;
    void* const hoverBefore     = ov.hoverKey;
    void* const selBefore       = ov.sel;
    void* const toolKeyBefore   = ov.toolHoverKey;
    const int   toolKindBefore  = ov.toolHoverKind;
    const int   hoverCardBefore = ov.hoverCardWs;
    if (const auto mon = ov.mon.lock()) {
        if (!ov.drag && swPanelOn()) {
            const int at = panelAt(mon, pos);
            if (at != ov.panelHover) {
                ov.panelHover = at;
                g_pHyprRenderer->damageBox(CBox{panelAreaBox(mon)}.expand(8.0));
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
            if (at != -1) {
                if (ov.hoverKey || ov.toolHoverKey || ov.hoverCardWs != 0) {
                    ovDamageItem(ov.hoverKey);
                    ovDamageCard(ov.hoverCardWs);
                    ov.hoverKey      = nullptr;
                    ov.toolHoverKey  = nullptr;
                    ov.toolHoverKind = 0;
                    ov.hoverCardWs   = 0;
                    mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
                }
                return;
            }
        } else if (ov.panelHover != -1) {
            ov.panelHover = -1;
            g_pHyprRenderer->damageBox(CBox{panelAreaBox(mon)}.expand(8.0));
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
    const bool  dragBefore     = ov.drag != nullptr;
    bool        repaint        = false;
    if (ov.pressed && !ov.drag && std::hypot(pos.x - ov.pressPos.x, pos.y - ov.pressPos.y) > DRAG_THRESHOLD) {
        if (auto* s = findByKey(ov.pressed)) {
            ov.drag          = ov.pressed;
            ov.dragOff       = {pos.x - s->ovCur.centre.x, pos.y - s->ovCur.centre.y};
            ov.sel           = ov.drag;
            ov.hoverKey      = nullptr;
            ov.toolHoverKey  = nullptr;
            ov.toolHoverKind = 0;
            ov.hoverCardWs   = 0;
            ovLayout(); // shrinks the dragged window
        }
    }

    if (!ov.drag) {
        int        tKind    = 0;
        bool       onBridge = false;
        const auto tw       = ovToolAt(pos, &tKind, &onBridge);
        if (tw) {
            ov.hoverKey      = tw.get();
            ov.sel           = tw.get();
            ov.toolHoverKey  = tKind != 0 ? tw.get() : nullptr;
            ov.toolHoverKind = tKind;
            ov.hoverCardWs   = 0;
        } else {
            ov.toolHoverKey  = nullptr;
            ov.toolHoverKind = 0;
            if (auto* s = ovHit(pos)) {
                ov.sel         = s->key;
                ov.hoverKey    = ovInCurrent(*s, ov.curWs) ? s->key : nullptr;
                ov.hoverCardWs = 0;
            } else {
                ov.hoverKey    = nullptr;
                ov.hoverCardWs = ovCardAt(pos);
            }
        }
    } else {
        ov.hoverKey      = nullptr;
        ov.toolHoverKey  = nullptr;
        ov.toolHoverKind = 0;
        ov.hoverCardWs   = 0;
        ovDropTarget(pos);
        repaint = true; // the dragged window follows the pointer
    }

    const bool toolChanged = ov.hoverKey != hoverBefore || ov.toolHoverKey != toolKeyBefore || ov.toolHoverKind != toolKindBefore;
    const bool cardChanged = ov.hoverCardWs != hoverCardBefore;
    // A pointer that only moves over the same window or card changes nothing on screen: no repaint, no tick.
    if (repaint || ov.sel != selBefore || toolChanged || cardChanged || ov.drag || dragBefore) {
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        if (const auto mon = ov.mon.lock()) {
            const bool liftToggle = ((selBefore == nullptr) != (ov.sel == nullptr)) && m_liftOv.v > 0.001;
            if (repaint || ov.drag || dragBefore || liftToggle)
                g_pHyprRenderer->damageMonitor(mon);
            else {
                ovDamageItem(selBefore);
                ovDamageItem(ov.sel);
                if (hoverBefore && hoverBefore != selBefore && hoverBefore != ov.sel)
                    ovDamageItem(hoverBefore);
                if (ov.hoverKey && ov.hoverKey != selBefore && ov.hoverKey != ov.sel && ov.hoverKey != hoverBefore)
                    ovDamageItem(ov.hoverKey);
                if (toolKeyBefore && toolKeyBefore != selBefore && toolKeyBefore != ov.sel && toolKeyBefore != hoverBefore)
                    ovDamageItem(toolKeyBefore);
                if (cardChanged) {
                    ovDamageCard(hoverCardBefore);
                    ovDamageCard(ov.hoverCardWs);
                }
            }
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
}

bool CManager::ovOnButton(bool press, uint32_t button, Vec2 pos) {
    if (!ov.active)
        return false;

    ov.pointer = pos;

    // while the view is closing, clicks are swallowed but do nothing
    if (!ov.open && !ov.gesture)
        return true;

    if (!press && ov.panelPressed) {
        ov.panelPressed = false;
        return true;
    }
    if (!press && ov.toolPressed) {
        ov.toolPressed = false;
        return true;
    }
    if (press && swPanelOn()) {
        if (const auto mon = ov.mon.lock()) {
            if (const int at = panelAt(mon, pos); at != -1) {
                ov.panelPressed = true;
                if (button == BTN_LEFT_CODE)
                    panelClick(at);
                return true;
            }
        }
    }

    if (press) {
        if (button == BTN_LEFT_CODE) {
            int tKind = 0;
            if (const auto tw = ovToolAt(pos, &tKind)) {
                ov.toolPressed = true;
                if (tKind == 1)
                    toggleWindowDesktop(tw);
                else if (tKind == 2)
                    toggleWindowPin(tw);
                else if (tKind == 3)
                    (void)Config::Actions::closeWindow(tw);
                return true;
            }
        }
        if (button == BTN_MIDDLE_CODE) {
            if (auto* s = ovHit(pos)) {
                if (const auto w = s->window.lock())
                    (void)Config::Actions::closeWindow(w);
            } else {
                ovClose();
            }
            return true;
        }
        if (button != BTN_LEFT_CODE) {
            if (!ovHit(pos))
                ovClose();
            return true;
        }
        if (auto* s = ovHit(pos)) {
            ov.pressed  = s->key;
            ov.pressPos = pos;
            return true;
        }
        if (const int cardWs = ovCardAt(pos); cardWs > 0 && cardWs != ov.curWs) {
            ovClose();
            (void)Config::Actions::changeWorkspaceOnCurrentMonitor(std::to_string(cardWs));
            return true;
        }
        if (const auto mon = ov.mon.lock(); mon && ov.curWs > 0 && ov.curWs != wsNum(mon->m_activeWorkspace) &&
            pos.x >= ov.mainRegion.x && pos.x <= ov.mainRegion.x + ov.mainRegion.w &&
            pos.y >= ov.mainRegion.y && pos.y <= ov.mainRegion.y + ov.mainRegion.h) {
            ovClose();
            (void)Config::Actions::changeWorkspaceOnCurrentMonitor(std::to_string(ov.curWs));
            return true;
        }
        ovClose(); // empty space closes
        return true;
    }

    // release
    void* key = ov.pressed;
    ov.pressed = nullptr;
    if (!key)
        return true;

    auto* s = findByKey(key);
    if (!s)
        return true;

    if (ov.drag == key) {
        ov.drag = nullptr;
        ovDrop(*s, pos);
        ovRefresh();
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        if (const auto mon = ov.mon.lock()) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
        return true;
    }

    ovPick(s);
    return true;
}

// Mouse wheel / two-finger scroll while the overview is up: rotates workspaces into the center (or cycles the selection
// when all windows are on a single workspace).
bool CManager::ovOnAxis(double delta, int32_t deltaDiscrete, bool /*horizontal*/, Vec2 pos) {
    if (!ov.active)
        return false;
    if (!ov.open && !ov.gesture)
        return true;

    int dir = 0;
    if (deltaDiscrete != 0) {
        dir          = deltaDiscrete > 0 ? 1 : -1;
        ov.scrollAcc = 0;
    } else if (std::abs(delta) > 0.01) {
        const auto now = Clock::now();
        if (now - ov.scrollT > std::chrono::milliseconds(250) || ov.scrollAcc * delta < 0)
            ov.scrollAcc = 0;
        ov.scrollT = now;
        ov.scrollAcc += delta;
        constexpr double THRESH = 18.0;
        if (std::abs(ov.scrollAcc) >= THRESH) {
            dir          = ov.scrollAcc > 0 ? 1 : -1;
            ov.scrollAcc = std::fmod(ov.scrollAcc, THRESH);
        }
    }
    if (dir == 0)
        return true;

    const auto mon = ov.mon.lock();
    if (swPanelOn() && m_panelOpen && mon && panelAt(mon, pos) != -1) {
        swPageSet(m_panelPage + dir);
        return true;
    }

    std::vector<int> wsIds;
    for (const auto& c : ov.cards) {
        if (std::ranges::find(wsIds, c.ws) == wsIds.end())
            wsIds.push_back(c.ws);
    }
    std::ranges::sort(wsIds, [](int a, int b) { return (a == 0 ? INT_MAX : a) < (b == 0 ? INT_MAX : b); });

    if (wsIds.size() >= 2) {
        auto       it  = std::ranges::find(wsIds, ov.curWs);
        const int  n   = (int)wsIds.size();
        const int  cur = it == wsIds.end() ? 0 : (int)(it - wsIds.begin());
        const int  nxt = ((cur + dir) % n + n) % n;
        ov.curWs       = wsIds[nxt];
        ovLayout();
        ov.sel = nullptr;
        for (auto* key : ov.items) {
            if (const auto* s = findByKey(key); s && s->ovGroup == ov.curWs) {
                ov.sel = key;
                break;
            }
        }
        if (Animation::mgr())
            Animation::mgr()->requestTick();
        if (mon) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    } else if (!ov.items.empty()) {
        std::vector<void*> curItems;
        for (auto* key : ov.items) {
            if (const auto* s = findByKey(key); s && ovInCurrent(*s, ov.curWs))
                curItems.push_back(key);
        }
        if (curItems.size() >= 2) {
            void* const selBefore = ov.sel;
            auto        it        = std::ranges::find(curItems, ov.sel);
            const int   n         = (int)curItems.size();
            const int   cur       = it == curItems.end() ? 0 : (int)(it - curItems.begin());
            ov.sel                = curItems[((cur + dir) % n + n) % n];
            if (Animation::mgr())
                Animation::mgr()->requestTick();
            if (mon) {
                ovDamageItem(selBefore);
                ovDamageItem(ov.sel);
                mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
            }
        }
    }
    return true;
}

// Mouse wheel / scroll over the empty desktop background switches workspaces (1..10) on the hovered monitor.
// Never hijacks scroll over normal/floating windows, desktop widgets, minimized slats, or top/overlay/bottom layers.
bool CManager::desktopOnAxis(double delta, int32_t deltaDiscrete, bool /*horizontal*/, Vec2 pos) {
    if (ov.active || sw.active || sw.visual || desk.active || snap.dragging || m_gripWidget != nullptr)
        return false;
    if (g_pInputManager && ((uint32_t)g_pInputManager->getModsFromAllKBs() &
                            ((uint32_t)Input::HL_MODIFIER_CTRL | (uint32_t)Input::HL_MODIFIER_ALT |
                             (uint32_t)Input::HL_MODIFIER_META | (uint32_t)Input::HL_MODIFIER_SHIFT)) != 0)
        return false;

    const Vector2D pt{pos.x, pos.y};
    PHLMONITOR     mon;
    for (const auto& m : State::monitorState()->monitors()) {
        if (m && CBox{m->m_position, m->m_size}.containsPoint(pt)) {
            mon = m;
            break;
        }
    }
    if (!mon)
        mon = Desktop::focusState()->monitor();
    if (!mon || !mon->m_activeWorkspace || mon->m_activeSpecialWorkspace || Fullscreen::controller()->hasFullscreen(mon->m_activeWorkspace))
        return false;

    if (boxHitAt(pos) || widgetBtnHitAt(pos))
        return false;

    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.widget || s.dead)
            continue;
        const auto w = s.window.lock();
        if (!widgetVisibleOn(w, mon))
            continue;
        if (widgetRect(s).containsPoint(pt))
            return false;
    }

    Desktop::CViewHitTester ht{*Desktop::viewState()};
    PHLLS                   foundLayer = nullptr;
    Vector2D                layerCoords;
    ht.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY], &layerCoords, &foundLayer);
    if (!foundLayer)
        ht.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_TOP], &layerCoords, &foundLayer);
    if (!foundLayer)
        ht.layerSurfaceAt(pt, &mon->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM], &layerCoords, &foundLayer);
    if (foundLayer)
        return false;

    if (const auto hit = ht.windowAt(pt, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING)) {
        const auto* hs = find(hit);
        if (!hs || !hs->boxed)
            return false;
    }

    const auto now = Clock::now();
    int        dir = 0;
    if (deltaDiscrete != 0) {
        dir             = deltaDiscrete > 0 ? 1 : -1;
        m_deskScrollAcc = 0;
    } else if (std::abs(delta) > 0.01) {
        if (now - m_deskScrollT > std::chrono::milliseconds(260) || m_deskScrollAcc * delta < 0)
            m_deskScrollAcc = 0;
        m_deskScrollT = now;
        m_deskScrollAcc += delta;
        constexpr double THRESH = 24.0;
        if (std::abs(m_deskScrollAcc) >= THRESH) {
            if (now - m_deskSwitchT >= std::chrono::milliseconds(150)) {
                dir             = m_deskScrollAcc > 0 ? 1 : -1;
                m_deskScrollAcc = std::fmod(m_deskScrollAcc, THRESH);
            } else {
                m_deskScrollAcc = 0;
            }
        }
    }
    if (dir == 0)
        return true;

    const int cur = wsNum(mon->m_activeWorkspace);
    if (cur <= 0)
        return false;
    const int nxt = std::clamp(cur + dir, 1, 10);
    if (nxt != cur) {
        m_deskSwitchT = now;
        if (Desktop::focusState()->monitor() != mon)
            (void)Config::Actions::focusMonitor(mon);
        (void)Config::Actions::changeWorkspaceOnCurrentMonitor(std::to_string(nxt));
    }
    return true;
}

bool CManager::ovOnKey(uint32_t code, bool press) {
    if (!ov.active)
        return false;

    if (!press) {
        // A release is only swallowed when its press was; stray releases must not be lost for the rest of the system.
        const auto it = std::ranges::find(ov.swallowedKeys, code);
        if (it == ov.swallowedKeys.end())
            return false;
        ov.swallowedKeys.erase(it);
        return true;
    }

    constexpr uint32_t ESC = 1, ENTER = 28, KPENTER = 96, SPACE = 57, TAB = 15, W_KEY = 17, P_KEY = 25, D_KEY = 32, X_KEY = 45, UP = 103, LEFT = 105, RIGHT = 106, DOWN = 108, SLASH = 53, F1 = 59;
    const uint32_t     modMask = (uint32_t)g_pInputManager->getModsFromAllKBs();
    const bool         bare    = (modMask & ((uint32_t)Input::HL_MODIFIER_CTRL | (uint32_t)Input::HL_MODIFIER_META)) == 0;
    const bool         shift   = (modMask & (uint32_t)Input::HL_MODIFIER_SHIFT) != 0;
    if (bare && swPanelOn() && m_panelOpen && ov.open && swPanelKey(code, shift)) {
        ov.swallowedKeys.push_back(code);
        return true;
    }
    const bool         ours    = code == SLASH || code == F1 || code == ESC || code == ENTER || code == KPENTER || code == SPACE || code == TAB || ((code == X_KEY || code == W_KEY || code == D_KEY || code == P_KEY) && bare) || code == UP || code == LEFT || code == RIGHT || code == DOWN;
    if (!ours)
        return false; // modifiers and everything else keep working

    ov.swallowedKeys.push_back(code);
    if (!ov.open && !ov.gesture)
        return true;

    switch (code) {
        case SLASH:
        case F1: help = !help; break;
        case ESC:
            if (help)
                help = false;
            else
                ovClose();
            break;
        case ENTER:
        case KPENTER:
        case SPACE:
            if (auto* s = findByKey(ov.sel))
                ovPick(s);
            else if (const auto mon = ov.mon.lock(); mon && ov.curWs > 0 && ov.curWs != wsNum(mon->m_activeWorkspace)) {
                ovClose();
                (void)Config::Actions::changeWorkspaceOnCurrentMonitor(std::to_string(ov.curWs));
            } else
                ovClose();
            break;
        case W_KEY:
            swSetOpt("overview_workspaces", m_opt.ovWorkspaces ? "false" : "true");
            break;
        case D_KEY:
            if (auto* s = findByKey(ov.sel))
                if (const auto w = s->window.lock())
                    toggleWindowDesktop(w);
            break;
        case P_KEY:
            if (auto* s = findByKey(ov.sel))
                if (const auto w = s->window.lock())
                    toggleWindowPin(w);
            break;
        case X_KEY:
            if (auto* s = findByKey(ov.sel))
                if (const auto w = s->window.lock())
                    (void)Config::Actions::closeWindow(w);
            break;
        case LEFT: ovMoveSel(-1, 0); break;
        case RIGHT: ovMoveSel(1, 0); break;
        case UP: ovMoveSel(0, -1); break;
        case DOWN: ovMoveSel(0, 1); break;
        case TAB: ovMoveSel(shift ? -1 : 1, 0); break;
    }

    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = ov.mon.lock()) {
        g_pHyprRenderer->damageMonitor(mon);
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Drawing

SP<Render::ITexture> CManager::text(const std::string& str, int px, bool bold) {
    const std::string key = std::to_string(px) + (bold ? "b|" : "n|") + str;
    if (const auto it = m_texts.find(key); it != m_texts.end())
        return it->second;
    if (m_texts.size() > 300)
        m_texts.clear();
    const prof::SStageScope ps(prof::ST_TEXT);
    auto tex = g_pHyprRenderer->renderText(str, CHyprColor{1.0, 1.0, 1.0, 1.0}, px, false, "Sans", 0, bold ? 700 : 400);
    m_texts.emplace(key, tex);
    return tex;
}

void CManager::drawOverlay(Render::CRenderContext& ctx, bool backdrop) {
    if (!ov.active) {
        drawBoxFx(ctx, backdrop);
        if (!backdrop) {
            if (snapNeeded())
                snapDrawOverlay(ctx);
            if (desk.active)
                deskDrawOverlay(ctx);
        }
        return;
    }
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon || !ov.active || mon != ov.mon.lock())
        return;

    const double p = ov.p.v;
    if (p <= 0.001)
        return;

    const double S = mon->m_scale;
    auto         px = [&](CBox b) {
        b.x -= mon->m_position.x;
        b.y -= mon->m_position.y;
        return b.scale(S);
    };
    auto rect = [&](CBox b, const CHyprColor& c, int round = 0) {
        b = px(b);
        if (b.w < 1 || b.h < 1)
            return;
        Render::GL::g_pHyprOpenGL->scissor(ctx, b);
        Render::GL::g_pHyprOpenGL->renderRect(ctx, b, c, {.round = (int)(round * S)});
    };

    const Vec2 shift{-mon->m_position.x, -mon->m_position.y};
    auto       planeOf = [&](const SState& s, const PHLWINDOW& w) {
        CBox localBox = w->getFullWindowBoundingBox();
        localBox.x += shift.x;
        localBox.y += shift.y;
        return SHlPlane{poseFor(s, localBox, shift, mon), cameraOf(s, localBox, shift, mon), localBox.w, localBox.h};
    };

    // Collect pinned desktop widgets that have captured snapshots so every side workspace preview shows them.
    std::vector<SState*> pinnedWidgetSnaps;
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s || !s->widget || !s->snapOK || !s->snap || s->dead)
            continue;
        const auto w = s->window.lock();
        if (!w || !widgetIsPinned(w))
            continue;
        const auto tex = s->snap->getTexture();
        if (tex && tex->ok())
            pinnedWidgetSnaps.push_back(s);
    }
    std::ranges::sort(pinnedWidgetSnaps, [&](SState* a, SState* b) { return widgetRect(*a).x < widgetRect(*b).x; });

    if (backdrop) {
        rect(CBox{mon->m_position.x, mon->m_position.y, mon->m_size.x, mon->m_size.y}, CHyprColor(0.02, 0.03, 0.07, 0.62 * p));
        // Animated 3D frosted-glass workspace cards (both empty side cards and empty center card) plus miniature
        // pinned desktop widgets on every side workspace preview, drawn before snapshots and live windows so
        // dragged windows always glide cleanly on top.
        Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        {
            const Camera cam  = cameraFor(mon, shift);
            const double open = std::clamp(p, 0.0, 1.0);

            auto drawQuad3D = [&](const SP<Render::ITexture>& tex, const Pose& pose, double cw, double ch, double alpha) {
                if (!tex || !tex->ok() || alpha <= 0.004 || cw < 1.0 || ch < 1.0)
                    return;
                const Quad q = projectQuad(pose, cam, cw, ch);
                if (q.back)
                    return;
                const CBox       EXT{q.minX, q.minY, std::max(1.0, q.maxX - q.minX), std::max(1.0, q.maxY - q.minY)};
                const CBox       PX   = CBox{EXT}.scale(S);
                const SProjector proj(pose, cam);
                constexpr int    G    = 4;
                constexpr int    STR  = G + 1;
                const double     invG = 1.0 / G, invEw = 1.0 / EXT.w, invEh = 1.0 / EXT.h;
                std::array<SMeshRenderVertex, STR * STR> gridV;
                for (int iy = 0; iy <= G; ++iy) {
                    const double v  = iy * invG;
                    const double ly = (v - 0.5) * ch;
                    for (int ix = 0; ix <= G; ++ix) {
                        const double u = ix * invG;
                        const Vec2   P = proj.at((u - 0.5) * cw, ly);
                        auto&        o = gridV[(size_t)iy * (size_t)STR + (size_t)ix];
                        o.x            = (float)((P.x - EXT.x) * invEw);
                        o.y            = (float)((P.y - EXT.y) * invEh);
                        o.u            = (float)u;
                        o.v            = (float)v;
                    }
                }
                auto& verts = m_scratchV1;
                verts.clear();
                verts.reserve((size_t)G * (size_t)G * 6);
                for (int iy = 0; iy < G; ++iy) {
                    const size_t r0 = (size_t)iy * (size_t)STR;
                    const size_t r1 = r0 + (size_t)STR;
                    for (int ix = 0; ix < G; ++ix) {
                        const auto& a  = gridV[r0 + (size_t)ix];
                        const auto& b  = gridV[r1 + (size_t)ix];
                        const auto& cc = gridV[r0 + (size_t)ix + 1];
                        const auto& d  = gridV[r1 + (size_t)ix + 1];
                        verts.push_back(a); verts.push_back(b); verts.push_back(cc);
                        verts.push_back(cc); verts.push_back(b); verts.push_back(d);
                    }
                }
                Render::GL::g_pHyprOpenGL->scissor(ctx, PX);
                Render::GL::g_pHyprOpenGL->renderTextureMesh(ctx, tex, PX, verts, {.damage = &ctx.m_data.damage, .a = (float)alpha, .allowCustomUV = true});
            };

            struct SCardDraw {
                const SOverview::SCard*     card;
                const SOverview::SCardAnim* anim;
            };
            std::vector<SCardDraw> order;
            order.reserve(ov.cards.size());
            for (const auto& c : ov.cards) {
                if (const auto it = ov.cardCur.find(c.ws); it != ov.cardCur.end() && it->second.init)
                    order.push_back({&c, &it->second});
            }
            std::ranges::stable_sort(order, [](const SCardDraw& a, const SCardDraw& b) { return a.anim->z < b.anim->z; });

            for (const auto& item : order) {
                const auto& c      = *item.card;
                const auto& anim   = *item.anim;
                const bool  isSide = c.ws != ov.curWs;
                const bool  isDrop = isSide && ov.drag && ov.dropValid && ov.dropWs == c.ws;
                const bool  isHov  = isSide && !ov.drag && ov.hoverCardWs == c.ws;

                Pose pose;
                pose.centre = {anim.centre.x + shift.x + (1.0 - open) * (isSide ? (c.left ? -36.0 : 36.0) : 0.0),
                               anim.centre.y + shift.y};
                pose.yaw    = anim.yaw;
                pose.z      = anim.z + ((isHov || isDrop) ? 28.0 : 0.0);
                pose.scale  = anim.scale * (0.86 + 0.14 * open) * ((isHov || isDrop) ? 1.05 : 1.0);
                pose.alpha  = anim.alpha * open;

                if (pose.alpha > 0.005) {
                    const auto tex = uiEmptyWsCard(S, (isHov || isDrop) ? 1 : 0);
                    drawQuad3D(tex, pose, anim.size.x, anim.size.y, pose.alpha);
                }

                // Draw pinned desktop widgets along the bottom desktop strip of every side workspace preview.
                if (isSide && !pinnedWidgetSnaps.empty()) {
                    const int    nw    = (int)pinnedWidgetSnaps.size();
                    const double padX  = anim.size.x * 0.08;
                    const double gapX  = anim.size.x * 0.04;
                    const double maxW  = std::max(8.0, (anim.size.x - 2.0 * padX - gapX * std::max(0, nw - 1)) / std::max(1, nw));
                    const double maxH  = std::max(8.0, anim.size.y * 0.28);
                    std::vector<Vec2> msz(nw);
                    double            totW = 0.0;
                    for (int i = 0; i < nw; ++i) {
                        const double bw = std::max(1.0, pinnedWidgetSnaps[i]->snapBox.x);
                        const double bh = std::max(1.0, pinnedWidgetSnaps[i]->snapBox.y);
                        const double sc = std::min(maxW / bw, maxH / bh);
                        msz[i]          = {bw * sc, bh * sc};
                        totW += msz[i].x + (i > 0 ? gapX : 0.0);
                    }
                    const double cyLocal = anim.size.y * 0.5 - maxH * 0.5 - anim.size.y * 0.07;
                    double       lx      = -totW * 0.5;
                    const double radY    = pose.yaw * DEG;
                    const double cyaw    = std::cos(radY);
                    const double syaw    = std::sin(radY);
                    for (int i = 0; i < nw; ++i) {
                        const double wxLocal = (lx + msz[i].x * 0.5) * pose.scale;
                        Pose         wp      = pose;
                        wp.centre            = {pose.centre.x + wxLocal * cyaw, pose.centre.y + cyLocal * pose.scale};
                        wp.z                 = pose.z + (-wxLocal * syaw) + 4.0;
                        wp.alpha             = 0.92 * open;
                        drawQuad3D(pinnedWidgetSnaps[i]->snap->getTexture(), wp, msz[i].x, msz[i].y, wp.alpha);
                        lx += msz[i].x + gapX;
                    }
                }
            }
        }
        // Bottom Desktop Bar backdrop (drawn before drawSnaps and preDrawWidgets so both live and snapshot widgets sit on top).
        if (ov.hasStrip) {
            const double open = std::clamp(p, 0.0, 1.0);
            CBox         sb   = ov.strip;
            sb.y += (1.0 - open) * 26.0;
            rect(sb, CHyprColor(0.05, 0.07, 0.12, 0.58 * open), 14);
            rect(CBox{sb.x + 14.0, sb.y, std::max(1.0, sb.w - 28.0), 1.0}, CHyprColor(0.78, 0.86, 1.0, 0.20 * open));
        }
        // Side-workspace snapshots draw first (each with its own under-glow right behind itself in z-order), then
        // under-glows of live windows draw on top of the side workspaces and right behind the live windows themselves.
        Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        drawSnaps(ctx);
        m_hlImmediate = true;
        for (auto* key : ov.items) {
            auto* s = findByKey(key);
            if (!s || s->hoverA.v < 0.01)
                continue;
            const auto w = s->window.lock();
            if (!w)
                continue;
            if (wantsSnap(*s, w, mon) && !(w->m_workspace && w->m_workspace->m_forceRendering) && s->snapOK && s->snap)
                continue; // already drawn in drawSnaps() right behind its snapshot
            const Quad     q     = quadGlobal(*s, w);
            const SHlPlane plane = planeOf(*s, w);
            hlDraw(ctx, m_fxOv, px(CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY}), w->presentation().rounding() * S * s->ovCur.scale, p * s->hoverA.v, S, true, &plane);
        }
        m_hlImmediate = false;
        Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        return;
    }

    // draws a texture with its centre at `at` (global logical coordinates)
    auto drawText = [&](const SP<Render::ITexture>& tex, Vec2 at, double a, bool leftAlign = false) {
        if (!tex || !tex->ok())
            return;
        CBox b{at.x - (leftAlign ? 0 : tex->m_size.x / S / 2), at.y - tex->m_size.y / S / 2, tex->m_size.x / S, tex->m_size.y / S};
        b = px(b);
        Render::GL::g_pHyprOpenGL->scissor(ctx, b);
        Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, b, {.a = (float)a});
    };

    // Bottom Desktop Bar label & drag-to-desktop drop highlight
    if (ov.hasStrip) {
        const double open = std::clamp(p, 0.0, 1.0);
        const double sy   = ov.strip.y + (1.0 - open) * 26.0;
        drawText(text("Desktop", (int)(12 * S), true), {ov.strip.x + 16.0, sy + 11.0}, 0.55 * open, true);
        if (ov.drag && ov.dropStrip) {
            const auto&      hs = m_fxOv.cur;
            const CHyprColor edge(hs.r, hs.g, hs.b, 0.9 * p);
            CBox             b = ov.strip;
            b.expand(4.0);
            rect(b, CHyprColor(hs.r, hs.g, hs.b, 0.14 * p), 14);
            rect(CBox{b.x, b.y, b.w, 2.5}, edge);
            rect(CBox{b.x, b.y + b.h - 2.5, b.w, 2.5}, edge);
            rect(CBox{b.x, b.y, 2.5, b.h}, edge);
            rect(CBox{b.x + b.w - 2.5, b.y, 2.5, b.h}, edge);
            const auto   lbl = text("Send to desktop", (int)(13 * S), true);
            const double lw  = lbl ? lbl->m_size.x / S : 100.0;
            const double lh  = lbl ? lbl->m_size.y / S : 18.0;
            rect(CBox{b.x + (b.w - lw) * 0.5 - 10.0, b.y + (b.h - lh) * 0.5 - 5.0, lw + 20.0, lh + 10.0}, CHyprColor(0.05, 0.07, 0.11, 0.86 * p), 8);
            drawText(lbl, {b.x + b.w * 0.5, b.y + b.h * 0.5}, p);
        }
    }

    // what a dragged window would do: highlight the card it would move to
    if (ov.drag && ov.dropValid && !ov.dropStrip) {
        const auto&      hs = m_fxOv.cur;
        const CHyprColor edge(hs.r, hs.g, hs.b, 0.9 * p);
        auto frame = [&](CBox b, double t, const CHyprColor& c) {
            rect(CBox{b.x, b.y, b.w, t}, c);
            rect(CBox{b.x, b.y + b.h - t, b.w, t}, c);
            rect(CBox{b.x, b.y, t, b.h}, c);
            rect(CBox{b.x + b.w - t, b.y, t, b.h}, c);
        };
        for (const auto& c : ov.cards) {
            if (c.ws != ov.dropWs)
                continue;
            const bool isSide = c.ws != ov.curWs;
            CBox       b      = c.region;
            b.expand(isSide ? 3.0 : 10.0);
            rect(b, CHyprColor(hs.r, hs.g, hs.b, (isSide ? 0.16 : 0.10) * p), isSide ? 10 : 14);
            frame(b, isSide ? 2.5 : 3.0, edge);
            if (isSide) {
                const auto   lbl = text("Move to " + std::to_string(c.ws), (int)(13 * S), true);
                const double lw  = lbl ? lbl->m_size.x / S : 68.0;
                const double lh  = lbl ? lbl->m_size.y / S : 18.0;
                const CBox   pill{b.x + (b.w - lw) * 0.5 - 8.0, b.y + (b.h - lh) * 0.5 - 4.0, lw + 16.0, lh + 8.0};
                rect(pill, CHyprColor(0.05, 0.07, 0.11, 0.84 * p), 8);
                drawText(lbl, {b.x + b.w * 0.5, b.y + b.h * 0.5}, p);
            } else {
                const auto* ds = findByKey(ov.drag);
                drawText(text(ds && ds->widget ? "Lift to workspace" : "Move here", (int)(15 * S), true), {b.x + b.w / 2, b.y + b.h + 14}, p);
            }
        }
    }

    // workspace labels (following each card's animated 3D position during workspace transitions)
    double sideCardH = 120.0;
    for (const auto& c : ov.cards) {
        if (c.ws != ov.curWs) {
            sideCardH = c.region.h;
            break;
        }
    }
    const int  emptySidePx   = std::clamp((int)std::lround(sideCardH * 0.26), 15, 22);
    const bool hasPinnedMini = !pinnedWidgetSnaps.empty();
    for (const auto& l : ov.labels) {
        const bool isDropTarget = ov.drag && ov.dropValid && !ov.dropStrip && ov.dropWs == l.ws;
        const auto animIt       = ov.cardCur.find(l.ws);
        const bool hasAnim      = animIt != ov.cardCur.end() && animIt->second.init;
        if (!l.side) {
            const Vec2 pos = (l.empty && hasAnim) ? animIt->second.centre : l.anchor;
            drawText(text("Workspace " + std::to_string(l.ws), (int)((l.empty ? 20 : 17) * S), true), {pos.x, pos.y - (l.empty ? 8.0 : 0.0)}, 0.75 * p);
            if (l.empty)
                drawText(text("Empty", (int)(13 * S), false), {pos.x, pos.y + 16.0}, 0.45 * p);
        } else if (l.empty) {
            if (isDropTarget)
                continue; // "Move to N" pill already sits centered in this card
            const bool hov = !ov.drag && ov.hoverCardWs == l.ws;
            Vec2       pos = hasAnim ? animIt->second.centre : l.anchor;
            if (hasPinnedMini && hasAnim)
                pos.y -= animIt->second.size.y * 0.14;
            drawText(text(std::to_string(l.ws), (int)(emptySidePx * S), true), pos, (hov ? 0.98 : 0.72) * p);
        } else {
            if (isDropTarget && sideCardH < 110.0)
                continue; // keep short cards uncluttered while the drop pill is centered
            const auto   lbl = text(std::to_string(l.ws), (int)(14 * S), true);
            const double lw  = lbl ? lbl->m_size.x / S : 14.0;
            const double lh  = lbl ? lbl->m_size.y / S : 16.0;
            const double pw  = std::max(24.0, lw + 12.0);
            const double ph  = lh + 5.0;
            const Vec2   pos = hasAnim ? Vec2{animIt->second.centre.x, animIt->second.centre.y - animIt->second.size.y * 0.5 + 12.0} : l.anchor;
            rect(CBox{pos.x - pw * 0.5, pos.y - ph * 0.5, pw, ph}, CHyprColor(0.05, 0.07, 0.12, 0.78 * p), (int)(ph * 0.5));
            drawText(lbl, pos, 0.95 * p);
        }
    }

    // titles and highlight
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s)
            continue;
        const auto w = s->window.lock();
        if (!w)
            continue;
        const Quad q = quadGlobal(*s, w);

        if (ovInCurrent(*s, ov.curWs) && m_opt.ovTitles) {
            std::string title = w->metadata().title();
            if (title.empty())
                title = w->metadata().appID();
            if (title.size() > 42)
                title = title.substr(0, 40) + "...";
            drawText(text(title, (int)(13 * S), false), {(q.minX + q.maxX) / 2, q.maxY + 14}, (ov.sel == key ? 1.0 : 0.7) * p);
        }

        if (s->hoverA.v > 0.01) { // the selection's frame effects, fading with the selection
            const SHlPlane plane = planeOf(*s, w);
            m_hlImmediate        = true;
            hlDraw(ctx, m_fxOv, px(CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY}), w->presentation().rounding() * S * s->ovCur.scale, p * s->hoverA.v, S, false, &plane);
            m_hlImmediate = false;
        }
    }

    if (const auto b = ovToolBadge(mon)) {
        const int hov = (b->key == ov.toolHoverKey && (ov.toolHoverKind == 1 || ov.toolHoverKind == 2)) ? ov.toolHoverKind : 0;
        auto      tex = uiWinToolBadge(S, hov, b->isWidget, b->pinned);
        if (tex && tex->ok()) {
            CBox dst = px(b->box);
            Render::GL::g_pHyprOpenGL->scissor(ctx, dst);
            Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, dst, {.a = (float)b->a});
        }
    }
    if (const auto cb = ovCloseBtn(mon)) {
        const bool hov = cb->key == ov.toolHoverKey && ov.toolHoverKind == 3;
        auto       tex = uiClose(hov, S);
        if (tex && tex->ok()) {
            CBox dst = px(CBox{cb->c.x - cb->r, cb->c.y - cb->r, 2 * cb->r, 2 * cb->r});
            Render::GL::g_pHyprOpenGL->scissor(ctx, dst);
            Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, dst, {.a = (float)cb->a});
        }
    }

    if (swPanelOn())
        panelDrawOn(ctx, mon, p, ov.active && ov.open ? ov.panelHover : -1, true, true);
    drawUi(ctx, p); // on top of everything else the overview draws
    Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
}

std::optional<CManager::SToolBadge> CManager::ovToolBadge(const PHLMONITOR& mon) const {
    if (!mon || !ov.active || !ov.open || ov.drag || help || mon != ov.mon.lock())
        return std::nullopt;
    const double a = std::clamp(ov.p.v, 0.0, 1.0);
    if (a < 0.35 || !ov.hoverKey)
        return std::nullopt;
    auto*       self = const_cast<CManager*>(this);
    const auto* s    = self->findByKey(ov.hoverKey);
    if (!s || !ovInCurrent(*s, ov.curWs))
        return std::nullopt;
    const auto w = s->window.lock();
    if (!w || !w->mapped())
        return std::nullopt;
    const Quad q = self->quadGlobal(*s, w);
    if (q.maxX - q.minX < 84)
        return std::nullopt;

    constexpr double BW = 120.0, BH = 26.0, GAP = 8.0;
    const CBox       wa    = swu::workArea(mon);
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

    SToolBadge b;
    b.key      = w.get();
    b.w        = w;
    b.box      = {bx, by, BW, BH};
    b.bridge   = above ? CBox{bx - 8.0, by - 4.0, BW + 16.0, BH + GAP + 14.0} : CBox{bx - 6.0, by - 6.0, BW + 12.0, BH + 12.0};
    b.deskW    = 86.0;
    b.a        = a;
    b.isWidget = s->widget;
    b.pinned   = widgetIsPinned(w);
    return b;
}

std::optional<CManager::SCloseBtn> CManager::ovCloseBtn(const PHLMONITOR& mon) const {
    if (!mon || !ov.active || !ov.open || ov.drag || help || !m_opt.close || mon != ov.mon.lock())
        return std::nullopt;
    const double a = std::clamp(ov.p.v, 0.0, 1.0);
    if (a < 0.35 || !ov.hoverKey)
        return std::nullopt;
    auto*       self = const_cast<CManager*>(this);
    const auto* s    = self->findByKey(ov.hoverKey);
    if (!s || !ovInCurrent(*s, ov.curWs))
        return std::nullopt;
    const auto w = s->window.lock();
    if (!w || !w->mapped())
        return std::nullopt;
    const Quad q = self->quadGlobal(*s, w);
    if (q.maxX - q.minX < 84)
        return std::nullopt;

    const CBox wa     = swu::workArea(mon);
    const Vec2 corner = q.back ? q.p[0] : q.p[1];
    SCloseBtn  cb;
    cb.key = w.get();
    cb.w   = w;
    cb.r   = 11.0;
    cb.a   = a;
    cb.c   = {std::clamp(corner.x - 6.0, wa.x + cb.r + 4.0, wa.x + wa.w - cb.r - 4.0),
              std::clamp(corner.y + 6.0, wa.y + cb.r + 4.0, wa.y + wa.h - cb.r - 4.0)};
    if (self->swPanelOn()) {
        CBox pb = self->panelAreaBox(mon);
        if (self->m_panelOpen && (self->m_panelPage == 1 || self->m_panelPage == 3))
            pb.h += 130;
        pb.expand(cb.r + 3);
        if (pb.containsPoint(Vector2D{cb.c.x, cb.c.y}))
            cb.c.x = std::max(wa.x + cb.r + 4.0, self->panelAreaBox(mon).x - cb.r - 8.0);
    }
    return cb;
}

PHLWINDOW CManager::ovToolAt(Vec2 pos, int* kindOut, bool* onBridgeOut) const {
    if (onBridgeOut)
        *onBridgeOut = false;
    if (kindOut)
        *kindOut = 0;
    const auto mon = ov.mon.lock();
    if (const auto cb = ovCloseBtn(mon)) {
        if (std::hypot(pos.x - cb->c.x, pos.y - cb->c.y) <= cb->r + 2.0) {
            if (kindOut)
                *kindOut = 3;
            return cb->w.lock();
        }
    }
    if (const auto b = ovToolBadge(mon)) {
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

// ---------------------------------------------------------------------------------------------
// Desktop widgets
//
// A widget is a real window turned into a small, floating, pinned one. Hyprland would draw it above
// every normal window; instead it is drawn by preDrawWidgets at the start of the window pass (below
// everything, above the wallpaper and bottom layers) and the normal draw is swallowed by the
// transformer. It stays at its true geometry and unscaled, so input is exact. Pointer focus goes to it
// only where no normal window covers the pointer (widgetCover toggles no_focus).

CBox CManager::widgetRect(SState& s) {
    const auto w = s.window.lock();
    if (!w)
        return {};
    if (const auto t = w->layoutTarget())
        return t->position();
    return w->logicalBox().value_or(w->getFullWindowBoundingBox());
}

// Puts a floating window at a position right now, without Hyprland's own animation.
static void placeNow(const PHLWINDOW& w, double x, double y) {
    const auto t = w->layoutTarget();
    if (!t)
        return;
    const CBox b = t->position();
    t->setPositionGlobal(CBox{x, y, b.w, b.h}, Layout::TARGET_UPDATE_NO_CLIENT_CONFIGURE);
    t->warpPositionSize();
}

// Settles a widget at a place: instantly, or as a lightly underdamped spring that overshoots a little.
void CManager::widgetGoto(SState& s, Vec2 tl, bool animate) {
    const auto w = s.window.lock();
    if (!w)
        return;
    const CBox cur = widgetRect(s);
    s.wGoal        = tl;
    s.wx.target    = tl.x;
    s.wy.target    = tl.y;
    if (!animate || !animationsOn()) {
        s.wx.v = tl.x; s.wy.v = tl.y; s.wx.vel = s.wy.vel = 0;
        s.wMoving = false;
        placeNow(w, tl.x, tl.y);
        s.restTL = tl;
        return;
    }
    s.wx.v   = cur.x;
    s.wy.v   = cur.y;
    s.wx.vel = s.wy.vel = 0;
    s.wMoving = true;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
    if (const auto mon = w->m_monitor.lock())
        mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

namespace {
    constexpr double WBTN_GRIP_W = 28.0;
    constexpr double WBTN_LIFT_W = 68.0;
    constexpr double WBTN_PIN_W  = 34.0;
    constexpr double WBTN_W      = WBTN_GRIP_W + WBTN_LIFT_W + WBTN_PIN_W;
    constexpr double WBTN_H      = 26.0;
    constexpr double WBTN_GAP    = 7.0;
    constexpr double WBTN_GRACE_MS = 240.0;

    int widgetBtnPart(const CBox& btn, double px) {
        if (px < btn.x + WBTN_GRIP_W)
            return 1; // 6-dot drag grip
        if (px >= btn.x + WBTN_GRIP_W + WBTN_LIFT_W)
            return 3; // Pin toggle
        return 2;     // Lift
    }

    CBox widgetBtnRectForSide(const CBox& r, const PHLMONITOR& mon, int side) {
        const CBox   wa = swu::workArea(mon);
        const double cx = std::clamp(r.x + (r.w - WBTN_W) * 0.5, wa.x + 6.0, std::max(wa.x + 6.0, wa.x + wa.w - WBTN_W - 6.0));
        const double sy = std::clamp(r.y + 10.0, wa.y + 4.0, std::max(wa.y + 4.0, wa.y + wa.h - WBTN_H - 4.0));
        switch (side) {
            case 0: return {cx, r.y - WBTN_H - WBTN_GAP, WBTN_W, WBTN_H};
            case 1: return {cx, r.y + r.h + WBTN_GAP, WBTN_W, WBTN_H};
            case 2: return {r.x + r.w + WBTN_GAP, sy, WBTN_W, WBTN_H};
            case 3: return {r.x - WBTN_W - WBTN_GAP, sy, WBTN_W, WBTN_H};
            default: return {cx, wa.y + 6.0, WBTN_W, WBTN_H};
        }
    }

    CBox widgetBtnBridge(const CBox& btn, int side) {
        switch (side) {
            case 0: return CBox{btn.x - 8, btn.y - 4, btn.w + 16, btn.h + WBTN_GAP + 12};
            case 1: return CBox{btn.x - 8, btn.y - WBTN_GAP - 8, btn.w + 16, btn.h + WBTN_GAP + 12};
            case 2: return CBox{btn.x - WBTN_GAP - 8, btn.y - 8, btn.w + WBTN_GAP + 12, btn.h + 16};
            case 3: return CBox{btn.x - 4, btn.y - 8, btn.w + WBTN_GAP + 12, btn.h + 16};
            default: return CBox{btn.x - 4, btn.y - 4, btn.w + 8, btn.h + 8};
        }
    }

    CBox computeWidgetBtn(const CBox& r, const PHLMONITOR& mon, int& sideOut, const std::function<bool(Vec2)>& isCovered) {
        const CBox   wa = swu::workArea(mon);
        const double cx = std::clamp(r.x + (r.w - WBTN_W) * 0.5, wa.x + 6.0, std::max(wa.x + 6.0, wa.x + wa.w - WBTN_W - 6.0));
        const double sy = std::clamp(r.y + 10.0, wa.y + 4.0, std::max(wa.y + 4.0, wa.y + wa.h - WBTN_H - 4.0));

        struct Cand {
            int  side;
            bool fits;
            CBox box;
        };
        const Cand cands[4] = {
            {0, r.y - WBTN_H - WBTN_GAP >= wa.y + 2.0, {cx, r.y - WBTN_H - WBTN_GAP, WBTN_W, WBTN_H}},
            {1, r.y + r.h + WBTN_GAP + WBTN_H <= wa.y + wa.h - 2.0, {cx, r.y + r.h + WBTN_GAP, WBTN_W, WBTN_H}},
            {2, r.x + r.w + WBTN_GAP + WBTN_W <= wa.x + wa.w - 2.0, {r.x + r.w + WBTN_GAP, sy, WBTN_W, WBTN_H}},
            {3, r.x - WBTN_W - WBTN_GAP >= wa.x + 2.0, {r.x - WBTN_W - WBTN_GAP, sy, WBTN_W, WBTN_H}},
        };

        int firstFit = -1;
        for (int i = 0; i < 4; ++i) {
            if (!cands[i].fits)
                continue;
            if (firstFit < 0)
                firstFit = i;
            const CBox& b = cands[i].box;
            if (!isCovered || !isCovered({b.x + b.w * 0.5, b.y + b.h * 0.5})) {
                sideOut = cands[i].side;
                return b;
            }
        }
        if (firstFit >= 0) {
            sideOut = cands[firstFit].side;
            return cands[firstFit].box;
        }
        sideOut = 4;
        return CBox{cx, wa.y + 6.0, WBTN_W, WBTN_H};
    }
}

void CManager::widgetTick(double dt, bool& moving) {
    dt /= slowmo();
    const auto now     = Clock::now();
    const auto focused = Desktop::focusState()->window();
    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.widget || s.dead)
            continue;
        const auto w = s.window.lock();
        if (!w)
            continue;
        const auto mon     = w->m_monitor.lock();
        const bool visible = widgetVisibleOn(w, mon);

        if (m_dragWidget != k && !s.wMoving && !s.morphing)
            s.restTL = {widgetRect(s).x, widgetRect(s).y};

        // risen while the pointer is on it or it has focus; otherwise it rests behind the glass
        const bool   hoverNow = visible && (s.wHover || s.wBtnHover != 0) && !s.coverBlocked;
        const double want     = (visible && (hoverNow || focused == w) && !s.coverBlocked) ? 1.0 : 0.0;
        if (s.riseA.to != want)
            s.riseA.set(want, 170, !animationsOn());
        bool changing = s.riseA.step(now);

        // external floating [ ⋮⋮ | ↑ Lift | Pin ] toolbar: appears outside the widget on hover (and stays locked while grip-dragging)
        const bool gripping = m_gripWidget == k;
        const bool inGrace  = visible && now < s.wHoverUntil;
        const bool allowBtn = visible && !ov.active && !sw.shown && !s.morphing && !s.raised && m_dragWidget != k && (gripping || !s.coverBlocked);
        const double wantBtn = (allowBtn && (gripping || s.wHover || s.wBtnHover != 0 || inGrace)) ? 1.0 : 0.0;
        if (s.wBtnA.to != wantBtn)
            s.wBtnA.set(wantBtn, wantBtn > 0.5 ? 120 : 150, !animationsOn());
        const bool btnStep = s.wBtnA.step(now);
        if (inGrace && !s.wHover && s.wBtnHover == 0)
            moving = true; // wake again once grace expires so the button fades out cleanly
        if (s.wBtnA.v <= 0.003 && wantBtn < 0.5) {
            s.wBtnValid = false;
            s.wBtnHover = 0;
        }
        if (btnStep && s.wBtnBox.w > 1 && s.wBtnBox.h > 1) {
            moving = true;
            g_pHyprRenderer->damageBox(CBox{s.wBtnBox}.expand(10));
        }

        if (s.wMoving && m_dragWidget != k) {
            s.wx.step(dt, 170, 17);
            s.wy.step(dt, 170, 17);
            if (s.wx.settled(0.4) && s.wy.settled(0.4)) {
                s.wMoving = false;
                placeNow(w, s.wGoal.x, s.wGoal.y);
                s.restTL = s.wGoal;
            } else
                placeNow(w, s.wx.v, s.wy.v);
            changing = true;
        } else if (s.wMoving)
            s.wMoving = false; // picked up by hand

        if (changing) {
            moving = true;
            const CBox b = widgetRect(s);
            g_pHyprRenderer->damageBox(CBox{b}.expand(70));
        }
    }
}

// Pushes overlapping widgets apart (and back inside the monitor) and settles them.
static void relax(std::map<SState*, Vec2>& goals, const std::function<CBox(SState*)>& rectOf, const PHLMONITOR& mon) {
    const double gap = 12, margin = 10;
    for (int it = 0; it < 16; ++it) {
        bool any = false;
        for (auto i = goals.begin(); i != goals.end(); ++i) {
            for (auto j = std::next(i); j != goals.end(); ++j) {
                const CBox a = rectOf(i->first), b = rectOf(j->first);
                const double ax1 = i->second.x - gap / 2, ay1 = i->second.y - gap / 2, ax2 = i->second.x + a.w + gap / 2, ay2 = i->second.y + a.h + gap / 2;
                const double bx1 = j->second.x - gap / 2, by1 = j->second.y - gap / 2, bx2 = j->second.x + b.w + gap / 2, by2 = j->second.y + b.h + gap / 2;
                const double ox = std::min(ax2, bx2) - std::max(ax1, bx1), oy = std::min(ay2, by2) - std::max(ay1, by1);
                if (ox <= 0 || oy <= 0)
                    continue;
                any = true;
                if (ox < oy) {
                    const double d = (ox / 2 + 0.5) * (((ax1 + ax2) < (bx1 + bx2)) ? -1 : 1);
                    i->second.x += d; j->second.x -= d;
                } else {
                    const double d = (oy / 2 + 0.5) * (((ay1 + ay2) < (by1 + by2)) ? -1 : 1);
                    i->second.y += d; j->second.y -= d;
                }
            }
        }
        for (auto& [s, p] : goals) {
            const CBox r = rectOf(s);
            p.x = std::clamp(p.x, mon->m_position.x + margin, std::max(mon->m_position.x + margin, mon->m_position.x + mon->m_size.x - r.w - margin));
            p.y = std::clamp(p.y, mon->m_position.y + margin, std::max(mon->m_position.y + margin, mon->m_position.y + mon->m_size.y - r.h - margin));
        }
        if (!any)
            break;
    }
}

// All visible widgets on `mon`, as (state -> goal top-left), starting from where they are.
static std::map<SState*, Vec2> currentGoals(CManager& m, const PHLMONITOR& mon) {
    std::map<SState*, Vec2> goals;
    for (auto& [k, sp] : m.states()) {
        if (!sp->widget || sp->dead)
            continue;
        const auto w = sp->window.lock();
        if (!widgetVisibleOn(w, mon))
            continue;
        const CBox r = m.widgetRectPublic(*sp);
        goals[sp.get()] = {sp->wMoving ? sp->wGoal.x : r.x, sp->wMoving ? sp->wGoal.y : r.y};
    }
    return goals;
}

void CManager::widgetResolve(SState* priority) {
    if (!priority)
        return;
    const auto w = priority->window.lock();
    const auto mon = w ? w->m_monitor.lock() : nullptr;
    if (!mon)
        return;
    auto goals = currentGoals(*this, mon);
    relax(goals, [&](SState* s) { return widgetRect(*s); }, mon);
    for (auto& [s, p] : goals) {
        const CBox r = widgetRect(*s);
        if (std::abs(p.x - r.x) > 0.5 || std::abs(p.y - r.y) > 0.5)
            widgetGoto(*s, p, true);
    }
}

// Two widgets trade places (their centres), then everything is relaxed so nothing overlaps.
void CManager::widgetSwap(SState& a, SState& b) {
    const auto wa = a.window.lock(), wb = b.window.lock();
    const auto mon = wa ? wa->m_monitor.lock() : nullptr;
    if (!wa || !wb || !mon)
        return;
    const CBox ra = widgetRect(a), rb = widgetRect(b);
    auto goals = currentGoals(*this, mon);
    goals[&a] = {rb.x + rb.w / 2 - ra.w / 2, rb.y + rb.h / 2 - ra.h / 2};
    goals[&b] = {ra.x + ra.w / 2 - rb.w / 2, ra.y + ra.h / 2 - rb.h / 2};
    relax(goals, [&](SState* s) { return widgetRect(*s); }, mon);
    const bool animate = !ov.active;
    for (auto& [s, p] : goals)
        widgetGoto(*s, p, animate);
}

// A widget moved by hand has been let go: on top of another one it takes that one's place and the other
// takes the place it came from; otherwise it stays where it was dropped unless that crowds a neighbour.
void CManager::widgetDrop(PHLWINDOW d) {
    auto* ds = find(d);
    const auto mon = d ? d->m_monitor.lock() : nullptr;
    if (!ds || !mon)
        return;

    const CBox        rd = widgetRect(*ds);
    const auto        p  = g_pInputManager->getMouseCoordsInternal();
    SState*           hit = nullptr;
    double            best = 0.0;
    for (auto& [k, sp] : m_states) {
        if (!sp->widget || sp.get() == ds || sp->dead)
            continue;
        const auto w = sp->window.lock();
        if (!widgetVisibleOn(w, mon))
            continue;
        const CBox ro = widgetRect(*sp);
        if (ro.containsPoint(Vector2D{p.x, p.y})) {
            hit = sp.get();
            break;
        }
        const CBox in = rd.intersection(ro);
        const double ov = (in.w * in.h) / std::max(1.0, std::min(rd.w * rd.h, ro.w * ro.h));
        if (ov > 0.35 && ov > best) {
            best = ov;
            hit  = sp.get();
        }
    }

    auto goals = currentGoals(*this, mon);
    if (hit) {
        const CBox rt = widgetRect(*hit);
        goals[ds]  = {rt.x + rt.w / 2 - rd.w / 2, rt.y + rt.h / 2 - rd.h / 2};
        // the other widget takes the place the dropped one came from
        goals[hit] = {ds->restTL.x + rd.w / 2 - rt.w / 2, ds->restTL.y + rd.h / 2 - rt.h / 2};
    }
    relax(goals, [&](SState* s) { return widgetRect(*s); }, mon);
    for (auto& [s, pos] : goals) {
        const CBox r = widgetRect(*s);
        if (std::abs(pos.x - r.x) > 0.5 || std::abs(pos.y - r.y) > 0.5)
            widgetGoto(*s, pos, true);
        else
            s->restTL = {r.x, r.y};
    }
}

// ---- decorations
//
// A widget shows only its content. It is drawn by preDrawWidgets without decorations (border,
// shadow, and any plugin decoration). Omarchy's titlebars also reserve space and take clicks, so the bar is told to
// hide through its own no_bar window effect, injected as a dynamic property. The injected property carries no rule
// mask, so Hyprland's rule re-evaluation never drops it, and nothing removes it but us: every way a window stops
// being a widget (leaving widget mode, the plugin unloading) must end in syncDecor,
// and a load scavenges what an earlier load left behind.

namespace {
    uint32_t noBarIdx() {
        return Desktop::Rule::windowEffects()->registerEffect("hyprbars:no_bar"); // an existing name returns its id
    }
}

void CManager::widgetDecor(SState& s, bool hide) {
    const auto w = s.window.lock();
    if (!w)
        return;
    const auto idx   = noBarIdx();
    auto&      props = w->m_ruleApplicator->m_otherProps.props;
    bool       changed = false;
    if (hide && !props.contains(idx)) {
        auto c    = makeUnique<Desktop::Rule::CWindowRuleApplicator::SCustomPropContainer>();
        c->idx    = idx;
        c->effect = "true";
        props[idx] = std::move(c);
        s.noBarInjected = true;
        changed = true;
    } else if (!hide && s.noBarInjected) {
        if (props.contains(idx) && props.at(idx)->propMask == Desktop::Rule::RULE_PROP_NONE)
            props.erase(idx); // ours; a property a rule has since claimed is left to the rule
        s.noBarInjected = false;
        changed = true;
    }
    if (changed)
        Event::bus()->m_events.window.updateRules.emit(w);
}

// The decorations of a window follow its state.
void CManager::syncDecor(SState& s) {
    widgetDecor(s, s.widget && !(g_config.widgetDecorations && g_config.widgetDecorations->value()));
}

// Rule re-evaluation (a config reload, a tag change) is a moment where a hide may have been lost or a release missed:
// make the property match the state again.
void CManager::widgetRules(PHLWINDOW w) {
    auto* s = find(w);
    if (!s || s->dead)
        return;
    const bool hide = s->widget && !(g_config.widgetDecorations && g_config.widgetDecorations->value());
    if (hide) {
        if (!w->m_ruleApplicator->m_otherProps.props.contains(noBarIdx())) {
            s->noBarInjected = false;
            widgetDecor(*s, true);
        }
    } else if (s->noBarInjected) {
        widgetDecor(*s, false);
    }
}

// Unloading: every window we hid gets its titlebar back, whatever state it was in.
void CManager::releaseDecor() {
    std::vector<PHLWINDOW> ws;
    for (auto& [k, s] : m_states)
        if (s->noBarInjected)
            if (const auto w = s->window.lock())
                ws.push_back(w);
    for (auto& w : ws)
        if (auto* s = find(w)) {
            s->widget = false;
            widgetDecor(*s, false);
        }
}

// Loading: a previous load that was unloaded without releasing (or that crashed) left its hide on windows nobody tracks any
// more. Ours is told apart from a rule's by having no rule mask; the lab covers it.
void CManager::scavengeDecor() {
    const auto idx = noBarIdx();
    std::vector<PHLWINDOW> stale;
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->m_ruleApplicator)
            continue;
        const auto& props = w->m_ruleApplicator->m_otherProps.props;
        if (const auto it = props.find(idx); it != props.end() && it->second && it->second->propMask == Desktop::Rule::RULE_PROP_NONE && it->second->effect == "true")
            stale.push_back(w);
    }
    for (auto& w : stale) {
        w->m_ruleApplicator->m_otherProps.props.erase(idx);
        Event::bus()->m_events.window.updateRules.emit(w);
    }
    if (!stale.empty())
        VDBG("scavenged the titlebar hide of %zu window(s) left by an earlier load\n", stale.size());
}

// Test driver: leaves a hide on a window that no state tracks, as an earlier load that did not release it would have.
void CManager::debugStale(PHLWINDOW w) {
    if (!w)
        return;
    auto c    = makeUnique<Desktop::Rule::CWindowRuleApplicator::SCustomPropContainer>();
    c->idx    = noBarIdx();
    c->effect = "true";
    w->m_ruleApplicator->m_otherProps.props[c->idx] = std::move(c);
    Event::bus()->m_events.window.updateRules.emit(w);
}

// Test driver: "[vitro] decor <title>|floating|widget|raised|noBar|injected|barTop" for every mapped window. barTop is the
// room the window's decorations reserve above it (a titlebar), the ground truth of whether a bar is there.
void CManager::debugDecor() {
    const auto idx = noBarIdx();
    for (const auto& w : Desktop::windowState()->windows()) {
        if (!w || !w->mapped())
            continue;
        const auto* s = find(w);
        const bool  noBar = w->m_ruleApplicator->m_otherProps.props.contains(idx);
        fprintf(stderr, "[vitro] decor %s|%d|%d|%d|%d|%d|%.0f\n", w->metadata().title().c_str(), w->isFloating(), s && s->widget, s && s->raised, noBar, s && s->noBarInjected,
                w->getFullWindowReservedArea().topLeft.y);
    }
    fflush(stderr);
}

void CManager::drawWidgetFx(Render::CRenderContext& ctx, int kind, const CBox& box, double round, double a) {
    if (box.w < 1 || box.h < 1 || a <= 0.001)
        return;
    const double S = ctx.m_data.pMonitor->m_scale;
    if (kind == 0) {
        // A soft shadow from stacked translucent rounded rects, wider as they get fainter; Hyprland's own
        // shadow renderer is tied to its shadow decoration settings.
        CBox wide = box;
        wide.expand(40 * S);
        Render::GL::g_pHyprOpenGL->scissor(ctx, wide);
        const int layers = 9;
        for (int i = layers; i >= 1; --i) {
            CBox l = box;
            l.expand(i * 3.2 * S);
            l.y += 5 * S;
            const double la = a * 0.075 * (1.0 - (i - 1.0) / layers);
            Render::GL::g_pHyprOpenGL->renderRect(ctx, l, CHyprColor(0.0, 0.01, 0.05, la), {.round = (int)(round + i * 3.2 * S)});
        }
    } else {
        Render::GL::g_pHyprOpenGL->scissor(ctx, box);
        Render::GL::g_pHyprOpenGL->renderRect(ctx, box, CHyprColor(0.05, 0.09, 0.2, a), {.round = (int)round});
    }
}

// ---------------------------------------------------------------------------------------------
// Widget lifecycle
//
// A widget is a real window that has been made small, floating and pinned. Hyprland would draw it above
// every normal window; instead it is drawn by preDrawWidgets at the start of the window pass (below
// everything, above the wallpaper and bottom layers) and the normal draw is swallowed by the
// transformer. It stays at its true geometry and unscaled, so input is exact. Pointer focus goes to it
// only where no normal window covers the pointer (widgetCover toggles no_focus).

void CManager::drawWidgetBtn(Render::CRenderContext& ctx, const CBox& box, int hover, bool pinned, double a) {
    if (box.w < 1 || box.h < 1 || a <= 0.003)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;
    auto tex = uiWidgetLiftBtn(mon->m_scale, hover, pinned);
    if (!tex)
        return;
    CBox sc = box;
    sc.expand(2 * mon->m_scale);
    Render::GL::g_pHyprOpenGL->scissor(ctx, sc);
    Render::GL::g_pHyprOpenGL->renderTexture(ctx, tex, box, {.a = (float)a});
}

void CManager::toggleWidgetPin(PHLWINDOW w) {
    auto* s = find(w);
    if (!s || !s->widget || !w)
        return;
    const bool nowPinned = !widgetIsPinned(w);
    (void)Config::Actions::pinWindow(nowPinned ? Config::Actions::TOGGLE_ACTION_ENABLE : Config::Actions::TOGGLE_ACTION_DISABLE, w);
    s->wasPinned = widgetIsPinned(w);
    if (s->wBtnBox.w > 1 && s->wBtnBox.h > 1)
        g_pHyprRenderer->damageBox(CBox{s->wBtnBox}.expand(12));
    if (Animation::mgr())
        Animation::mgr()->requestTick();
}

void CManager::toggleWindowPin(PHLWINDOW w) {
    if (!w || w->isHidden() || !w->mapped())
        return;
    const bool nowPinned = !widgetIsPinned(w);
    if (nowPinned && !w->isFloating()) {
        const CBox curBox = w->layoutTarget() ? w->layoutTarget()->position() : w->logicalBox().value_or(w->getFullWindowBoundingBox());
        (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, w);
        (void)Config::Actions::resize(Vector2D{curBox.w, curBox.h}, false, w);
        (void)Config::Actions::move(Vector2D{curBox.x, curBox.y}, false, w);
    }
    (void)Config::Actions::pinWindow(nowPinned ? Config::Actions::TOGGLE_ACTION_ENABLE : Config::Actions::TOGGLE_ACTION_DISABLE, w);
    if (auto* s = find(w)) {
        s->wasPinned = widgetIsPinned(w);
        if (s->widget && s->wBtnBox.w > 1 && s->wBtnBox.h > 1)
            g_pHyprRenderer->damageBox(CBox{s->wBtnBox}.expand(12));
    }
    if (ov.active) {
        ovLayout();
        if (const auto mon = ov.mon.lock()) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
    if (sw.active) {
        m_swRows.erase(w.get());
        if (const auto mon = sw.mon.lock()) {
            int       ws     = 0;
            const int origin = swOriginOf(w, mon, &ws);
            if (auto* st = find(w))
                st->swOrigin = origin;
            for (auto& it : sw.items) {
                if (it.key == w.get()) {
                    it.origin = origin;
                    it.ws     = ws;
                }
            }
        }
        swDamage();
    }
    if (Animation::mgr())
        Animation::mgr()->requestTick();
}

void CManager::toggleWindowDesktop(PHLWINDOW w) {
    if (!w || w->isHidden() || !w->mapped() || Fullscreen::controller()->isFullscreen(w))
        return;
    auto* s = find(w);
    if (s && s->widget) {
        unWidget(w);
    } else {
        if (s && s->boxed)
            unminimize(w, true);
        if (s && s->parked)
            unpark(w);
        const CBox curBox = w->layoutTarget() ? w->layoutTarget()->position() : w->logicalBox().value_or(w->getFullWindowBoundingBox());
        makeWidget(w, std::nullopt, !ov.active && !sw.active, curBox);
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
            if (next)
                Desktop::focusState()->fullWindowFocus(next, Desktop::FOCUS_REASON_CLICK);
        }
    }
    if (ov.active) {
        ovLayout();
        if (const auto mon = ov.mon.lock()) {
            g_pHyprRenderer->damageMonitor(mon);
            mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
        }
    }
    if (sw.active) {
        m_swRows.erase(w.get());
        if (const auto mon = sw.mon.lock()) {
            int       ws     = 0;
            const int origin = swOriginOf(w, mon, &ws);
            if (auto* st = find(w))
                st->swOrigin = origin;
            for (auto& it : sw.items) {
                if (it.key == w.get()) {
                    it.origin = origin;
                    it.ws     = ws;
                }
            }
        }
        swDamage();
    }
    if (Animation::mgr())
        Animation::mgr()->requestTick();
}

void CManager::widgetGripStart(PHLWINDOW w, Vec2 pos) {
    auto* s = find(w);
    if (!s || !s->widget || !w)
        return;
    const CBox r = widgetRect(*s);
    m_gripWidget = w.get();
    m_gripOff    = {pos.x - r.x, pos.y - r.y};
    s->wMoving   = false;
    s->wHover    = true;
    s->wBtnHover = 1;
    s->wBtnValid = true;
    s->wBtnA.v = s->wBtnA.to = 1.0;
    s->wBtnA.running         = false;
    if (Animation::mgr())
        Animation::mgr()->requestTick();
}

void CManager::widgetGripMove(Vec2 pos) {
    if (!m_gripWidget)
        return;
    auto* s = findByKey(m_gripWidget);
    const auto w = s ? s->window.lock() : nullptr;
    const auto mon = w ? w->m_monitor.lock() : nullptr;
    if (!s || !s->widget || !w || !mon) {
        m_gripWidget = nullptr;
        return;
    }
    const CBox oldR   = widgetRect(*s);
    const CBox oldBtn = s->wBtnBox;
    const CBox wa     = swu::workArea(mon);
    const double minX = wa.x + 4.0, maxX = std::max(minX, wa.x + wa.w - oldR.w - 4.0);
    const double minY = wa.y + 4.0, maxY = std::max(minY, wa.y + wa.h - oldR.h - 4.0);
    const double nx   = std::clamp(pos.x - m_gripOff.x, minX, maxX);
    const double ny   = std::clamp(pos.y - m_gripOff.y, minY, maxY);

    placeNow(w, nx, ny);
    s->restTL      = {nx, ny};
    s->wBtnBox     = widgetBtnRectForSide(CBox{nx, ny, oldR.w, oldR.h}, mon, s->wBtnSide);
    s->wBtnValid   = true;
    s->wBtnHover   = 1;
    s->wHover      = true;
    s->wHoverUntil = Clock::now() + std::chrono::milliseconds((int)WBTN_GRACE_MS);

    g_pHyprRenderer->damageBox(CBox{oldR}.expand(70));
    g_pHyprRenderer->damageBox(CBox{nx, ny, oldR.w, oldR.h}.expand(70));
    if (oldBtn.w > 1 && oldBtn.h > 1)
        g_pHyprRenderer->damageBox(CBox{oldBtn}.expand(12));
    if (s->wBtnBox.w > 1 && s->wBtnBox.h > 1)
        g_pHyprRenderer->damageBox(CBox{s->wBtnBox}.expand(12));
    mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

void CManager::widgetGripEnd() {
    if (!m_gripWidget)
        return;
    const auto key = m_gripWidget;
    m_gripWidget   = nullptr;
    if (auto* s = findByKey(key); s && s->widget) {
        const CBox r = widgetRect(*s);
        s->restTL    = {r.x, r.y};
        if (s->widgetKeep)
            s->widgetPrev = r;
        s->wHoverUntil = Clock::now() + std::chrono::milliseconds((int)WBTN_GRACE_MS);
        if (s->wBtnBox.w > 1 && s->wBtnBox.h > 1)
            g_pHyprRenderer->damageBox(CBox{s->wBtnBox}.expand(12));
    }
}

void CManager::makeWidget(PHLWINDOW w, std::optional<Vec2> where, bool animate, std::optional<CBox> keepBox) {
    if (!w || w->isHidden() || !w->mapped() || Fullscreen::controller()->isFullscreen(w))
        return;
    const auto mon = w->m_monitor.lock();
    if (!mon)
        return;

    auto& s = ensure(w);
    if (s.widget)
        return;

    // a widget is not displaced
    s.parked = false;
    s.floatedByPark = false;

    const CBox curBox  = w->layoutTarget() ? w->layoutTarget()->position() : w->logicalBox().value_or(w->getFullWindowBoundingBox());
    const CBox origBox = keepBox.value_or(curBox);
    s.wasFloating      = w->isFloating();
    s.wasPinned        = widgetIsPinned(w);
    s.widgetKeep       = keepBox.has_value();
    s.widgetPrev       = origBox;
    s.prevWs           = w->m_workspace;

    if (!w->isFloating())
        (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_ENABLE, w);

    double tw = origBox.w, th = origBox.h;
    Vec2   topLeft{origBox.x, origBox.y};
    if (keepBox) {
        tw        = std::clamp(origBox.w, 120.0, mon->m_size.x);
        th        = std::clamp(origBox.h, 80.0, mon->m_size.y);
        topLeft.x = std::clamp(origBox.x, mon->m_position.x, std::max(mon->m_position.x, mon->m_position.x + mon->m_size.x - tw));
        topLeft.y = std::clamp(origBox.y, mon->m_position.y, std::max(mon->m_position.y, mon->m_position.y + mon->m_size.y - th));
    } else {
        tw = std::clamp(origBox.w * 0.42, 300.0, 560.0);
        th = std::min(origBox.h * (tw / std::max(1.0, origBox.w)), mon->m_size.y * 0.42);
        int count = 0;
        for (auto& [k, o] : m_states)
            if (o->widget && widgetVisibleOn(o->window.lock(), mon))
                ++count;
        Vec2 centre = where.value_or(Vec2{mon->m_position.x + mon->m_size.x - tw / 2 - 28 - (count % 3) * (tw + 24), mon->m_position.y + mon->m_size.y - th / 2 - 28 - (count / 3) * (th + 24)});
        centre.x    = std::clamp(centre.x, mon->m_position.x + tw / 2 + 8, mon->m_position.x + mon->m_size.x - tw / 2 - 8);
        centre.y    = std::clamp(centre.y, mon->m_position.y + th / 2 + 8, mon->m_position.y + mon->m_size.y - th / 2 - 8);
        topLeft     = {centre.x - tw / 2, centre.y - th / 2};
    }

    (void)Config::Actions::resize(Vector2D{tw, th}, false, w);
    (void)Config::Actions::move(Vector2D{topLeft.x, topLeft.y}, false, w);

    // Pinned windows remain pinned across all workspaces; unpinned windows stay on their current workspace.

    s.widget      = true;
    s.riseA       = {};
    s.wBtnA       = {};
    s.wHover      = false;
    s.wBtnHover   = 0;
    s.wBtnValid   = false;
    s.wHoverUntil = {};
    s.restTL      = topLeft;

    syncDecor(s);

    // pushed back into the desktop: from where the window was, sinking into place
    if (animate && animationsOn()) {
        s.morphFrom  = {curBox.x + curBox.w / 2, curBox.y + curBox.h / 2};
        s.morphScale = keepBox ? 1.0 : std::max(1.0, curBox.w / std::max(1.0, tw));
        s.morphDip   = keepBox ? -70 : -90;
        s.morph.v    = 0;
        s.morph.set(1.0, durationMs() * slowmo(), false);
        s.morphing = s.morph.running;
    }

    kick(s);
    g_pHyprRenderer->damageBox(CBox{curBox}.expand(80));
    g_pHyprRenderer->damageBox(CBox{topLeft.x, topLeft.y, tw, th}.expand(80));
}

void CManager::unWidget(PHLWINDOW w) {
    auto* s = find(w);
    if (!s || !s->widget)
        return;

    if (m_gripWidget == w.get())
        m_gripWidget = nullptr;
    if (desk.active)
        deskClose(w, false);

    const CBox cur     = widgetRect(*s);
    const CBox prevBtn = s->wBtnBox;
    const bool wasKeep = s->widgetKeep;
    s->widget          = false;
    s->widgetKeep      = false;
    s->raised          = false;
    s->raisedLeaving   = false;
    s->raisedA         = {};
    s->coverBlocked    = false;
    s->wMoving         = false;
    s->wHover          = false;
    s->wBtnHover       = 0;
    s->wBtnValid       = false;
    s->wBtnA           = {};
    s->wHoverUntil     = {};
    syncInputBlock(*s);
    syncDecor(*s);

    if (s->wasFloating || widgetIsPinned(w)) {
        if (!wasKeep && s->wasFloating) {
            (void)Config::Actions::resize(Vector2D{s->widgetPrev.w, s->widgetPrev.h}, false, w);
            (void)Config::Actions::move(Vector2D{s->widgetPrev.x, s->widgetPrev.y}, false, w);
        }
    } else {
        (void)Config::Actions::floatWindow(Config::Actions::TOGGLE_ACTION_DISABLE, w);
    }

    // back on the workspace being looked at (if not pinned)
    if (!widgetIsPinned(w))
        if (const auto mon = w->m_monitor.lock(); mon && mon->m_activeWorkspace && w->m_workspace != mon->m_activeWorkspace)
            (void)Config::Actions::moveToWorkspace(mon->m_activeWorkspace, true, w);

    if (w->isFloating())
        (void)Config::Actions::alterZOrder("top", w);

    // rising out of the desktop: from the widget's place and size, growing to the window's
    if (s->wasFloating && animationsOn() && !ov.active) {
        const CBox dst = wasKeep ? cur : s->widgetPrev;
        s->morphFrom   = {cur.x + cur.w / 2, cur.y + cur.h / 2};
        s->morphScale  = wasKeep ? 0.96 : std::clamp(cur.w / std::max(1.0, dst.w), 0.2, 1.0);
        s->morphDip    = 60;
        s->morph.v     = 0;
        s->morph.set(1.0, durationMs() * slowmo(), false);
        s->morphing = s->morph.running;
    }

    kick(*s);
    g_pHyprRenderer->damageBox(CBox{cur}.expand(80));
    if (prevBtn.w > 1 && prevBtn.h > 1)
        g_pHyprRenderer->damageBox(CBox{prevBtn}.expand(12));
}

void CManager::toggleWidget(PHLWINDOW w) {
    if (!w)
        return;
    if (auto* s = find(w); s && s->widget)
        unWidget(w);
    else {
        makeWidget(w);
        if (auto* n = find(w); n && n->widget)
            widgetResolve(n);
    }
    if (ov.active)
        ovRefresh();
}

bool CManager::swallowsNormalDraw(const SState& s) const {
    if (s.swDraw)
        return true; // drawn by the switcher, above everything, through its own transformer
    if (m_preDrawing || m_preWidgetXform)
        return false;
    // Desktop widgets always render in preDrawWidgets (below normal windows) — including during Overview and sink morph —
    // unless picked in Overview or momentarily lifted in front (raised).
    if (s.widget && !s.ovPicked && !(s.raised && !s.raisedLeaving))
        return true;
    return s.raised && !s.morphing && ov.p.v <= 0.0;
}

// Pointer focus & external lift-button hover for widgets: the widget gets focus where nothing normal is above the pointer,
// and hovering an exposed widget (or moving across the short bridge onto its external Lift pill) keeps the pill visible.
void CManager::widgetCover(Vec2 pos) {
    const auto now = Clock::now();
    // Pure read-only check: never toggle no_focus just to probe hit-testing (setProp re-runs dynamic window rules and can drop focus).
    auto normalAt = [&](Vec2 p, const PHLMONITOR& mon) -> bool {
        if (!mon)
            return false;
        for (const auto& o : Desktop::windowState()->windows()) {
            if (!o || !o->mapped() || o->isHidden() || o->m_monitor.lock() != mon)
                continue;
            const bool pinned = widgetIsPinned(o);
            if (!pinned && (!o->m_workspace || !o->m_workspace->visible()))
                continue;
            if (const auto* os = find(o); os && (os->widget || os->boxed || os->deskItem || os->dead || os->userActive()))
                continue;
            if (o->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS).containsPoint(Vector2D{p.x, p.y}))
                return true;
        }
        return false;
    };

    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        if (!s.widget || s.raised)
            continue;
        const auto w   = s.window.lock();
        const auto mon = w ? w->m_monitor.lock() : nullptr;
        if (!w || !mon)
            continue;

        const bool visible = widgetVisibleOn(w, mon);
        bool       blocked = false, inside = false;
        if (!visible) {
            // Never keep no_focus=true on off-workspace widgets: otherwise switching back to their workspace drops focus.
            blocked = false;
        } else if (ov.active || sw.shown) {
            blocked = true;
        } else {
            const CBox box = w->getWindowBoxUnified(Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS);
            inside         = box.containsPoint(Vector2D{pos.x, pos.y});
            if (inside)
                blocked = normalAt(pos, mon);
        }
        if (blocked != s.coverBlocked || (blocked && !s.inputBlocked)) {
            s.coverBlocked = blocked;
            syncInputBlock(s);
        }

        const bool hoverBody   = visible && !ov.active && !sw.shown && inside && !blocked;
        int        hoverPart   = 0;
        bool       hoverBridge = false;

        if (visible && !ov.active && !sw.shown && !s.morphing) {
            const CBox r = widgetRect(s);
            // Recompute placement when entering hover (or keep existing side stable while the button is showing)
            if (!s.wBtnValid || s.wBtnA.v <= 0.05) {
                int side = 0;
                s.wBtnBox   = computeWidgetBtn(r, mon, side, [&](Vec2 cp) { return normalAt(cp, mon); });
                s.wBtnSide  = side;
            } else {
                s.wBtnBox = widgetBtnRectForSide(r, mon, s.wBtnSide);
            }

            if (s.wBtnValid && (s.wBtnA.v > 0.05 || s.wHover)) {
                const bool onBtn    = s.wBtnBox.containsPoint(Vector2D{pos.x, pos.y});
                const bool onBridge = !onBtn && widgetBtnBridge(s.wBtnBox, s.wBtnSide).containsPoint(Vector2D{pos.x, pos.y});
                if ((onBtn || onBridge) && !normalAt(pos, mon)) {
                    if (onBtn)
                        hoverPart = widgetBtnPart(s.wBtnBox, pos.x);
                    hoverBridge = onBridge;
                }
            }
            if (hoverBody)
                s.wBtnValid = true;
        } else {
            s.wBtnValid = false;
        }

        const bool hover = hoverBody || hoverPart != 0 || hoverBridge;
        if (hoverBody || hoverPart != 0)
            s.wHoverUntil = now + std::chrono::milliseconds((int)WBTN_GRACE_MS);

        if (hover != s.wHover || hoverPart != s.wBtnHover) {
            s.wHover    = hover;
            s.wBtnHover = hoverPart;
            if (s.wBtnBox.w > 1 && s.wBtnBox.h > 1)
                g_pHyprRenderer->damageBox(CBox{s.wBtnBox}.expand(10));
            if (Animation::mgr())
                Animation::mgr()->requestTick();
        }
    }
}

PHLWINDOW CManager::widgetBtnHitAt(Vec2 pos, int* partOut) const {
    if (ov.active || sw.shown)
        return nullptr;
    for (auto& [k, sp] : m_states) {
        const auto& s = *sp;
        if (!s.widget || s.dead || s.morphing || s.raised || !s.wBtnValid || s.wBtnA.v <= 0.15)
            continue;
        const auto w   = s.window.lock();
        const auto mon = w ? w->m_monitor.lock() : nullptr;
        if (!widgetVisibleOn(w, mon))
            continue;
        if (s.wBtnBox.containsPoint(Vector2D{pos.x, pos.y})) {
            if (partOut)
                *partOut = widgetBtnPart(s.wBtnBox, pos.x);
            return w;
        }
    }
    return nullptr;
}

void CManager::preDrawWidgets(Render::CRenderContext& ctx) {
    if (m_states.empty())
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;

    // RENDER_PRE_WINDOWS also fires for fading special workspaces (after the main workspace's windows): draw widgets once per frame.
    if (m_preWidgetsFrame[mon.get()] == m_frameNo)
        return;
    m_preWidgetsFrame[mon.get()] = m_frameNo;

    const double depth     = std::clamp(cfgF(g_config.widgetDepth, 1.0), 0.0, 1.0);
    const bool   decorated = g_config.widgetDecorations && g_config.widgetDecorations->value();

    for (auto& [k, sp] : m_states) {
        auto& s = *sp;
        // Skip picked Overview widgets (drawn on top), active raised widgets (drawn by drawRaised),
        // and widgets currently active in Switcher (except non-selected ones while Switcher is leaving, so they never pop).
        if (!s.widget || s.dead || s.ovPicked || (s.raised && !s.raisedLeaving))
            continue;
        if (s.swDraw && (!sw.leaving || k == sw.selKey))
            continue;
        const auto w = s.window.lock();
        if (!w || !w->mapped() || w->isHidden() || w->m_monitor.lock() != mon || !g_pHyprRenderer->shouldRenderWindow(w, mon))
            continue;

        const bool useXform = (ov.p.v > 0.0 && s.ovItem) || s.morphing;
        if (useXform) {
            // Draw with CVitroTransformer active (Overview 3D pose or sink morph) strictly on the desktop pass below normal windows.
            m_preDrawing     = false;
            m_preWidgetXform = true;
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CPrePhaseElement>(true));
            g_pHyprRenderer->renderWindow(ctx, w, mon, w->presentation().renderPresentation(), Time::steadyNow(), decorated, Render::RENDER_PASS_ALL);
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CPrePhaseElement>(false));
            m_preWidgetXform = false;
            continue;
        }

        if (ov.p.v > 0.0)
            continue;

        m_preDrawing = true;
        const CBox r  = widgetRect(s);
        CBox       px = r;
        px.x -= mon->m_position.x;
        px.y -= mon->m_position.y;
        double wsAlpha = 1.0;
        if (!widgetIsPinned(w) && w->m_workspace) {
            const auto off = w->m_workspace->m_renderOffset->value();
            px.x += off.x;
            px.y += off.y;
            wsAlpha = std::clamp((double)w->m_workspace->m_alpha->value(), 0.0, 1.0);
        }
        px.scale(mon->m_scale);
        const double round = w->presentation().rounding() * mon->m_scale;
        const double rise  = s.raisedLeaving ? std::max(s.riseA.v, s.raisedA.v) : s.riseA.v;

        const double fog = 0.30, shade = 0.55 + 0.45 * rise;
        if (depth > 0 && wsAlpha > 0.003)
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CWidgetFxElement>(0, px, round, depth * shade * wsAlpha));
        g_pHyprRenderer->renderWindow(ctx, w, mon, w->presentation().renderPresentation(), Time::steadyNow(), decorated, Render::RENDER_PASS_ALL);
        if (depth > 0 && wsAlpha > 0.003)
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CWidgetFxElement>(1, px, round, fog * depth * (1.0 - rise) * wsAlpha));

        if (!s.raised && s.wBtnValid && s.wBtnA.v > 0.005 && s.wBtnBox.w > 1 && s.wBtnBox.h > 1 && wsAlpha > 0.5) {
            CBox bpx = s.wBtnBox;
            bpx.x -= mon->m_position.x;
            bpx.y -= mon->m_position.y;
            bpx.scale(mon->m_scale);
            Render::IHyprRenderer::addPassElement(ctx, makeUnique<CWidgetBtnElement>(bpx, s.wBtnHover, widgetIsPinned(w), s.wBtnA.v));
        }
        m_preDrawing = false;
    }
}

// Prints "[vitro] item <title>|<ws>|<cx>|<cy>|<widget>" for every overview item, for the lab scenarios.
void CManager::debugItems() {
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s)
            continue;
        const auto w = s->window.lock();
        if (!w)
            continue;
        const Quad q = quadGlobal(*s, w);
        fprintf(stderr, "[vitro] item %s|%d|%.0f|%.0f|%d\n", w->metadata().title().c_str(), s->ovGroup, (q.minX + q.maxX) / 2, (q.minY + q.maxY) / 2, s->widget ? 1 : 0);
    }
    fflush(stderr);
}

void vitro::addOverlay(Render::CRenderContext& ctx, bool backdrop) {
    if (!g_manager || !g_manager->overlayNeeded())
        return;
    Render::IHyprRenderer::addPassElement(ctx, makeUnique<COverlayElement>(backdrop));
}


// Where a window being dragged in the overview would go: onto a card, which moves it to that workspace. A card counts from
// a margin outside its grid; anywhere else is the backdrop, and a drop there does nothing.
void CManager::ovDropTarget(Vec2 pos) {
    ov.dropValid  = false;
    ov.dropStrip  = false;
    const auto* ds = findByKey(ov.drag);
    if (ov.hasStrip && ds && !ds->widget) {
        if (pos.x >= ov.strip.x - 6.0 && pos.x <= ov.strip.x + ov.strip.w + 6.0 &&
            pos.y >= ov.strip.y - 6.0 && pos.y <= ov.strip.y + ov.strip.h + 6.0) {
            ov.dropStrip = true;
            return;
        }
    }
    double bestD2 = 1e30;
    for (const auto& c : ov.cards) {
        const double mx = std::min(10.0, c.region.w * 0.06);
        const double my = std::min(4.0, c.region.h * 0.05);
        if (pos.x >= c.region.x - mx && pos.x <= c.region.x + c.region.w + mx && pos.y >= c.region.y - my && pos.y <= c.region.y + c.region.h + my) {
            const double dx = pos.x - (c.region.x + c.region.w * 0.5);
            const double dy = pos.y - (c.region.y + c.region.h * 0.5);
            const double d2 = dx * dx + dy * dy;
            if (d2 < bestD2) {
                bestD2       = d2;
                ov.dropWs    = c.ws;
                ov.dropValid = true;
            }
        }
    }
}

// A window let go in the overview. On the Desktop Bar it anchors to the desktop; on a card it moves to that workspace
// (or lifts a desktop widget back onto the current workspace); anywhere else on the backdrop, nothing happens.
void CManager::ovDrop(SState& s, Vec2 pos) {
    const auto w = s.window.lock();
    if (!w || ov.cards.empty())
        return;
    ovDropTarget(pos);
    const bool onStrip = ov.dropStrip;
    const bool onCard  = ov.dropValid;
    const int  ws      = ov.dropWs;
    ov.dropStrip       = false;
    ov.dropValid       = false;
    if (onStrip && !s.widget) {
        toggleWindowDesktop(w);
        return;
    }
    if (onCard) {
        if (s.widget && ws == ov.curWs) {
            unWidget(w);
            return;
        }
        if (wsNum(w->m_workspace) != ws)
            (void)Config::Actions::moveToWorkspace(std::to_string(ws), true, w);
    }
}
