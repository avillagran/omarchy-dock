#include "vitro.hpp"
#include "swutil.hpp"

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/input/Keys.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/render/Renderer.hpp>

#include <algorithm>
#include <cmath>

using namespace vitro;
using namespace vitro::swu;

// The sticky switcher: opened by a three-finger swipe down (or switcher_open / switcher_toggle), it stays up without Alt and
// is steered with swipes, arrows, Tab and the pointer until it is committed or cancelled.
//
//   * The opening follows the fingers: the scrim and every window's travel from where it lives are driven by the swipe's
//     progress, and it commits at progress 0.4 or a fast swipe, as the overview does.
//   * A stepping swipe (left and right for Noria, Cradle and Sounding, up and down for Reel) moves the wheel with the
//     fingers, content following them, and settles on a detent when they lift; a long or fast swipe steps several.
//   * Commit and cancel are the swipes across the other axis (see swipeStart), Enter and Space, a click on a window, Esc
//     and a click on the scrim.

namespace {
    constexpr uint32_t K_ENTER = 28, K_KPENTER = 96, K_SPACE = 57, K_UP = 103, K_LEFT = 105, K_RIGHT = 106, K_DOWN = 108;
    constexpr double   OPEN_MS = 180, CAP_OUT = 70;
    constexpr double   PROJECT = 0.06; // seconds of the fingers' speed added to where they are before the wheel picks its detent
}

// Opens a sticky session. With `follow` the opening is driven by swStickyOpenUpdate until swStickyOpenEnd; Sounding has nothing
// to follow with (its preview is one window that lifts or arrives), so there only the end shows it.
bool CManager::swStickyOpen(bool follow, int dir) {
    if (!swEnabled() || sw.active || ov.active)
        return false;
    if (!swOpen(dir, true))
        return false;
    if (!follow) {
        swShow();
        return true;
    }
    sw.gesOpen = true;
    sw.gesP    = 0;
    if (sw.style) {
        sw.shown  = true;
        sw.visual = true;
        carShow(0.0, true);
    }
    return true;
}

void CManager::swStickyOpenUpdate(double progress, double vel) {
    if (!sw.active || !sw.gesOpen)
        return;
    sw.gesP = std::clamp(progress, 0.0, 1.0);
    swDamage();
}

void CManager::swStickyOpenEnd(bool commit, double vel) {
    if (!sw.active || !sw.gesOpen)
        return;
    sw.gesOpen = false;
    if (!commit) {
        swCancel();
        return;
    }
    if (!sw.style) {
        swShow();
        return;
    }
    const bool   instant = !animationsOn();
    const double rest    = std::clamp(1.0 - sw.gesP, 0.0, 1.0);
    const double ms      = std::max(60.0, OPEN_MS * rest) * slowmo();
    sw.dim.v             = sw.dim.to = sw.gesP;
    sw.dim.set(1.0, ms, instant);
    for (auto* k : sw.drawn)
        if (auto* s = findByKey(k); s && s->swCar) {
            s->swIn.v = s->swIn.to = sw.gesP;
            s->swIn.set(1.0, ms, instant);
            s->swIn.startVel = vel;
        }
    swDamage();
}

void CManager::swToggleSticky() {
    if (sw.active) {
        if (sw.sticky && !sw.gesOpen)
            swCancel();
        return;
    }
    if (ov.active) {
        ovToSwitcher();
        return;
    }
    swStickyOpen(false);
}

// Mouse side buttons (Mouse 4 = BTN_SIDE / 275, Mouse 5 = BTN_EXTRA / 276).
// When switcher_mouse_button or overview_mouse_button is configured, each button toggles its assigned view (and hands
// off cleanly if the other view is currently open), leaving unassigned buttons for normal apps. When both are "off" and
// legacy mouse_buttons is true, both side buttons open and step the sticky switcher.
bool CManager::swMouseButton(bool press, uint32_t button) {
    constexpr uint32_t BTN_SIDE_CODE = 275, BTN_EXTRA_CODE = 276;
    if (button != BTN_SIDE_CODE && button != BTN_EXTRA_CODE)
        return false;

    auto btnCodeOf = [](std::string v) -> uint32_t {
        for (auto& c : v)
            c = (char)std::tolower((unsigned char)c);
        if (v == "mouse4")
            return BTN_SIDE_CODE;
        if (v == "mouse5")
            return BTN_EXTRA_CODE;
        return 0;
    };

    // SUPER + Mouse 4 / Mouse 5 trigger Show Desktop (Mode A thumbs / Mode B edges), even without a trackpad.
    const bool superHeld = g_pInputManager && (g_pInputManager->getModsFromAllKBs() & Input::HL_MODIFIER_META) != Input::HL_MODIFIER_NONE;
    if (superHeld) {
        const uint32_t dThumbBtn = btnCodeOf(optStr("desktop_thumbs_mouse_button"));
        const uint32_t dEdgeBtn  = btnCodeOf(optStr("desktop_edges_mouse_button"));
        if (button == dThumbBtn || button == dEdgeBtn) {
            if (!press)
                return true;
            deskToggle(button == dThumbBtn ? 0 : 1);
            return true;
        }
    }

    const uint32_t swBtn = btnCodeOf(optStr("switcher_mouse_button"));
    const uint32_t ovBtn = btnCodeOf(optStr("overview_mouse_button"));

    if (swBtn != 0 || ovBtn != 0) {
        if (button != swBtn && button != ovBtn)
            return false;
        if (!press)
            return true;
        if (button == swBtn) {
            if (ov.active) {
                ovToSwitcher();
            } else if (sw.active) {
                if (sw.sticky && !sw.gesOpen && !sw.leaving)
                    swCancel();
            } else {
                swStickyOpen(false);
            }
            return true;
        }
        // button == ovBtn
        if (sw.active || sw.visual) {
            swToOverview();
        } else {
            ovToggle();
        }
        return true;
    }

    if (!optBool("mouse_buttons"))
        return false;
    if (!press || ov.active)
        return true; // the release of a taken press, or the overview owns the pointer: nothing to do, and the app does not see it either
    const int dir = button == BTN_EXTRA_CODE ? 1 : -1;
    if (sw.active) {
        if (!sw.gesOpen && !sw.leaving)
            swStep(dir);
    } else
        swStickyOpen(false, dir);
    return true;
}

// settings_open / settings_toggle: the settings panel opened without a gesture. A sticky session is the preview behind it, so the
// choices show on the real windows; with fewer than two windows there is nothing to preview and a notice says so.
void CManager::swSettings(int page, bool toggle) {
    if (ov.active) {
        if (toggle && m_panelOpen && (page < 0 || page == m_panelPage))
            panelSetOpen(false);
        else {
            if (page >= 0)
                swPageSet(page);
            panelSetOpen(true);
        }
        return;
    }
    if (sw.active) {
        if (toggle && sw.sticky && !sw.gesOpen && m_panelOpen && (page < 0 || page == m_panelPage))
            swCancel();
        else {
            if (page >= 0)
                swPageSet(page);
            panelSetOpen(true);
        }
        return;
    }
    if (page >= 0)
        m_panelPage = ((page % PANEL_PAGES) + PANEL_PAGES) % PANEL_PAGES;
    panelSetOpen(true);
    if (!swStickyOpen(false))
        HyprlandAPI::addNotification(VITRO_HANDLE, "[vitro] Open two or more windows to preview the settings", CHyprColor{1.0, 0.8, 0.3, 1.0}, 3500);
}

// A stepping swipe has begun: from here the fingers place the wheel, not the spring.
void CManager::swTrackStart() {
    if (!sw.active || !sw.shown || sw.leaving)
        return;
    sw.gesTrack = true;
    sw.gesX     = 0;
    sw.gesV     = 0;
    sw.spinning = false;
    sw.capA.set(0.0, CAP_OUT * slowmo(), !animationsOn());
    sw.capIdx = -1;
}

// `slots`: how far the fingers have taken the wheel (positive: towards the next window); `vel` in slots per second.
void CManager::swTrackUpdate(double slots, double vel) {
    if (!sw.active || !sw.gesTrack)
        return;
    sw.gesV = vel;
    if (std::abs(vel) > 0.05)
        sw.dirLast = vel > 0 ? 1 : -1;
    if (sw.style) {
        sw.gesX = slots;
        swDamage();
        return;
    }
    // Sounding has no wheel: each full slot of travel is one step, the remainder waits for the release
    sw.gesX = slots;
    while (sw.gesX >= 1.0) {
        swStep(1);
        sw.gesX -= 1.0;
    }
    while (sw.gesX <= -1.0) {
        swStep(-1);
        sw.gesX += 1.0;
    }
}

// The fingers lifted: the wheel settles on a detent. Where it would coast to (the fingers' speed for a moment more) is
// rounded with a low threshold (0.4 of a slot), so a short swipe still steps, and a long or fast one steps several.
void CManager::swTrackEnd(bool cancelled) {
    if (!sw.active || !sw.gesTrack)
        return;
    sw.gesTrack = false;
    const int n = (int)sw.order.size();
    if (n < 2)
        return;
    const double x = sw.gesX + sw.gesV * PROJECT;
    int          k = cancelled ? 0 : (int)std::floor(std::abs(x) + 0.6) * (x < 0 ? -1 : 1);
    if (n == 2)
        k = std::clamp(k, -1, 1);
    if (!sw.style) {
        if (k != 0)
            swStep(k > 0 ? 1 : -1);
        sw.gesX = 0;
        return;
    }
    // the wheel is at tgt + gesX now; the new target is k slots from tgt, and the spring starts from here with the fingers' speed
    sw.vel = sw.gesV;
    if (k != 0) {
        sw.tgt += k;
        sw.idx      = ((sw.idx + k) % n + n) % n;
        sw.lastStep = Clock::now();
        carStep(k > 0 ? 1 : -1, false);
    } else
        swDamage();
}

// Keys of a sticky session: arrows step along the style's axis, Enter and Space commit. The arrows of the other axis are
// taken and do nothing, so they never move a cursor in the window under the switcher.
bool CManager::swStickyKey(uint32_t code, bool shift) {
    if (!sw.active || !sw.sticky || !sw.shown || sw.leaving || sw.gesOpen)
        return false;
    if (code == K_ENTER || code == K_KPENTER || code == K_SPACE) {
        swCommit();
        return true;
    }
    int dir = 0;
    switch (code) {
        case K_RIGHT: dir = swVertical() ? 0 : 1; break;
        case K_LEFT: dir = swVertical() ? 0 : -1; break;
        case K_DOWN: dir = swVertical() ? 1 : 0; break;
        case K_UP: dir = swVertical() ? -1 : 0; break;
        default: return false;
    }
    if (dir != 0) {
        const auto now = Clock::now();
        sw.tabHeld     = code; // the plugin's own repeat, as for Tab: the arrow is swallowed, so the client never repeats it
        sw.tabDownAt   = now;
        sw.nextRepeat  = now + std::chrono::milliseconds(420);
        sw.repeatDir   = dir;
        swStep(dir);
    }
    return true;
}

// The ladder row at a point (Sounding or Reel), in sw.order index, or -1 if none.
int CManager::swLadderAt(Vec2 pos) const {
    const auto mon = sw.mon.lock();
    const int  n   = (int)sw.order.size();
    if (!mon || n < 2 || !m_opt.strip)
        return -1;
    if (sw.style != 0 && sw.style != 2)
        return -1;

    constexpr double LADDER_X = 18, ROW_W = 300, ROW_H = 32, ROW_PITCH = 36;
    const CBox       wa = workArea(mon);
    const double     lx = mon->m_position.x + LADDER_X;

    if (sw.style == 0) {
        constexpr int LADDER_ROWS = 9;
        const int     rows        = std::min(LADDER_ROWS, n);
        const int     first       = std::clamp(sw.idx - rows / 2, 0, n - rows);
        const double  top         = wa.y + wa.h / 2 - (rows * ROW_PITCH - (ROW_PITCH - ROW_H)) / 2;
        for (int i = 0; i < rows; ++i) {
            const int    k  = first + i;
            const double rw = ROW_W + (k == sw.idx ? 8 : 0);
            const double ry = top + i * ROW_PITCH;
            if (pos.x >= lx && pos.x <= lx + rw && pos.y >= ry && pos.y <= ry + ROW_H)
                return k;
        }
        return -1;
    }

    // Reel: curved ladder on the left edge (matches carousel.cpp furniture())
    auto offset = [&](int i) {
        if (n == 2) {
            double x = std::fmod(sw.phi - i, 2.0);
            if (x < 0)
                x += 2;
            return x <= 1 ? x : 2 - x;
        }
        double r = std::fmod(i - sw.phi + n / 2.0, (double)n);
        if (r < 0)
            r += n;
        return r - n / 2.0;
    };
    const double R = ROW_PITCH / (20.0 * DEG), cy = wa.y + 0.45 * wa.h;
    int          best  = -1;
    double       bestD = 1e9;
    for (int i = 0; i < n; ++i) {
        const double d = offset(i);
        if (std::abs(d) > 4.4 || (n == 2 && i != sw.idx && std::abs(d) > 1.01))
            continue;
        const bool   selected = std::abs(d) < 0.5;
        const double th       = std::min(std::abs(d) * 20.0, 86.0) * DEG * (d < 0 ? -1 : 1);
        const double cs       = std::cos(th);
        const double rh       = ROW_H * cs, rw = ROW_W + (selected ? 8 : 0);
        const double yc       = cy + R * std::sin(th);
        if (pos.x >= lx && pos.x <= lx + rw && pos.y >= yc - rh / 2 && pos.y <= yc + rh / 2 && std::abs(d) < bestD) {
            bestD = std::abs(d);
            best  = i;
        }
    }
    return best;
}

// Mouse wheel / two-finger scroll while the switcher is up: steps windows, or turns settings panel pages when over the panel.
bool CManager::swOnAxis(double delta, int32_t deltaDiscrete, bool /*horizontal*/, Vec2 pos) {
    if (!sw.active || !sw.shown || sw.leaving || sw.gesOpen)
        return false;
    int dir = 0;
    if (deltaDiscrete != 0) {
        dir          = deltaDiscrete > 0 ? 1 : -1;
        sw.scrollAcc = 0;
    } else if (std::abs(delta) > 0.01) {
        const auto now = Clock::now();
        if (now - sw.scrollT > std::chrono::milliseconds(250) || sw.scrollAcc * delta < 0)
            sw.scrollAcc = 0;
        sw.scrollT = now;
        sw.scrollAcc += delta;
        constexpr double THRESH = 18.0;
        if (std::abs(sw.scrollAcc) >= THRESH) {
            dir          = sw.scrollAcc > 0 ? 1 : -1;
            sw.scrollAcc = std::fmod(sw.scrollAcc, THRESH);
        }
    }
    if (dir == 0)
        return true;
    if (swPanelOn() && m_panelOpen && swPanelAt(pos) != -1) {
        swPageSet(m_panelPage + dir);
        return true;
    }
    swStep(dir);
    return true;
}

// The window drawn at a point, topmost first: the ladder (Sounding / Reel), then the selection, then the nearer neighbours.
int CManager::swWindowAt(Vec2 pos) const {
    if (const int l = swLadderAt(pos); l >= 0)
        return l;
    const auto mon = sw.mon.lock();
    if (!mon)
        return -1;
    auto*  self      = const_cast<CManager*>(this);
    int    best      = -1;
    double bestScore = 1e9;
    auto   indexOf   = [&](const PHLWINDOW& w) {
        for (size_t i = 0; i < sw.order.size(); ++i)
            if (sw.order[i].lock() == w)
                return (int)i;
        return -1;
    };
    if (sw.style) {
        for (const auto& it : sw.items) {
            if (it.dying || it.pose.alpha < 0.3)
                continue;
            const auto w = it.w.lock();
            if (!w || !w->mapped())
                continue;
            const auto* sp  = it.placard ? nullptr : self->findByKey(it.key);
            const CBox  box = w->getFullWindowBoundingBox();
            const Quad  q   = sp ? self->quadGlobal(*sp, w) : projectQuad(it.pose, self->cameraFor(mon, {}), box.w, box.h);
            if (!contains(q, pos))
                continue;
            const double score = std::abs(it.d) - (it.idx == sw.idx ? 0.001 : 0.0);
            if (score < bestScore) {
                bestScore = score;
                best      = indexOf(w);
            }
        }
    } else if (sw.cand) {
        if (auto* s = self->findByKey(sw.cand))
            if (const auto w = s->window.lock(); w && contains(self->quadGlobal(*s, w), pos))
                best = indexOf(w);
    }
    if (best < 0) {
        if (void* wk = swWingAt(pos))
            for (size_t i = 0; i < sw.order.size(); ++i)
                if (sw.order[i].lock().get() == wk)
                    return (int)i;
    }
    return best;
}

// The key and gesture hints at the bottom of the switcher.
std::vector<std::pair<std::string, std::string>> CManager::swHintItems() const {
    if (!sw.sticky)
        return {{"Tab / Scroll", "step"}, {"Shift+Tab", "back"}, {"Alt+D", "desktop"}, {"Alt+P", "pin"}, {"Alt+X", "close"}, {"Esc", "cancel"}};
    if (swVertical())
        return {{"3 fingers ↑ ↓ / Scroll", "step"}, {"Enter / Click", "pick"}, {"D", "desktop"}, {"P", "pin"}, {"X", "close"}, {"Esc", "cancel"}};
    return {{"3 fingers ← → / Scroll", "step"}, {"Enter / Click", "pick"}, {"D", "desktop"}, {"P", "pin"}, {"X", "close"}, {"Esc", "cancel"}};
}
