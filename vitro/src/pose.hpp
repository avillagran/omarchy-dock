#pragma once

// Pure projection math, free of Hyprland types so it can be reasoned about on its own.
//
// A window is a flat rectangle. It is scaled, rotated around its own centre (yaw around the vertical
// axis, then pitch around the horizontal one), pushed along the view axis (z > 0 is towards the viewer)
// and moved to `centre`. A pinhole camera at distance `dist` in front of `vanish` projects it to the screen.

#include <algorithm>
#include <array>
#include <cmath>

namespace vitro {

    struct Vec2 {
        double x = 0, y = 0;
    };

    struct Pose {
        double alpha = 1; // how opaque the window is drawn
        double yaw = 0, pitch = 0; // degrees. Positive yaw pushes the right edge away, positive pitch the top edge.
        double roll = 0;           // degrees, in the screen plane, applied first: positive turns the window clockwise
        double z     = 0;
        double scale = 1;
        Vec2   centre;
    };

    struct Camera {
        Vec2   vanish;
        double dist = 1000;
    };

    struct Quad {
        std::array<Vec2, 4> p; // top left, top right, bottom right, bottom left
        bool                back = false;
        double              minX = 0, minY = 0, maxX = 0, maxY = 0;
    };

    constexpr double DEG = 3.14159265358979323846 / 180.0;

    // Precomputed projection trig/camera terms so a whole mesh evaluates sin/cos once instead of per vertex.
    struct SProjector {
        double sy, cy, sp, cp, sr, cr;
        double scale, cx, cyC, z;
        double vx, vy, dist, maxZ;

        SProjector(const Pose& pose, const Camera& cam)
            : sy(std::sin(pose.yaw * DEG)), cy(std::cos(pose.yaw * DEG)),
              sp(std::sin(pose.pitch * DEG)), cp(std::cos(pose.pitch * DEG)),
              sr(std::sin(pose.roll * DEG)), cr(std::cos(pose.roll * DEG)),
              scale(pose.scale), cx(pose.centre.x), cyC(pose.centre.y), z(pose.z),
              vx(cam.vanish.x), vy(cam.vanish.y), dist(cam.dist), maxZ(cam.dist * 0.85) {}

        inline Vec2 at(double lx, double ly, double dz = 0.0) const {
            const double rx = lx * scale, ry = ly * scale;
            const double x0 = rx * cr - ry * sr, y0 = rx * sr + ry * cr;

            const double x1 = x0 * cy, z1 = -x0 * sy; // yaw
            const double y2 = y0 * cp - z1 * sp;      // pitch
            const double z2 = y0 * sp + z1 * cp;

            const double Z = std::min(z + z2 + dz, maxZ); // never reach the camera plane
            const double f = dist / (dist - Z);

            return {vx + (cx + x1 - vx) * f, vy + (cyC + y2 - vy) * f};
        }
    };

    // (lx, ly) is relative to the window centre, before scaling.
    inline Vec2 project(const Pose& pose, const Camera& cam, double lx, double ly) {
        return SProjector(pose, cam).at(lx, ly);
    }

    inline Quad projectQuad(const Pose& pose, const Camera& cam, double w, double h) {
        const SProjector pr(pose, cam);
        Quad             q;
        q.p[0] = pr.at(-w / 2, -h / 2);
        q.p[1] = pr.at(w / 2, -h / 2);
        q.p[2] = pr.at(w / 2, h / 2);
        q.p[3] = pr.at(-w / 2, h / 2);

        double area = 0;
        for (int i = 0; i < 4; ++i) {
            const auto& a = q.p[i];
            const auto& b = q.p[(i + 1) % 4];
            area += a.x * b.y - b.x * a.y;
        }
        q.back = area < 0;

        q.minX = q.maxX = q.p[0].x;
        q.minY = q.maxY = q.p[0].y;
        for (const auto& v : q.p) {
            q.minX = std::min(q.minX, v.x);
            q.maxX = std::max(q.maxX, v.x);
            q.minY = std::min(q.minY, v.y);
            q.maxY = std::max(q.maxY, v.y);
        }
        return q;
    }

    // How many mesh cells per edge a quad needs. A pinhole projection of a plane is exact for a similarity
    // (no yaw or pitch) and the affine interpolation inside a cell is off by about
    // edge * (depth ratio - 1) / (8 * cells^2), so cells grow only as far as that error stays under
    // about a tenth of a pixel.
    inline int meshCells(const Pose& pose, const Camera& cam, double w, double h, int maxCells) {
        const double sy = std::sin(pose.yaw * DEG);
        const double sp = std::sin(pose.pitch * DEG), cp = std::cos(pose.pitch * DEG);
        const double sr = std::sin(pose.roll * DEG), cr = std::cos(pose.roll * DEG);
        double       fMin = 1e30, fMax = -1e30;
        for (int i = 0; i < 4; ++i) {
            const double rx = ((i == 1 || i == 2) ? 0.5 : -0.5) * w * pose.scale, ry = (i >= 2 ? 0.5 : -0.5) * h * pose.scale;
            const double x0 = rx * cr - ry * sr, y0 = rx * sr + ry * cr;
            const double z1 = -x0 * sy;
            const double z2 = y0 * sp + z1 * cp;
            const double Z  = std::min(pose.z + z2, cam.dist * 0.85);
            const double f  = cam.dist / (cam.dist - Z);
            fMin            = std::min(fMin, f);
            fMax            = std::max(fMax, f);
        }
        const double ratio = fMax / fMin - 1.0;
        if (ratio < 1e-4)
            return 1;
        const double edge = std::max(w, h) * pose.scale * fMax;
        return std::clamp((int)std::ceil(std::sqrt(edge * ratio / 0.8)), 2, maxCells);
    }

    // The quad of a rectangle under perspective is convex, so one winding test is enough.
    inline bool contains(const Quad& q, Vec2 pt) {
        int pos = 0, neg = 0;
        for (int i = 0; i < 4; ++i) {
            const auto&  a = q.p[i];
            const auto&  b = q.p[(i + 1) % 4];
            const double c = (b.x - a.x) * (pt.y - a.y) - (b.y - a.y) * (pt.x - a.x);
            if (c > 0)
                ++pos;
            else if (c < 0)
                ++neg;
        }
        return pos == 0 || neg == 0;
    }

    inline double lerp(double a, double b, double t) {
        return a + (b - a) * t;
    }
}
