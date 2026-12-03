-- Managed default by omarchy-dock/vitro installer.
-- Edit freely; --uninstall preserves customized copies.

local function vitro(fn, ...)
  local args = { ... }
  return function()
    local v = hl.plugin and hl.plugin.vitro
    if v and v[fn] then v[fn](table.unpack(args)) end
  end
end

local v = hl.plugin and hl.plugin.vitro

hl.bind("SUPER + ALT + Z", vitro("toggle_glance"))
hl.bind("SUPER + ALT + O", vitro("toggle_overview"))
hl.bind("SUPER + ALT + D", vitro("toggle_desktop"))
hl.bind("SUPER + ALT + R", vitro("reset_all"))
hl.bind("SUPER + ALT + comma", vitro("settings_toggle"))

if v then
  hl.config({ plugin = { vitro = {
    box_style = "slats",
    switcher_style = "noria",
    gesture_step = 300,
    gesture_invert = false,
    highlight = "lift+glow",
    overview_highlight = "lift+glow",
    highlight_color = "white",
    highlight_opacity = 0.5,
    home_marker = "ghost",
    scrim_click = "none",
    mouse_buttons = false,
  } } })
end

-- ALT+TAB switcher (only overrides while vitro is loaded)
if v and v.switcher_next then
  hl.unbind("ALT + TAB")
  hl.unbind("ALT + SHIFT + TAB")
  hl.bind("ALT + TAB", vitro("switcher_next"))
  hl.bind("ALT + SHIFT + TAB", vitro("switcher_prev"))
end

-- Three-finger trackpad gestures (Overview, Switcher, workspace swipe)
if v and v.gesture and v.switcher_gesture then
  local function workspace_swipe(target)
    local distance, triggered = 0, false
    local function consume(event)
      if triggered then return end
      distance = distance + math.abs(event.delta.x)
      if distance >= 25 then
        triggered = true
        hl.dispatch(hl.dsp.focus({ workspace = target }))
      end
    end
    return {
      start = function(e) distance = 0; triggered = false; consume(e) end,
      update = consume,
      finish = function() distance = 0; triggered = false end,
    }
  end
  v.gesture({ fingers = 3, direction = "left", action = v.switcher_swipe("left", workspace_swipe("r+1")) })
  v.gesture({ fingers = 3, direction = "right", action = v.switcher_swipe("right", workspace_swipe("r-1")) })
  v.gesture({ fingers = 3, direction = "up", action = v.switcher_swipe("up", v.overview_gesture()) })
  v.gesture({ fingers = 3, direction = "down", action = v.switcher_gesture() })
end

-- Four-finger Show Desktop gestures:
--   pinch out / in   thumbs mode (live 3D spines on nearest screen edges)
--   up / down        edges mode (macOS-style perimeter edge peek)
if v and v.gesture and v.desktop_gesture then
  v.gesture({ fingers = 4, direction = "pinch", action = v.desktop_gesture("pinch") })
  v.gesture({ fingers = 4, direction = "vertical", action = v.desktop_gesture("swipe") })
end
