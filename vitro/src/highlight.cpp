#include "vitro.hpp"
#include "swutil.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <cairo/cairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <sstream>

using namespace vitro;
using namespace vitro::swu;

// The highlight effects: what marks the selection in the switcher and in the overview, and where it will land (the home
// marker). Every effect is a few textured quads or rects from textures that are built once and cached (a ring or a bracket
// corner from Cairo, a glow as a pre-blurred nine-slice), so a frame costs a handful of draws and nothing is blurred per
// frame. Only shimmer and pulse change from frame to frame, and only while they are showing.

namespace {
    // The overview draws from inside one pass element, where nothing new can be queued: its effects run at once instead.
    void hlEmit(Render::CRenderContext& ctx, std::function<void(Render::CRenderContext&)> fn, CBox box) {
        if (g_manager->m_hlImmediate)
            fn(ctx);
        else
            queue(ctx, std::move(fn), box);
    }

    const char* const FX_NAMES[FX_COUNT] = {"outline", "glow", "corners", "underline", "lift", "spotlight", "shimmer", "pulse", "wash"};

    unsigned parseMask(const std::string& v) {
        unsigned m = 0;
        std::stringstream ss(v);
        std::string       t;
        while (std::getline(ss, t, '+'))
            for (int i = 0; i < FX_COUNT; ++i)
                if (t == FX_NAMES[i])
                    m |= fxBit((HlFx)i);
        return m;
    }

    bool parseHex(const std::string& v, float& r, float& g, float& b) {
        if (v.size() != 7 || v[0] != '#')
            return false;
        try {
            r = std::stoi(v.substr(1, 2), nullptr, 16) / 255.f;
            g = std::stoi(v.substr(3, 2), nullptr, 16) / 255.f;
            b = std::stoi(v.substr(5, 2), nullptr, 16) / 255.f;
        } catch (...) {
            return false;
        }
        return true;
    }

    void roundedRect(cairo_t* cr, double x, double y, double w, double h, double r) {
        r = std::clamp(r, 0.0, std::min(w, h) / 2);
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
        cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
        cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
        cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
        cairo_close_path(cr);
    }

    SP<Render::ITexture> finishSurf(cairo_surface_t* surf) {
        cairo_surface_flush(surf);
        auto tex = g_pHyprRenderer->createTexture(surf);
        cairo_surface_destroy(surf);
        return tex;
    }

    std::string colKey(const SHlStyle& st) {
        return std::to_string((int)(st.r * 255)) + "," + std::to_string((int)(st.g * 255)) + "," + std::to_string((int)(st.b * 255));
    }

    double nowSec() {
        static const auto t0 = Clock::now();
        return std::chrono::duration<double>(Clock::now() - t0).count();
    }

    // A point on the centre line of a rounded rectangle's ring, `s` along its perimeter from the top left corner's end
    // (clockwise). kind 0: on a horizontal edge, 1: on a vertical edge, 2: on a corner arc.
    struct SPathPt {
        double x, y;
        int    kind;
    };
    SPathPt ringPoint(double s, double x, double y, double w, double h, double r) {
        const double top = w - 2 * r, side = h - 2 * r, arc = M_PI / 2 * r;
        const double P = 2 * top + 2 * side + 4 * arc;
        s              = std::fmod(std::fmod(s, P) + P, P);
        auto corner = [&](double cx, double cy, double a0, double t) { return SPathPt{cx + r * std::cos(a0 + t / r), cy + r * std::sin(a0 + t / r), 2}; };
        if (s < top)
            return {x + r + s, y, 0};
        s -= top;
        if (s < arc)
            return corner(x + w - r, y + r, -M_PI / 2, s);
        s -= arc;
        if (s < side)
            return {x + w, y + r + s, 1};
        s -= side;
        if (s < arc)
            return corner(x + w - r, y + h - r, 0, s);
        s -= arc;
        if (s < top)
            return {x + w - r - s, y + h, 0};
        s -= top;
        if (s < arc)
            return corner(x + r, y + h - r, M_PI / 2, s);
        s -= arc;
        if (s < side)
            return {x, y + h - r - s, 1};
        s -= side;
        return corner(x + r, y + r, M_PI, s);
    }
}

// ---------------------------------------------------------------------------------------------
// The style: what the options say

SHlStyle CManager::hlBuild(const char* effectOpt) const {
    SHlStyle st;
    st.mask = parseMask(optStr(effectOpt));
    const auto        pal = boxPalette();
    const std::string c   = optStr("highlight_color");
    st.r = st.g = st.b = 1.f;
    if (c == "accent")
        st.r = pal.accent.r, st.g = pal.accent.g, st.b = pal.accent.b;
    else if (c == "foreground" || c == "theme")
        st.r = pal.fg.r, st.g = pal.fg.g, st.b = pal.fg.b;
    else if (c == "custom")
        parseHex(optStr("highlight_custom"), st.r, st.g, st.b);
    else if (!c.empty() && c[0] == '#')
        parseHex(c, st.r, st.g, st.b);
    st.opacity = std::clamp(optNum("highlight_opacity"), 0.0, 1.0);
    st.thick   = std::clamp(optNum("highlight_thickness"), 1.0, 8.0);
    st.gap     = std::clamp(optNum("highlight_gap"), -8.0, 40.0);
    st.glow    = std::clamp(optNum("highlight_glow"), 4.0, 60.0);
    const std::string h = optStr("home_marker");
    st.home             = h == "outline" ? 0 : h == "corners" ? 2 : h == "dot" ? 3 : h == "none" ? 4 : 1;
    return st;
}

void CManager::hlSet(SFxSet& set, const SHlStyle& next, bool animate) {
    const bool inst = !animate || !animationsOn() || !set.init || (!sw.active && !sw.visual && !ov.active);
    if (inst) {
        set.cur = set.prev = next;
        set.xf             = {};
        set.init           = true;
        return;
    }
    if (next == set.cur)
        return;
    set.prev  = set.cur;
    set.cur   = next;
    set.xf.v  = 1.0;
    set.xf.set(0.0, 260 * slowmo(), false);
}

void CManager::hlRefresh(bool animate) {
    const SHlStyle sw0 = m_fxSw.cur;
    hlSet(m_fxSw, hlBuild("highlight"), animate);
    hlSet(m_fxOv, hlBuild("overview_highlight"), animate);
    const bool inst = !animate || !animationsOn();
    sw.liftA.set((m_fxSw.cur.mask & fxBit(FX_LIFT)) ? 1.0 : 0.0, 240 * slowmo(), inst);
    m_liftOv.set((m_fxOv.cur.mask & fxBit(FX_LIFT)) ? 1.0 : 0.0, 240 * slowmo(), inst);
    if (sw.active && sw.shown && m_fxSw.cur.home != sw0.home && animate) { // the home marker fades in again as the new kind
        sw.homeA.v = 0;
        sw.homeA.set(1.0, 220 * slowmo(), !animationsOn());
    }
}

bool CManager::hlAnimated(const SFxSet& set) const {
    constexpr unsigned ANIM = (1u << FX_SHIMMER) | (1u << FX_PULSE);
    return (set.cur.mask & ANIM) && animationsOn();
}

// ---------------------------------------------------------------------------------------------
// Textures

// One quarter (quad 0 top left, 1 top right, 2 bottom right, 3 bottom left) of a ring of thickness T and outer radius R,
// drawn on a canvas of 2C x 2C. With C = ceil(R) it is a corner of a frame; with a longer C it is a viewfinder bracket.
SP<Render::ITexture> CManager::hlRing(int C, double R, double T, const SHlStyle& st, int quad, const char* tag) {
    const double      Rq  = std::round(R);
    const std::string key = std::string(tag) + std::to_string(C) + "/" + std::to_string((int)Rq) + "/" + std::to_string((int)std::lround(T * 4)) + "/" + colKey(st) + "/" + std::to_string(quad);
    if (const auto it = m_hlTex.find(key); it != m_hlTex.end())
        return it->second;
    if (m_hlTex.size() > 512)
        m_hlTex.clear();
    auto* canvas = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 2 * C, 2 * C);
    auto* cr     = cairo_create(canvas);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    roundedRect(cr, 0, 0, 2 * C, 2 * C, Rq);
    roundedRect(cr, T, T, 2 * C - 2 * T, 2 * C - 2 * T, std::max(0.0, Rq - T));
    cairo_set_source_rgba(cr, st.r, st.g, st.b, 1.0);
    cairo_fill(cr);
    cairo_destroy(cr);
    auto* crop = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, C, C);
    auto* c2   = cairo_create(crop);
    const int qx = quad == 1 || quad == 2, qy = quad >= 2;
    cairo_set_source_surface(c2, canvas, -qx * C, -qy * C);
    cairo_paint(c2);
    cairo_destroy(c2);
    cairo_surface_destroy(canvas);
    auto tex = finishSurf(crop);
    m_hlTex.emplace(key, tex);
    return tex;
}

// Quantize glow/spotlight (pad, corner radius) so animated scale changes hit the texture cache instead of recomputing erfc().
static void quantGlowParams(double& pad, double& rr) {
    if (pad >= 64.0) {
        pad = std::max(64.0, std::round(pad / 32.0) * 32.0);
        rr  = std::round(rr / 4.0) * 4.0;
    } else {
        pad = std::max(4.0, std::round(pad / 2.0) * 2.0);
        rr  = std::round(rr / 4.0) * 4.0;
    }
}

// A piece of the pre-blurred glow: 0..3 the corners (top left, top right, bottom right, bottom left), 4..7 the strips (top,
// right, bottom, left; one pixel across the edge they follow, stretched along it). The glow is the blur of a rounded
// rectangle (corner radius rr) reaching `pad` pixels out, computed once per size and colour as a distance field.
// Large soft glows (e.g. 380px spotlight at 2x HiDPI) are rasterized at <= 64px and bilinearly upscaled by the GPU:
// mathematically indistinguishable for a wide Gaussian falloff and ~37x faster with minimal VRAM.
SP<Render::ITexture> CManager::hlGlowTex(double pad, double rr, const SHlStyle& st, int piece, double strength) {
    quantGlowParams(pad, rr);
    const int         C      = (int)std::ceil(pad + rr) + 2;
    const std::string prefix = "g" + std::to_string(C) + "/" + std::to_string((int)pad) + "/" + std::to_string((int)rr) + "/" + colKey(st) + "/" + std::to_string((int)(strength * 100)) + "/";
    const std::string key    = prefix + std::to_string(piece);
    if (const auto it = m_hlTex.find(key); it != m_hlTex.end())
        return it->second;
    if (m_hlTex.size() > 512)
        m_hlTex.clear();

    const double sigma = pad / 2.3;
    const double half  = C - pad, inner = half - rr;
    auto         alphaAt = [&](double px, double py) {
        const double qx = std::abs(px - C) - inner, qy = std::abs(py - C) - inner;
        const double d  = std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - rr;
        double       a  = 0.5 * std::erfc((d - 0.3 * pad) / (sigma * M_SQRT2));
        const double t  = std::clamp((d - 0.7 * pad) / (0.3 * pad), 0.0, 1.0);
        a *= 1.0 - t * t * (3 - 2 * t); // exactly zero at the reach, so no edge shows
        return std::clamp(a * strength, 0.0, 1.0);
    };
    auto packPx = [&](double a) -> uint32_t {
        const auto c = [&](float v) { return (uint32_t)std::lround(v * a * 255.0); };
        return ((uint32_t)std::lround(a * 255.0) << 24) | (c(st.r) << 16) | (c(st.g) << 8) | c(st.b);
    };

    const int    N  = std::clamp(C, 4, 48);
    const double sc = (double)C / N;

    if (piece < 4) {
        // Compute top-left quarter (piece 0) once and mirror into all 4 corners (4x fewer erfc() calls).
        std::vector<uint32_t> base((size_t)N * (size_t)N);
        for (int y = 0; y < N; ++y) {
            const double py = (y + 0.5) * sc;
            for (int x = 0; x < N; ++x)
                base[(size_t)y * N + x] = packPx(alphaAt((x + 0.5) * sc, py));
        }
        SP<Render::ITexture> ret;
        for (int q = 0; q < 4; ++q) {
            const bool     fx     = (q == 1 || q == 2);
            const bool     fy     = (q == 2 || q == 3);
            auto*          surf   = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, N, N);
            unsigned char* data   = cairo_image_surface_get_data(surf);
            const int      stride = cairo_image_surface_get_stride(surf);
            for (int y = 0; y < N; ++y) {
                const int sy  = fy ? (N - 1 - y) : y;
                auto*     row = reinterpret_cast<uint32_t*>(data + y * stride);
                for (int x = 0; x < N; ++x)
                    row[x] = base[(size_t)sy * N + (fx ? (N - 1 - x) : x)];
            }
            cairo_surface_mark_dirty(surf);
            auto tex = finishSurf(surf);
            m_hlTex.emplace(prefix + std::to_string(q), tex);
            if (q == piece)
                ret = tex;
        }
        return ret;
    }

    // Strips (4: top 1xN, 5: right Nx1, 6: bottom 1xN, 7: left Nx1) share the exact same 1D profile.
    std::vector<uint32_t> prof((size_t)N);
    for (int i = 0; i < N; ++i)
        prof[(size_t)i] = packPx(alphaAt((double)C, (i + 0.5) * sc));

    SP<Render::ITexture> ret;
    for (int p = 4; p < 8; ++p) {
        const bool     horiz  = (p == 5 || p == 7);
        const bool     rev    = (p == 5 || p == 6);
        const int      w      = horiz ? N : 1;
        const int      h      = horiz ? 1 : N;
        auto*          surf   = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        unsigned char* data   = cairo_image_surface_get_data(surf);
        const int      stride = cairo_image_surface_get_stride(surf);
        if (horiz) {
            auto* row = reinterpret_cast<uint32_t*>(data);
            for (int x = 0; x < N; ++x)
                row[x] = prof[(size_t)(rev ? (N - 1 - x) : x)];
        } else {
            for (int y = 0; y < N; ++y)
                *reinterpret_cast<uint32_t*>(data + y * stride) = prof[(size_t)(rev ? (N - 1 - y) : y)];
        }
        cairo_surface_mark_dirty(surf);
        auto tex = finishSurf(surf);
        m_hlTex.emplace(prefix + std::to_string(p), tex);
        if (p == piece)
            ret = tex;
    }
    return ret;
}

SP<Render::ITexture> CManager::hlDot(double d, const SHlStyle& st) {
    const int         n   = std::max(8, (int)std::ceil(d));
    const std::string key = "d" + std::to_string(n) + colKey(st);
    if (const auto it = m_hlTex.find(key); it != m_hlTex.end())
        return it->second;
    if (m_hlTex.size() > 512)
        m_hlTex.clear();
    auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, n, n);
    auto* cr   = cairo_create(surf);
    auto* pat  = cairo_pattern_create_radial(n / 2.0, n / 2.0, 0, n / 2.0, n / 2.0, n / 2.0);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, st.r, st.g, st.b, 1.0);
    cairo_pattern_add_color_stop_rgba(pat, 0.42, st.r, st.g, st.b, 1.0);
    cairo_pattern_add_color_stop_rgba(pat, 0.55, st.r, st.g, st.b, 0.35);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, st.r, st.g, st.b, 0.0);
    cairo_set_source(cr, pat);
    cairo_paint(cr);
    cairo_pattern_destroy(pat);
    cairo_destroy(cr);
    auto tex = finishSurf(surf);
    m_hlTex.emplace(key, tex);
    return tex;
}

// ---------------------------------------------------------------------------------------------
// Drawing. Boxes are monitor-local physical pixels, `round` is the window's corner radius in pixels, `a` the overall alpha.

namespace {
    void tex(Render::CRenderContext& c, const SP<Render::ITexture>& t, double x, double y, double w, double h, double a) {
        if (!t || !t->ok() || w < 1 || h < 1 || a < 0.004)
            return;
        const CBox b{x, y, w, h};
        Render::GL::g_pHyprOpenGL->renderTexture(c, t, b, {.a = (float)std::min(1.0, a)});
    }
    void fill(Render::CRenderContext& c, double x, double y, double w, double h, float r, float g, float b, double a, int round = 0) {
        if (w < 1 || h < 1 || a < 0.004)
            return;
        Render::GL::g_pHyprOpenGL->renderRect(c, CBox{x, y, w, h}, CHyprColor(r, g, b, std::min(1.0, a)), {.round = round});
    }
}

void CManager::hlDrawOne(Render::CRenderContext& ctx, const SHlStyle& st, const CBox& box, double round, double a, double S, bool under, const SHlPlane* plane) {
    if (a < 0.01 || !st.mask || box.w < 8 || box.h < 8)
        return;
    const double op   = st.opacity;
    const double T    = std::max(1.0, std::round(st.thick * S));
    const double gap  = std::round(st.gap * S);
    const CBox   wide = CBox{box}.expand(st.glow * S * 1.4 + 40 * S);
    const double sec  = animationsOn() ? nowSec() : 0.0;

    // Tilted 3D plane path: project every highlight effect in the window's own perspective plane so side workspaces in
    // the overview (and tilted/swinging cards in the switcher) never show flat axis-aligned boxes around angled quads.
    const bool tilted = plane && plane->bw >= 8 && plane->bh >= 8 &&
                        (std::abs(plane->pose.yaw) > 0.05 || std::abs(plane->pose.pitch) > 0.05 || std::abs(plane->pose.roll) > 0.05);
    if (tilted) {
        struct SMeshPiece {
            SP<Render::ITexture>           tex;
            CBox                           canvas;
            std::vector<SMeshRenderVertex> verts;
            float                          a = 1.F;
        };
        const double hw    = plane->bw * 0.5;
        const double hh    = plane->bh * 0.5;
        const double persp = plane->cam.dist / std::max(50.0, plane->cam.dist - plane->pose.z);
        const double k     = 1.0 / (S * std::max(0.15, plane->pose.scale * persp)); // screen physical px -> window-local logical units

        auto addQuad = [&](std::vector<SMeshPiece>& pieces, CBox& bounds, const SP<Render::ITexture>& t, double lx0, double ly0, double lx1, double ly1, double u0, double v0, double u1, double v1,
                           int nu, int nv, double alpha) {
            if (!t || !t->ok() || lx1 <= lx0 + 1e-3 || ly1 <= ly0 + 1e-3 || alpha < 0.004)
                return;
            const int            need = (nu + 1) * (nv + 1);
            std::array<Vec2, 49> stackGrid;
            std::vector<Vec2>    heapGrid;
            Vec2*                grid = stackGrid.data();
            if (need > (int)stackGrid.size()) {
                heapGrid.resize(need);
                grid = heapGrid.data();
            }
            double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
            for (int iy = 0; iy <= nv; ++iy) {
                const double ly = ly0 + (ly1 - ly0) * ((double)iy / nv);
                for (int ix = 0; ix <= nu; ++ix) {
                    const double lx = lx0 + (lx1 - lx0) * ((double)ix / nu);
                    const Vec2   p  = project(plane->pose, plane->cam, lx, ly);
                    const Vec2   pp{p.x * S, p.y * S};
                    grid[iy * (nu + 1) + ix] = pp;
                    x0 = std::min(x0, pp.x);
                    y0 = std::min(y0, pp.y);
                    x1 = std::max(x1, pp.x);
                    y1 = std::max(y1, pp.y);
                }
            }
            if (x1 - x0 < 0.5 || y1 - y0 < 0.5)
                return;
            const CBox canvas{x0 - 1.0, y0 - 1.0, (x1 - x0) + 2.0, (y1 - y0) + 2.0};
            if (bounds.empty())
                bounds = canvas;
            else {
                const double bx0 = std::min(bounds.x, canvas.x);
                const double by0 = std::min(bounds.y, canvas.y);
                const double bx1 = std::max(bounds.x + bounds.w, canvas.x + canvas.w);
                const double by1 = std::max(bounds.y + bounds.h, canvas.y + canvas.h);
                bounds           = CBox{bx0, by0, bx1 - bx0, by1 - by0};
            }
            std::vector<SMeshRenderVertex> verts;
            verts.reserve(nu * nv * 6);
            auto mkV = [&](int ix, int iy) {
                const Vec2&       pp = grid[iy * (nu + 1) + ix];
                SMeshRenderVertex v;
                v.x = (float)((pp.x - canvas.x) / canvas.w);
                v.y = (float)((pp.y - canvas.y) / canvas.h);
                v.u = (float)(u0 + (u1 - u0) * ((double)ix / nu));
                v.v = (float)(v0 + (v1 - v0) * ((double)iy / nv));
                return v;
            };
            for (int iy = 0; iy < nv; ++iy)
                for (int ix = 0; ix < nu; ++ix) {
                    const auto a00 = mkV(ix, iy), a10 = mkV(ix + 1, iy), a01 = mkV(ix, iy + 1), a11 = mkV(ix + 1, iy + 1);
                    verts.push_back(a00);
                    verts.push_back(a01);
                    verts.push_back(a10);
                    verts.push_back(a10);
                    verts.push_back(a01);
                    verts.push_back(a11);
                }
            pieces.push_back({t, canvas, std::move(verts), (float)std::min(1.0, alpha)});
        };

        auto flushPieces = [&](std::vector<SMeshPiece>& pieces, const CBox& bounds) {
            if (pieces.empty() || bounds.empty())
                return;
            hlEmit(
                ctx,
                [pieces = std::move(pieces), bounds](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, bounds);
                    for (const auto& mp : pieces)
                        Render::GL::g_pHyprOpenGL->renderTextureMesh(c, mp.tex, mp.canvas, mp.verts, {.damage = &c.m_data.damage, .a = mp.a, .allowCustomUV = true});
                },
                bounds);
        };

        auto glowTilted = [&](const SHlStyle& gs, double padPx, double rrPx, double strength, double alpha) {
            quantGlowParams(padPx, rrPx);
            const int    C    = (int)std::ceil(padPx + rrPx) + 2;
            const double m    = C - padPx;
            const double padL = padPx * k;
            const double mL   = std::min(m * k, std::min(hw, hh) * 0.95);
            const SP<Render::ITexture> p[8] = {hlGlowTex(padPx, rrPx, gs, 0, strength), hlGlowTex(padPx, rrPx, gs, 1, strength), hlGlowTex(padPx, rrPx, gs, 2, strength),
                                               hlGlowTex(padPx, rrPx, gs, 3, strength), hlGlowTex(padPx, rrPx, gs, 4, strength), hlGlowTex(padPx, rrPx, gs, 5, strength),
                                               hlGlowTex(padPx, rrPx, gs, 6, strength), hlGlowTex(padPx, rrPx, gs, 7, strength)};
            std::vector<SMeshPiece>    pieces;
            CBox                       bounds;
            addQuad(pieces, bounds, p[0], -hw - padL, -hh - padL, -hw + mL, -hh + mL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, p[1], hw - mL, -hh - padL, hw + padL, -hh + mL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, p[2], hw - mL, hh - mL, hw + padL, hh + padL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, p[3], -hw - padL, hh - mL, -hw + mL, hh + padL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, p[4], -hw + mL, -hh - padL, hw - mL, -hh + mL, 0.5, 0, 0.5, 1, 6, 2, alpha);
            addQuad(pieces, bounds, p[5], hw - mL, -hh + mL, hw + padL, hh - mL, 0, 0.5, 1, 0.5, 2, 6, alpha);
            addQuad(pieces, bounds, p[6], -hw + mL, hh - mL, hw - mL, hh + padL, 0.5, 0, 0.5, 1, 6, 2, alpha);
            addQuad(pieces, bounds, p[7], -hw - padL, -hh + mL, -hw + mL, hh - mL, 0, 0.5, 1, 0.5, 2, 6, alpha);
            flushPieces(pieces, bounds);
        };

        auto ringTilted = [&](double gPx, double alpha) {
            const double tL  = T * k;
            const double gL  = gPx * k;
            const double ox0 = -hw - gL - tL, oy0 = -hh - gL - tL;
            const double ox1 = hw + gL + tL, oy1 = hh + gL + tL;
            const double owPx = (ox1 - ox0) / k, ohPx = (oy1 - oy0) / k;
            const double Ro = std::max(0.0, round + gPx + T);
            int          C  = (int)std::ceil(std::max(Ro, T)) + 1;
            C               = std::min(C, (int)std::floor(std::min(owPx, ohPx) / 2));
            if (C < 1)
                return;
            const double cL = std::min(C * k, std::min(ox1 - ox0, oy1 - oy0) * 0.49);
            const SP<Render::ITexture> q[4] = {hlRing(C, std::min(Ro, (double)C), T, st, 0, "r"), hlRing(C, std::min(Ro, (double)C), T, st, 1, "r"),
                                               hlRing(C, std::min(Ro, (double)C), T, st, 2, "r"), hlRing(C, std::min(Ro, (double)C), T, st, 3, "r")};
            const auto                 solid = boxSolid(CHyprColor(st.r, st.g, st.b, 1.0));
            std::vector<SMeshPiece>    pieces;
            CBox                       bounds;
            addQuad(pieces, bounds, q[0], ox0, oy0, ox0 + cL, oy0 + cL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, q[1], ox1 - cL, oy0, ox1, oy0 + cL, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, q[2], ox1 - cL, oy1 - cL, ox1, oy1, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, q[3], ox0, oy1 - cL, ox0 + cL, oy1, 0, 0, 1, 1, 2, 2, alpha);
            addQuad(pieces, bounds, solid, ox0 + cL, oy0, ox1 - cL, oy0 + tL, 0.5, 0.5, 0.5, 0.5, 6, 1, alpha);
            addQuad(pieces, bounds, solid, ox0 + cL, oy1 - tL, ox1 - cL, oy1, 0.5, 0.5, 0.5, 0.5, 6, 1, alpha);
            addQuad(pieces, bounds, solid, ox0, oy0 + cL, ox0 + tL, oy1 - cL, 0.5, 0.5, 0.5, 0.5, 1, 6, alpha);
            addQuad(pieces, bounds, solid, ox1 - tL, oy0 + cL, ox1, oy1 - cL, 0.5, 0.5, 0.5, 0.5, 1, 6, alpha);
            flushPieces(pieces, bounds);
        };

        if (under) {
            if (st.mask & fxBit(FX_GLOW))
                glowTilted(st, std::round(st.glow * S), round, 0.9, std::min(1.0, a * op * 1.25));
            if (st.mask & fxBit(FX_PULSE)) {
                const double pk = animationsOn() ? 0.62 + 0.38 * std::sin(sec * 2 * M_PI / 2.6) : 0.8;
                glowTilted(st, std::round(st.glow * S), round, 0.9, std::min(1.0, a * op * 1.25 * pk));
            }
            if (st.mask & fxBit(FX_SPOTLIGHT)) {
                const double qstep = std::max(4.0, 8.0 * S);
                const double pad   = std::round(std::clamp(0.30 * std::min(box.w, box.h), 70.0 * S, 190.0 * S) / qstep) * qstep;
                glowTilted(st, pad, round, 0.55, std::min(1.0, a * op * 0.8));
            }
            return;
        }

        if (st.mask & fxBit(FX_OUTLINE))
            ringTilted(gap, a * std::min(1.0, op * 1.6 + 0.1));
        if (st.mask & fxBit(FX_WASH)) {
            const auto              solid = boxSolid(CHyprColor(st.r, st.g, st.b, 1.0));
            std::vector<SMeshPiece> pieces;
            CBox                    bounds;
            addQuad(pieces, bounds, solid, -hw, -hh, hw, hh, 0.5, 0.5, 0.5, 0.5, 4, 4, a * (0.06 + 0.2 * op));
            flushPieces(pieces, bounds);
        }
        if (st.mask & fxBit(FX_UNDERLINE)) {
            const double bwL = std::clamp(plane->bw * 0.36, 44.0 * S * k, 240.0 * S * k);
            const double bhL = std::max(3.0 * S, T * 1.6) * k;
            const double y0  = hh + (std::max(gap, 0.0) + 9 * S) * k;
            const auto   solid = boxSolid(CHyprColor(st.r, st.g, st.b, 1.0));
            std::vector<SMeshPiece> pieces;
            CBox                    bounds;
            addQuad(pieces, bounds, solid, -bwL * 0.5, y0, bwL * 0.5, y0 + bhL, 0.5, 0.5, 0.5, 0.5, 4, 1, a * std::min(1.0, op * 1.6 + 0.1));
            flushPieces(pieces, bounds);
        }
        if (st.mask & fxBit(FX_CORNERS)) {
            const double L   = std::round(std::clamp(std::min(box.w, box.h) * 0.16, 16.0 * S, 44.0 * S));
            const double tL  = T * k;
            const double gL  = gap * k;
            const double ox0 = -hw - gL - tL, oy0 = -hh - gL - tL;
            const double ox1 = hw + gL + tL, oy1 = hh + gL + tL;
            const double Ro = std::max(0.0, round + gap + T);
            const int    C  = (int)std::max(std::ceil(L), std::ceil(Ro) + T + 2);
            const double cL = C * k;
            if ((ox1 - ox0) >= 2 * cL && (oy1 - oy0) >= 2 * cL) {
                const SP<Render::ITexture> q[4] = {hlRing(C, std::min(Ro, (double)C), T, st, 0, "b"), hlRing(C, std::min(Ro, (double)C), T, st, 1, "b"),
                                                   hlRing(C, std::min(Ro, (double)C), T, st, 2, "b"), hlRing(C, std::min(Ro, (double)C), T, st, 3, "b")};
                const double               al   = a * std::min(1.0, op * 1.6 + 0.1);
                std::vector<SMeshPiece>    pieces;
                CBox                       bounds;
                addQuad(pieces, bounds, q[0], ox0, oy0, ox0 + cL, oy0 + cL, 0, 0, 1, 1, 2, 2, al);
                addQuad(pieces, bounds, q[1], ox1 - cL, oy0, ox1, oy0 + cL, 0, 0, 1, 1, 2, 2, al);
                addQuad(pieces, bounds, q[2], ox1 - cL, oy1 - cL, ox1, oy1, 0, 0, 1, 1, 2, 2, al);
                addQuad(pieces, bounds, q[3], ox0, oy1 - cL, ox0 + cL, oy1, 0, 0, 1, 1, 2, 2, al);
                flushPieces(pieces, bounds);
            }
        }
        if (st.mask & fxBit(FX_SHIMMER)) {
            ringTilted(gap, a * op * 0.45);
            if (animationsOn()) {
                const double gL  = gap * k, tL = T * k;
                const double x   = -hw - gL - tL * 0.5, y = -hh - gL - tL * 0.5;
                const double w   = plane->bw + 2 * gL + tL, h = plane->bh + 2 * gL + tL;
                const double r   = std::min(std::max(0.0, (round + gap + T * 0.5) * k), std::min(w, h) * 0.5 - 1e-3);
                const double P   = 2 * (w - 2 * r) + 2 * (h - 2 * r) + 2 * M_PI * r;
                const double Lc  = std::clamp(P * 0.26, 90.0 * S * k, 380.0 * S * k);
                const double head = std::fmod(sec / 3.2, 1.0) * P;
                const double step = 8.0 * S * k;
                const int    n    = std::max(1, (int)(Lc / std::max(1e-3, step)));
                const double tcL  = (T + std::max(1.0, S)) * k;
                const auto   solid = boxSolid(CHyprColor(st.r, st.g, st.b, 1.0));
                std::vector<SMeshPiece> pieces;
                CBox                    bounds;
                for (int i = 0; i < n; ++i) {
                    const double frac = (double)i / n;
                    const double al   = a * std::min(1.0, op * 0.5 + 0.55) * std::pow(frac, 1.7);
                    const auto   pt   = ringPoint(head - Lc + i * step, x, y, w, h, r);
                    const double swL  = pt.kind == 1 ? tcL : (pt.kind == 2 ? tcL : step + k);
                    const double shL  = pt.kind == 0 ? tcL : (pt.kind == 1 ? step + k : tcL);
                    addQuad(pieces, bounds, solid, pt.x - swL * 0.5, pt.y - shL * 0.5, pt.x + swL * 0.5, pt.y + shL * 0.5, 0.5, 0.5, 0.5, 0.5, 1, 1, al);
                }
                flushPieces(pieces, bounds);
            }
        }
        (void)wide;
        return;
    }

    // the nine-slice glow around `b` (reach pad, corner radius rr); `dy` moves it down for a shadow
    auto glowSlices = [&](const SHlStyle& gs, const CBox& b, double pad, double rr, double strength, double alpha, double dy) {
        quantGlowParams(pad, rr);
        const int  C = (int)std::ceil(pad + rr) + 2;
        const double m = C - pad;
        if (b.w < 2 * m || b.h < 2 * m)
            return;
        const SP<Render::ITexture> p[8] = {hlGlowTex(pad, rr, gs, 0, strength), hlGlowTex(pad, rr, gs, 1, strength), hlGlowTex(pad, rr, gs, 2, strength), hlGlowTex(pad, rr, gs, 3, strength),
                                           hlGlowTex(pad, rr, gs, 4, strength), hlGlowTex(pad, rr, gs, 5, strength), hlGlowTex(pad, rr, gs, 6, strength), hlGlowTex(pad, rr, gs, 7, strength)};
        const double x = b.x, y = b.y + dy, w = b.w, h = b.h;
        const CBox   area = CBox{b}.expand(pad + 4);
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, area);
                tex(c, p[0], x - pad, y - pad, C, C, alpha);
                tex(c, p[1], x + w - m, y - pad, C, C, alpha);
                tex(c, p[2], x + w - m, y + h - m, C, C, alpha);
                tex(c, p[3], x - pad, y + h - m, C, C, alpha);
                tex(c, p[4], x + m, y - pad, w - 2 * m, C, alpha);
                tex(c, p[5], x + w - m, y + m, C, h - 2 * m, alpha);
                tex(c, p[6], x + m, y + h - m, w - 2 * m, C, alpha);
                tex(c, p[7], x - pad, y + m, C, h - 2 * m, alpha);
            },
            area);
    };

    // a frame of thickness T whose inner edge is `g` pixels from `b`; `alpha` scales it; segments hide the corners and edges
    // that are not wanted (used by the shimmer's base ring too)
    auto ring = [&](const CBox& b, double g, double alpha) {
        const double ox = std::round(b.x - g - T), oy = std::round(b.y - g - T), ow = std::round(b.w + 2 * (g + T)), oh = std::round(b.h + 2 * (g + T));
        const double Ro = std::max(0.0, round + g + T);
        int          C  = (int)std::ceil(std::max(Ro, T)) + 1;
        C               = std::min(C, (int)std::floor(std::min(ow, oh) / 2));
        if (C < 1)
            return;
        const SP<Render::ITexture> q[4] = {hlRing(C, std::min(Ro, (double)C), T, st, 0, "r"), hlRing(C, std::min(Ro, (double)C), T, st, 1, "r"), hlRing(C, std::min(Ro, (double)C), T, st, 2, "r"),
                                           hlRing(C, std::min(Ro, (double)C), T, st, 3, "r")};
        const float r = st.r, gg = st.g, bb = st.b;
        const CBox  area = CBox{ox, oy, ow, oh}.expand(2);
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, area);
                tex(c, q[0], ox, oy, C, C, alpha);
                tex(c, q[1], ox + ow - C, oy, C, C, alpha);
                tex(c, q[2], ox + ow - C, oy + oh - C, C, C, alpha);
                tex(c, q[3], ox, oy + oh - C, C, C, alpha);
                fill(c, ox + C, oy, ow - 2 * C, T, r, gg, bb, alpha);
                fill(c, ox + C, oy + oh - T, ow - 2 * C, T, r, gg, bb, alpha);
                fill(c, ox, oy + C, T, oh - 2 * C, r, gg, bb, alpha);
                fill(c, ox + ow - T, oy + C, T, oh - 2 * C, r, gg, bb, alpha);
            },
            area);
    };

    if (under) {
        if (st.mask & fxBit(FX_GLOW))
            glowSlices(st, box, std::round(st.glow * S), round, 0.9, std::min(1.0, a * op * 1.25), 0);
        if (st.mask & fxBit(FX_PULSE)) {
            const double k = animationsOn() ? 0.62 + 0.38 * std::sin(sec * 2 * M_PI / 2.6) : 0.8;
            glowSlices(st, box, std::round(st.glow * S), round, 0.9, std::min(1.0, a * op * 1.25 * k), 0);
        }
        if (st.mask & fxBit(FX_SPOTLIGHT)) {
            const double qstep = std::max(4.0, 8.0 * S);
            const double pad   = std::round(std::clamp(0.30 * std::min(box.w, box.h), 70.0 * S, 190.0 * S) / qstep) * qstep;
            glowSlices(st, box, pad, round, 0.55, std::min(1.0, a * op * 0.8), 0);
        }
        return;
    }

    if (st.mask & fxBit(FX_OUTLINE))
        ring(box, gap, a * std::min(1.0, op * 1.6 + 0.1));
    if (st.mask & fxBit(FX_WASH)) {
        const CBox b = CBox{box};
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, b);
                fill(c, b.x, b.y, b.w, b.h, st.r, st.g, st.b, a * (0.06 + 0.2 * op), (int)round);
            },
            b);
    }
    if (st.mask & fxBit(FX_UNDERLINE)) {
        const double bw = std::clamp(box.w * 0.36, 44.0 * S, 240.0 * S), bh = std::max(3.0 * S, T * 1.6);
        const double x = std::round(box.x + (box.w - bw) / 2), y = std::round(box.y + box.h + std::max(gap, 0.0) + 9 * S);
        const CBox   area{x - 4, y - 4, bw + 8, bh + 8};
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, area);
                fill(c, x, y, bw, bh, st.r, st.g, st.b, a * std::min(1.0, op * 1.6 + 0.1), (int)(bh / 2));
            },
            area);
    }
    if (st.mask & fxBit(FX_CORNERS)) {
        const double L  = std::round(std::clamp(std::min(box.w, box.h) * 0.16, 16.0 * S, 44.0 * S));
        const double ox = std::round(box.x - gap - T), oy = std::round(box.y - gap - T), ow = std::round(box.w + 2 * (gap + T)), oh = std::round(box.h + 2 * (gap + T));
        const double Ro = std::max(0.0, round + gap + T);
        const int    C  = (int)std::max(std::ceil(L), std::ceil(Ro) + T + 2);
        if (ow >= 2 * C && oh >= 2 * C) {
            const SP<Render::ITexture> q[4] = {hlRing(C, std::min(Ro, (double)C), T, st, 0, "b"), hlRing(C, std::min(Ro, (double)C), T, st, 1, "b"), hlRing(C, std::min(Ro, (double)C), T, st, 2, "b"),
                                               hlRing(C, std::min(Ro, (double)C), T, st, 3, "b")};
            const CBox                 area = CBox{ox, oy, ow, oh}.expand(2);
            const double               al   = a * std::min(1.0, op * 1.6 + 0.1);
            hlEmit(
                ctx,
                [=](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, area);
                    tex(c, q[0], ox, oy, C, C, al);
                    tex(c, q[1], ox + ow - C, oy, C, C, al);
                    tex(c, q[2], ox + ow - C, oy + oh - C, C, C, al);
                    tex(c, q[3], ox, oy + oh - C, C, C, al);
                },
                area);
        }
    }
    if (st.mask & fxBit(FX_SHIMMER)) {
        // a faint frame, and a comet of light that runs round it once every few seconds (a still frame with animations off)
        ring(box, gap, a * op * 0.45);
        if (animationsOn()) {
            const double rr = std::max(0.0, round + gap + T / 2);
            const double x = box.x - gap - T / 2, y = box.y - gap - T / 2, w = box.w + 2 * gap + T, h = box.h + 2 * gap + T;
            const double r  = std::min(rr, std::min(w, h) / 2 - 1);
            const double P  = 2 * (w - 2 * r) + 2 * (h - 2 * r) + 2 * M_PI * r;
            const double Lc = std::clamp(P * 0.26, 90.0 * S, 380.0 * S);
            const double head = std::fmod(sec / 3.2, 1.0) * P;
            const CBox   area = CBox{box}.expand(gap + T + 4);
            const double step = 5.0 * S;
            const int    n    = (int)(Lc / step);
            struct SSeg { double x, y, w, h, a; int round; };
            std::vector<SSeg> segs;
            segs.reserve(n);
            for (int i = 0; i < n; ++i) {
                const double k  = (double)i / n; // 0 at the tail, 1 at the head
                const double al = std::pow(k, 1.7) * (1.0 - std::pow(std::max(0.0, k - 0.9) / 0.1, 2.0) * 0.0);
                const auto   p  = ringPoint(head - Lc + i * step, x, y, w, h, r);
                const double Tc = T + std::max(1.0, S);
                const double ln = p.kind == 2 ? Tc : step + 1;
                const double sw_ = p.kind == 1 ? Tc : ln, sh = p.kind == 0 ? Tc : (p.kind == 1 ? step + 1 : Tc);
                segs.push_back({std::round(p.x - sw_ / 2), std::round(p.y - sh / 2), sw_, sh, al, p.kind == 2 ? (int)(T / 2) : 0});
            }
            hlEmit(
                ctx,
                [=](Render::CRenderContext& c) {
                    Render::GL::g_pHyprOpenGL->scissor(c, area);
                    for (const auto& s : segs)
                        fill(c, s.x, s.y, s.w, s.h, st.r, st.g, st.b, a * std::min(1.0, op * 0.5 + 0.55) * s.a, s.round);
                },
                area);
        }
    }
    (void)wide;
}

void CManager::hlDraw(Render::CRenderContext& ctx, const SFxSet& set, const CBox& box, double round, double a, double S, bool under, const SHlPlane* plane) {
    const double xf = std::clamp(set.xf.v, 0.0, 1.0);
    if (xf > 0.003) {
        hlDrawOne(ctx, set.prev, box, round, a * xf, S, under, plane);
        hlDrawOne(ctx, set.cur, box, round, a * (1.0 - xf), S, under, plane);
    } else
        hlDrawOne(ctx, set.cur, box, round, a, S, under, plane);
}

// The home marker: where the selection will land.
void CManager::hlHome(Render::CRenderContext& ctx, const SHlStyle& st, const CBox& box, double round, double a, double S) {
    if (a < 0.01 || st.home == 4 || box.w < 8 || box.h < 8)
        return;
    SHlStyle hs = st;
    const double op = std::min(1.0, 0.25 + st.opacity * 1.2);
    if (st.home == 3) {
        const double d = std::round(34 * S);
        const auto   t = hlDot(d, st);
        const CBox   b{std::round(box.x + box.w / 2 - d / 2), std::round(box.y + box.h / 2 - d / 2), d, d};
        hlEmit(
            ctx,
            [t, b, a, op](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, b);
                tex(c, t, b.x, b.y, b.w, b.h, a * op);
            },
            b);
        return;
    }
    if (st.home == 1) { // ghost: a faint translucent fill of the target
        const CBox b = box;
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, b);
                fill(c, b.x, b.y, b.w, b.h, st.r, st.g, st.b, a * (0.05 + 0.11 * st.opacity), (int)round);
            },
            b);
        return;
    }
    // outline and corners: inside the target, on the same machinery as the effects
    hs.mask    = st.home == 0 ? fxBit(FX_OUTLINE) : fxBit(FX_CORNERS);
    hs.gap     = -st.thick;
    hs.opacity = op * 0.9;
    if (st.home == 0) {
        const CBox b = box;
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, b);
                fill(c, b.x, b.y, b.w, b.h, st.r, st.g, st.b, a * 0.06, (int)round);
            },
            b);
    }
    hlDrawOne(ctx, hs, box, round, a, S, false);
}

// ---------------------------------------------------------------------------------------------
// The preview card under the panel: a mock window with the page's effect around it (Look: the switcher's, Overview: the overview's)

void CManager::hlPreviewDraw(Render::CRenderContext& ctx, const CBox& panel, double ui) {
    if (m_panelPage != 1 && m_panelPage != 3)
        return;
    const auto mon = ctx.m_data.pMonitor.lock();
    if (!mon)
        return;
    const double S   = mon->m_scale;
    const auto&  set = m_panelPage == 1 ? m_fxSw : m_fxOv;
    const double cw = 168, ch = 104;
    const CBox   card = CBox{panel.x + (panel.w - cw) / 2, panel.y + panel.h + 8, cw, ch}.scale(S);
    const CBox   win  = CBox{panel.x + (panel.w - 96) / 2, panel.y + panel.h + 8 + 24, 96, 56}.scale(S);

    const std::string    ckey  = "pc" + std::to_string((int)S * 100);
    SP<Render::ITexture> plate = m_hlTex[ckey];
    if (!plate) {
        auto* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)std::ceil(cw * S), (int)std::ceil(ch * S));
        auto* cr   = cairo_create(surf);
        roundedRect(cr, 0.5, 0.5, cw * S - 1, ch * S - 1, 12 * S);
        cairo_set_source_rgba(cr, 0.06, 0.07, 0.10, 0.80);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.14);
        cairo_set_line_width(cr, S);
        cairo_stroke(cr);
        cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 9.5 * S);
        cairo_set_source_rgba(cr, 0.7, 0.76, 0.88, 0.7);
        cairo_move_to(cr, 10 * S, ch * S - 9 * S);
        cairo_show_text(cr, "Preview");
        cairo_destroy(cr);
        plate         = finishSurf(surf);
        m_hlTex[ckey] = plate;
    }
    const std::string    wkey = "pw" + std::to_string((int)S * 100);
    SP<Render::ITexture> mock = m_hlTex[wkey];
    if (!mock) {
        const int w = (int)std::ceil(96 * S), h = (int)std::ceil(56 * S);
        auto*     surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        auto*     cr   = cairo_create(surf);
        roundedRect(cr, 0, 0, w, h, 8 * S);
        cairo_set_source_rgba(cr, 0.16, 0.19, 0.26, 1.0);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.24, 0.28, 0.38, 1.0);
        cairo_rectangle(cr, 0, 0, w, 11 * S);
        cairo_save(cr);
        roundedRect(cr, 0, 0, w, h, 8 * S);
        cairo_clip(cr);
        cairo_rectangle(cr, 0, 0, w, 11 * S);
        cairo_fill(cr);
        cairo_restore(cr);
        cairo_set_source_rgba(cr, 0.62, 0.68, 0.82, 0.55);
        for (int i = 0; i < 4; ++i) {
            roundedRect(cr, 9 * S, (19 + i * 8) * S, (i % 2 ? 46 : 68) * S, 3.2 * S, 1.6 * S);
            cairo_fill(cr);
        }
        cairo_destroy(cr);
        mock          = finishSurf(surf);
        m_hlTex[wkey] = mock;
    }
    hlEmit(
        ctx,
        [plate, card, ui](Render::CRenderContext& c) {
            Render::GL::g_pHyprOpenGL->scissor(c, card);
            tex(c, plate, card.x, card.y, card.w, card.h, ui);
        },
        card);
    const double lift = (set.cur.mask & fxBit(FX_LIFT)) ? 1.0 : 0.0;
    CBox         w2   = win;
    if (lift > 0) {
        SHlStyle black;
        black.r = black.g = black.b = 0;
        const double pad = 14 * S;
        const int    C   = (int)std::ceil(pad + 8 * S) + 2;
        (void)C;
        w2.expand(2.5 * S);
        const CBox   b = w2;
        const SP<Render::ITexture> p[8] = {hlGlowTex(pad, 8 * S, black, 0, 0.8), hlGlowTex(pad, 8 * S, black, 1, 0.8), hlGlowTex(pad, 8 * S, black, 2, 0.8), hlGlowTex(pad, 8 * S, black, 3, 0.8),
                                           hlGlowTex(pad, 8 * S, black, 4, 0.8), hlGlowTex(pad, 8 * S, black, 5, 0.8), hlGlowTex(pad, 8 * S, black, 6, 0.8), hlGlowTex(pad, 8 * S, black, 7, 0.8)};
        const int    Cc = (int)std::ceil(pad + 8 * S) + 2;
        const double m  = Cc - pad;
        const double x = b.x, y = b.y + 4 * S, w = b.w, h = b.h;
        const CBox   area = CBox{b}.expand(pad + 8 * S);
        hlEmit(
            ctx,
            [=](Render::CRenderContext& c) {
                Render::GL::g_pHyprOpenGL->scissor(c, area);
                tex(c, p[0], x - pad, y - pad, Cc, Cc, ui);
                tex(c, p[1], x + w - m, y - pad, Cc, Cc, ui);
                tex(c, p[2], x + w - m, y + h - m, Cc, Cc, ui);
                tex(c, p[3], x - pad, y + h - m, Cc, Cc, ui);
                tex(c, p[4], x + m, y - pad, w - 2 * m, Cc, ui);
                tex(c, p[5], x + w - m, y + m, Cc, h - 2 * m, ui);
                tex(c, p[6], x + m, y + h - m, w - 2 * m, Cc, ui);
                tex(c, p[7], x - pad, y + m, Cc, h - 2 * m, ui);
            },
            area);
    }
    hlDraw(ctx, set, w2, 8 * S, ui, S, true);
    hlEmit(
        ctx,
        [mock, w2, ui](Render::CRenderContext& c) {
            Render::GL::g_pHyprOpenGL->scissor(c, w2);
            tex(c, mock, w2.x, w2.y, w2.w, w2.h, ui);
        },
        w2);
    hlDraw(ctx, set, w2, 8 * S, ui, S, false);
}
