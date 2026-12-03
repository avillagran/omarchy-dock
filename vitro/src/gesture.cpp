#include "vitro.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>

using namespace vitro;

// Appends a line to $XDG_RUNTIME_DIR/vitro.log when `plugin.vitro.debug_log` is on.
void CManager::vlog(const std::string& line) const {
    if (!g_config.debugLog || !g_config.debugLog->value())
        return;
    const char* dir = getenv("XDG_RUNTIME_DIR");
    const std::string path = std::string(dir ? dir : "/tmp") + "/vitro.log";
    if (FILE* f = fopen(path.c_str(), "a")) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        fprintf(f, "%lld %s\n", (long long)ms, line.c_str());
        fclose(f);
    }
}

// Three-finger swipes.
//
// The direction of a swipe comes from how the gesture was declared, never from an assumed sign of the event's delta: the
// sign seen on the first movement along the declared axis is taken as "along the swipe", and everything follows the
// movement along it, so a trackpad that reports the opposite sign behaves the same.
//
// Who takes a swipe depends on what is up:
//   * the overview (Role::Overview): up opens it, down closes it, both following the fingers;
//   * a switcher session (Role::Switcher and Role::Opener): left and right step it (Noria, Cradle, Sounding) or up and down
//     (Reel), the wheel following the fingers; across the other axis, up (Reel: right) picks the selection and down (Reel:
//     left) cancels. With no session, Role::Switcher is not taken (the caller's own action runs) and Role::Opener closes the
//     overview if it is up, or opens a sticky session following the fingers.

namespace {
    int physicalSign(const std::string& declared) { // which way the fingers move: right and down are positive
        return declared == "left" || declared == "up" ? -1 : 1;
    }
    bool horizontal(const std::string& declared) {
        return declared == "left" || declared == "right";
    }
    constexpr double ONE_SHOT = 60; // libinput units along the swipe that commit or cancel a session
}

bool CManager::swipeStart(ESwipeRole role, const std::string& declared, const std::string& dir, double dx, double dy, int fingers) {
    m_swipeKind     = 0;
    m_swipeDeclared = declared;
    m_swipeSign     = 0;
    m_swipeAcc      = 0;
    m_swipeVel      = 0;
    m_swipeAction   = 0;
    m_swipeFired    = false;
    m_swipeT        = Clock::now();
    bool        taken = true;
    std::string why   = "ok";
    const bool  up    = declared == "up";

    if (role != ESwipeRole::Overview && sw.active) {
        if (sw.shown && !sw.leaving && !sw.gesOpen) {
            const bool vertical = swVertical();
            const bool onAxis   = vertical ? !horizontal(declared) : horizontal(declared);
            if (onAxis) {
                m_swipeKind = 3;
                swTrackStart();
            } else {
                m_swipeKind   = 4;
                m_swipeAction = (vertical ? declared == "right" : up) ? 1 : 2;
            }
        } else
            why = "switcher busy";
    } else if (role == ESwipeRole::Switcher)
        taken = false;
    else if (role == ESwipeRole::Opener) {
        if (ov.active && ov.open) {
            m_swipeKind = 1;
            ovGestureStart(true);
        } else if (!ov.active && swStickyOpen(true))
            m_swipeKind = 2;
        else
            why = "nothing to do";
    } else if (up) {
        if (!(ov.active && ov.open)) {
            m_swipeKind = 1;
            ovGestureStart(false);
        } else
            why = "nothing to do (overview already open)";
    } else {
        if (ov.active && ov.open) {
            m_swipeKind = 1;
            ovGestureStart(true);
        } else
            why = "nothing to do (overview not open)";
    }
    vlog(std::format("gesture start declared={} event_direction={} fingers={} delta=({:.2f},{:.2f}) kind={} taken={} ov.active={} sw.active={} -> {}", declared, dir, fingers, dx, dy, m_swipeKind, taken,
                     ov.active, sw.active, why));
    if (m_swipeKind != 0 && (std::abs(dx) > 0 || std::abs(dy) > 0))
        swipeUpdate(dx, dy);
    return taken;
}

void CManager::swipeUpdate(double dx, double dy) {
    if (m_swipeKind == 0)
        return;
    const double d = horizontal(m_swipeDeclared) ? dx : dy;
    if (m_swipeSign == 0 && std::abs(d) > 0.5)
        m_swipeSign = d > 0 ? 1 : -1;
    const double along = m_swipeSign == 0 ? 0.0 : d * m_swipeSign; // positive: further along the swipe
    const auto   now   = Clock::now();
    const double dt    = std::max(0.012, std::chrono::duration<double>(now - m_swipeT).count());
    m_swipeT           = now;
    const double dist  = std::max(100.0, optNum("gesture_distance"));
    double       shown = 0;

    switch (m_swipeKind) {
        case 1:
            // the overview's update keeps its own convention: down is positive
            ovGestureUpdate(m_swipeDeclared == "up" ? -along : along);
            shown = ov.p.v;
            break;
        case 2: {
            const double before = std::clamp(m_swipeAcc / dist, 0.0, 1.0);
            m_swipeAcc += along;
            const double p = std::clamp(m_swipeAcc / dist, 0.0, 1.0);
            m_swipeVel += (((p - before) / dt) - m_swipeVel) * 0.4;
            swStickyOpenUpdate(p, m_swipeVel);
            shown = p;
            break;
        }
        case 3: {
            // the wheel follows the fingers: content moves with them, so fingers to the left (or up) bring the next window
            const double step = std::max(60.0, optNum("gesture_step"));
            const double flip = optBool("gesture_invert") ? -1.0 : 1.0;
            const double before = m_swipeAcc;
            m_swipeAcc += along;
            const double toNext = -physicalSign(m_swipeDeclared) * flip / step; // slots per unit travelled along the swipe
            m_swipeVel += (((m_swipeAcc - before) * toNext / dt) - m_swipeVel) * 0.4;
            swTrackUpdate(m_swipeAcc * toNext, m_swipeVel);
            shown = m_swipeAcc * toNext;
            break;
        }
        case 4:
            m_swipeAcc += along;
            if (!m_swipeFired && m_swipeAcc >= ONE_SHOT) {
                m_swipeFired = true;
                if (m_swipeAction == 1)
                    swCommit();
                else
                    swCancel();
            }
            shown = m_swipeAcc;
            break;
    }
    vlog(std::format("gesture update delta=({:.2f},{:.2f}) sign={} along={:.2f} kind={} value={:.3f}", dx, dy, m_swipeSign, along, m_swipeKind, shown));
}

void CManager::swipeEnd(bool cancelled) {
    switch (m_swipeKind) {
        case 1: ovGestureEnd(cancelled); break;
        case 2: {
            // a swipe that stopped before the fingers lifted has no momentum left
            const double vel = std::chrono::duration<double>(Clock::now() - m_swipeT).count() > 0.1 ? 0.0 : m_swipeVel;
            const double p   = sw.gesP;
            const bool   commit = cancelled ? false : (std::abs(vel) > 1.4 ? vel > 0 : p > 0.4);
            swStickyOpenEnd(commit, commit ? vel : 0.0);
            break;
        }
        case 3:
            if (std::chrono::duration<double>(Clock::now() - m_swipeT).count() > 0.1)
                sw.gesV = 0; // stopped before the fingers lifted: no coasting
            swTrackEnd(cancelled);
            break;
        default: break;
    }
    vlog(std::format("gesture end cancelled={} kind={} -> ov.open={} sw.active={} sw.sticky={} sw.idx={}", cancelled, m_swipeKind, ov.open, sw.active, sw.sticky, sw.idx));
    m_swipeKind = 0;
}
