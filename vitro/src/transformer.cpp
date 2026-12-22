#include "vitro.hpp"
#include "prof.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/output/MonitorResources.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>
#include <hyprland/src/render/transformer/Transformer.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>

#include <cairo/cairo.h>
#include <GLES3/gl32.h>

#include <algorithm>
#include <cmath>
#include <string_view>

using namespace vitro;
using namespace Render;

namespace {

    constexpr int    MAX_GRID = 16;  // mesh cells per edge; <= 0.15 px perspective error while cutting triangles 3x vs 28
    constexpr double PAD  = 2.0; // logical px of slack around the projected quad

    // Window boxes reach the transformer in two frames: monitor-local when rendering and layout-global
    // when damaging. A global box always overlaps the window's own global box; a local one does not
    // once the monitor is not at the origin.
    Vec2 frameShiftFor(const PHLWINDOW& w, const PHLMONITOR& mon, const CBox& box) {
        if (!mon || (mon->m_position.x == 0 && mon->m_position.y == 0))
            return {};
        if (!box.intersection(w->getFullWindowBoundingBox()).empty())
            return {};
        return {-mon->m_position.x, -mon->m_position.y};
    }

    CBox extentsOf(const Quad& q) {
        return CBox{q.minX - PAD, q.minY - PAD, (q.maxX - q.minX) + 2 * PAD, (q.maxY - q.minY) + 2 * PAD};
    }

    // The work buffer of a minimized item also holds its shadow, outline and caption; rich dragfx pads for shadows/trails/cloth.
    CBox extentsFor(const Quad& q, const SState* s) {
        CBox b = extentsOf(q);
        if (s && g_manager && s->dragFxMode >= 2 && s->dfx.active) {
            const Vec2 pad = g_manager->dragFxPadding(*s);
            if (pad.x > 0.1 || pad.y > 0.1)
                b = CBox{b.x - pad.x, b.y - pad.y, b.w + 2 * pad.x, b.h + 2 * pad.y};
        }
        if (!s || !g_manager || !g_manager->boxActive(*s))
            return b;
        double       bottom = 0;
        const double side   = g_manager->boxMargin(*s, &bottom);
        return CBox{q.minX - side, q.minY - side, (q.maxX - q.minX) + 2 * side, (q.maxY - q.minY) + side + bottom};
    }

    SP<ITexture> makeCard(SState& s, const PHLWINDOW& w, double pw, double ph, double scale) {
        const std::string cls   = w->metadata().appID().empty() ? "window" : w->metadata().appID();
        const std::string title = w->metadata().title();

        if (s.card && s.cardSize.x == pw && s.cardSize.y == ph && s.cardClass == cls && s.cardTitle == title)
            return s.card;

        const int iw = std::max(2, (int)std::lround(pw)), ih = std::max(2, (int)std::lround(ph));
        auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
        auto*     cr   = cairo_create(surf);

        // body
        const double r = 14 * scale;
        auto         rounded = [&](double x, double y, double ww, double hh, double rad) {
            cairo_new_sub_path(cr);
            cairo_arc(cr, x + ww - rad, y + rad, rad, -M_PI / 2, 0);
            cairo_arc(cr, x + ww - rad, y + hh - rad, rad, 0, M_PI / 2);
            cairo_arc(cr, x + rad, y + hh - rad, rad, M_PI / 2, M_PI);
            cairo_arc(cr, x + rad, y + rad, rad, M_PI, 3 * M_PI / 2);
            cairo_close_path(cr);
        };

        rounded(0, 0, iw, ih, r);
        auto* grad = cairo_pattern_create_linear(0, 0, 0, ih);
        cairo_pattern_add_color_stop_rgba(grad, 0, 0.13, 0.15, 0.22, 0.97);
        cairo_pattern_add_color_stop_rgba(grad, 1, 0.07, 0.08, 0.12, 0.97);
        cairo_set_source(cr, grad);
        cairo_fill_preserve(cr);
        cairo_pattern_destroy(grad);
        cairo_set_source_rgba(cr, 0.55, 0.62, 0.85, 0.55);
        cairo_set_line_width(cr, 2 * scale);
        cairo_stroke(cr);

        rounded(10 * scale, 10 * scale, iw - 20 * scale, ih - 20 * scale, r * 0.7);
        cairo_set_source_rgba(cr, 0.55, 0.62, 0.85, 0.16);
        cairo_set_line_width(cr, 1 * scale);
        cairo_stroke(cr);

        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);

        auto fit = [&](const std::string& text, double size, double maxW) {
            cairo_set_font_size(cr, size);
            cairo_text_extents_t e;
            std::string          t = text;
            cairo_text_extents(cr, t.c_str(), &e);
            while (e.x_advance > maxW && t.size() > 1) {
                // drop whole UTF-8 characters, then mark the cut
                do
                    t.pop_back();
                while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80);
                cairo_text_extents(cr, (t + "…").c_str(), &e);
                if (e.x_advance <= maxW) {
                    t += "…";
                    break;
                }
            }
            cairo_text_extents(cr, t.c_str(), &e);
            return std::pair<std::string, double>{t, e.x_advance};
        };

        const double clsSize = std::clamp(ih * 0.085, 20.0 * scale, 52.0 * scale);
        const auto [ct, cw] = fit(cls, clsSize, iw * 0.8);
        cairo_set_source_rgba(cr, 0.93, 0.95, 1.0, 1.0);
        cairo_set_font_size(cr, clsSize);
        cairo_move_to(cr, (iw - cw) / 2, ih * 0.46);
        cairo_show_text(cr, ct.c_str());

        // accent rule
        cairo_set_source_rgba(cr, 0.47, 0.64, 1.0, 0.9);
        cairo_rectangle(cr, iw / 2.0 - 28 * scale, ih * 0.46 + 14 * scale, 56 * scale, 3 * scale);
        cairo_fill(cr);

        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        const double titleSize = clsSize * 0.5;
        const auto [tt, tw] = fit(title, titleSize, iw * 0.82);
        cairo_set_source_rgba(cr, 0.72, 0.77, 0.92, 0.9);
        cairo_set_font_size(cr, titleSize);
        cairo_move_to(cr, (iw - tw) / 2, ih * 0.46 + 14 * scale + titleSize * 1.9);
        cairo_show_text(cr, tt.c_str());

        cairo_destroy(cr);
        cairo_surface_flush(surf);

        s.card      = g_pHyprRenderer->createTexture(surf);
        s.cardSize  = {pw, ph};
        s.cardClass = cls;
        s.cardTitle = title;
        cairo_surface_destroy(surf);
        return s.card;
    }

    // A parked window is drawn far smaller than it is rendered. Plain bilinear sampling then drops thin
    // features (borders, text strokes) and shimmers, so such a texture gets a mip chain and, where the
    // driver has it, anisotropic filtering for the one draw. Hyprland's pooled work textures are put back
    // exactly as found.
    struct SMips {
        SP<ITexture> tex;
        GLenum       oldMin = GL_LINEAR;
        bool         on     = false;
        bool         aniso  = false;
    };

    SMips beginMips(const SP<ITexture>& tex, DRMFormat fmt) {
        static DRMFormat testedFmt = DRM_FORMAT_INVALID;
        static bool      broken    = false; // set when the driver refuses for this format
        SMips            m;
        const bool       retest = testedFmt != fmt;
        if ((!retest && broken) || !tex || tex->m_texID == 0)
            return m;

        static const bool HAS_ANISO = [] {
            const auto ext = (const char*)glGetString(GL_EXTENSIONS);
            return ext && std::string_view(ext).contains("GL_EXT_texture_filter_anisotropic");
        }();

        GLint prev = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
        if (retest)
            while (glGetError() != GL_NO_ERROR) {}

        glBindTexture(GL_TEXTURE_2D, tex->m_texID);
        glGenerateMipmap(GL_TEXTURE_2D);
        bool failed = false;
        if (retest) {
            failed    = glGetError() != GL_NO_ERROR;
            broken    = failed;
            testedFmt = fmt;
        }
        if (!failed && HAS_ANISO)
            glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, 8.F);
        glBindTexture(GL_TEXTURE_2D, prev);

        if (failed)
            return m;

        m.tex    = tex;
        m.oldMin = tex->minFilter;
        m.on     = true;
        m.aniso  = HAS_ANISO;
        tex->minFilter = GL_LINEAR_MIPMAP_LINEAR; // renderTextureMesh applies this one
        return m;
    }

    void endMips(SMips& m) {
        if (!m.on)
            return;
        const GLint restore = m.oldMin ? m.oldMin : GL_LINEAR;
        m.tex->minFilter    = restore;
        m.tex->setTexParameter(GL_TEXTURE_MIN_FILTER, restore);
        if (m.aniso) {
            GLint prev = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
            glBindTexture(GL_TEXTURE_2D, m.tex->m_texID);
            glTexParameterf(GL_TEXTURE_2D, 0x84FE, 1.F);
            glBindTexture(GL_TEXTURE_2D, prev);
        }
        m.on = false;
    }

    // The next size of a compact ladder (pixels) that holds `v`, capped at `cap` (the monitor) unless `v` itself is larger.
    double stepUp(double v, double cap) {
        static constexpr double STEPS[] = {256, 384, 512, 640, 768, 1024, 1280, 1536, 2048, 2560, 3072, 4096};
        const double            hi      = std::max(cap, v);
        for (const double st : STEPS)
            if (st >= v)
                return std::min(st, hi);
        return hi;
    }

    class CVitroBase : public IWindowTransformer {
      public:
        // `sw`: the switcher's own instance. Hyprland decides at queue time which transformers apply to a draw, and
        // runs them when the pass executes: the normal pass of a window the switcher draws has the ordinary
        // instance swallow it, and the switcher's own draw (above everything) has only this one active.
        explicit CVitroBase(PHLWINDOWREF w, bool sw) : m_window(w), m_sw(sw) {}
        virtual ~CVitroBase() = default;

        virtual SWindowTransformBuffer transform(CRenderContext& ctx, const SWindowTransformBuffer& in, const SWindowTransformContext& context) override;

        // After Hyprland's own wobble and motion blur, so a dragged window tilts as a whole.
        virtual int priority() const override {
            return 100;
        }

        virtual bool active() const override {
            const auto w = m_window.lock();
            if (!w || !g_manager)
                return false;
            const auto s = g_manager->find(w);
            // Hyprland asks twice: when the draw is queued (is the window rendered off screen?) and when the pass runs it
            // (which transformers apply?). The switcher's window is queued between two markers that raise m_swPhase.
            const bool swNow = g_manager->m_swDrawing || g_manager->m_swPhase;
            if (m_sw)
                return s && !s->dead && (s->swDraw || g_manager->m_swWingCap) && swNow;
            const bool onlyWing = s && s->swWing && !s->swDraw && !s->ovItem && !s->deskItem && !s->boxed && !s->widget && !s->parked && !s->flipped && !s->raised && !s->morphing && !s->dragging;
            return s && !s->dead && !onlyWing && !s->settled() && !g_manager->preDrawing() && !swNow;
        }

        virtual bool blocksDirectScanout() const override {
            // the carousel is drawn over everything: a fullscreen window must not be scanned out under it
            if (g_manager && g_manager->swSessionOn()) {
                const auto w = m_window.lock();
                const auto s = w && g_manager ? g_manager->find(w) : nullptr;
                if (s && s->swHold)
                    return true;
            }
            return active();
        }

        virtual CBox transformedExtents(const CBox& currentBox) const override {
            const auto w = m_window.lock();
            if (!w || !g_manager)
                return currentBox;
            const auto s = g_manager->find(w);
            const auto mon = w->m_monitor.lock();
            if (!s || s->dead || !mon)
                return currentBox;
            if (m_sw && g_manager->m_swWingCap)
                return currentBox;
            if (!m_sw && (s->swDraw || g_manager->swallowsNormalDraw(*s)))
                return CBox{0, 0, 0, 0}; // swallowed: skip normal-pass source FBO rasterization, blur matte, and fallback direct draw

            const Vec2 shift = frameShiftFor(w, mon, currentBox);
            return extentsFor(g_manager->quadFor(*s, currentBox, shift, mon), s);
        }

        // The whole window feeds the projection.
        virtual CBox sourceBoxForOutput(const CBox&, const CBox& inputBox) const override {
            return inputBox;
        }

      private:
        PHLWINDOWREF m_window;
        bool         m_sw = false;
    };

    class CVitroTransformer : public CVitroBase {
      public:
        explicit CVitroTransformer(PHLWINDOWREF w) : CVitroBase(w, false) {}
    };

    class CVitroSwitcherTransformer : public CVitroBase {
      public:
        explicit CVitroSwitcherTransformer(PHLWINDOWREF w) : CVitroBase(w, true) {}
    };
}

prof::SScope::~SScope() {
    if (prof::deep())
        glFinish(); // lab profiling only: attribute the GPU work to this call
    const double ms = prof::msSince(t0);
    if (prof::deep())
        prof::g.meshGpuMs += ms;
    prof::addTransform(ms, verts, vertMs, bufMs, other);
}

SWindowTransformBuffer CVitroBase::transform(CRenderContext& ctx, const SWindowTransformBuffer& in, const SWindowTransformContext& context) {
    std::optional<prof::SScope> profScope;
    double priorMs = 0;
    if (prof::on()) {
        if (prof::deep()) {
            const auto t = prof::PClock::now();
            glFinish(); // what was queued before us (the window's own render) is not ours
            priorMs = prof::msSince(t);
            prof::g.priorMs += priorMs;
        }
        profScope.emplace();
    }
    if (context.standalone || context.renderingSnapshot || !in.framebuffer || !in.framebuffer->getTexture())
        return in;

    const prof::SStageScope xformScope(prof::ST_XFORM);
    const auto w   = m_window.lock();
    const auto mon = context.monitor.lock();
    if (!w || !mon || !g_manager)
        return in;
    auto* s = g_manager->find(w);
    if (!s || s->dead)
        return in;

    if (profScope && prof::deep() && std::string_view(getenv("VITRO_PROF")) == "why")
        fprintf(stderr, "[vitro-why] blur=%d opaque=%d alpha=%.2f\n", (int)w->shouldBlur(), (int)w->presentation().opaque(), w->presentation().alphaValue(Desktop::View::WINDOW_ALPHA_ACTIVE));
    if (profScope) {
        // other workspaces are force-rendered by the overview; a window seen twice in a frame is the blur matte pass
        profScope->other = w->m_workspace && mon->m_activeWorkspace && w->m_workspace != mon->m_activeWorkspace;
        const bool first = prof::g_seen.empty();
        const bool fresh = prof::firstSeen(w.get());
        if (prof::deep()) {
            if (first)
                prof::g.priorFirstMs += priorMs;
            else if (fresh)
                prof::g.priorSrcMs += priorMs, ++prof::g.nSrc;
            else
                prof::g.priorMatteMs += priorMs, ++prof::g.nMatte;
        }
    }

    const double SCALE = mon->m_scale;
    const CBox   box   = context.currentBox;


    if (box.w <= 0 || box.h <= 0)
        return in;

    // Match the input work buffer's exact DRM pixel format (FP16 / 10-bit in HDR, ARGB8888 in SDR)
    // and Color Management image description so Hyprland's renderTextureMesh performs lossless passthrough
    // instead of clipping to 8-bit or double-converting SDR->HDR when compositing OUT back onto mainFB.
    const DRMFormat fbFmt  = alphaFormatFor(in.framebuffer->m_drmFormat);
    auto            fbDesc = in.framebuffer->imageDescription();
    if (fbDesc.expired())
        fbDesc = g_pHyprRenderer->workBufferImageDescription(ctx);

    // Off-screen snapshot capture for a side-workspace wing window in Switcher: capture into s->snap and emit nothing.
    if (m_sw && g_manager->m_swWingCap) {
        if (s->snapFrame != g_manager->m_frameNo) {
            s->snapFrame = g_manager->m_frameNo;
            if (const auto stex = in.framebuffer->getTexture(); stex && stex->m_size.x > 0 && stex->m_size.y > 0)
                g_manager->captureSnap(ctx, *s, stex, box, in.box, SCALE, fbFmt, fbDesc);
        }
        if (const auto empty = g_manager->takeEmptyFb(ctx, fbFmt, fbDesc))
            return {.framebuffer = empty, .box = CBox{in.box.x, in.box.y, 1, 1}};
        return {.framebuffer = in.framebuffer, .box = in.box, .success = false};
    }

    // A desktop widget (or a window drawn by the switcher) is drawn in its own pass; the normal pass must show nothing.
    if (!m_sw && g_manager->swallowsNormalDraw(*s)) {
        if (const auto empty = g_manager->takeEmptyFb(ctx, fbFmt, fbDesc))
            return {.framebuffer = empty, .box = CBox{in.box.x, in.box.y, 1, 1}};
        const auto EMPTY = g_pHyprRenderer->getWorkBuffer(ctx, Vector2D{1, 1});
        if (!EMPTY)
            return {.framebuffer = in.framebuffer, .box = in.box, .success = false};
        auto&         rd2   = ctx.m_data;
        const CRegion od    = rd2.damage.copy();
        const auto    op    = rd2.projectionType;
        const auto    ofb   = rd2.fbSize;
        {
            auto guard = g_pHyprRenderer->bindTempFB(ctx, EMPTY);
            rd2.damage = CRegion{0.0, 0.0, 1.0, 1.0};
            rd2.fbSize = Vector2D{1, 1};
            g_pHyprRenderer->setProjectionType(ctx, RPT_EXPORT);
            GL::g_pHyprOpenGL->scissor(ctx, CBox{});
            g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});
        }
        rd2.damage = od;
        rd2.fbSize = ofb;
        g_pHyprRenderer->setProjectionType(ctx, op);
        return {.framebuffer = EMPTY, .box = CBox{in.box.x, in.box.y, 1, 1}};
    }

    const Vec2   shift = {-mon->m_position.x, -mon->m_position.y}; // render frame is monitor-local
    const Pose   pose  = g_manager->poseFor(*s, box, shift, mon);
    const Camera cam   = g_manager->cameraOf(*s, box, shift, mon);
    const Quad   q     = projectQuad(pose, cam, box.w, box.h);
    const CBox   EXT   = extentsFor(q, s);
    // A minimized item is drawn with a shadow under it and, over it, fog, a lit edge, an outline and a caption.
    const bool   boxy  = !m_sw && g_manager->boxActive(*s) && !(s->ovItem && g_manager->ov.p.v > 0.0);
    CManager::SBoxEval ev;
    if (boxy)
        ev = g_manager->boxEval(*s, box, shift, mon);

    // The work buffer only needs to hold the projected quad (clipped to the output), not the whole output:
    // clearing and compositing a full-screen buffer for every window is what made a busy overview crawl.
    const CBox OUTBOX = context.outputBox.copy().expand(1.0 / SCALE);
    CBox       canvasLogical = EXT.intersection(OUTBOX);
    if (canvasLogical.empty())
        canvasLogical = OUTBOX;
    auto OUTPUTCANVAS = pixelBoxForLogical(canvasLogical, SCALE);
    if (OUTPUTCANVAS.empty())
        return in;
    {
        // The canvas grows and shrinks with the projected quad all through an animation, and the monitor's work-buffer pool
        // only reuses a buffer of exactly the size asked for: every frame at a new size was a fresh multi-megabyte allocation
        // (a DRM ioctl, 1 to 9 ms on the M2). Round it up in steps instead (never past the monitor), so the same few
        // buffers come back. The extra pixels are transparent and lie right of / below the quad.
        static const bool NOQUANT = getenv("VITRO_NOQUANT") != nullptr || prof::baseline(); // lab A/B
        if (!NOQUANT) {
            OUTPUTCANVAS.w = stepUp(OUTPUTCANVAS.w, mon->m_pixelSize.x);
            OUTPUTCANVAS.h = stepUp(OUTPUTCANVAS.h, mon->m_pixelSize.y);
        }
    }

    SP<IFramebuffer> OUT;
    {
        const prof::SStageScope bufScope(prof::ST_BUF);
        if (!prof::baseline()) {
            int gotW = (int)OUTPUTCANVAS.w, gotH = (int)OUTPUTCANVAS.h;
            OUT = g_manager->takeOutFb(gotW, gotH, fbFmt, fbDesc, &gotW, &gotH);
            if (OUT) {
                OUTPUTCANVAS.w = gotW;
                OUTPUTCANVAS.h = gotH;
            }
        }
        if (!OUT) // ours failed to allocate: Hyprland's context-matched work buffer (same DRM format & CM desc)
            OUT = g_pHyprRenderer->getWorkBuffer(ctx, OUTPUTCANVAS.size());
    }
    if (!OUT)
        return {.framebuffer = in.framebuffer, .box = in.box, .success = false};

    // Which texture covers the quad: the window itself, or the card on its back.
    SP<ITexture> tex = in.framebuffer->getTexture();
    const bool   back = q.back;
    if (back) {
        const auto card = makeCard(*s, w, std::round(box.w * SCALE), std::round(box.h * SCALE), SCALE);
        if (card && card->ok())
            tex = card;
    }

    const Vector2D TEXSIZE = tex->m_size;
    if (TEXSIZE.x <= 0 || TEXSIZE.y <= 0)
        return in;

    // A window of a workspace that is not showing: keep a downscaled copy, which the view draws on frames when the
    // workspace is not rendered. Also capture pinned desktop widgets once in Overview so every side workspace preview
    // can render them cleanly. Only the first pass of a frame holds the window (the second is the blur matte).
    const bool pinnedWidgetSnap = !back && !m_sw && g_manager->ov.active && s->ovItem && s->widget &&
                                  bool(w->m_state & Desktop::View::WINDOW_STATE_PINNED) &&
                                  (!s->snapOK || s->snapDirty || std::abs(s->snapBox.x - box.w) > 1.0 || std::abs(s->snapBox.y - box.h) > 1.0);
    if (!back && !m_sw && s->snapFrame != g_manager->m_frameNo && (g_manager->wantsSnap(*s, w, mon) || pinnedWidgetSnap)) {
        s->snapFrame = g_manager->m_frameNo;
        g_manager->captureSnap(ctx, *s, tex, box, in.box, SCALE, fbFmt, fbDesc);
    } else if (!back && m_sw && s->swWing && s->snapFrame != g_manager->m_frameNo &&
               (!s->snapOK || s->snapDirty || std::abs(s->snapBox.x - box.w) > 1.0 || std::abs(s->snapBox.y - box.h) > 1.0)) {
        s->snapFrame = g_manager->m_frameNo;
        g_manager->captureSnap(ctx, *s, tex, box, in.box, SCALE, fbFmt, fbDesc);
    }

    const bool useDragFx = !m_sw && !back && !boxy && s->dragFxMode >= 2 && s->dfx.active &&
                           !(s->ovItem && g_manager->ov.p.v > 0.0) && !(s->deskItem && g_manager->desk.active);
    const int  GRID      = useDragFx ? 1 : meshCells(pose, cam, box.w, box.h, MAX_GRID);

    std::array<SMeshRenderVertex, (MAX_GRID + 1) * (MAX_GRID + 1)> gridV;
    auto&                                                          verts      = g_manager->m_scratchV1;
    auto&                                                          solidVerts = g_manager->m_scratchV2;
    verts.clear();
    solidVerts.clear();

    if (!useDragFx) {
        // Precompute trig once and evaluate each (GRID+1)^2 mesh corner once instead of 6x per triangle.
        const SProjector proj(pose, cam);
        const int        stride = GRID + 1;
        const double     invG   = 1.0 / GRID;
        const double     invEw  = 1.0 / EXT.w, invEh = 1.0 / EXT.h;
        const double     uBase  = (box.x * SCALE - in.box.x) / TEXSIZE.x;
        const double     uStep  = (box.w * SCALE) / TEXSIZE.x;
        const double     vBase  = (box.y * SCALE - in.box.y) / TEXSIZE.y;
        const double     vStep  = (box.h * SCALE) / TEXSIZE.y;

        for (int iy = 0; iy <= GRID; ++iy) {
            const double v   = iy * invG;
            const double ly0 = (v - 0.5) * box.h;
            const float  tv  = back ? (float)v : (float)(vBase + v * vStep);
            for (int ix = 0; ix <= GRID; ++ix) {
                const double u  = ix * invG;
                const Vec2   P  = proj.at((u - 0.5) * box.w, ly0);
                auto&        o  = gridV[(size_t)iy * (size_t)stride + (size_t)ix];
                o.x             = (float)((P.x - EXT.x) * invEw);
                o.y             = (float)((P.y - EXT.y) * invEh);
                o.u             = back ? (float)(1.0 - u) : (float)(uBase + u * uStep);
                o.v             = tv;
            }
        }

        verts.reserve((size_t)GRID * (size_t)GRID * 6);
        if (profScope)
            profScope->verts = GRID * GRID * 6;
        for (int iy = 0; iy < GRID; ++iy) {
            const size_t r0 = (size_t)iy * (size_t)stride;
            const size_t r1 = r0 + (size_t)stride;
            for (int ix = 0; ix < GRID; ++ix) {
                const auto& a = gridV[r0 + (size_t)ix];
                const auto& b = gridV[r1 + (size_t)ix];
                const auto& c = gridV[r0 + (size_t)ix + 1];
                const auto& d = gridV[r1 + (size_t)ix + 1];
                verts.push_back(a);
                verts.push_back(b);
                verts.push_back(c);
                verts.push_back(c);
                verts.push_back(b);
                verts.push_back(d);
            }
        }
    }

    if (profScope)
        profScope->vertMs = prof::msSince(profScope->t0);
    const CBox LOCALEXT = CBox{EXT}.scale(SCALE).translate(-OUTPUTCANVAS.pos());

    // How much smaller than its texture the quad is on its smallest axis.
    auto len = [](Vec2 a, Vec2 b) { return std::hypot(a.x - b.x, a.y - b.y); };
    const double minify = std::min({len(q.p[0], q.p[1]) / box.w, len(q.p[3], q.p[2]) / box.w, len(q.p[0], q.p[3]) / box.h, len(q.p[1], q.p[2]) / box.h});
    SMips mips;
    static const bool NOMIPS = getenv("VITRO_NOMIPS") != nullptr;
    // Live glGenerateMipmap on a borrowed full-res work FBO triggers a 20-30ms AGX GPU stall on Apple Silicon;
    // restrict it to heavily minified parked spines / minimized slats (overview snapshots keep their one-time mip chain).
    if (!m_sw && !s->ovItem && !s->deskItem && minify < 0.35 && !NOMIPS) {
        const prof::SStageScope mipScope(prof::ST_MIPS);
        mips = beginMips(tex, fbFmt);
    }

    auto&         rd            = ctx.m_data;
    const CRegion oldDamage     = rd.damage.copy();
    const auto    oldProjection = rd.projectionType;
    const auto    oldFBSize     = rd.fbSize;

    {
        auto guard = g_pHyprRenderer->bindTempFB(ctx, OUT);
        rd.damage  = CRegion{0.0, 0.0, std::floor(OUTPUTCANVAS.w), std::floor(OUTPUTCANVAS.h)};
        rd.fbSize  = OUTPUTCANVAS.size();
        g_pHyprRenderer->setProjectionType(ctx, RPT_EXPORT);

        GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});

        // `x, y, w, h` are monitor-local logical pixels, like the quad; a solid colour or a texture, as a mesh.
        auto quadTex = [&](const SP<ITexture>& t, double x, double y, double w, double h, double a, bool solid = true) {
            if (!t || a < 0.003 || w <= 0 || h <= 0)
                return;
            auto& v = g_manager->m_scratchQuad;
            v.clear();
            v.reserve(6);
            auto V = [&](double px, double py, float u, float vv) {
                SMeshRenderVertex o;
                o.x = (float)((px - EXT.x) / EXT.w);
                o.y = (float)((py - EXT.y) / EXT.h);
                o.u = solid ? 0.5F : u;
                o.v = solid ? 0.5F : vv;
                v.push_back(o);
            };
            V(x, y, 0, 0);
            V(x, y + h, 0, 1);
            V(x + w, y, 1, 0);
            V(x + w, y, 1, 0);
            V(x, y + h, 0, 1);
            V(x + w, y + h, 1, 1);
            GL::g_pHyprOpenGL->renderTextureMesh(ctx, t, LOCALEXT, v, {.damage = &rd.damage, .a = (float)a, .allowCustomUV = true});
        };
        const auto   pal = boxPalette();
        const double A   = pose.alpha;

        if (boxy) {
            const auto black = g_manager->boxSolid(CHyprColor(0, 0, 0, 1));
            const double qw = q.maxX - q.minX, qh = q.maxY - q.minY;
            const double peekA = ev.mix * ev.pf; // a card going back to its window sheds the peek's trimmings
            if (peekA > 0.01) { // single feathered shadow quad instead of 6 stacked overdraw passes
                if (const auto sh = g_manager->dragRampTex(4); sh && sh->ok())
                    quadTex(sh, q.minX - 18, q.minY - 15, qw + 36, qh + 36, 0.72 * peekA * A, false);
            }
            const auto& sl = s->boxSlot;
            if (ev.fog > 0.003 && sl.style == EBoxStyle::Slats && !sl.pip) { // a thin shadow under the slat, kept inside the gap
                const double limit = sl.barBottom + sl.g + shift.y;
                const double y0 = q.maxY, y1 = std::min(q.maxY + 2, limit);
                if (y1 > y0)
                    quadTex(black, q.p[3].x + 1, y0, (q.p[2].x - q.p[3].x) - 2, std::min(1.0, y1 - y0), 0.26 * ev.fog * A);
                if (y1 > y0 + 1)
                    quadTex(black, q.p[3].x + 2, y0 + 1, (q.p[2].x - q.p[3].x) - 4, y1 - y0 - 1, 0.12 * ev.fog * A);
            }
        }
        const bool customDrawn = useDragFx && g_manager->dragFxRender(ctx, *s, w, mon, tex, box, in.box, pose, cam, EXT, LOCALEXT, SCALE, &rd.damage);
        if (!customDrawn)
            GL::g_pHyprOpenGL->renderTextureMesh(ctx, tex, LOCALEXT, verts, {.damage = &rd.damage, .a = (float)pose.alpha, .allowCustomUV = true});
        auto makeSolidVerts = [&] {
            solidVerts = verts;
            for (auto& sv : solidVerts)
                sv.u = sv.v = 0.5F;
        };
        if (m_sw && s->swCar && s->swKind == 2) {
            // the carousel's fog follows the quad exactly, tilted or not
            const double fa = std::clamp(0.85 * s->swFog, 0.0, 0.95) * pose.alpha;
            if (fa > 0.01) {
                makeSolidVerts();
                GL::g_pHyprOpenGL->renderTextureMesh(ctx, g_manager->boxSolid(CHyprColor(0.05, 0.09, 0.2, 1.0)), LOCALEXT, solidVerts, {.damage = &rd.damage, .a = (float)fa, .allowCustomUV = true});
            }
        }
        if (boxy) {
            const double qw = q.maxX - q.minX, qh = q.maxY - q.minY;
            if (ev.fog > 0.003) { // fog toward the theme: a slat rests behind the glass
                makeSolidVerts();
                GL::g_pHyprOpenGL->renderTextureMesh(ctx, g_manager->boxSolid(pal.bg), LOCALEXT, solidVerts, {.damage = &rd.damage, .a = (float)(0.30 * ev.fog * A), .allowCustomUV = true});
                // the lit top edge
                quadTex(g_manager->boxSolid(pal.accent), q.p[0].x, q.p[0].y, q.p[1].x - q.p[0].x, 1.0, 0.6 * ev.fog * A);
            }
            const double peekA = ev.mix * ev.pf;
            if (peekA > 0.01) { // the peek: an outline and what it is called
                const auto&  hl  = g_manager->m_fxSw.cur;
                const auto   acc = g_manager->boxSolid(CHyprColor(hl.r, hl.g, hl.b, 1.0));
                const double a   = 0.9 * peekA * A;
                if (g_manager->m_opt.boxPeekFrame) {
                    quadTex(acc, q.minX, q.minY, qw, 1, a);
                    quadTex(acc, q.minX, q.maxY - 1, qw, 1, a);
                    quadTex(acc, q.minX, q.minY, 1, qh, a);
                    quadTex(acc, q.maxX - 1, q.minY, 1, qh, a);
                }
                if (peekA > 0.5) {
                    const double chipH = 20;
                    const auto   cap   = g_manager->boxCaption(w->metadata().appID().empty() ? "window" : w->metadata().appID(), w->metadata().title(), qw * SCALE, chipH * SCALE);
                    quadTex(cap, q.minX, q.maxY + 3, qw, chipH, (peekA - 0.5) * 2 * A, false);
                }
            }
        }
    }
    endMips(mips);
    if (profScope) {
        if (prof::deep())
            glFinish();
        profScope->bufMs = prof::msSince(profScope->t0) - profScope->vertMs;
    }

    rd.damage = oldDamage;
    rd.fbSize = oldFBSize;
    g_pHyprRenderer->setProjectionType(ctx, oldProjection);
    return {.framebuffer = OUT, .box = OUTPUTCANVAS};
}

void vitro::attachTransformer(const PHLWINDOW& w) {
    const auto& list = w->effects().transformers();
    if (!list->get<CVitroTransformer>())
        list->emplace<CVitroTransformer>(w);
}

void vitro::attachSwitcherTransformer(const PHLWINDOW& w) {
    const auto& list = w->effects().transformers();
    if (!list->get<CVitroSwitcherTransformer>())
        list->emplace<CVitroSwitcherTransformer>(w);
}

void vitro::detachTransformer(const PHLWINDOW& w) {
    // The state is already marked dead, which makes the transformer inactive; the list then drops it.
    w->effects().transformers()->removeInactive();
}

// Test driver: which of the plugin's transformers a window has (1 the ordinary one, 2 the switcher's own).
int vitro::transformerMask(const PHLWINDOW& w) {
    const auto& list = w->effects().transformers();
    return (list->get<CVitroTransformer>() ? 1 : 0) | (list->get<CVitroSwitcherTransformer>() ? 2 : 0);
}


// ---------------------------------------------------------------------------------------------
// Snapshots of the windows of workspaces that are not showing (the overview)

namespace {
    constexpr double SNAP_SCALE    = 0.6;  // of the window's size in device pixels
    constexpr double SNAP_MAX_EDGE = 1600; // device pixels
}

// Copies `tex` (the window as Hyprland rendered it, `inBox` device pixels of the monitor) into the window's snapshot.
void CManager::captureSnap(CRenderContext& ctx, SState& s, const SP<ITexture>& tex, const CBox& box, const CBox& inBox, double SCALE,
                           DRMFormat format, NColorManagement::PImageDescription desc) {
    const prof::SStageScope snapScope(prof::ST_SNAP);
    const DRMFormat         fmt = alphaFormatFor(format);
    const double k  = std::min(SNAP_SCALE, SNAP_MAX_EDGE / std::max(1.0, std::max(box.w, box.h) * SCALE));
    const int    pw = std::max(2, (int)std::lround(box.w * SCALE * k)), ph = std::max(2, (int)std::lround(box.h * SCALE * k));
    if (!s.snap)
        s.snap = prof::baseline() ? nullptr : takeSnapFb(pw, ph, fmt); // a buffer of this size/format parked by the last view
    if (!s.snap)
        s.snap = g_pHyprRenderer->createFB("vitro-snap");
    if (!s.snap->isAllocated() || (int)s.snap->m_size.x != pw || (int)s.snap->m_size.y != ph || s.snap->m_drmFormat != fmt) {
        if (!s.snap->alloc(pw, ph, fmt))
            return;
    }
    // Tag before binding so renderTextureMesh sees srcDesc == dstDesc (lossless HDR passthrough)
    // and drawSnaps / swDrawWings inherit the exact color space.
    s.snap->setImageDescription(desc);

    auto&         rd            = ctx.m_data;
    const CRegion oldDamage     = rd.damage.copy();
    const auto    oldProjection = rd.projectionType;
    const auto    oldFBSize     = rd.fbSize;
    {
        auto guard = g_pHyprRenderer->bindTempFB(ctx, s.snap);
        rd.damage  = CRegion{0.0, 0.0, (double)pw, (double)ph};
        rd.fbSize  = Vector2D{(double)pw, (double)ph};
        g_pHyprRenderer->setProjectionType(ctx, RPT_EXPORT);
        GL::g_pHyprOpenGL->scissor(ctx, CBox{});
        g_pHyprRenderer->draw(ctx, CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)});

        auto& v = m_scratchQuad;
        v.clear();
        v.reserve(6);
        auto V = [&](double u, double w) {
            SMeshRenderVertex o;
            o.x = (float)u;
            o.y = (float)w;
            o.u = (float)(((box.x + u * box.w) * SCALE - inBox.x) / tex->m_size.x);
            o.v = (float)(((box.y + w * box.h) * SCALE - inBox.y) / tex->m_size.y);
            v.push_back(o);
        };
        V(0, 0); V(0, 1); V(1, 0);
        V(1, 0); V(0, 1); V(1, 1);
        GL::g_pHyprOpenGL->renderTextureMesh(ctx, tex, CBox{0, 0, (double)pw, (double)ph}, v, {.damage = &rd.damage, .a = 1.F, .allowCustomUV = true});
    }
    rd.damage = oldDamage;
    rd.fbSize = oldFBSize;
    g_pHyprRenderer->setProjectionType(ctx, oldProjection);

    // a mip chain, kept: the snapshot is drawn much smaller than it is
    if (const auto st = s.snap->getTexture()) {
        static DRMFormat testedFmt = DRM_FORMAT_INVALID;
        static bool      noMips    = false;
        const bool       retest    = testedFmt != fmt;
        if (retest || !noMips) {
            const prof::SStageScope mipScope(prof::ST_MIPS);
            GLint prev = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
            if (retest)
                while (glGetError() != GL_NO_ERROR) {}
            glBindTexture(GL_TEXTURE_2D, st->m_texID);
            glGenerateMipmap(GL_TEXTURE_2D);
            if (retest) {
                noMips    = glGetError() != GL_NO_ERROR;
                testedFmt = fmt;
            }
            glBindTexture(GL_TEXTURE_2D, prev);
            if (!noMips) {
                st->minFilter = GL_LINEAR_MIPMAP_LINEAR;
                st->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            }
        }
    }
    s.snapOK    = true;
    s.snapDirty = false;
    s.snapBox = {box.w, box.h};
}

// Draws the snapshots of the windows whose workspace is not rendering this frame, at their poses, behind the live ones.
void CManager::drawSnaps(CRenderContext& ctx) {
    const prof::SStageScope snapDrawScope(prof::ST_SNAPDRAW);
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!ov.active || !mon || mon != ov.mon.lock())
        return;

    struct SItem {
        SState*   s;
        PHLWINDOW w;
        Pose      pose;
        Camera    cam;
        CBox      box;
    };
    std::vector<SItem> items;
    const Vec2         shift = {-mon->m_position.x, -mon->m_position.y};
    for (auto* key : ov.items) {
        auto* s = findByKey(key);
        if (!s || !s->snapOK || !s->snap || s->dead)
            continue;
        const auto w = s->window.lock();
        if (!w || !w->mapped() || w->isHidden() || !wantsSnap(*s, w, mon) || w->m_workspace->m_forceRendering || w->m_workspace->visible())
            continue;
        CBox b = w->getFullWindowBoundingBox();
        if (std::abs(s->snapBox.x - b.w) > 1.0 || std::abs(s->snapBox.y - b.h) > 1.0)
            continue; // resized since: retaken on the next forced frame
        const auto pres = w->presentation().renderPresentation();
        b.translate(pres.workspaceOffset + pres.floatingOffset - mon->m_position);
        items.push_back({s, w, poseFor(*s, b, shift, mon), cameraOf(*s, b, shift, mon), b});
    }
    std::ranges::stable_sort(items, [](const SItem& a, const SItem& b) { return a.pose.z < b.pose.z; });

    auto& rd = ctx.m_data;
    for (const auto& it : items) {
        const Quad q = projectQuad(it.pose, it.cam, it.box.w, it.box.h);
        if (q.back || it.pose.alpha < 0.003)
            continue;
        const auto tex = it.s->snap->getTexture();
        if (!tex || !tex->ok())
            continue;
        if (it.s->hoverA.v >= 0.01) {
            // Draw this snapshot's under-glow right before itself (after further-back snapshots).
            const double   S = mon->m_scale;
            const SHlPlane plane{it.pose, it.cam, it.box.w, it.box.h};
            const CBox     qb = CBox{q.minX, q.minY, q.maxX - q.minX, q.maxY - q.minY}.scale(S);
            m_hlImmediate     = true;
            hlDraw(ctx, m_fxOv, qb, it.w->presentation().rounding() * S * it.s->ovCur.scale, ov.p.v * it.s->hoverA.v, S, true, &plane);
            m_hlImmediate = false;
        }
        const CBox       EXT    = extentsOf(q);
        const CBox       PX     = CBox{EXT}.scale(mon->m_scale);
        const int        GRID   = meshCells(it.pose, it.cam, it.box.w, it.box.h, MAX_GRID);
        const SProjector proj(it.pose, it.cam);
        const int        stride = GRID + 1;
        const double     invG   = 1.0 / GRID, invEw = 1.0 / EXT.w, invEh = 1.0 / EXT.h;
        std::array<SMeshRenderVertex, (MAX_GRID + 1) * (MAX_GRID + 1)> snapGrid;
        auto&                                                          verts = m_scratchV1;
        for (int iy = 0; iy <= GRID; ++iy) {
            const double v  = iy * invG;
            const double ly = (v - 0.5) * it.box.h;
            for (int ix = 0; ix <= GRID; ++ix) {
                const double u = ix * invG;
                const Vec2   P = proj.at((u - 0.5) * it.box.w, ly);
                auto&        o = snapGrid[(size_t)iy * (size_t)stride + (size_t)ix];
                o.x            = (float)((P.x - EXT.x) * invEw);
                o.y            = (float)((P.y - EXT.y) * invEh);
                o.u            = (float)u;
                o.v            = (float)v;
            }
        }
        verts.clear();
        verts.reserve((size_t)GRID * (size_t)GRID * 6);
        for (int iy = 0; iy < GRID; ++iy) {
            const size_t r0 = (size_t)iy * (size_t)stride;
            const size_t r1 = r0 + (size_t)stride;
            for (int ix = 0; ix < GRID; ++ix) {
                const auto& a = snapGrid[r0 + (size_t)ix];
                const auto& b = snapGrid[r1 + (size_t)ix];
                const auto& c = snapGrid[r0 + (size_t)ix + 1];
                const auto& d = snapGrid[r1 + (size_t)ix + 1];
                verts.push_back(a);
                verts.push_back(b);
                verts.push_back(c);
                verts.push_back(c);
                verts.push_back(b);
                verts.push_back(d);
            }
        }
        GL::g_pHyprOpenGL->scissor(ctx, PX);
        GL::g_pHyprOpenGL->renderTextureMesh(ctx, tex, PX, verts, {.damage = &rd.damage, .a = (float)it.pose.alpha, .allowCustomUV = true});
    }
    GL::g_pHyprOpenGL->scissor(ctx, CBox{});
}
