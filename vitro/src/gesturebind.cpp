// Silent gesture rebinding. hl.gesture refuses a second gesture on the same fingers, direction and modifiers, and unsetting
// one that does not exist is a config error Hyprland records even inside a pcall. These helpers look at the trackpad
// gesture manager's list first, so a config can replace whatever is bound (or nothing) without an error.
#include "vitro.hpp"

#include <algorithm>
#include <any>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// Only the access to the manager's list of gestures is opened; every standard header is already in.
#define private public
#include <hyprland/src/managers/input/trackpad/TrackpadGestures.hpp>
#undef private

#include <hyprland/src/keybinds/Resolver.hpp>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace {
    struct SSpec {
        size_t                    fingers = 0;
        eTrackpadGestureDirection dir     = TRACKPAD_GESTURE_DIR_NONE;
        Input::ModifierMask       mods    = Input::HL_MODIFIER_NONE;
    };

    // Reads fingers, direction and mods from a table at `idx` or from the positional arguments (fingers, direction[, mods]).
    bool readSpec(lua_State* L, SSpec& s, bool table) {
        std::string dir, mods;
        if (table) {
            if (!lua_istable(L, 1))
                return false;
            lua_getfield(L, 1, "fingers");
            s.fingers = (size_t)lua_tointeger(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "direction");
            if (lua_type(L, -1) == LUA_TSTRING)
                dir = lua_tostring(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, 1, "mods");
            if (lua_type(L, -1) == LUA_TSTRING)
                mods = lua_tostring(L, -1);
            lua_pop(L, 1);
        } else {
            s.fingers = (size_t)lua_tointeger(L, 1);
            if (lua_type(L, 2) == LUA_TSTRING)
                dir = lua_tostring(L, 2);
            if (lua_type(L, 3) == LUA_TSTRING)
                mods = lua_tostring(L, 3);
        }
        s.dir = g_pTrackpadGestures->dirForString(dir);
        if (!mods.empty())
            s.mods = Keybinds::modMaskFromString(mods);
        return s.fingers > 0 && s.dir != TRACKPAD_GESTURE_DIR_NONE;
    }

    bool matches(const SSpec& s, const SP<CTrackpadGestures::SGestureData>& g) {
        return g && g->fingerCount == s.fingers && g->direction == s.dir && g->modMask == s.mods;
    }

    bool has(const SSpec& s) {
        return std::ranges::any_of(g_pTrackpadGestures->m_gestures, [&](const auto& g) { return matches(s, g); });
    }

    bool erase(const SSpec& s) {
        auto& v = g_pTrackpadGestures->m_gestures;
        return std::erase_if(v, [&](const auto& g) { return matches(s, g); }) > 0;
    }
}

namespace vitro {
    // has_gesture(fingers, direction [, mods]) -> boolean
    int luaHasGesture(lua_State* L) {
        SSpec s;
        lua_pushboolean(L, readSpec(L, s, false) && has(s));
        return 1;
    }

    // gesture({ fingers = 3, direction = "down", action = ... [, mods = "SUPER"] }): replaces whatever is bound to that
    // fingers/direction/mods, then adds the new gesture through hl.gesture. With action = "unset" it only removes (silently,
    // also when nothing is bound). Returns whether something was replaced or removed.
    int luaGesture(lua_State* L) {
        SSpec s;
        if (!readSpec(L, s, true))
            return luaL_error(L, "vitro.gesture: expected { fingers = N, direction = \"left\"|\"right\"|\"up\"|\"down\"|..., action = ... [, mods = \"...\"] }");
        const bool had = erase(s);
        lua_getfield(L, 1, "action");
        const bool unset = lua_type(L, -1) == LUA_TSTRING && std::string(lua_tostring(L, -1)) == "unset";
        lua_pop(L, 1);
        if (!unset) {
            lua_getglobal(L, "hl");
            lua_getfield(L, -1, "gesture");
            lua_remove(L, -2);
            if (!lua_isfunction(L, -1)) {
                lua_pop(L, 1);
                return luaL_error(L, "vitro.gesture: hl.gesture is not available");
            }
            lua_pushvalue(L, 1);
            lua_call(L, 1, 0);
        }
        lua_pushboolean(L, had);
        return 1;
    }
}
