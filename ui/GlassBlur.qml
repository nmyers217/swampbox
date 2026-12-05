import QtQuick
import Quickshell
import Quickshell.Io

// Runtime Hyprland frosted-glass layer rule for the `swampbox-glass` namespace.
// Uses ignore_alpha = 0.6 so drop shadows never trigger a jagged blur halo.
// Restores every modified Hyprland blur setting cleanly when disabled or unloaded.
Item {
  id: g

  property var svc: null
  readonly property string ns: "swampbox-glass"
  readonly property bool wantDesktopBlur: !!svc && String(svc.setting("desktopBlur", true)) === "true"

  property bool hyprBlur: false
  property bool ours: false
  property bool known: false
  readonly property bool compositor: hyprBlur
  readonly property bool userBlur: hyprBlur && !ours

  readonly property var desktopBlurValues: ({
    enabled: "true",
    size: "10",
    passes: "3",
    new_optimizations: "true",
    xray: "false",
    contrast: "1.0",
    brightness: "0.85",
    noise: "0.015",
    vibrancy: "0.25",
    vibrancy_darkness: "0.2",
    popups: "false",
    special: "false"
  })

  function lua(code) {
    Quickshell.execDetached(["/usr/bin/hyprctl", "eval", code])
  }

  readonly property string ruleOffLua:
    "local R = _G.__swampbox_v2_glass; if R then for _, r in pairs(R) do pcall(function() r:set_enabled(false) end) end end; _G.__swampbox_v2_glass = nil; "

  readonly property string desktopOffLua:
    "local R = _G.__swampbox_v2_desktop_blur; if R then pcall(function() R:set_enabled(false) end) end; _G.__swampbox_v2_desktop_blur = nil; " +
    "local P = _G.__swampbox_v2_blur_prev; _G.__swampbox_v2_blur_prev = nil; " +
    "if P then pcall(hl.config, { decoration = { blur = P } }) end; " +
    "local en = P and P.enabled; if type(en) ~= \"boolean\" then en = (en == 1) end; " +
    "pcall(hl.config, { decoration = { blur = { enabled = en } } }); "

  function registerRule() {
    lua(
      ruleOffLua +
      "_G.__swampbox_v2_glass = { hl.layer_rule({ match = { namespace = [[^" + ns + "$]] }, " +
      "blur = true, blur_popups = true, ignore_alpha = 0.6, no_anim = true }) }"
    )
  }

  function enableDesktop() {
    const names = Object.keys(desktopBlurValues)
    const set = names.map(function(k) { return k + " = " + desktopBlurValues[k] }).join(", ")
    const keys = names.map(function(k) { return "\"" + k + "\"" }).join(", ")
    lua(
      "local R = _G.__swampbox_v2_desktop_blur; if R then pcall(function() R:set_enabled(false) end) end; " +
      "if not _G.__swampbox_v2_blur_prev then local P = {}; for _, k in ipairs({ " + keys + " }) do P[k] = hl.get_config(\"decoration.blur.\" .. k) end; _G.__swampbox_v2_blur_prev = P end; " +
      "hl.config({ decoration = { blur = { " + set + " } } }); " +
      "_G.__swampbox_v2_desktop_blur = hl.window_rule({ match = { class = [[.*]] }, no_blur = true })"
    )
    g.ours = true
    g.hyprBlur = true
  }

  function disableDesktop() {
    lua(desktopOffLua)
    g.ours = false
    g.hyprBlur = false
  }

  function apply() {
    if (!known) return
    if (wantDesktopBlur && !hyprBlur) enableDesktop()
    else if (!wantDesktopBlur && ours) disableDesktop()
  }

  onWantDesktopBlurChanged: apply()

  function refresh() {
    registerRule()
    if (!query.running) query.running = true
  }

  Process {
    id: query
    command: ["/usr/bin/hyprctl", "-j", "getoption", "decoration:blur:enabled"]
    stdout: StdioCollector {
      onStreamFinished: {
        try {
          const parsed = JSON.parse(text)
          g.hyprBlur = Number(parsed.int) === 1
        } catch (e) {
          g.hyprBlur = false
        }
        g.known = true
        g.apply()
      }
    }
  }

  Component.onCompleted: refresh()
  Component.onDestruction: {
    if (ours) disableDesktop()
    lua(ruleOffLua)
  }
}
