// Keeping the glass view's buffers between uses, and rendering its labels before the first frame.
//
// Measured with the stack sampler (VITRO_SAMPLE=1) on the M2: nearly every slow frame of a swipe was inside a DRM ioctl
// called from CGLFramebuffer::internalAlloc, i.e. a work buffer or a snapshot being (re)allocated. Hyprland's work-buffer
// pool resizes whichever idle buffer it hands out, so a frame that asks for a few different sizes reallocates several of
// them; the snapshot buffers were freed with the view and allocated again at the next swipe.
#include "vitro.hpp"
#include "prof.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>

#include <algorithm>

using namespace vitro;

namespace {
    constexpr int SWEEP_MS = 5000;
}

SP<Render::IFramebuffer> CManager::takeSnapFb(int w, int h) {
    for (auto it = m_snapSpare.begin(); it != m_snapSpare.end(); ++it) {
        if (it->fb && it->fb->isAllocated() && (int)it->fb->m_size.x == w && (int)it->fb->m_size.y == h) {
            auto fb = it->fb;
            m_snapSpare.erase(it);
            return fb;
        }
    }
    return nullptr;
}

void CManager::parkSnap(SP<Render::IFramebuffer> fb) {
    if (!fb || !fb->isAllocated())
        return;
    m_snapSpare.push_back({std::move(fb), Clock::now()});
}

void CManager::forgetSnap(void* key) {
    m_snapCache.erase(key);
}

// An output buffer of exactly this size that nothing holds.
SP<Render::IFramebuffer> CManager::takeOutFb(int w, int h) {
    auto& list = m_outPool[{w, h}];
    for (auto& b : list) {
        if (b.fb.strongRef() == 1) { // nothing holds it: the compositor is done with what a window drew into it
            b.frame = m_frameNo;
            b.used  = Clock::now();
            return b.fb;
        }
    }
    auto fb = g_pHyprRenderer->createFB("vitro-out");
    if (!fb || !fb->alloc(w, h))
        return nullptr;
    if (static const bool TRACE = getenv("VITRO_TRACE") != nullptr; TRACE) {
        char line[200];
        std::string refs;
        for (auto& b : list)
            refs += std::to_string(b.fb.strongRef()) + (b.frame == m_frameNo ? "* " : " ");
        snprintf(line, sizeof line, "[vitro-trace] new out buffer %dx%d (frame %lu, existing refs: %s)\n", w, h, (unsigned long)m_frameNo, refs.c_str());
        prof::writeLine(line);
    }
    list.push_back({fb, m_frameNo, Clock::now()});
    return fb;
}

// Persistent 1x1 transparent framebuffer for swallowed window draws: avoids grabbing and shrinking a shared Hyprland
// work buffer (and re-clearing it) on every swallowed window every frame.
SP<Render::IFramebuffer> CManager::takeEmptyFb(Render::CRenderContext& ctx) {
    if (m_emptyFb && m_emptyFb->isAllocated() && m_emptyFb->getTexture())
        return m_emptyFb;
    auto fb = g_pHyprRenderer->createFB("vitro-empty");
    if (!fb || !fb->alloc(1, 1))
        return nullptr;
    auto&         rd2 = ctx.m_data;
    const CRegion od  = rd2.damage.copy();
    const auto    op  = rd2.projectionType;
    const auto    ofb = rd2.fbSize;
    {
        auto guard = g_pHyprRenderer->bindTempFB(ctx, fb);
        rd2.damage = CRegion{0.0, 0.0, 1.0, 1.0};
        rd2.fbSize = Vector2D{1, 1};
        g_pHyprRenderer->setProjectionType(ctx, Render::RPT_EXPORT);
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    }
    rd2.damage = od;
    rd2.fbSize = ofb;
    g_pHyprRenderer->setProjectionType(ctx, op);
    m_emptyFb = fb;
    return m_emptyFb;
}

// Frees what has been idle for `keep_warm` seconds (everything with `all`).
void CManager::warmSweep(bool all) {
    const auto now  = Clock::now();
    const auto keep = std::chrono::seconds(std::max<long>(0, g_config.keepWarm ? g_config.keepWarm->value() : 0));
    for (auto it = m_outPool.begin(); it != m_outPool.end();) {
        std::erase_if(it->second, [&](const SOutBuf& b) { return all || (b.fb.strongRef() == 1 && now - b.used > keep); });
        it = it->second.empty() ? m_outPool.erase(it) : std::next(it);
    }
    std::erase_if(m_snapSpare, [&](const SSnapSpare& sp) { return all || now - sp.since > keep; });
    std::erase_if(m_snapCache, [&](const auto& kv) { return all || now - kv.second.since > keep; });
    if (all)
        m_emptyFb.reset();
}

// The view closed: a slow timer frees the buffers when they have been idle for long enough, and stops itself when none is left.
void CManager::warmArm() {
    if ((g_config.keepWarm ? g_config.keepWarm->value() : 0) <= 0 || !g_pEventLoopManager) {
        warmShutdown();
        return;
    }
    if (m_warmTimer)
        return;
    m_warmTimer = makeShared<CEventLoopTimer>(
        std::chrono::milliseconds(SWEEP_MS),
        [this](SP<CEventLoopTimer> self, void*) {
            if (g_manager.get() != this)
                return; // the plugin was unloaded under the timer
            if (!ov.active && !sw.active && !sw.visual)
                warmSweep(false);
            if (m_warmTimer != self)
                return;
            if (m_outPool.empty() && m_snapSpare.empty() && m_snapCache.empty())
                warmShutdown();
            else
                self->updateTimeout(std::chrono::milliseconds(SWEEP_MS));
        },
        nullptr);
    g_pEventLoopManager->addTimer(m_warmTimer);
}

void CManager::warmShutdown() {
    if (m_warmTimer) {
        m_warmTimer->cancel();
        if (g_pEventLoopManager)
            g_pEventLoopManager->removeTimer(m_warmTimer);
        m_warmTimer.reset();
    }
    warmSweep(true);
    m_dragRamps.fill(nullptr);
}

// The strings drawOverlay will ask text() for, so Pango and the first glyph uploads happen outside the opening frames
// (the first view after a login spent 12 ms of its second frame in them).
void CManager::ovWarmText() {
    const auto mon = ov.mon.lock();
    if (!mon)
        return;
    const double S = mon->m_scale;
    for (const auto& l : ov.labels) {
        const bool cur = l.ws == ov.curWs;
        text(cur ? "Workspace " + std::to_string(l.ws) : std::to_string(l.ws), (int)((cur ? 17 : 26) * S), true);
    }
    for (auto* key : ov.items) {
        const auto* s = findByKey(key);
        const auto  w = s ? s->window.lock() : nullptr;
        if (!w || !(s->ovGroup == ov.curWs || s->widget))
            continue;
        std::string title = w->metadata().title();
        if (title.empty())
            title = w->metadata().appID();
        if (title.size() > 42)
            title = title.substr(0, 40) + "...";
        text(title, (int)(13 * S), false);
    }
}
