#define WLR_USE_UNSTABLE

#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>
#include <hyprland/src/state/MonitorState.hpp>

#include <string>
#include <vector>

#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <hyprland/src/devices/IPointer.hpp>

#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>

#include "vitro.hpp"
#include "prof.hpp"

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

using namespace vitro;

// Do NOT change this function.
APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

namespace {
    CHyprSignalListener g_tick, g_destroy, g_workspace, g_fullscreen, g_motion, g_stage, g_key, g_axis, g_open, g_rules, g_reload, g_active, g_wsActive;

    // Lua: numbers are the action's arguments, one trailing string is a window address ("0x...").
    struct SArgs {
        std::vector<double> nums;
        std::string         addr;
    };

    SArgs parseArgs(lua_State* L) {
        SArgs a;
        const int n = lua_gettop(L);
        for (int i = 1; i <= n; ++i) {
            if (lua_type(L, i) == LUA_TNUMBER)
                a.nums.push_back(lua_tonumber(L, i));
            else if (lua_type(L, i) == LUA_TSTRING)
                a.addr = lua_tostring(L, i);
        }
        return a;
    }

    PHLWINDOW target(lua_State* L, const SArgs& a) {
        if (!a.addr.empty()) {
            const auto w = windowByAddress(a.addr);
            if (!w)
                luaL_error(L, "vitro: no window with address %s", a.addr.c_str());
            return w;
        }
        return activeWindow();
    }

    int luaTilt(lua_State* L) {
        const auto a = parseArgs(L);
        if (a.nums.empty())
            return luaL_error(L, "vitro.tilt: expected tilt(yaw_degrees [, pitch_degrees] [, window_address])");
        if (const auto w = target(L, a))
            g_manager->tilt(w, std::clamp(a.nums[0], -80.0, 80.0), a.nums.size() > 1 ? std::clamp(a.nums[1], -60.0, 60.0) : 0.0);
        return 0;
    }

    int luaReset(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->reset(w);
        return 0;
    }

    int luaResetAll(lua_State*) {
        g_manager->resetAll(false);
        return 0;
    }

    int luaPark(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->park(w);
        return 0;
    }

    int luaUnpark(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->unpark(w);
        return 0;
    }

    int luaTogglePark(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->togglePark(w);
        return 0;
    }

    int luaFlip(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->flip(w);
        return 0;
    }

    int luaToggleOverview(lua_State*) {
        g_manager->ovToggle();
        return 0;
    }
    int luaOverview(lua_State*) {
        g_manager->ovOpen();
        return 0;
    }
    int luaCloseOverview(lua_State*) {
        g_manager->ovClose();
        return 0;
    }

    int luaToggleGlance(lua_State* L) {
        g_manager->toggleGlance(target(L, parseArgs(L)));
        return 0;
    }

    int luaToggleMinimize(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->toggleMinimize(w);
        return 0;
    }

    int luaSwitcherNext(lua_State*) {
        g_manager->swSwitch(1);
        return 0;
    }
    int luaSwitcherPrev(lua_State*) {
        g_manager->swSwitch(-1);
        return 0;
    }
    int luaResetSettings(lua_State*) {
        g_manager->resetSettings();
        return 0;
    }
    // The settings panel on its own: a sticky switcher session is the live preview behind it. settings_open([page]) opens it at a
    // page (1 Switcher, 2 Look, 3 Labels, 4 Overview, 5 Minimize, 6 Gestures); settings_toggle() opens it or closes it again.
    int luaSettingsOpen(lua_State* L) {
        g_manager->swSettings(lua_isnumber(L, 1) ? (int)lua_tointeger(L, 1) - 1 : -1, false);
        return 0;
    }
    int luaSettingsToggle(lua_State* L) {
        g_manager->swSettings(lua_isnumber(L, 1) ? (int)lua_tointeger(L, 1) - 1 : -1, true);
        return 0;
    }
    int luaDebugSwitcher(lua_State*) {
        g_manager->debugSwitcher();
        return 0;
    }

    int luaToggleWidget(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->toggleWidget(w);
        return 0;
    }

    // Gesture callbacks. Hyprland calls start(event), update(event) and finish(event) with event.direction, event.fingers,
    // event.delta.{x,y} and event.cancelled. Each closure carries three upvalues: the declared direction ("up", "down", "left"
    // or "right"), the role (CManager::ESwipeRole) and the action to run when the plugin does not take the swipe.
    struct SEvent {
        std::string dir;
        double      dx = 0, dy = 0;
        int         fingers = 0;
        bool        cancelled = false;
    };
    SEvent readEvent(lua_State* L) {
        SEvent e;
        if (!lua_istable(L, 1))
            return e;
        lua_getfield(L, 1, "direction");
        if (lua_type(L, -1) == LUA_TSTRING)
            e.dir = lua_tostring(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 1, "fingers");
        e.fingers = (int)lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 1, "cancelled");
        e.cancelled = lua_toboolean(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 1, "delta");
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "x");
            e.dx = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "y");
            e.dy = lua_tonumber(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return e;
    }

    // Whether the swipe being delivered was left to the caller's own action; one swipe at a time.
    bool g_fallback = false;

    // Runs the caller's action for the swipe the plugin did not take: a table's start, update or finish with the same event,
    // or, for a plain function, the function when the swipe ends (what Hyprland itself does with one).
    void runFallback(lua_State* L, const char* phase, bool cancelled) {
        lua_pushvalue(L, lua_upvalueindex(3));
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, phase);
            lua_remove(L, -2);
        } else if (lua_isfunction(L, -1) && std::string(phase) == "finish" && !cancelled) {
            // the function itself
        } else {
            lua_pop(L, 1);
            return;
        }
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            return;
        }
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 0, 0) != 0)
            lua_pop(L, 1); // a failing fallback must not break the gesture machinery
    }

    int luaSwipeStart(lua_State* L) {
        const auto e        = readEvent(L);
        const char* declared = lua_tostring(L, lua_upvalueindex(1));
        const auto role     = (CManager::ESwipeRole)lua_tointeger(L, lua_upvalueindex(2));
        g_fallback          = !g_manager->swipeStart(role, declared ? declared : "", e.dir, e.dx, e.dy, e.fingers);
        if (g_fallback)
            runFallback(L, "start", false);
        return 0;
    }
    int luaSwipeUpdate(lua_State* L) {
        if (g_fallback)
            runFallback(L, "update", false);
        else {
            const auto e = readEvent(L);
            g_manager->swipeUpdate(e.dx, e.dy);
        }
        return 0;
    }
    int luaSwipeFinish(lua_State* L) {
        const bool cancelled = readEvent(L).cancelled;
        if (g_fallback) {
            runFallback(L, "finish", cancelled);
            g_fallback = false;
        } else
            g_manager->swipeEnd(cancelled);
        return 0;
    }

    // The { start, update, finish } table for hl.gesture; `fallback` is a Lua value on the stack's top, or nil.
    int pushSwipe(lua_State* L, const char* declared, CManager::ESwipeRole role, int fallbackIdx) {
        lua_newtable(L);
        for (const auto& [name, fn] : {std::pair<const char*, lua_CFunction>{"start", luaSwipeStart}, {"update", luaSwipeUpdate}, {"finish", luaSwipeFinish}}) {
            lua_pushstring(L, declared);
            lua_pushinteger(L, (lua_Integer)role);
            if (fallbackIdx != 0)
                lua_pushvalue(L, fallbackIdx);
            else
                lua_pushnil(L);
            lua_pushcclosure(L, fn, 3);
            lua_setfield(L, -2, name);
        }
        return 1;
    }

    int luaOverviewGesture(lua_State* L) {
        // up (the default) opens the overview; "down" closes it
        const bool down = lua_type(L, 1) == LUA_TSTRING && (std::string(lua_tostring(L, 1)) == "close" || std::string(lua_tostring(L, 1)) == "down");
        return pushSwipe(L, down ? "down" : "up", CManager::ESwipeRole::Overview, 0);
    }
    // Three fingers down: opens the sticky switcher following the fingers, closes the overview when it is up, and steers a
    // switcher that is already open.
    int luaSwitcherGesture(lua_State* L) {
        return pushSwipe(L, "down", CManager::ESwipeRole::Opener, 0);
    }
    // switcher_swipe(direction [, fallback]): a swipe that steers an open switcher session and runs `fallback` (a { start,
    // update, finish } table such as overview_gesture() returns, or a function) when none is open.
    int luaSwitcherSwipe(lua_State* L) {
        const std::string dir = luaL_checkstring(L, 1);
        if (dir != "up" && dir != "down" && dir != "left" && dir != "right")
            return luaL_error(L, "vitro.switcher_swipe: direction must be \"up\", \"down\", \"left\" or \"right\"");
        return pushSwipe(L, dir.c_str(), CManager::ESwipeRole::Switcher, lua_gettop(L) >= 2 && !lua_isnil(L, 2) ? 2 : 0);
    }
    int luaSwitcherOpen(lua_State*) {
        g_manager->swStickyOpen(false);
        return 0;
    }
    int luaSwitcherToggle(lua_State*) {
        g_manager->swToggleSticky();
        return 0;
    }

    int parseDeskStyleArg(lua_State* L, int idx) {
        if (lua_gettop(L) < idx || lua_type(L, idx) != LUA_TSTRING)
            return -1;
        const std::string s = lua_tostring(L, idx);
        if (s == "edges" || s == "edge")
            return 1;
        if (s == "thumbs" || s == "thumb")
            return 0;
        return -1;
    }

    int luaToggleDesktop(lua_State* L) {
        g_manager->deskToggle(parseDeskStyleArg(L, 1));
        return 0;
    }

    int luaDeskStart(lua_State* L) {
        const char* mode = lua_tostring(L, lua_upvalueindex(1));
        std::string type, dir;
        double      dy = 0, scale = 1.0;
        if (lua_istable(L, 1)) {
            lua_getfield(L, 1, "type");
            if (lua_type(L, -1) == LUA_TSTRING)
                type = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "direction");
            if (lua_type(L, -1) == LUA_TSTRING)
                dir = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "scale");
            if (lua_isnumber(L, -1))
                scale = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "delta");
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "y");
                if (lua_isnumber(L, -1))
                    dy = lua_tonumber(L, -1);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        const bool isPinch = type == "pinch" || dir == "PINCH" || dir == "PINCH_IN" || dir == "PINCH_OUT";
        g_manager->deskGestureStart(mode ? mode : "", isPinch, dir, dy, scale);
        return 0;
    }

    int luaDeskUpdate(lua_State* L) {
        double dy = 0, scale = 1.0;
        if (lua_istable(L, 1)) {
            lua_getfield(L, 1, "scale");
            if (lua_isnumber(L, -1))
                scale = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "delta");
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "y");
                if (lua_isnumber(L, -1))
                    dy = lua_tonumber(L, -1);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }
        g_manager->deskGestureUpdate(dy, scale);
        return 0;
    }

    int luaDeskFinish(lua_State* L) {
        bool cancelled = false;
        if (lua_istable(L, 1)) {
            lua_getfield(L, 1, "cancelled");
            cancelled = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }
        g_manager->deskGestureEnd(cancelled);
        return 0;
    }

    // desktop_gesture([mode]): returns { start, update, finish } for hl.gesture / v.gesture.
    // mode: "pinch" (follows desktop_pinch_style, default thumbs), "swipe" (follows desktop_swipe_style, default edges),
    // "thumbs", "edges", or omitted (auto-detects pinch vs swipe from the event).
    int luaDesktopGesture(lua_State* L) {
        const char* mode = (lua_gettop(L) >= 1 && lua_type(L, 1) == LUA_TSTRING) ? lua_tostring(L, 1) : "";
        lua_newtable(L);
        for (const auto& [name, fn] : {std::pair<const char*, lua_CFunction>{"start", luaDeskStart}, {"update", luaDeskUpdate}, {"finish", luaDeskFinish}}) {
            lua_pushstring(L, mode);
            lua_pushcclosure(L, fn, 1);
            lua_setfield(L, -2, name);
        }
        return 1;
    }

    int luaDebugDesktop(lua_State* L) {
        const double p = luaL_checknumber(L, 1);
        g_manager->deskSetProgress(p, parseDeskStyleArg(L, 2));
        return 0;
    }

    // Test drivers, not part of the interface: set the swipe progress by hand, release it.
    int luaDebugOverview(lua_State* L) {
        g_manager->ovSetProgress(luaL_checknumber(L, 1));
        return 0;
    }
    int luaDebugProf(lua_State* L) {
        prof::report(luaL_optstring(L, 1, ""));
        return 0;
    }
    int luaDebugItems(lua_State*) {
        g_manager->debugItems();
        return 0;
    }
    int luaDebugDecor(lua_State*) {
        g_manager->debugDecor();
        return 0;
    }
    int luaDebugStale(lua_State* L) {
        if (const auto w = target(L, parseArgs(L)))
            g_manager->debugStale(w);
        return 0;
    }
    int luaDebugBox(lua_State*) {
        g_manager->debugBox();
        return 0;
    }
    int luaDebugRelease(lua_State*) {
        g_manager->ovGestureEnd(false);
        return 0;
    }

    struct SLua {
        const char* name;
        lua_CFunction fn;
    };

    const SLua LUA_FUNCTIONS[] = {
        {"gesture", vitro::luaGesture}, {"settings_toggle", luaSettingsToggle}, {"settings_open", luaSettingsOpen}, {"has_gesture", vitro::luaHasGesture},
        {"switcher_next", luaSwitcherNext}, {"switcher_prev", luaSwitcherPrev}, {"switcher_open", luaSwitcherOpen}, {"switcher_toggle", luaSwitcherToggle}, {"switcher_gesture", luaSwitcherGesture}, {"switcher_swipe", luaSwitcherSwipe}, {"reset_settings", luaResetSettings}, {"debug_switcher", luaDebugSwitcher}, {"toggle_overview", luaToggleOverview}, {"overview", luaOverview}, {"close_overview", luaCloseOverview}, {"overview_gesture", luaOverviewGesture},
        {"toggle_widget", luaToggleWidget}, {"toggle_minimize", luaToggleMinimize}, {"toggle_glance", luaToggleGlance}, {"toggle_desktop", luaToggleDesktop}, {"desktop_gesture", luaDesktopGesture}, {"debug_desktop", luaDebugDesktop}, {"debug_overview", luaDebugOverview}, {"debug_release", luaDebugRelease}, {"debug_items", luaDebugItems}, {"debug_box", luaDebugBox}, {"debug_decor", luaDebugDecor}, {"debug_stale", luaDebugStale}, {"debug_prof", luaDebugProf},
        {"tilt", luaTilt}, {"reset", luaReset}, {"reset_all", luaResetAll}, {"park", luaPark}, {"unpark", luaUnpark}, {"toggle_park", luaTogglePark}, {"flip", luaFlip},
    };

    void pruneStale() {
        std::vector<void*> stale;
        for (auto& [k, s] : g_manager->states()) {
            if (!s->window.lock())
                stale.push_back(k);
        }
        for (auto* k : stale)
            g_manager->forget(k);
    }

    template <typename T, typename... A>
    SP<T> addConfig(A&&... args) {
        auto v = makeShared<T>(std::forward<A>(args)...);
        HyprlandAPI::addConfigValueV2(VITRO_HANDLE, v);
        return v;
    }
}

static PLUGIN_DESCRIPTION_INFO initialize(HANDLE handle) {
    VITRO_HANDLE = handle;

    const std::string HASH = __hyprland_api_get_hash();
    const std::string CLIENT_HASH = __hyprland_api_get_client_hash();
    if (HASH != CLIENT_HASH) {
        HyprlandAPI::addNotification(handle, "[vitro] Version mismatch: running " + HASH + ", built against " + CLIENT_HASH, CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[vitro] version mismatch");
    }

    g_manager = makeUnique<CManager>();

    using namespace Config::Values;
    g_config.dragTilt    = addConfig<CBoolValue>("plugin:vitro:drag_tilt", "Tilt floating windows in 3D while they are dragged", true);
    g_config.dragOpacity = addConfig<CFloatValue>("plugin:vitro:drag_opacity", "Opacity multiplier of a window while it is move-dragged (1 disables)", 0.85F);
    g_config.boxStyle    = addConfig<CStringValue>("plugin:vitro:box_style", "How minimized windows look in the gap under the bar: slats, slips or beads", "slats");
    g_config.boxWidth    = addConfig<CIntValue>("plugin:vitro:box_width", "Width of a minimized window's strip in logical pixels (0: automatic, from the gap)", 0);
    g_config.boxPeekWidth = addConfig<CIntValue>("plugin:vitro:box_peek_width", "Width of the peek shown when a minimized item is hovered (0: automatic)", 0);
    g_config.dragTiltMax = addConfig<CFloatValue>("plugin:vitro:drag_tilt_max", "Maximum drag tilt in degrees", 14.F);
    g_config.perspective = addConfig<CFloatValue>("plugin:vitro:perspective", "Perspective strength; the camera sits at monitor width / this value", 1.F);
    g_config.parkAngle   = addConfig<CFloatValue>("plugin:vitro:park_angle", "Angle in degrees a parked window is turned away from the screen", 78.F);
    g_config.parkScale   = addConfig<CFloatValue>("plugin:vitro:park_scale", "Size of a parked window relative to its normal size", 0.55F);
    g_config.parkDepth   = addConfig<CFloatValue>("plugin:vitro:park_depth", "How far back a parked window is pushed, in pixels", 160.F);
    g_config.parkMargin  = addConfig<CIntValue>("plugin:vitro:park_margin", "Gap between the screen side and the first parked window, in pixels", 14);
    g_config.parkFloat   = addConfig<CBoolValue>("plugin:vitro:park_float", "Float a tiled window while it is parked so its neighbours close the gap", true);
    g_config.gestureDistance = addConfig<CFloatValue>("plugin:vitro:gesture_distance", "Swipe distance that opens the overview completely", 300.F);
    g_config.gestureStep = addConfig<CFloatValue>("plugin:vitro:gesture_step", "Swipe distance that turns the sticky switcher's wheel by one window", 300.F);
    g_config.gestureInvert = addConfig<CBoolValue>("plugin:vitro:gesture_invert", "Reverse the stepping direction of the three-finger swipes in the sticky switcher", false);
    g_config.widgetDepth = addConfig<CFloatValue>("plugin:vitro:widget_depth", "Strength of the depth cues on desktop widgets (shadow and fog), 0 to 1", 1.F);
    g_config.widgetDecorations = addConfig<CBoolValue>("plugin:vitro:widget_decorations", "Keep window decorations (titlebar, border, shadow) on desktop widgets", false);
    g_config.switcherHideLayers = addConfig<CStringValue>("plugin:vitro:switcher_hide_layers", "Comma-separated layer-shell namespaces (or parts of them) faded out while the ALT+TAB switcher is showing; the Omarchy dock is omarchy-dock", "dock");
    g_config.overviewHideLayers = addConfig<CStringValue>("plugin:vitro:overview_hide_layers", "Comma-separated layer-shell namespaces (or parts of them) faded out while the overview is open", "dock");
    g_config.keepWarm   = addConfig<CIntValue>("plugin:vitro:keep_warm", "Seconds the overview keeps its output buffers and snapshots allocated after it closes, so the next swipe does not allocate them (0: free them at once)", 30);
    g_config.profile    = addConfig<CBoolValue>("plugin:vitro:profile", "Append per-second frame timing of the overview to $XDG_RUNTIME_DIR/vitro-prof.log", false);
    g_config.debugLog   = addConfig<CBoolValue>("plugin:vitro:debug_log", "Append gesture traces to $XDG_RUNTIME_DIR/vitro.log", false);
    g_config.showHints  = addConfig<CBoolValue>("plugin:vitro:show_hints", "Show the key legend while the overview or the ALT+TAB switcher is open", true);
    g_config.switcher      = addConfig<CBoolValue>("plugin:vitro:switcher", "Enable the ALT+TAB window switcher (switcher_next / switcher_prev)", true);
    g_config.switcherDelay = addConfig<CIntValue>("plugin:vitro:switcher_delay", "Milliseconds after the first Tab before the switcher draws anything (a quick tap shows no UI)", 150);
    g_config.switcherStyle = addConfig<CStringValue>("plugin:vitro:switcher_style", "Look of the ALT+TAB switcher: noria (a horizon wheel), reel (a vertical drum), cradle (windows hanging from a rail) or sounding", "noria");
    g_config.switcherDarkness = addConfig<CStringValue>("plugin:vitro:switcher_darkness", "How dark the ALT+TAB backdrop is: light, medium or dark", "medium");
    g_config.switcherSettings = addConfig<CBoolValue>("plugin:vitro:switcher_settings", "Show the settings panel at the top right while the ALT+TAB switcher is open", true);
    g_config.duration    = addConfig<CIntValue>("plugin:vitro:duration", "Duration of park, flip and tilt animations in milliseconds (at most 300)", 280);

    registerOptions(handle);
    loadSettings();
    g_manager->refreshOptCache();
    g_manager->hlRefresh(false); // choices saved by the switcher's panel win over the Lua config

    for (const auto& f : LUA_FUNCTIONS)
        HyprlandAPI::addLuaFunction(handle, "vitro", f.name, f.fn);

    g_tick       = Event::bus()->m_events.tick.listen([] {
        const auto t0 = prof::PClock::now();
        g_manager->tick();
        if (prof::on())
            prof::g_tickMs += prof::msSince(t0);
    });
    g_destroy    = Event::bus()->m_events.window.destroy.listen([](PHLWINDOWREF r) {
        if (g_manager) {
            g_manager->forget(r.get());
            g_manager->forgetRecency(r.get());
            g_manager->forgetSnap(r.get());
            g_manager->forgetSnapSaved(r.get());
            g_manager->cancelFloatFade();
            if (g_manager->ovActive())
                g_manager->ovRefresh();
        }
        pruneStale();
    });
    g_workspace  = Event::bus()->m_events.window.moveToWorkspace.listen([](PHLWINDOW w, PHLWORKSPACE) { g_manager->reset(w, true); });
    g_fullscreen = Event::bus()->m_events.window.fullscreen.listen([](PHLWINDOW w) {
        g_manager->reset(w, true);
        if (g_manager->ovActive())
            g_manager->ovRefresh();
    });

    g_motion = Event::bus()->m_events.input.mouse.move.listen([](Vector2D pos, Event::SCallbackInfo& info) {
        g_manager->onPointerMove();
        g_manager->widgetGripMove({pos.x, pos.y});
        g_manager->boxOnMove({pos.x, pos.y});
        g_manager->widgetCover({pos.x, pos.y});
        g_manager->raisedCover({pos.x, pos.y});
        g_manager->deskOnMove({pos.x, pos.y});
        g_manager->ovOnMove({pos.x, pos.y});
        g_manager->swOnMove({pos.x, pos.y});
        if (g_manager->swModal()) { // the backdrop is modal: nothing under it sees the pointer
            info.cancelled = true;
            g_manager->swModalSuppress();
        }
    });
    g_axis = Event::bus()->m_events.input.mouse.axis.listen([](IPointer::SAxisEvent e, Event::SCallbackInfo& info) {
        const auto pos = g_pInputManager->getMouseCoordsInternal();
        if (g_manager->swModal()) {
            g_manager->swOnAxis(e.delta, e.deltaDiscrete, e.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL, {pos.x, pos.y});
            info.cancelled = true;
            return;
        }
        if (g_manager->ovActive()) {
            g_manager->ovOnAxis(e.delta, e.deltaDiscrete, e.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL, {pos.x, pos.y});
            info.cancelled = true;
            return;
        }
        if (g_manager->desktopOnAxis(e.delta, e.deltaDiscrete, e.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL, {pos.x, pos.y})) {
            info.cancelled = true;
            return;
        }
        g_manager->widgetCover({pos.x, pos.y});
    });
    g_key = Event::bus()->m_events.input.keyboard.key.listen([](IKeyboard::SKeyEvent e, Event::SCallbackInfo& info) {
        const bool press = e.state == WL_KEYBOARD_KEY_STATE_PRESSED;
        if (g_manager->snapOnKey(e.keycode, press)) {
            info.cancelled = true;
            return;
        }
        if (g_manager->snap.dragging && Animation::mgr())
            Animation::mgr()->requestTick(); // SUPER/SHIFT released when drag started with modifier
        if (g_manager->swOnKey(e.keycode, press) || g_manager->ovOnKey(e.keycode, press) || g_manager->deskOnKey(e.keycode, press))
            info.cancelled = true;
    });
    g_open = Event::bus()->m_events.window.open.listen([](PHLWINDOW w) {
        if (g_manager->deskActive())
            g_manager->deskClose(w, false);
        if (g_manager->ovActive())
            g_manager->ovRefresh();
    });
    g_rules = Event::bus()->m_events.window.updateRules.listen([](PHLWINDOW w) {
        if (g_manager)
            g_manager->widgetRules(w);
    });
    g_reload = Event::bus()->m_events.config.reloaded.listen([] {
        if (!g_manager)
            return;
        g_manager->refreshOptCache();
        g_manager->hlRefresh(true);
        if (Animation::mgr())
            Animation::mgr()->requestTick(); // box_style, gaps_out and the bar may have changed
        std::vector<PHLWINDOW> ws;
        for (auto& [k, s] : g_manager->states())
            if (s->widget || s->noBarInjected)
                if (const auto w = s->window.lock())
                    ws.push_back(w);
        for (auto& w : ws)
            g_manager->widgetRules(w);
    });
    g_wsActive = Event::bus()->m_events.workspace.active.listen([](PHLWORKSPACE) {
        if (g_manager) {
            g_manager->cancelFloatFade();
            g_manager->snapCancel();
            g_manager->deskClose(nullptr, true);
            g_manager->lowerAllRaised(true); // a momentarily lifted widget must not ride on top of a workspace slide
            if (g_manager->ov.active && (g_manager->ov.open || g_manager->ov.gesture))
                g_manager->ovEnd();
            if (g_pInputManager) {
                const auto pos = g_pInputManager->getMouseCoordsInternal();
                g_manager->widgetCover({pos.x, pos.y});
            }
        }
        if (g_manager && g_manager->sw.active && g_manager->sw.sticky)
            g_manager->swCancel(); // a sticky session belongs to the workspace it was opened on
        if (g_manager && Animation::mgr())
            Animation::mgr()->requestTick(); // the minimized rows cross-fade
    });
    g_active = Event::bus()->m_events.window.active.listen([](PHLWINDOW w, Desktop::eFocusReason) {
        if (g_manager) {
            g_manager->onActive(w);
        }
        if (g_manager && Animation::mgr())
            Animation::mgr()->requestTick();
    });
    g_stage = Event::bus()->m_events.render.stage.listen([](Event::SRenderStageEvent ev) {
        if (ev.stage == RENDER_PRE) {
            prof::g_light = g_config.profile && g_config.profile->value();
            // only the frames of the monitor in use are profiled: another monitor's frames would interleave in the gaps
            if (prof::on() && (!ev.monitor || ev.monitor == Desktop::focusState()->monitor())) {
                if (!g_manager)
                    prof::g_ovState = 0;
                else if (g_manager->ov.active || g_manager->ov.p.v > 0.0)
                    prof::g_ovState = g_manager->ov.gesture ? 1 : g_manager->ov.p.running ? 2 : 3;
                else if (g_manager->sw.shown || g_manager->sw.visual) {
                    const bool swAnim = g_manager->sw.dim.running || g_manager->sw.leaveA.running || g_manager->sw.gesOpen || g_manager->sw.gesTrack ||
                                        std::abs((double)g_manager->sw.tgt - g_manager->sw.phi) > 0.003 || std::abs(g_manager->sw.vel) > 0.04 || !g_manager->sw.dying.empty();
                    prof::g_ovState = swAnim ? 4 : 5;
                } else
                    prof::g_ovState = 0;
                prof::frameBegin(ev.monitor ? ev.monitor->m_refreshRate : 60.F);
            }
        } else if (prof::g.inFrame) {
            switch (ev.stage) {
                case RENDER_BEGIN:
                    prof::phaseEnd(0);
                    if (ev.context && ev.monitor && ev.monitor->m_pixelSize.x > 0 && ev.monitor->m_pixelSize.y > 0) {
                        double area = 0;
                        ev.context->get().m_data.damage.forEachRect([&](const pixman_box32& r) { area += (double)(r.x2 - r.x1) * (r.y2 - r.y1); });
                        prof::g_dmgFrac = std::clamp(area / (ev.monitor->m_pixelSize.x * ev.monitor->m_pixelSize.y), 0.0, 1.0);
                    }
                    break;
                case RENDER_PRE_WINDOWS: prof::phaseEnd(1); break;
                case RENDER_POST_WINDOWS: prof::phaseEnd(2); break;
                case RENDER_LAST_MOMENT: prof::phaseEnd(3); break;
                case RENDER_POST:
                    prof::phaseEnd(4);
                    prof::g_busy = g_manager && g_manager->profBusy();
                    prof::frameEnd();
                    break;
                default: break;
            }
        }
        if (g_manager && ev.stage == RENDER_PRE) {
            const prof::SStageScope sc(prof::ST_BEGIN);
            g_manager->floatFadeSyncZOrder();
            g_manager->swPreRender();
            g_manager->ovFrameBegin();
        } else if (g_manager && ev.stage == RENDER_POST)
            g_manager->ovFrameEnd();
        if (!ev.context || !g_manager)
            return;
        auto& ctx = ev.context->get();
        if (ev.stage == RENDER_PRE_WINDOWS) {
            if (g_manager->ov.p.v > 0.0) {
                addOverlay(ctx, true); // Overview backdrop scrim stays under widgets too
                g_manager->preDrawWidgets(ctx);
            } else {
                g_manager->preDrawWidgets(ctx);
                addOverlay(ctx, true);
            }
        } else if (ev.stage == RENDER_POST_WINDOWS) {
            g_manager->drawFloatFade(ctx);
            g_manager->drawRaised(ctx);
            g_manager->drawSwitcher(ctx);
            addOverlay(ctx, false);
        } else if (ev.stage == RENDER_LAST_MOMENT) {
            addBoxLate(ctx);
        }
    });

    initInput();
    sampler::start();
    g_manager->scavengeDecor();

    HyprlandAPI::reloadConfig();

    return {"vitro", "Live 3D window transforms: tilt, park, flip and drag tilt.", "Andrés Villagrán", "0.1"};
}

static void shutdown() {
    sampler::stop();
    g_tick.reset();
    g_destroy.reset();
    g_workspace.reset();
    g_fullscreen.reset();
    g_motion.reset();
    g_axis.reset();
    g_key.reset();
    g_open.reset();
    g_stage.reset();
    g_rules.reset();
    g_active.reset();
    g_wsActive.reset();
    g_reload.reset();

    exitInput();

    if (g_manager) {
        // Put everything back by hand: tiled windows re-tiled, then every transformer is made inactive and dropped.
        g_manager->resetAll(true);
        g_manager->releaseBlur();
        g_manager->warmShutdown();
        g_manager->layerHideRelease();
        g_manager->releaseDecor(); // no window keeps a hidden titlebar once the plugin is gone
        for (auto& [k, s] : g_manager->states())
            s->dead = true;
        for (auto& w : Desktop::windowState()->windows()) {
            if (w)
                w->effects().transformers()->removeInactive();
        }
        g_manager->states().clear();
    }

    for (const auto& f : LUA_FUNCTIONS)
        HyprlandAPI::removeLuaFunction(VITRO_HANDLE, "vitro", f.name);

    g_manager.reset();

    for (auto& m : State::monitorState()->monitors())
        m->m_scheduledRecalc = true;
    g_pHyprRenderer->damageBox(CBox{-50000, -50000, 100000, 100000});
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    return initialize(handle);
}

APICALL EXPORT void PLUGIN_EXIT() {
    shutdown();
}
