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
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>

#include <algorithm>
#include <climits>

using namespace vitro;

namespace {
    constexpr int SWEEP_MS = 5000;
}

SP<Render::IFramebuffer> CManager::takeSnapFb(int w, int h, DRMFormat format) {
    const DRMFormat fmt = alphaFormatFor(format);
    for (auto it = m_snapSpare.begin(); it != m_snapSpare.end(); ++it) {
        if (it->fb && it->fb->isAllocated() && (int)it->fb->m_size.x == w && (int)it->fb->m_size.y == h && it->fb->m_drmFormat == fmt) {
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

// An output buffer that fits (reqW, reqH) in `format` and nothing holds.
// Keyed by (w, h, format) so SDR (ARGB8888) and HDR (FP16 / 10-bit) FBOs are never mixed across
// monitors or mode switches, and always tagged with `desc` so Hyprland passes HDR through losslessly.
SP<Render::IFramebuffer> CManager::takeOutFb(int reqW, int reqH, DRMFormat format, NColorManagement::PImageDescription desc, int* gotW, int* gotH) {
    const DRMFormat fmt   = alphaFormatFor(format);
    auto&           exact = m_outPool[{reqW, reqH, fmt}];
    for (auto& b : exact) {
        if (b.frame != m_frameNo && b.fb.strongRef() == 1) {
            b.frame = m_frameNo;
            b.used  = Clock::now();
            b.fb->setImageDescription(desc);
            if (gotW) *gotW = reqW;
            if (gotH) *gotH = reqH;
            return b.fb;
        }
    }
    const int64_t reqArea = (int64_t)reqW * reqH;
    // Adjacent ladder steps are ~1.6x in area; allow 2.25x so shrinking/growing windows reuse idle FBOs
    // instead of paying multi-ms DRM ioctl allocations mid-animation.
    const int64_t maxArea = reqArea * 2 + reqArea / 4;
    SOutBuf*      best    = nullptr;
    int           bestW = 0, bestH = 0;
    int64_t       bestArea = INT64_MAX;
    for (auto& [key, list] : m_outPool) {
        if (key.format != fmt || key.w < reqW || key.h < reqH)
            continue;
        const int64_t area = (int64_t)key.w * key.h;
        if (area > maxArea || area >= bestArea)
            continue;
        for (auto& b : list) {
            if (b.frame != m_frameNo && b.fb.strongRef() == 1) {
                best     = &b;
                bestW    = key.w;
                bestH    = key.h;
                bestArea = area;
                break;
            }
        }
    }
    if (best) {
        best->frame = m_frameNo;
        best->used  = Clock::now();
        best->fb->setImageDescription(desc);
        if (gotW) *gotW = bestW;
        if (gotH) *gotH = bestH;
        return best->fb;
    }
    auto fb = g_pHyprRenderer->createFB("vitro-out");
    if (!fb || !fb->alloc(reqW, reqH, fmt))
        return nullptr;
    fb->setImageDescription(desc);
    if (static const bool TRACE = getenv("VITRO_TRACE") != nullptr; TRACE) {
        char        line[200];
        std::string refs;
        for (auto& b : exact)
            refs += std::to_string(b.fb.strongRef()) + (b.frame == m_frameNo ? "* " : " ");
        snprintf(line, sizeof line, "[vitro-trace] new out buffer %dx%d fmt=0x%x (frame %lu, existing refs: %s)\n", reqW, reqH, (unsigned)fmt, (unsigned long)m_frameNo, refs.c_str());
        prof::writeLine(line);
    }
    exact.push_back({fb, m_frameNo, Clock::now()});
    if (gotW) *gotW = reqW;
    if (gotH) *gotH = reqH;
    return fb;
}

// Persistent 1x1 transparent framebuffer per DRM format for swallowed window draws: avoids grabbing and shrinking a
// shared Hyprland work buffer (and re-clearing it) on every swallowed window every frame, while matching HDR CM.
SP<Render::IFramebuffer> CManager::takeEmptyFb(Render::CRenderContext& ctx, DRMFormat format, NColorManagement::PImageDescription desc) {
    const DRMFormat fmt = alphaFormatFor(format);
    if (const auto it = m_emptyFbs.find(fmt); it != m_emptyFbs.end() && it->second && it->second->isAllocated() && it->second->getTexture()) {
        it->second->setImageDescription(desc);
        return it->second;
    }
    auto fb = g_pHyprRenderer->createFB("vitro-empty");
    if (!fb || !fb->alloc(1, 1, fmt))
        return nullptr;
    fb->setImageDescription(desc);
    auto&         rd2 = ctx.m_data;
    const CRegion od  = rd2.damage.copy();
    const auto    op  = rd2.projectionType;
    const auto    ofb = rd2.fbSize;
    {
        auto guard = g_pHyprRenderer->bindTempFB(ctx, fb);
        rd2.damage = CRegion{0.0, 0.0, 1.0, 1.0};
        rd2.fbSize = Vector2D{1, 1};
        g_pHyprRenderer->setProjectionType(ctx, Render::RPT_EXPORT);
        Render::GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
    }
    rd2.damage = od;
    rd2.fbSize = ofb;
    g_pHyprRenderer->setProjectionType(ctx, op);
    m_emptyFbs[fmt] = fb;
    return fb;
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
        m_emptyFbs.clear();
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
    m_scrimTex.reset();
    m_dragRamps.fill(nullptr);
}

// The strings drawOverlay will ask text() for, so Pango and the first glyph uploads happen outside the opening frames
// (the first view after a login spent 12 ms of its second frame in them).
void CManager::ovWarmText() {
    const auto mon = ov.mon.lock();
    if (!mon)
        return;
    const double S = mon->m_scale;
    double       sideCardH = 120.0;
    for (const auto& c : ov.cards) {
        if (c.ws != ov.curWs) {
            sideCardH = c.region.h;
            break;
        }
    }
    const int emptySidePx = std::clamp((int)std::lround(sideCardH * 0.26), 15, 22);
    if (m_opt.ovWorkspaces) {
        uiEmptyWsCard(S, 0);
        uiEmptyWsCard(S, 1);
    }
    if (ov.hasStrip)
        text("Desktop", (int)(12 * S), true);
    for (const auto& l : ov.labels) {
        if (!l.side) {
            text("Workspace " + std::to_string(l.ws), (int)((l.empty ? 20 : 17) * S), true);
            if (l.empty)
                text("Empty", (int)(13 * S), false);
        } else if (l.empty) {
            text(std::to_string(l.ws), (int)(emptySidePx * S), true);
        } else {
            text(std::to_string(l.ws), (int)(14 * S), true);
        }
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
    // Pre-warm the active glow/spotlight textures so the very first hover has zero Cairo/erfc spike.
    const auto& st = m_fxOv.cur;
    if (st.mask & fxBit(FX_GLOW)) {
        hlGlowTex(st.glow * S, 4.0 * S, st, 0, 1.0);
        hlGlowTex(st.glow * S, 4.0 * S, st, 4, 1.0);
        hlGlowTex(st.glow * S, 6.0 * S, st, 0, 1.0);
        hlGlowTex(st.glow * S, 6.0 * S, st, 4, 1.0);
    }
    if (st.mask & fxBit(FX_SPOTLIGHT)) {
        hlGlowTex(std::max(140.0 * S, st.glow * 6.0 * S), 6.0 * S, st, 0, 0.52);
        hlGlowTex(std::max(140.0 * S, st.glow * 6.0 * S), 6.0 * S, st, 4, 0.52);
    }
}

// Pre-warm static Switcher UI & highlight textures before its first render pass so Frame 1 never stalls on Cairo builds.
void CManager::swWarmUi() {
    const auto mon = sw.mon.lock();
    if (!mon)
        return;
    const double S = mon->m_scale;
    if (!m_scrimTex || !m_scrimTex->ok())
        m_scrimTex = uiScrim(mon->m_pixelSize.x, mon->m_pixelSize.y);
    dragRampTex(4); // drop shadow quad
    if (swPanelOn())
        uiPanelBtn(S, false);
    if (m_opt.close)
        uiClose(false, S);
    const auto& st = m_fxSw.cur;
    if (st.mask & fxBit(FX_GLOW)) {
        hlGlowTex(st.glow * S, 6.0 * S, st, 0, 1.0);
        hlGlowTex(st.glow * S, 6.0 * S, st, 4, 1.0);
    }
    if (st.mask & fxBit(FX_SPOTLIGHT)) {
        hlGlowTex(std::max(140.0 * S, st.glow * 6.0 * S), 6.0 * S, st, 0, 0.52);
        hlGlowTex(std::max(140.0 * S, st.glow * 6.0 * S), 6.0 * S, st, 4, 0.52);
    }
}
