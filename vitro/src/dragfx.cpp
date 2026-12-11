#include "vitro.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <cairo/cairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

using namespace vitro;
using namespace Render;

namespace {
    // Emit a single textured quad into `v` (logical monitor-local coords -> normalized EXT coords).
    void pushQuad(std::vector<SMeshRenderVertex>& v, const CBox& ext,
                  Vec2 p0, Vec2 p1, Vec2 p2, Vec2 p3,
                  Vec2 u0, Vec2 u1, Vec2 u2, Vec2 u3) {
        const double invW = 1.0 / std::max(1e-4, ext.w);
        const double invH = 1.0 / std::max(1e-4, ext.h);
        auto         V    = [&](Vec2 p, Vec2 uv) {
            SMeshRenderVertex o;
            o.x = (float)((p.x - ext.x) * invW);
            o.y = (float)((p.y - ext.y) * invH);
            o.u = (float)uv.x;
            o.v = (float)uv.y;
            return o;
        };
        const auto a = V(p0, u0), b = V(p3, u3), c = V(p1, u1), d = V(p2, u2);
        v.push_back(a);
        v.push_back(b);
        v.push_back(c);
        v.push_back(c);
        v.push_back(b);
        v.push_back(d);
    }

    // Helper: push a 4-strip perimeter border ring (width `bw` in local logical px) of a window box.
    void pushBorderRing(std::vector<SMeshRenderVertex>& v, const SProjector& proj, const CBox& ext,
                        const CBox& box, const CBox& inBox, const Vector2D& texSz, double scale,
                        double bw, double uvInsetPx, Vec2 localOff = {}, double dz = 0.0, bool solidUv = false) {
        const double hw = box.w * 0.5, hh = box.h * 0.5;
        const double b  = std::min({bw, hw * 0.45, hh * 0.45});
        const double u0 = (box.x * scale - inBox.x) / texSz.x;
        const double uS = (box.w * scale) / texSz.x;
        const double v0 = (box.y * scale - inBox.y) / texSz.y;
        const double vS = (box.h * scale) / texSz.y;

        auto pt = [&](double lx, double ly) { return proj.at(lx + localOff.x, ly + localOff.y, dz); };
        auto uv = [&](double lx, double ly) -> Vec2 {
            if (solidUv)
                return {0.5, 0.5};
            // Pull outer-edge UVs slightly inward for cylindrical glass bevel refraction
            double ux = (lx + hw) / std::max(1.0, box.w);
            double vy = (ly + hh) / std::max(1.0, box.h);
            if (uvInsetPx != 0.0) {
                const double dx = lx / std::max(1.0, hw);
                const double dy = ly / std::max(1.0, hh);
                ux              = std::clamp(ux - dx * (uvInsetPx / std::max(1.0, box.w)), 0.001, 0.999);
                vy              = std::clamp(vy - dy * (uvInsetPx / std::max(1.0, box.h)), 0.001, 0.999);
            }
            return {u0 + ux * uS, v0 + vy * vS};
        };

        // 4 outer corners (O) and 4 inner corners (I): TL, TR, BR, BL
        const Vec2 O[4] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
        const Vec2 I[4] = {{-hw + b, -hh + b}, {hw - b, -hh + b}, {hw - b, hh - b}, {-hw + b, hh - b}};
        for (int s = 0; s < 4; ++s) {
            const int n = (s + 1) % 4;
            pushQuad(v, ext,
                     pt(O[s].x, O[s].y), pt(O[n].x, O[n].y), pt(I[n].x, I[n].y), pt(I[s].x, I[s].y),
                     uv(O[s].x, O[s].y), uv(O[n].x, O[n].y), uv(I[n].x, I[n].y), uv(I[s].x, I[s].y));
        }
    }

    // Sample trail history `agoSec` seconds before `nowTime` (linearly interpolated).
    SState::SDragFx::STrail sampleTrail(const SState::SDragFx& d, double agoSec, Vec2 curPos) {
        SState::SDragFx::STrail res;
        res.pos = curPos;
        if (d.trailCount <= 0)
            return res;
        const double targetT = d.time - agoSec;
        const int    N       = SState::SDragFx::TRAIL_N;
        const int    newest  = (d.trailHead - 1 + N) % N;
        const int    count   = std::min(d.trailCount, N);

        auto at = [&](int ageIdx) -> const SState::SDragFx::STrail& {
            return d.trail[(newest - ageIdx + N) % N];
        };
        if (targetT >= at(0).t || count == 1)
            return at(0);
        for (int i = 0; i < count - 1; ++i) {
            const auto& a = at(i);
            const auto& b = at(i + 1);
            if (targetT >= b.t) {
                const double span = std::max(1e-5, a.t - b.t);
                const double f    = std::clamp((targetT - b.t) / span, 0.0, 1.0);
                res.pos           = {vitro::lerp(b.pos.x, a.pos.x, f), vitro::lerp(b.pos.y, a.pos.y, f)};
                res.yaw           = vitro::lerp(b.yaw, a.yaw, f);
                res.roll          = vitro::lerp(b.roll, a.roll, f);
                res.t             = targetT;
                return res;
            }
        }
        return at(count - 1);
    }

    // Build a smooth extruded luminous ribbon from a Verlet thread chain.
    void pushRibbon(std::vector<SMeshRenderVertex>& v, const CBox& ext, const SProjector& proj,
                    const std::array<SState::SDragFx::SThreadNode, SState::SDragFx::THR_N>& chain,
                    double halfWidth, double zLift, double startFrac, double endFrac) {
        constexpr int N = SState::SDragFx::THR_N;
        Vec2          pts[N];
        for (int i = 0; i < N; ++i)
            pts[i] = proj.at(chain[i].x, chain[i].y, zLift);

        for (int i = 0; i < N - 1; ++i) {
            const double t0 = (double)i / (N - 1);
            const double t1 = (double)(i + 1) / (N - 1);
            if (t1 <= startFrac || t0 >= endFrac)
                continue;
            Vec2 a = pts[i], b = pts[i + 1];
            if (t0 < startFrac) {
                const double f = (startFrac - t0) / std::max(1e-5, t1 - t0);
                a              = {vitro::lerp(a.x, b.x, f), vitro::lerp(a.y, b.y, f)};
            }
            if (t1 > endFrac) {
                const double f = (endFrac - t0) / std::max(1e-5, t1 - t0);
                b              = {vitro::lerp(a.x, b.x, f), vitro::lerp(a.y, b.y, f)};
            }
            const double dx  = b.x - a.x, dy = b.y - a.y;
            const double len = std::hypot(dx, dy);
            if (len < 0.2)
                continue;
            const double nx = -dy / len, ny = dx / len;
            // Taper gently toward the anchor end
            const double w0 = halfWidth * (0.75 + 0.35 * std::sin(t0 * M_PI));
            const double w1 = halfWidth * (0.75 + 0.35 * std::sin(t1 * M_PI));
            pushQuad(v, ext,
                     {a.x - nx * w0, a.y - ny * w0}, {a.x + nx * w0, a.y + ny * w0},
                     {b.x + nx * w1, b.y + ny * w1}, {b.x - nx * w1, b.y - ny * w1},
                     {0.0, 0.5}, {1.0, 0.5}, {1.0, 0.5}, {0.0, 0.5});
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Shared Cairo ramp & soft shadow textures (created lazily once on CManager, freed in warmShutdown)

SP<ITexture> CManager::dragRampTex(int id) {
    if (id < 0 || id >= (int)m_dragRamps.size())
        return nullptr;
    if (m_dragRamps[id] && m_dragRamps[id]->ok())
        return m_dragRamps[id];

    cairo_surface_t* surf = nullptr;
    if (id <= 3) {
        // 256 x 1 horizontal lighting / sheen / filament ramp
        constexpr int W = 256;
        surf            = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, 1);
        auto* px        = cairo_image_surface_get_data(surf);
        for (int i = 0; i < W; ++i) {
            const double u = (double)i / (W - 1);
            double       r = 1.0, g = 1.0, b = 1.0, a = 0.0;
            if (id == 0) {
                // Specular glass sheen: sharp gaussian peak at u = 0.5 with soft shoulders
                const double d = (u - 0.5) * 2.0;
                const double p = std::exp(-d * d * 18.0);
                const double s = std::exp(-d * d * 4.0) * 0.25;
                r = 0.88; g = 0.95; b = 1.0;
                a = std::clamp(p * 0.44 + s * 0.22, 0.0, 0.52);
            } else if (id == 1) {
                // Fold shadow: dark at u=0, transparent for u>=0.55
                const double k = std::clamp((0.55 - u) / 0.55, 0.0, 1.0);
                r = 0.02; g = 0.03; b = 0.07;
                a = k * k * 0.54;
            } else if (id == 2) {
                // Crest highlight: transparent for u<=0.45, soft white-blue at u=1
                const double k = std::clamp((u - 0.45) / 0.55, 0.0, 1.0);
                r = 0.85; g = 0.93; b = 1.0;
                a = k * k * 0.38;
            } else {
                // Luminous silk filament / hinge glint: bright cyan-white core at u = 0.5
                const double d = (u - 0.5) * 2.0;
                const double c = std::exp(-d * d * 10.0);
                const double h = std::exp(-d * d * 2.8) * 0.55;
                r = vitro::lerp(0.50, 0.96, c);
                g = vitro::lerp(0.78, 0.99, c);
                b = 1.0;
                a = std::clamp(c * 0.95 + h * 0.45, 0.0, 1.0);
            }
            // Premultiplied BGRA (CAIRO_FORMAT_ARGB32 on little-endian)
            const auto B = (uint8_t)std::clamp(std::lround(b * a * 255.0), 0L, 255L);
            const auto G = (uint8_t)std::clamp(std::lround(g * a * 255.0), 0L, 255L);
            const auto R = (uint8_t)std::clamp(std::lround(r * a * 255.0), 0L, 255L);
            const auto A = (uint8_t)std::clamp(std::lround(a * 255.0), 0L, 255L);
            px[i * 4 + 0] = B;
            px[i * 4 + 1] = G;
            px[i * 4 + 2] = R;
            px[i * 4 + 3] = A;
        }
        cairo_surface_mark_dirty(surf);
    } else if (id == 4) {
        // 64 x 64 feathered soft rounded shadow
        constexpr int S = 64;
        surf            = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
        auto* px        = cairo_image_surface_get_data(surf);
        const int str   = cairo_image_surface_get_stride(surf);
        for (int y = 0; y < S; ++y) {
            const double ny = std::abs((y + 0.5) / S - 0.5) * 2.0;
            for (int x = 0; x < S; ++x) {
                const double nx = std::abs((x + 0.5) / S - 0.5) * 2.0;
                // Rounded-box signed distance: solid core inside 0.58, feathered smooth falloff to 1.0
                const double qx = std::max(0.0, nx - 0.55);
                const double qy = std::max(0.0, ny - 0.55);
                const double d  = std::hypot(qx, qy) / 0.45;
                const double t  = std::clamp(1.0 - d, 0.0, 1.0);
                const double a  = t * t * (3.0 - 2.0 * t) * 0.50;
                const auto   A  = (uint8_t)std::clamp(std::lround(a * 255.0), 0L, 255L);
                px[y * str + x * 4 + 0] = 0;
                px[y * str + x * 4 + 1] = 0;
                px[y * str + x * 4 + 2] = 0;
                px[y * str + x * 4 + 3] = A;
            }
        }
        cairo_surface_mark_dirty(surf);
    } else {
        // id == 5: 32 x 32 smooth radial cyan-white glow bead (for Threads anchors & Emulsion drop)
        constexpr int S = 32;
        surf            = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, S, S);
        auto* px        = cairo_image_surface_get_data(surf);
        const int str   = cairo_image_surface_get_stride(surf);
        for (int y = 0; y < S; ++y) {
            const double dy = ((y + 0.5) / S - 0.5) * 2.0;
            for (int x = 0; x < S; ++x) {
                const double dx = ((x + 0.5) / S - 0.5) * 2.0;
                const double r  = std::hypot(dx, dy);
                const double c  = std::exp(-r * r * 9.0);
                const double h  = std::exp(-r * r * 2.6) * 0.55;
                const double a  = r >= 1.0 ? 0.0 : std::clamp(c * 0.98 + h * 0.48, 0.0, 1.0);
                const double cr = vitro::lerp(0.55, 1.0, c);
                const double cg = vitro::lerp(0.82, 1.0, c);
                const double cb = 1.0;
                px[y * str + x * 4 + 0] = (uint8_t)std::clamp(std::lround(cb * a * 255.0), 0L, 255L);
                px[y * str + x * 4 + 1] = (uint8_t)std::clamp(std::lround(cg * a * 255.0), 0L, 255L);
                px[y * str + x * 4 + 2] = (uint8_t)std::clamp(std::lround(cr * a * 255.0), 0L, 255L);
                px[y * str + x * 4 + 3] = (uint8_t)std::clamp(std::lround(a * 255.0), 0L, 255L);
            }
        }
        cairo_surface_mark_dirty(surf);
    }

    auto tex = g_pHyprRenderer->createTexture(surf);
    cairo_surface_destroy(surf);
    if (tex && tex->ok()) {
        tex->setTexParameter(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        tex->setTexParameter(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    m_dragRamps[id] = tex;
    return tex;
}

// ---------------------------------------------------------------------------------------------
// Physics & lifecycle

void CManager::dragFxReset(SState& s) {
    const bool had = s.dfx.active || s.dragFxMode >= 2;
    s.dfx          = SState::SDragFx{};
    s.dragFxMode   = 0;
    if (had) {
        m_blurDirty = true;
        syncBlur();
    }
}

bool CManager::dragFxSettled(const SState& s) const {
    if (s.dragFxMode < 2)
        return true;
    const auto& d = s.dfx;
    if (!d.active)
        return true;
    if (s.dragging)
        return false;

    switch (s.dragFxMode) {
        case 2: // Glass: settle after drop ripple finishes (0.28s) + lift settled
            return d.releaseT > 0.30 && d.grabA < 0.01;
        case 3: { // Cloth: check max node displacement & speed
            double maxE = 0.0;
            for (const auto& n : d.cloth) {
                maxE = std::max(maxE, std::abs(n.ox) + std::abs(n.oy) + std::abs(n.oz));
                maxE = std::max(maxE, (std::abs(n.ox - n.pox) + std::abs(n.oy - n.poy) + std::abs(n.oz - n.poz)) * 40.0);
            }
            return d.releaseT > 0.95 || (d.releaseT > 0.15 && maxE < 0.4);
        }
        case 4: { // Accordion: all 4 panel springs & hinge flashes settled
            bool ok = true;
            for (int i = 0; i < 4; ++i)
                ok &= d.accAng[i].settled(0.15);
            for (int i = 0; i < 3; ++i)
                ok &= d.accFlash[i] < 0.01;
            return ok && d.grabA < 0.01;
        }
        case 5: // Echoes: magnetized snap + click flash finishes in 0.34s
            return d.releaseT > 0.36;
        case 6: // Emulsion: release ripple crosses window in 0.42s
            return d.releaseT > 0.44 && d.emulDent < 0.01;
        case 7: // Deck: two-step bottom-to-top snap closes in 0.26s
            return d.releaseT > 0.28 && d.grabA < 0.01;
        case 8: // Peel: magnetic plate snaps flat
            return d.peel.settled(0.008) && d.peel.v < 0.01 && d.releaseT > 0.10;
        case 9: // Threads: retract into anchors in 0.26s
            return d.releaseT > 0.28 && d.grabA < 0.01;
        default: return true;
    }
}

Vec2 CManager::dragFxPadding(const SState& s) const {
    if (s.dragFxMode < 2 || !s.dfx.active)
        return {0.0, 0.0};
    switch (s.dragFxMode) {
        case 2: return {68.0, 68.0};   // Glass bevel + directional shadow + contact ring
        case 3: return {125.0, 125.0}; // Cloth corners swinging + shadow
        case 4: return {48.0, 48.0};   // Accordion perspective depth
        case 5: return {250.0, 250.0}; // Echoes frame trail (clamped <= 230px)
        case 6: return {24.0, 24.0};   // Emulsion dent/ripple stays mostly inside box
        case 7: return {56.0, 56.0};   // Deck fanning plates (clamped <= 36px)
        case 8: return {72.0, 72.0};   // Peel lifted corner + separation shadow
        case 9: return {90.0, 90.0};   // Threads whip loops near grab edge
        default: return {0.0, 0.0};
    }
}

void CManager::dragFxTick(SState& s, const PHLWINDOW& /*w*/, const CBox& box, bool isDragged, int fxMode, double maxTilt, double dt) {
    const double K = std::clamp(maxTilt / 14.0, 0.4, 2.2);
    auto&        d = s.dfx;

    // Newly started drag with one of the 8 rich modes (2..9)
    if (isDragged && fxMode >= 2) {
        if (!d.wasDragged || s.dragFxMode != fxMode) {
            d              = SState::SDragFx{};
            d.active       = true;
            d.grabStartPos = {box.x, box.y};
            d.lastBoxPos   = {box.x, box.y};
            d.haveBoxPos   = true;
            s.dragFxMode   = fxMode;
            if (fxMode == 6) {
                d.emulPts[0] = {s.dragGrab.x * box.w, s.dragGrab.y * box.h};
                d.emulCount  = 1;
            }
            m_blurDirty = true;
            syncBlur();
        }
        d.wasDragged = true;
        d.releaseT   = 0.0;
        d.time += dt;
        d.grabA = std::min(1.0, d.grabA + dt / 0.11);
    } else if (d.active && s.dragFxMode >= 2) {
        if (d.wasDragged) {
            // Preserve last velocity impulse right before state.cpp zeroes velX/velY
            d.lastVel    = {s.velX, s.velY};
            d.wasDragged = false;
            d.releaseT   = 0.0001;
        } else {
            d.releaseT += dt;
        }
        d.time += dt;
        d.grabA = std::max(0.0, d.grabA - dt / 0.18);
    } else {
        return;
    }

    const Vec2 delta = d.haveBoxPos ? Vec2{box.x - d.lastBoxPos.x, box.y - d.lastBoxPos.y} : Vec2{};
    d.lastBoxPos     = {box.x, box.y};
    d.haveBoxPos     = true;
    if (isDragged)
        d.distDragged += std::hypot(delta.x, delta.y);

    const int mode = s.dragFxMode;

    // Default rigid springs for modes that use subtle lift/scale
    s.dragYaw.target = s.dragPitch.target = s.dragRoll.target = s.dragLift.target = s.dragScale.target = 0.0;

    switch (mode) {
        case 2: { // Glass: crisp hover lift + slight scale boost
            if (isDragged) {
                s.dragLift.target  = 46.0 * std::clamp(K, 0.75, 1.35);
                s.dragScale.target = 0.018;
                s.dragYaw.target   = -4.5 * K * std::tanh(s.velX / 1100.0);
                s.dragPitch.target = 3.5 * K * std::tanh(s.velY / 1100.0);
            }
            s.dragLift.step(dt, 260, 17);
            s.dragScale.step(dt, 260, 18);
            s.dragYaw.step(dt, 220, 20);
            s.dragPitch.step(dt, 220, 20);
            break;
        }
        case 3: { // Cloth: 9x7 Verlet simulation with grab pin, gravity droop, and inertial waves
            constexpr int CW = SState::SDragFx::CLOTH_W, CH = SState::SDragFx::CLOTH_H;
            if (!d.clothInit) {
                d.cloth.fill({});
                d.clothInit = true;
            }
            const double gx = (s.dragGrab.x + 0.5) * (CW - 1);
            const double gy = (s.dragGrab.y + 0.5) * (CH - 1);
            const double dxRest = box.w / (CW - 1);
            const double dyRest = box.h / (CH - 1);
            const double diagR  = std::hypot(dxRest, dyRest);

            const int    steps  = std::clamp((int)std::ceil(dt / (1.0 / 240.0)), 1, 6);
            const double h      = dt / steps;
            const double invH   = 1.0 / std::max(1e-4, h);
            const double h2     = h * h;
            const double damp   = isDragged ? 0.986 : 0.972;
            const double stepDx = delta.x / steps, stepDy = delta.y / steps;
            constexpr double pinR  = 1.15;
            constexpr double pinR2 = pinR * pinR;

            for (int st = 0; st < steps; ++st) {
                for (int iy = 0; iy < CH; ++iy) {
                    const double dyg = iy - gy;
                    for (int ix = 0; ix < CW; ++ix) {
                        auto&        n     = d.cloth[iy * CW + ix];
                        const double dxg   = ix - gx;
                        const double dist2 = dxg * dxg + dyg * dyg;
                        // Grab pin holds the exact cursor neighborhood lifted at z = +26
                        if (isDragged && dist2 < pinR2) {
                            const double pinW = std::clamp(1.0 - std::sqrt(dist2) / pinR, 0.0, 1.0);
                            n.ox              = vitro::lerp(n.ox, 0.0, pinW * 0.85);
                            n.oy              = vitro::lerp(n.oy, 0.0, pinW * 0.85);
                            n.oz              = vitro::lerp(n.oz, 26.0 * K, pinW * 0.85);
                            n.pox             = n.ox;
                            n.poy             = n.oy;
                            n.poz             = n.oz;
                            continue;
                        }
                        double vx = (n.ox - n.pox) * damp - stepDx * 0.72;
                        double vy = (n.oy - n.poy) * damp - stepDy * 0.72;
                        double vz = (n.oz - n.poz) * damp;
                        n.pox     = n.ox;
                        n.poy     = n.oy;
                        n.poz     = n.oz;

                        // Gentle gravity droop & trailing Z-billow while held; elastic restore to flat on release
                        double ax = 0.0, ay = 0.0, az = 0.0;
                        if (isDragged) {
                            ay += 135.0 * K;
                            az += -75.0 * K - 0.14 * (stepDx * dxg + stepDy * dyg) * invH;
                            // Soft tether prevents wild crinkling while preserving flowing folds
                            ax += -38.0 * n.ox;
                            ay += -38.0 * n.oy;
                            az += -44.0 * n.oz;
                        } else {
                            ax += -145.0 * n.ox;
                            ay += -145.0 * n.oy;
                            az += -165.0 * n.oz;
                        }
                        n.ox = std::clamp(n.ox + vx + ax * h2, -88.0, 88.0);
                        n.oy = std::clamp(n.oy + vy + ay * h2, -88.0, 88.0);
                        n.oz = std::clamp(n.oz + vz + az * h2, -72.0, 72.0);
                    }
                }
                // Structural & shear distance constraints (4 passes for silky satin drape)
                auto relax = [&](int aIdx, int bIdx, double restLen, double bxOff, double byOff) {
                    auto&        a  = d.cloth[aIdx];
                    auto&        b  = d.cloth[bIdx];
                    const double dx = (bxOff + b.ox - a.ox);
                    const double dy = (byOff + b.oy - a.oy);
                    const double dz = (b.oz - a.oz);
                    const double l  = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (l < 1e-4)
                        return;
                    const double corr = (l - restLen) / l * 0.44;
                    a.ox += dx * corr;
                    a.oy += dy * corr;
                    a.oz += dz * corr;
                    b.ox -= dx * corr;
                    b.oy -= dy * corr;
                    b.oz -= dz * corr;
                };
                for (int it = 0; it < 4; ++it) {
                    for (int iy = 0; iy < CH; ++iy) {
                        for (int ix = 0; ix < CW; ++ix) {
                            const int idx = iy * CW + ix;
                            if (ix + 1 < CW)
                                relax(idx, idx + 1, dxRest, dxRest, 0.0);
                            if (iy + 1 < CH)
                                relax(idx, idx + CW, dyRest, 0.0, dyRest);
                            if (ix + 1 < CW && iy + 1 < CH)
                                relax(idx, idx + CW + 1, diagR, dxRest, dyRest);
                            if (ix > 0 && iy + 1 < CH)
                                relax(idx, idx + CW - 1, diagR, -dxRest, dyRest);
                        }
                    }
                    // Re-pin cursor anchor cleanly
                    if (isDragged) {
                        const int px = std::clamp((int)std::lround(gx), 0, CW - 1);
                        const int py = std::clamp((int)std::lround(gy), 0, CH - 1);
                        auto&     an = d.cloth[py * CW + px];
                        an.ox = an.oy = 0.0;
                        an.oz         = 26.0 * K;
                    }
                }
            }
            break;
        }
        case 4: { // Accordion (Biombo): 4 staggered folding panels
            if (isDragged) {
                if (std::abs(s.velY) > std::abs(s.velX) * 1.45 && std::abs(s.velY) > 260.0)
                    d.accVert = true;
                else if (std::abs(s.velX) > std::abs(s.velY) * 1.25 && std::abs(s.velX) > 180.0)
                    d.accVert = false;
                const double speed  = d.accVert ? s.velY : s.velX;
                const double mag    = (10.0 + 26.0 * std::abs(std::tanh(speed / 650.0))) * std::clamp(K, 0.65, 1.5);
                const double sign   = speed >= 0.0 ? 1.0 : -1.0;
                const double grabP  = (d.accVert ? s.dragGrab.y : s.dragGrab.x) + 0.5;
                const int    anchor = std::clamp((int)(grabP * 4.0), 0, 3);
                for (int i = 0; i < 4; ++i) {
                    const double distW = 0.72 + 0.14 * std::abs(i - anchor);
                    d.accAng[i].target = ((i % 2 == 0) ? 1.0 : -1.0) * sign * mag * distW;
                }
                s.dragLift.target = 34.0;
            } else {
                // Domino cascade unfold: panel 0..3 staggered by 42 ms each
                for (int i = 0; i < 4; ++i) {
                    if (d.releaseT >= i * 0.042) {
                        const double prev = d.accAng[i].v;
                        d.accAng[i].target = 0.0;
                        if (i < 3 && std::abs(prev) > 3.5 && std::abs(d.accAng[i].v) <= 3.5)
                            d.accFlash[i] = 1.0;
                    }
                }
            }
            for (int i = 0; i < 4; ++i) {
                const double prev = d.accAng[i].v;
                // Staggered stiffness creates a wave traveling along the hinges
                d.accAng[i].step(dt, 235.0 - i * 18.0, 15.5);
                if (!isDragged && i < 3 && std::abs(prev) > 2.0 && std::abs(d.accAng[i].v) <= 2.0 && d.accFlash[i] <= 0.01)
                    d.accFlash[i] = 1.0;
            }
            for (int i = 0; i < 3; ++i)
                d.accFlash[i] = std::max(0.0, d.accFlash[i] - dt / 0.18);
            s.dragLift.step(dt, 240, 20);
            break;
        }
        case 5:   // Echoes
        case 7: { // Deck — both use the circular trajectory buffer
            d.trailAccum += dt;
            if (isDragged && (d.trailCount == 0 || d.trailAccum >= 0.012)) {
                d.trailAccum            = 0.0;
                auto& tr                = d.trail[d.trailHead];
                tr.pos                  = {box.x, box.y};
                tr.yaw                  = -5.5 * K * std::tanh(s.velX / 900.0);
                tr.roll                 = 4.0 * K * std::tanh(s.velX / 900.0);
                tr.t                    = d.time;
                d.trailHead             = (d.trailHead + 1) % SState::SDragFx::TRAIL_N;
                d.trailCount            = std::min(d.trailCount + 1, SState::SDragFx::TRAIL_N);
            }
            if (isDragged) {
                s.dragLift.target = mode == 5 ? 24.0 : 32.0;
            } else if (mode == 5 && d.releaseT > 0.21 && d.releaseT < 0.27) {
                // Crisp micro-compression click when the last echo snaps home
                s.dragScale.target = -0.014;
            }
            s.dragLift.step(dt, 250, 21);
            s.dragScale.step(dt, 380, 22);
            break;
        }
        case 6: { // Emulsion: liquid fingertip dent + lagging wake + release ripple
            const Vec2 curLocal{s.dragGrab.x * box.w, s.dragGrab.y * box.h};
            if (isDragged) {
                d.emulDent = std::min(1.0, d.emulDent + dt / 0.08);
                d.emulRip  = 0.0;
                // Shift trail in local coords by -delta so wake curves behind the moving fingertip
                for (int i = 0; i < d.emulCount; ++i) {
                    d.emulPts[i].x -= delta.x;
                    d.emulPts[i].y -= delta.y;
                }
                if (d.emulCount == 0 || std::hypot(d.emulPts[0].x - curLocal.x, d.emulPts[0].y - curLocal.y) > 10.0) {
                    const int lim = std::min(d.emulCount, SState::SDragFx::EMUL_N - 1);
                    for (int i = lim; i > 0; --i)
                        d.emulPts[i] = d.emulPts[i - 1];
                    d.emulPts[0] = curLocal;
                    d.emulCount  = std::min(d.emulCount + 1, SState::SDragFx::EMUL_N);
                }
                // Gently relax older wake points toward cursor so wake fades when resting
                for (int i = 1; i < d.emulCount; ++i) {
                    const double f = 1.0 - std::exp(-dt / (0.07 + 0.02 * i));
                    d.emulPts[i].x = vitro::lerp(d.emulPts[i].x, d.emulPts[i - 1].x, f);
                    d.emulPts[i].y = vitro::lerp(d.emulPts[i].y, d.emulPts[i - 1].y, f);
                }
                s.dragLift.target = 22.0;
            } else {
                d.emulDent = std::max(0.0, d.emulDent - dt / 0.09);
                d.emulRip  = std::min(1.0, d.releaseT / 0.38);
            }
            s.dragLift.step(dt, 250, 22);
            break;
        }
        case 8: { // Peel: magnetic plate peels from grab point then pops free
            if (isDragged) {
                const double speed = std::hypot(s.velX, s.velY);
                if (!d.peelPopped && (d.distDragged > 68.0 || speed > 520.0)) {
                    d.peelPopped = true;
                    d.peel.vel += 2.4; // tactile snap impulse as the far edge pops loose
                }
                d.peel.target      = d.peelPopped ? 1.0 : 0.54;
                s.dragYaw.target   = d.peelPopped ? (-7.0 * K * std::tanh(s.velX / 900.0)) : 0.0;
                s.dragPitch.target = d.peelPopped ? (5.0 * K * std::tanh(s.velY / 900.0)) : 0.0;
            } else {
                d.peel.target = 0.0;
            }
            d.peel.step(dt, d.peelPopped ? 175.0 : 210.0, d.peelPopped ? 14.5 : 18.0);
            s.dragYaw.step(dt, 210, 19);
            s.dragPitch.step(dt, 210, 19);
            break;
        }
        case 9: { // Threads: 2x8 Verlet luminous silk filaments anchoring cursor to nearest frame edge
            constexpr int TN = SState::SDragFx::THR_N;
            // Pick closest edge to grab point and place two anchors ~120px apart
            const double hw = box.w * 0.5, hh = box.h * 0.5;
            const Vec2   grabP{s.dragGrab.x * box.w, s.dragGrab.y * box.h};
            Vec2         ancL, ancR;
            const double dTop = std::abs(grabP.y - (-hh)), dBot = std::abs(grabP.y - hh);
            const double dLft = std::abs(grabP.x - (-hw)), dRgt = std::abs(grabP.x - hw);
            const double dMin = std::min({dTop, dBot, dLft, dRgt});
            const double span = std::min(75.0, std::min(hw, hh) * 0.55);
            if (dMin == dTop || dMin == dBot) {
                const double ey = (dMin == dTop) ? -hh : hh;
                const double cx = std::clamp(grabP.x, -hw + span + 12.0, hw - span - 12.0);
                ancL            = {cx - span, ey};
                ancR            = {cx + span, ey};
            } else {
                const double ex = (dMin == dLft) ? -hw : hw;
                const double cy = std::clamp(grabP.y, -hh + span + 12.0, hh - span - 12.0);
                ancL            = {ex, cy - span};
                ancR            = {ex, cy + span};
            }

            // Slight dynamic pull offset of the cursor handle opposite velocity
            const Vec2 handle{grabP.x + std::clamp(s.velX * 0.022 * K, -42.0, 42.0),
                              grabP.y + std::clamp(s.velY * 0.022 * K, -42.0, 42.0)};

            auto initChain = [](std::array<SState::SDragFx::SThreadNode, TN>& ch, Vec2 a, Vec2 b) {
                for (int i = 0; i < TN; ++i) {
                    const double f = (double)i / (TN - 1);
                    ch[i].x = ch[i].px = vitro::lerp(a.x, b.x, f);
                    ch[i].y = ch[i].py = vitro::lerp(a.y, b.y, f);
                }
            };
            if (!d.thrInit) {
                initChain(d.thrL, handle, ancL);
                initChain(d.thrR, handle, ancR);
                d.thrInit = true;
            }

            auto stepChain = [&](std::array<SState::SDragFx::SThreadNode, TN>& ch, Vec2 startP, Vec2 endP, double& tensOut) {
                const double restSeg = std::hypot(endP.x - grabP.x, endP.y - grabP.y) / (TN - 1) * 1.06;
                const int    steps   = std::clamp((int)std::ceil(dt / (1.0 / 240.0)), 1, 6);
                const double h       = dt / steps;
                for (int st = 0; st < steps; ++st) {
                    for (int i = 1; i < TN - 1; ++i) {
                        auto&        n  = ch[i];
                        const double vx = (n.x - n.px) * 0.982 - (delta.x / steps) * 0.65;
                        const double vy = (n.y - n.py) * 0.982 - (delta.y / steps) * 0.65;
                        n.px            = n.x;
                        n.py            = n.y;
                        n.x += vx;
                        n.y += vy + 180.0 * h * h; // tiny silk droop when slack
                    }
                    for (int it = 0; it < 5; ++it) {
                        ch[0].x      = startP.x;
                        ch[0].y      = startP.y;
                        ch[TN - 1].x = endP.x;
                        ch[TN - 1].y = endP.y;
                        for (int i = 0; i < TN - 1; ++i) {
                            const double dx = ch[i + 1].x - ch[i].x;
                            const double dy = ch[i + 1].y - ch[i].y;
                            const double l  = std::hypot(dx, dy);
                            if (l < 1e-4)
                                continue;
                            const double diff = (l - restSeg) / l;
                            if (i == 0) {
                                ch[i + 1].x -= dx * diff;
                                ch[i + 1].y -= dy * diff;
                            } else if (i + 1 == TN - 1) {
                                ch[i].x += dx * diff;
                                ch[i].y += dy * diff;
                            } else {
                                ch[i].x += dx * diff * 0.5;
                                ch[i].y += dy * diff * 0.5;
                                ch[i + 1].x -= dx * diff * 0.5;
                                ch[i + 1].y -= dy * diff * 0.5;
                            }
                        }
                    }
                }
                const double chord = std::hypot(endP.x - startP.x, endP.y - startP.y);
                const double total = restSeg * (TN - 1);
                tensOut            = std::clamp((chord / std::max(1.0, total) - 0.85) / 0.25, 0.0, 1.0);
            };

            stepChain(d.thrL, handle, ancL, d.thrTensL);
            stepChain(d.thrR, handle, ancR, d.thrTensR);
            if (isDragged)
                s.dragLift.target = 28.0;
            s.dragLift.step(dt, 240, 21);
            break;
        }
        default: break;
    }

    if (!isDragged && dragFxSettled(s)) {
        d.active     = false;
        s.dragFxMode = 0;
        m_blurDirty  = true;
        syncBlur();
    }
}

// ---------------------------------------------------------------------------------------------
// Rendering inside CVitroBase::transform's work FBO (returns true when custom dragfx rendered the window)

bool CManager::dragFxRender(CRenderContext& ctx, SState& s, const PHLWINDOW& /*w*/, const PHLMONITOR& mon,
                            const SP<ITexture>& tex, const CBox& box, const CBox& inBox,
                            const Pose& pose, const Camera& cam, const CBox& ext, const CBox& localExt,
                            double scale, CRegion* damage) {
    if (s.dragFxMode < 2 || !s.dfx.active)
        return false;

    const auto&      d     = s.dfx;
    const SProjector proj(pose, cam);
    const Vector2D   texSz = tex->m_size;
    const double     uBase = (box.x * scale - inBox.x) / texSz.x;
    const double     uStep = (box.w * scale) / texSz.x;
    const double     vBase = (box.y * scale - inBox.y) / texSz.y;
    const double     vStep = (box.h * scale) / texSz.y;
    const float      alpha = (float)pose.alpha;
    const int        mode  = s.dragFxMode;

    auto drawMesh = [&](const SP<ITexture>& t, const std::vector<SMeshRenderVertex>& mv, float a) {
        if (!t || !t->ok() || mv.empty() || a < 0.004F)
            return;
        GL::g_pHyprOpenGL->renderTextureMesh(ctx, t, localExt, mv, {.damage = damage, .a = a, .allowCustomUV = true});
    };

    auto drawWindowFlat = [&](double offX = 0.0, double offY = 0.0, double dz = 0.0, float a = -1.F) {
        auto& mv = m_scratchQuad;
        mv.clear();
        mv.reserve(6);
        const double hw = box.w * 0.5, hh = box.h * 0.5;
        pushQuad(mv, ext,
                 proj.at(-hw + offX, -hh + offY, dz), proj.at(hw + offX, -hh + offY, dz),
                 proj.at(hw + offX, hh + offY, dz), proj.at(-hw + offX, hh + offY, dz),
                 {uBase, vBase}, {uBase + uStep, vBase}, {uBase + uStep, vBase + vStep}, {uBase, vBase + vStep});
        drawMesh(tex, mv, a < 0.F ? alpha : a);
    };

    switch (mode) {
        case 2: { // 1. GLASS SLAB (Losa de Cristal)
            const double env = d.grabA;
            // Directional soft drop shadow underneath
            if (const auto sh = dragRampTex(4); sh && env > 0.01) {
                const double sx = std::clamp(-s.velX * 0.032, -42.0, 42.0);
                const double sy = std::clamp(-s.velY * 0.032, -42.0, 42.0) + 14.0 * env;
                const double hw = box.w * 0.5 + 24.0 * env;
                const double hh = box.h * 0.5 + 24.0 * env;
                auto& sv = m_scratchQuad;
                sv.clear();
                sv.reserve(6);
                pushQuad(sv, ext,
                         proj.at(-hw + sx, -hh + sy, -30.0), proj.at(hw + sx, -hh + sy, -30.0),
                         proj.at(hw + sx, hh + sy, -30.0), proj.at(-hw + sx, hh + sy, -30.0),
                         {0, 0}, {1, 0}, {1, 1}, {0, 1});
                drawMesh(sh, sv, (float)(0.82 * env * alpha));
            }
            // Main crisp window
            drawWindowFlat();
            // Subtle 7px cylindrical glass bevel around the border (no doubled text)
            if (env > 0.02) {
                auto& bv = m_scratchV1;
                bv.clear();
                bv.reserve(24);
                pushBorderRing(bv, proj, ext, box, inBox, texSz, scale, 7.0, 1.8 * env);
                drawMesh(tex, bv, (float)(0.75 * env * alpha));

                // Luminous edge highlight along the glass bevel
                if (const auto fil = dragRampTex(3)) {
                    auto& rim = m_scratchV1;
                    rim.clear();
                    rim.reserve(24);
                    pushBorderRing(rim, proj, ext, box, inBox, texSz, scale, 3.0, 0.0, {}, 0.0, true);
                    drawMesh(fil, rim, (float)(0.48 * env * alpha));
                }
            }
            // Screen-space fixed overhead specular light sweep (moves with screen position!)
            if (const auto sp = dragRampTex(0); sp && env > 0.02) {
                const double hw    = box.w * 0.5, hh = box.h * 0.5;
                const double span  = std::max(420.0, mon->m_size.x * 0.55);
                const double phase = std::fmod((box.x * 0.78 + box.y * 0.52) / span + 4.0, 1.0);
                // Map a diagonal sheen band across the 4 corners based on screen position
                auto sheenU = [&](double lx, double ly) {
                    const double norm = ((lx / std::max(1.0, box.w)) * 0.65 + (ly / std::max(1.0, box.h)) * 0.45) + 0.5;
                    return std::clamp(0.5 + (norm - phase) * 1.45, 0.0, 1.0);
                };
                auto& gv = m_scratchQuad;
                gv.clear();
                gv.reserve(6);
                pushQuad(gv, ext,
                         proj.at(-hw, -hh), proj.at(hw, -hh), proj.at(hw, hh), proj.at(-hw, hh),
                         {sheenU(-hw, -hh), 0.5}, {sheenU(hw, -hh), 0.5}, {sheenU(hw, hh), 0.5}, {sheenU(-hw, hh), 0.5});
                drawMesh(sp, gv, (float)(0.88 * env * alpha));
            }
            // Drop contact ripple ring
            if (!s.dragging && d.releaseT > 0.0 && d.releaseT < 0.28) {
                const double t   = d.releaseT / 0.28;
                const double exp = t * 28.0;
                const float  ra  = (float)((1.0 - t) * (1.0 - t) * 0.72 * alpha);
                if (const auto fil = dragRampTex(3); fil && ra > 0.01F) {
                    CBox bigBox{box.x - exp, box.y - exp, box.w + 2 * exp, box.h + 2 * exp};
                    auto& rv = m_scratchV1;
                    rv.clear();
                    rv.reserve(24);
                    pushBorderRing(rv, proj, ext, bigBox, inBox, texSz, scale, 3.5, 0.0, {}, 0.0, true);
                    drawMesh(fil, rv, ra);
                }
            }
            return true;
        }

        case 3: { // 2. CLOTH (Seda Verlet 9x7 -> 12x9 shaded mesh)
            constexpr int CW = SState::SDragFx::CLOTH_W, CH = SState::SDragFx::CLOTH_H;
            constexpr int GW = 12, GH = 9;
            const double  invW = 1.0 / std::max(1e-4, ext.w), invH = 1.0 / std::max(1e-4, ext.h);

            // 1-pass Laplacian smoothing on the 9x7 Verlet offsets for flowing satin folds
            std::array<SState::SDragFx::SClothNode, CW * CH> sm = d.cloth;
            for (int iy = 0; iy < CH; ++iy) {
                for (int ix = 0; ix < CW; ++ix) {
                    double sx = d.cloth[iy * CW + ix].ox * 2.0, sy = d.cloth[iy * CW + ix].oy * 2.0, sz = d.cloth[iy * CW + ix].oz * 2.0;
                    double sw = 2.0;
                    const int nb[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                    for (auto& o : nb) {
                        const int nx = ix + o[0], ny = iy + o[1];
                        if (nx >= 0 && nx < CW && ny >= 0 && ny < CH) {
                            sx += d.cloth[ny * CW + nx].ox;
                            sy += d.cloth[ny * CW + nx].oy;
                            sz += d.cloth[ny * CW + nx].oz;
                            sw += 1.0;
                        }
                    }
                    sm[iy * CW + ix].ox = sx / sw;
                    sm[iy * CW + ix].oy = sy / sw;
                    sm[iy * CW + ix].oz = sz / sw;
                }
            }
            // Bilinear sample of the smoothed 9x7 cloth grid
            auto sampleCloth = [&](double u, double v) {
                const double fx = std::clamp(u, 0.0, 1.0) * (CW - 1);
                const double fy = std::clamp(v, 0.0, 1.0) * (CH - 1);
                const int    x0 = std::min((int)fx, CW - 2), y0 = std::min((int)fy, CH - 2);
                const double tx = fx - x0, ty = fy - y0;
                const auto&  c00 = sm[y0 * CW + x0];
                const auto&  c10 = sm[y0 * CW + x0 + 1];
                const auto&  c01 = sm[(y0 + 1) * CW + x0];
                const auto&  c11 = sm[(y0 + 1) * CW + x0 + 1];
                auto         bl  = [&](double a, double b, double c, double e) {
                    return vitro::lerp(vitro::lerp(a, b, tx), vitro::lerp(c, e, tx), ty);
                };
                struct P3 { double x, y, z; };
                return P3{(u - 0.5) * box.w + bl(c00.ox, c10.ox, c01.ox, c11.ox),
                          (v - 0.5) * box.h + bl(c00.oy, c10.oy, c01.oy, c11.oy),
                          bl(c00.oz, c10.oz, c01.oz, c11.oz)};
            };

            struct GVert {
                double lx, ly, lz;
                Vec2   scr;
                float  u, v;
                float  lit; // 0 dark trough .. 1 bright crest
            };
            std::array<GVert, (GW + 1) * (GH + 1)> grid;
            constexpr int                          STR = GW + 1;
            for (int iy = 0; iy <= GH; ++iy) {
                const double v = (double)iy / GH;
                for (int ix = 0; ix <= GW; ++ix) {
                    const double u  = (double)ix / GW;
                    const auto   p3 = sampleCloth(u, v);
                    auto&        g  = grid[iy * STR + ix];
                    g.lx            = p3.x;
                    g.ly            = p3.y;
                    g.lz            = p3.z;
                    g.scr           = proj.at(p3.x, p3.y, p3.z);
                    g.u             = (float)(uBase + u * uStep);
                    g.v             = (float)(vBase + v * vStep);
                    g.lit           = 0.5F;
                }
            }
            // Finite-difference surface normals -> crease shadow & crest highlight
            for (int iy = 0; iy <= GH; ++iy) {
                const int ym = std::max(0, iy - 1), yp = std::min(GH, iy + 1);
                for (int ix = 0; ix <= GW; ++ix) {
                    const int   xm = std::max(0, ix - 1), xp = std::min(GW, ix + 1);
                    const auto& L  = grid[iy * STR + xm];
                    const auto& R  = grid[iy * STR + xp];
                    const auto& T  = grid[ym * STR + ix];
                    const auto& B  = grid[yp * STR + ix];
                    const double tx = R.lx - L.lx, ty = R.ly - L.ly, tz = R.lz - L.lz;
                    const double bx = B.lx - T.lx, by = B.ly - T.ly, bz = B.lz - T.lz;
                    // Cross product T x B -> normal pointing toward camera (+Z)
                    double nx = ty * bz - tz * by;
                    double ny = tz * bx - tx * bz;
                    double nz = tx * by - ty * bx;
                    const double nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (nl > 1e-4) {
                        nx /= nl; ny /= nl; nz /= nl;
                    }
                    // Light from top-left-front (-0.42, -0.42, 0.80)
                    const double ndl = nx * (-0.42) + ny * (-0.42) + nz * 0.80;
                    // Amplify fold contrast slightly around flat ndl=0.80
                    grid[iy * STR + ix].lit = (float)std::clamp(0.5 + (ndl - 0.80) * 3.8, 0.0, 1.0);
                }
            }

            auto& winV = m_scratchV1;
            auto& litV = m_scratchV2;
            winV.clear();
            litV.clear();
            winV.reserve(GW * GH * 6);
            litV.reserve(GW * GH * 6);
            auto emitTri = [&](const GVert& g) {
                SMeshRenderVertex o;
                o.x = (float)((g.scr.x - ext.x) * invW);
                o.y = (float)((g.scr.y - ext.y) * invH);
                o.u = g.u;
                o.v = g.v;
                winV.push_back(o);
                o.u = g.lit;
                o.v = 0.5F;
                litV.push_back(o);
            };
            for (int iy = 0; iy < GH; ++iy) {
                for (int ix = 0; ix < GW; ++ix) {
                    const auto& a = grid[iy * STR + ix];
                    const auto& b = grid[(iy + 1) * STR + ix];
                    const auto& c = grid[iy * STR + ix + 1];
                    const auto& e = grid[(iy + 1) * STR + ix + 1];
                    emitTri(a); emitTri(b); emitTri(c);
                    emitTri(c); emitTri(b); emitTri(e);
                }
            }
            // Ground shadow
            if (const auto sh = dragRampTex(4); sh && d.grabA > 0.02) {
                auto& gsh = m_scratchQuad;
                gsh.clear();
                gsh.reserve(6);
                const double hw = box.w * 0.5 + 20.0, hh = box.h * 0.5 + 20.0;
                pushQuad(gsh, ext,
                         proj.at(-hw, -hh + 22, -40), proj.at(hw, -hh + 22, -40),
                         proj.at(hw, hh + 22, -40), proj.at(-hw, hh + 22, -40),
                         {0, 0}, {1, 0}, {1, 1}, {0, 1});
                drawMesh(sh, gsh, (float)(0.65 * d.grabA * alpha));
            }
            drawMesh(tex, winV, alpha);
            drawMesh(dragRampTex(1), litV, (float)(0.85 * alpha));
            drawMesh(dragRampTex(2), litV, (float)(0.80 * alpha));
            return true;
        }

        case 4: { // 3. ACCORDION (Biombo: 4 articulated panels with shoji light & glowing hinges)
            constexpr int N  = 4;
            const bool    vt = d.accVert;
            const double  span = vt ? box.h : box.w;
            const double  pLen = span / N;
            const double  invW = 1.0 / std::max(1e-4, ext.w), invH = 1.0 / std::max(1e-4, ext.h);

            // Compute hinge positions along the folding axis (accumulated cos/sin chain)
            double pos[N + 1]{}, zPos[N + 1]{};
            for (int i = 0; i < N; ++i) {
                const double rad = d.accAng[i].v * DEG;
                pos[i + 1]       = pos[i] + std::cos(rad) * pLen;
                zPos[i + 1]      = zPos[i] + std::sin(rad) * pLen;
            }
            // Anchor so the grab point stays centered under the cursor
            const double gFrac   = std::clamp((vt ? s.dragGrab.y : s.dragGrab.x) + 0.5, 0.0, 1.0);
            const double gIdx    = gFrac * N;
            const int    gi      = std::min((int)gIdx, N - 1);
            const double gf      = gIdx - gi;
            const double curGrab = vitro::lerp(pos[gi], pos[gi + 1], gf);
            const double wantG   = (gFrac - 0.5) * span;
            const double shiftA  = wantG - curGrab;
            const double zAvg    = (zPos[0] + zPos[N]) * 0.5;
            for (int i = 0; i <= N; ++i) {
                pos[i] += shiftA;
                zPos[i] -= zAvg;
            }

            auto&         winV   = m_scratchV1;
            auto&         litV   = m_scratchV2;
            auto&         hingeV = m_scratchV3;
            constexpr int SU = 3, SV = 6;
            winV.clear();
            litV.clear();
            hingeV.clear();
            winV.reserve(N * SU * SV * 6);
            litV.reserve(N * SU * SV * 6);
            hingeV.reserve(3 * 6);

            std::array<SMeshRenderVertex, (SU + 1) * (SV + 1)> pGrid;
            for (int i = 0; i < N; ++i) {
                const double ang   = d.accAng[i].v;
                // Facet shading from panel angle vs top-left light
                const float  litUv = (float)std::clamp(0.5 + (ang / 36.0) * 0.48, 0.0, 1.0);
                const double u0    = (double)i / N, u1 = (double)(i + 1) / N;

                for (int iy = 0; iy <= SV; ++iy) {
                    const double fb = (double)iy / SV;
                    const double pb = (fb - 0.5) * (vt ? box.w : box.h);
                    for (int ix = 0; ix <= SU; ++ix) {
                        const double fa = (double)ix / SU;
                        const double pa = vitro::lerp(pos[i], pos[i + 1], fa);
                        const double pz = vitro::lerp(zPos[i], zPos[i + 1], fa);
                        const Vec2   P  = proj.at(vt ? pb : pa, vt ? pa : pb, pz);
                        const double tu = vt ? fb : vitro::lerp(u0, u1, fa);
                        const double tv = vt ? vitro::lerp(u0, u1, fa) : fb;
                        auto&        o  = pGrid[iy * (SU + 1) + ix];
                        o.x             = (float)((P.x - ext.x) * invW);
                        o.y             = (float)((P.y - ext.y) * invH);
                        o.u             = (float)(uBase + tu * uStep);
                        o.v             = (float)(vBase + tv * vStep);
                    }
                }
                auto add = [&](SMeshRenderVertex v) {
                    winV.push_back(v);
                    v.u = litUv;
                    v.v = 0.5F;
                    litV.push_back(v);
                };
                for (int iy = 0; iy < SV; ++iy) {
                    const int r0 = iy * (SU + 1), r1 = r0 + (SU + 1);
                    for (int ix = 0; ix < SU; ++ix) {
                        const auto& p00 = pGrid[r0 + ix];
                        const auto& p01 = pGrid[r1 + ix];
                        const auto& p10 = pGrid[r0 + ix + 1];
                        const auto& p11 = pGrid[r1 + ix + 1];
                        add(p00); add(p01); add(p10);
                        add(p10); add(p01); add(p11);
                    }
                }
                // Glowing hinge seam between panel i and i+1
                if (i < N - 1) {
                    const double seamGlow = std::max(d.grabA * 0.55, d.accFlash[i]);
                    if (seamGlow > 0.02) {
                        const double hw = (vt ? box.w : box.h) * 0.5;
                        const double px = pos[i + 1], pz = zPos[i + 1];
                        const double bw = 2.6 + 3.0 * d.accFlash[i];
                        const Vec2   q0 = vt ? proj.at(-hw, px - bw, pz + 1.0) : proj.at(px - bw, -hw, pz + 1.0);
                        const Vec2   q1 = vt ? proj.at(-hw, px + bw, pz + 1.0) : proj.at(px + bw, -hw, pz + 1.0);
                        const Vec2   q2 = vt ? proj.at(hw, px + bw, pz + 1.0) : proj.at(px + bw, hw, pz + 1.0);
                        const Vec2   q3 = vt ? proj.at(hw, px - bw, pz + 1.0) : proj.at(px - bw, hw, pz + 1.0);
                        pushQuad(hingeV, ext, q0, q1, q2, q3, {0, 0.5}, {1, 0.5}, {1, 0.5}, {0, 0.5});
                    }
                }
            }
            drawMesh(tex, winV, alpha);
            drawMesh(dragRampTex(1), litV, (float)(0.85 * alpha));
            drawMesh(dragRampTex(2), litV, (float)(0.78 * alpha));
            if (!hingeV.empty())
                drawMesh(dragRampTex(3), hingeV, (float)(0.82 * alpha));
            return true;
        }

        case 5: { // 4. ECHOES (Eco Cronográfico: 6 real-border frame echoes magnetizing on drop)
            static constexpr double AGES[6] = {0.168, 0.130, 0.096, 0.066, 0.040, 0.018};
            const double            magT    = s.dragging ? 0.0 : std::clamp(d.releaseT / 0.22, 0.0, 1.0);
            for (int i = 0; i < 6; ++i) {
                const auto tr = sampleTrail(d, AGES[i], {box.x, box.y});
                // Accelerating magnetic pull-in on drop (outer echoes arrive slightly later)
                const double pull = s.dragging ? 0.0 : std::clamp((magT - (5 - i) * 0.06) / 0.65, 0.0, 1.0);
                const double ease = pull * pull * pull;
                const double ox   = std::clamp((tr.pos.x - box.x) * (1.0 - ease), -230.0, 230.0);
                const double oy   = std::clamp((tr.pos.y - box.y) * (1.0 - ease), -230.0, 230.0);
                if (std::hypot(ox, oy) < 2.0 && !s.dragging)
                    continue;
                Pose ep = pose;
                ep.scale *= 0.96 + 0.007 * i;
                ep.z -= (6 - i) * 7.0;
                const SProjector eproj(ep, cam);
                auto& ev = m_scratchV1;
                ev.clear();
                ev.reserve(24);
                pushBorderRing(ev, eproj, ext, box, inBox, texSz, scale, 15.0, 0.0, {ox, oy});
                const float ea = (float)((0.12 + 0.085 * i) * (1.0 - ease * 0.85) * alpha);
                drawMesh(tex, ev, ea);
            }
            // Main crisp undeformed window on top
            drawWindowFlat();
            // Crisp cyan-white border flash on grab & when echoes click home
            double flash = 0.0;
            if (s.dragging && d.time < 0.16)
                flash = (1.0 - d.time / 0.16) * 0.65;
            else if (!s.dragging && d.releaseT > 0.18 && d.releaseT < 0.36)
                flash = (1.0 - (d.releaseT - 0.18) / 0.18) * 0.85;
            if (flash > 0.02) {
                if (const auto fil = dragRampTex(3)) {
                    auto& fv = m_scratchV1;
                    fv.clear();
                    fv.reserve(24);
                    pushBorderRing(fv, proj, ext, box, inBox, texSz, scale, 4.5, 0.0, {}, 1.0, true);
                    drawMesh(fil, fv, (float)(flash * alpha));
                }
            }
            return true;
        }

        case 6: { // 5. EMULSION (Liquid fingertip dent + curved wake + release ripple)
            constexpr int G    = 20;
            const int     STR  = G + 1;
            const double  invW = 1.0 / std::max(1e-4, ext.w), invH = 1.0 / std::max(1e-4, ext.h);
            const double  diag = std::hypot(box.w, box.h);
            const double  ripR = d.emulRip * diag * 1.05;
            const double  ripA = (!s.dragging && d.emulRip > 0.001 && d.emulRip < 1.0) ? (1.0 - d.emulRip) * (1.0 - d.emulRip) : 0.0;
            const Vec2    ripC = d.emulCount > 0 ? d.emulPts[0] : Vec2{s.dragGrab.x * box.w, s.dragGrab.y * box.h};

            auto evalHeight = [&](double lx, double ly) {
                double h = 0.0;
                if (d.emulDent > 0.005) {
                    for (int k = 0; k < d.emulCount; ++k) {
                        const double rad  = (k == 0 ? 54.0 : 38.0);
                        const double dx   = lx - d.emulPts[k].x;
                        const double dy   = ly - d.emulPts[k].y;
                        const double r2   = dx * dx + dy * dy;
                        const double rad2 = rad * rad;
                        if (r2 > rad2 * 7.8)
                            continue;
                        const double w   = (k == 0 ? 1.0 : 0.55 * (1.0 - (double)k / SState::SDragFx::EMUL_N)) * d.emulDent;
                        const double g   = std::exp(-r2 / rad2);
                        const double dl  = std::sqrt(r2) - rad * 1.05;
                        const double lip = std::exp(-(dl * dl) / (rad2 * 0.24));
                        h += w * (-g + 0.28 * lip);
                    }
                }
                if (ripA > 0.01) {
                    const double dr = (std::hypot(lx - ripC.x, ly - ripC.y) - ripR) / 28.0;
                    if (dr * dr < 8.0)
                        h += ripA * 0.9 * std::exp(-dr * dr) * std::cos(dr * 2.4);
                }
                return h;
            };

            // Evaluate height field ONCE per grid vertex (5x fewer transcendental calls than central-diff sampling).
            std::array<double, (G + 1) * (G + 1)> hGrid;
            for (int iy = 0; iy <= G; ++iy) {
                const double ly = ((double)iy / G - 0.5) * box.h;
                for (int ix = 0; ix <= G; ++ix)
                    hGrid[iy * STR + ix] = evalHeight(((double)ix / G - 0.5) * box.w, ly);
            }
            const double invCellW = G / std::max(1.0, box.w);
            const double invCellH = G / std::max(1.0, box.h);

            std::array<SMeshRenderVertex, (G + 1) * (G + 1)> winG;
            for (int iy = 0; iy <= G; ++iy) {
                const double v  = (double)iy / G;
                const double ly = (v - 0.5) * box.h;
                const int    ym = std::max(0, iy - 1), yp = std::min(G, iy + 1);
                const double iySpan = invCellH / std::max(1, yp - ym);
                for (int ix = 0; ix <= G; ++ix) {
                    const double u  = (double)ix / G;
                    const double lx = (u - 0.5) * box.w;
                    const int    xm = std::max(0, ix - 1), xp = std::min(G, ix + 1);
                    const double h0 = hGrid[iy * STR + ix];
                    const double gx = (hGrid[iy * STR + xp] - hGrid[iy * STR + xm]) * (invCellW / std::max(1, xp - xm));
                    const double gy = (hGrid[yp * STR + ix] - hGrid[ym * STR + ix]) * iySpan;

                    const Vec2   P    = proj.at(lx, ly, h0 * 14.0);
                    const double duPx = std::clamp(gx * 260.0, -5.5, 5.5);
                    const double dvPx = std::clamp(gy * 260.0, -5.5, 5.5);
                    const double uRef = std::clamp(u + duPx / std::max(1.0, box.w), 0.0, 1.0);
                    const double vRef = std::clamp(v + dvPx / std::max(1.0, box.h), 0.0, 1.0);

                    auto& wv = winG[iy * STR + ix];
                    wv.x     = (float)((P.x - ext.x) * invW);
                    wv.y     = (float)((P.y - ext.y) * invH);
                    wv.u     = (float)(uBase + uRef * uStep);
                    wv.v     = (float)(vBase + vRef * vStep);
                }
            }
            auto& winV = m_scratchV1;
            winV.clear();
            winV.reserve(G * G * 6);
            for (int iy = 0; iy < G; ++iy) {
                for (int ix = 0; ix < G; ++ix) {
                    const int i00 = iy * STR + ix, i01 = (iy + 1) * STR + ix, i10 = iy * STR + ix + 1, i11 = (iy + 1) * STR + ix + 1;
                    winV.push_back(winG[i00]); winV.push_back(winG[i01]); winV.push_back(winG[i10]);
                    winV.push_back(winG[i10]); winV.push_back(winG[i01]); winV.push_back(winG[i11]);
                }
            }
            drawMesh(tex, winV, alpha);

            // Smooth circular caustic ring + wake droplets (zero coarse-grid triangulation!)
            if (const auto fil = dragRampTex(3); fil && d.emulDent > 0.01) {
                auto drawRing = [&](Vec2 ctr, double rad, double thick, float ra) {
                    if (ra < 0.01F)
                        return;
                    constexpr int SEG = 28;
                    auto&         rv  = m_scratchV2;
                    rv.clear();
                    rv.reserve(SEG * 6);
                    const double r0 = std::max(2.0, rad - thick), r1 = rad + thick;
                    double       c0 = 1.0, s0 = 0.0;
                    for (int i = 0; i < SEG; ++i) {
                        const double a1 = (double)(i + 1) / SEG * 2.0 * M_PI;
                        const double c1 = (i + 1 == SEG) ? 1.0 : std::cos(a1);
                        const double s1 = (i + 1 == SEG) ? 0.0 : std::sin(a1);
                        const Vec2   p0 = proj.at(ctr.x + c0 * r0, ctr.y + s0 * r0, 2.0);
                        const Vec2   p1 = proj.at(ctr.x + c0 * r1, ctr.y + s0 * r1, 2.0);
                        const Vec2   p2 = proj.at(ctr.x + c1 * r1, ctr.y + s1 * r1, 2.0);
                        const Vec2   p3 = proj.at(ctr.x + c1 * r0, ctr.y + s1 * r0, 2.0);
                        pushQuad(rv, ext, p0, p1, p2, p3, {0.0, 0.5}, {1.0, 0.5}, {1.0, 0.5}, {0.0, 0.5});
                        c0 = c1;
                        s0 = s1;
                    }
                    drawMesh(fil, rv, ra);
                };
                if (d.emulCount > 0) {
                    // Subtle dark shadow inside fingertip depression + glowing liquid meniscus ring
                    if (const auto sh = dragRampTex(4)) {
                        const Vec2 c = d.emulPts[0];
                        auto& dv = m_scratchQuad;
                        dv.clear();
                        dv.reserve(6);
                        pushQuad(dv, ext,
                                 proj.at(c.x - 48, c.y - 48, 1), proj.at(c.x + 48, c.y - 48, 1),
                                 proj.at(c.x + 48, c.y + 48, 1), proj.at(c.x - 48, c.y + 48, 1),
                                 {0, 0}, {1, 0}, {1, 1}, {0, 1});
                        drawMesh(sh, dv, (float)(0.45 * d.emulDent * alpha));
                    }
                    drawRing(d.emulPts[0], 44.0, 4.5, (float)(0.72 * d.emulDent * alpha));
                    if (const auto dot = dragRampTex(5)) {
                        for (int k = 1; k < d.emulCount; ++k) {
                            const double wf = (1.0 - (double)k / SState::SDragFx::EMUL_N) * d.emulDent;
                            const double rr = 14.0 + 18.0 * wf;
                            const Vec2   c  = d.emulPts[k];
                            auto& bv = m_scratchQuad;
                            bv.clear();
                            bv.reserve(6);
                            pushQuad(bv, ext,
                                     proj.at(c.x - rr, c.y - rr, 1.5), proj.at(c.x + rr, c.y - rr, 1.5),
                                     proj.at(c.x + rr, c.y + rr, 1.5), proj.at(c.x - rr, c.y + rr, 1.5),
                                     {0, 0}, {1, 0}, {1, 1}, {0, 1});
                            drawMesh(dot, bv, (float)(0.34 * wf * alpha));
                        }
                    }
                }
                if (ripA > 0.02)
                    drawRing(ripC, ripR, 6.0, (float)(0.75 * ripA * alpha));
            }
            return true;
        }

        case 7: { // 6. LIGHT DECK (Baraja de luz: 2 crisp vector-sharp glass plates fanning behind the window)
            const auto fill1 = boxSolid(CHyprColor(0.24, 0.42, 0.72, 1.0));
            const auto fill2 = boxSolid(CHyprColor(0.14, 0.24, 0.46, 1.0));
            const auto rim   = dragRampTex(3);
            struct SLayer {
                double ago, peekY, zOff, closeStart, closeEnd, fillOp, rimOp;
                bool   backLayer;
            };
            const SLayer layers[2] = {
                {0.064, 14.0, -28.0, 0.00, 0.13, 0.34, 0.65, true},
                {0.028, 7.0, -14.0, 0.07, 0.20, 0.46, 0.90, false},
            };
            for (const auto& L : layers) {
                const double closeT = s.dragging ? 0.0 : std::clamp((d.releaseT - L.closeStart) / (L.closeEnd - L.closeStart), 0.0, 1.0);
                const double keep   = (1.0 - closeT * closeT) * (s.dragging ? d.grabA : 1.0);
                if (keep < 0.01)
                    continue;
                const auto   tr = sampleTrail(d, L.ago, {box.x, box.y});
                const double ox = std::clamp((tr.pos.x - box.x) * keep, -36.0, 36.0);
                const double oy = std::clamp(((tr.pos.y - box.y) + L.peekY) * keep, -36.0, 36.0);
                Pose         lp = pose;
                lp.yaw          = tr.yaw * keep;
                lp.roll         = tr.roll * keep;
                lp.z += L.zOff * keep;
                const SProjector lproj(lp, cam);
                const double     hw = box.w * 0.5, hh = box.h * 0.5;
                // Crisp translucent tinted slab fill
                auto& lv = m_scratchQuad;
                lv.clear();
                lv.reserve(6);
                pushQuad(lv, ext,
                         lproj.at(-hw + ox, -hh + oy), lproj.at(hw + ox, -hh + oy),
                         lproj.at(hw + ox, hh + oy), lproj.at(-hw + ox, hh + oy),
                         {0.5, 0.5}, {0.5, 0.5}, {0.5, 0.5}, {0.5, 0.5});
                drawMesh(L.backLayer ? fill2 : fill1, lv, (float)(L.fillOp * keep * alpha));
                // Vector-sharp 3px illuminated edge border
                if (rim) {
                    auto& rv = m_scratchV1;
                    rv.clear();
                    rv.reserve(24);
                    pushBorderRing(rv, lproj, ext, box, inBox, texSz, scale, 3.2, 0.0, {ox, oy}, 0.5, true);
                    drawMesh(rim, rv, (float)(L.rimOp * keep * alpha));
                }
            }
            // Crisp foreground window on top
            drawWindowFlat();
            return true;
        }

        case 8: { // 7. MAGNETIC PEEL (Despegue magnético: flexible steel/glass plate peeling from grab corner)
            constexpr int GW = 12, GH = 9, STR = GW + 1;
            const double  invW = 1.0 / std::max(1e-4, ext.w), invH = 1.0 / std::max(1e-4, ext.h);
            const double  p    = std::clamp(d.peel.v, 0.0, 1.15);
            // Peel axis from grab corner toward opposite far corner
            double ax = -s.dragGrab.x, ay = -s.dragGrab.y;
            const double al = std::hypot(ax, ay);
            if (al < 0.08) {
                ax = 0.0;
                ay = 1.0; // center grab peels top-to-bottom
            } else {
                ax /= al;
                ay /= al;
            }
            // Project corners onto peel axis to normalize s ∈ [0 (grab corner) .. 1 (far edge)]
            const double sMin = -0.5 * (std::abs(ax) + std::abs(ay));
            const double sMax = -sMin;

            // Separation shadow underneath the peeled region
            if (const auto sh = dragRampTex(4); sh && p > 0.02) {
                const double hw = box.w * 0.5 + 16.0 * p, hh = box.h * 0.5 + 16.0 * p;
                const double sx = -ax * 22.0 * p, sy = -ay * 22.0 * p + 12.0 * p;
                auto& sv = m_scratchQuad;
                sv.clear();
                sv.reserve(6);
                pushQuad(sv, ext,
                         proj.at(-hw + sx, -hh + sy, -26), proj.at(hw + sx, -hh + sy, -26),
                         proj.at(hw + sx, hh + sy, -26), proj.at(-hw + sx, hh + sy, -26),
                         {0, 0}, {1, 0}, {1, 1}, {0, 1});
                drawMesh(sh, sv, (float)(0.75 * std::min(1.0, p) * alpha));
            }

            std::array<SMeshRenderVertex, (GW + 1) * (GH + 1)> winG, specG;
            // Front line moves from -0.15 -> 1.25 as peel goes 0 -> 1
            const double front = -0.15 + p * 1.40;
            for (int iy = 0; iy <= GH; ++iy) {
                const double v  = (double)iy / GH;
                const double ly = (v - 0.5) * box.h;
                for (int ix = 0; ix <= GW; ++ix) {
                    const double u  = (double)ix / GW;
                    const double lx = (u - 0.5) * box.w;
                    const double sv = ((u - 0.5) * ax + (v - 0.5) * ay - sMin) / std::max(1e-4, sMax - sMin);
                    // Smooth S-curve lift behind the peel front, magnetically flat (z=0) ahead of it
                    const double behind = std::clamp((front - sv) / 0.42, 0.0, 1.0);
                    const double smooth = behind * behind * (3.0 - 2.0 * behind);
                    const double zLift  = smooth * 64.0;
                    // Subtle curvature pull along peel axis near the bend crease
                    const double bend   = 4.0 * smooth * (1.0 - smooth);
                    const Vec2   P      = proj.at(lx - ax * bend * 10.0, ly - ay * bend * 10.0, zLift);

                    auto& wv = winG[iy * STR + ix];
                    wv.x     = (float)((P.x - ext.x) * invW);
                    wv.y     = (float)((P.y - ext.y) * invH);
                    wv.u     = (float)(uBase + u * uStep);
                    wv.v     = (float)(vBase + v * vStep);

                    // Bright metallic sheen band rides right along the moving peel crease!
                    auto& sp = specG[iy * STR + ix];
                    sp.x     = wv.x;
                    sp.y     = wv.y;
                    sp.u     = (float)std::clamp(0.5 + (sv - (front - 0.20)) * 2.2, 0.0, 1.0);
                    sp.v     = 0.5F;
                }
            }
            auto& winV  = m_scratchV1;
            auto& specV = m_scratchV2;
            winV.clear();
            specV.clear();
            winV.reserve(GW * GH * 6);
            specV.reserve(GW * GH * 6);
            for (int iy = 0; iy < GH; ++iy) {
                for (int ix = 0; ix < GW; ++ix) {
                    const int i00 = iy * STR + ix, i01 = (iy + 1) * STR + ix, i10 = iy * STR + ix + 1, i11 = (iy + 1) * STR + ix + 1;
                    winV.push_back(winG[i00]); winV.push_back(winG[i01]); winV.push_back(winG[i10]);
                    winV.push_back(winG[i10]); winV.push_back(winG[i01]); winV.push_back(winG[i11]);
                    specV.push_back(specG[i00]); specV.push_back(specG[i01]); specV.push_back(specG[i10]);
                    specV.push_back(specG[i10]); specV.push_back(specG[i01]); specV.push_back(specG[i11]);
                }
            }
            drawMesh(tex, winV, alpha);
            // Fade specular crease out once completely flat or fully popped & settled
            const double creaseVis = std::clamp(p * (1.35 - p) * 2.5, 0.0, 1.0);
            if (creaseVis > 0.02)
                drawMesh(dragRampTex(0), specV, (float)(0.95 * creaseVis * alpha));
            return true;
        }

        case 9: { // 8. TENSION THREADS (Seda tensada: 2 Verlet luminous silk filaments)
            // Soft lift shadow
            if (const auto sh = dragRampTex(4); sh && d.grabA > 0.02) {
                const double hw = box.w * 0.5 + 18.0, hh = box.h * 0.5 + 18.0;
                auto& sv = m_scratchQuad;
                sv.clear();
                sv.reserve(6);
                pushQuad(sv, ext,
                         proj.at(-hw, -hh + 14, -22), proj.at(hw, -hh + 14, -22),
                         proj.at(hw, hh + 14, -22), proj.at(-hw, hh + 14, -22),
                         {0, 0}, {1, 0}, {1, 1}, {0, 1});
                drawMesh(sh, sv, (float)(0.62 * d.grabA * alpha));
            }
            // Crisp undeformed window
            drawWindowFlat();

            // Luminous Verlet silk ribbons over the grab zone (retract cleanly into anchors on drop)
            if (const auto fil = dragRampTex(3)) {
                const double retStart = s.dragging ? 0.0 : std::clamp(d.releaseT / 0.22, 0.0, 1.0);
                if (retStart < 0.99) {
                    auto& lv = m_scratchV1;
                    auto& rv = m_scratchV2;
                    lv.clear();
                    rv.clear();
                    lv.reserve(48);
                    rv.reserve(48);
                    pushRibbon(lv, ext, proj, d.thrL, 4.2 + 1.8 * d.thrTensL, 2.0, retStart, 1.0);
                    pushRibbon(rv, ext, proj, d.thrR, 4.2 + 1.8 * d.thrTensR, 2.0, retStart, 1.0);
                    const double fade = s.dragging ? d.grabA : (1.0 - retStart * 0.65);
                    drawMesh(fil, lv, (float)((0.65 + 0.35 * d.thrTensL) * fade * alpha));
                    drawMesh(fil, rv, (float)((0.65 + 0.35 * d.thrTensR) * fade * alpha));

                    // Smooth round glowing silk-knot beads at cursor & frame attachment points
                    if (const auto dot = dragRampTex(5)) {
                        auto bead = [&](Vec2 lp, double rad, float ba) {
                            const Vec2 p = proj.at(lp.x, lp.y, 2.5);
                            auto& bv = m_scratchQuad;
                            bv.clear();
                            bv.reserve(6);
                            pushQuad(bv, ext,
                                     {p.x - rad, p.y - rad}, {p.x + rad, p.y - rad},
                                     {p.x + rad, p.y + rad}, {p.x - rad, p.y + rad},
                                     {0.0, 0.0}, {1.0, 0.0}, {1.0, 1.0}, {0.0, 1.0});
                            drawMesh(dot, bv, ba);
                        };
                        constexpr int TN = SState::SDragFx::THR_N;
                        bead({d.thrL[TN - 1].x, d.thrL[TN - 1].y}, 8.0, (float)(0.95 * fade * alpha));
                        bead({d.thrR[TN - 1].x, d.thrR[TN - 1].y}, 8.0, (float)(0.95 * fade * alpha));
                        if (s.dragging)
                            bead({d.thrL[0].x, d.thrL[0].y}, 9.5, (float)(0.98 * fade * alpha));
                    }
                }
            }
            return true;
        }
        default: return false;
    }
}
