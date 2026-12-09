import QtQuick
import "../lib/Model.js" as Model
import "../theme" as SwampTheme

// Vimium-style spatial Hint Mode overlay (f or Ctrl+J) with a compact contextual shortcut strip.
// Automatically discovers visible, viewport-clipped interactive targets and assigns prefix-free
// home-row keycap badges for 1-2 keystroke activation without tabbing.
Item {
  id: root

  property Item targetRoot: null
  property string shortcutSummary: ""
  property bool active: false
  property string typed: ""
  property var hints: []

  signal closed()

  visible: active
  focus: active
  z: 38

  function openHints() {
    if (!targetRoot) return
    typed = ""
    const collected = collectHints()
    if (collected.length === 0) return
    hints = collected
    active = true
    Qt.callLater(function() { root.forceActiveFocus() })
  }

  function closeHints() {
    if (!active) return
    active = false
    typed = ""
    hints = []
    closed()
  }

  function collectHints() {
    const candidates = []
    const rootBounds = { left: 0, top: 0, right: root.width, bottom: root.height }
    walk(targetRoot, rootBounds, candidates)

    // Reading order: top-to-bottom in 18px bands, left-to-right within each band.
    candidates.sort(function(a, b) {
      const bandA = Math.floor(a.y / 18)
      const bandB = Math.floor(b.y / 18)
      if (bandA !== bandB) return bandA - bandB
      return a.x - b.x
    })

    const codes = Model.generateHintCodes(candidates.length)
    const out = []
    for (let i = 0; i < candidates.length && i < codes.length; i++) {
      const c = candidates[i]
      out.push({
        code: codes[i],
        item: c.item,
        x: c.x,
        y: c.y,
        w: c.w,
        h: c.h
      })
    }
    return out
  }

  function walk(item, clipRect, out) {
    if (!item || item === root) return
    if (!item.visible || !item.enabled || item.opacity < 0.05) return
    if (item.skipHints === true) return

    const pos = item.mapToItem(root, 0, 0)
    const x = pos.x
    const y = pos.y
    const w = item.width
    const h = item.height

    let nextClip = clipRect
    if (item.clip && w > 0 && h > 0) {
      nextClip = {
        left: Math.max(clipRect.left, x),
        top: Math.max(clipRect.top, y),
        right: Math.min(clipRect.right, x + w),
        bottom: Math.min(clipRect.bottom, y + h)
      }
      if (nextClip.right <= nextClip.left || nextClip.bottom <= nextClip.top) return
    }

    if (item.isHintTarget === true && typeof item.hintActivate === "function" && w >= 12 && h >= 12) {
      const visLeft = Math.max(x, nextClip.left)
      const visTop = Math.max(y, nextClip.top)
      const visRight = Math.min(x + w, nextClip.right)
      const visBottom = Math.min(y + h, nextClip.bottom)
      const visW = visRight - visLeft
      const visH = visBottom - visTop
      if (visW >= Math.min(14, w * 0.5) && visH >= Math.min(14, h * 0.5)) {
        let dup = false
        for (let d = 0; d < out.length; d++) {
          if (Math.abs(out[d].x - visLeft) < 6 && Math.abs(out[d].y - visTop) < 6) {
            dup = true
            break
          }
        }
        if (!dup) {
          out.push({ item: item, x: visLeft, y: visTop, w: visW, h: visH })
        }
      }
    }

    const kids = item.children
    if (!kids) return
    for (let i = 0; i < kids.length; i++) {
      walk(kids[i], nextClip, out)
    }
  }

  function activateTarget(targetItem) {
    closeHints()
    if (targetItem && typeof targetItem.hintActivate === "function") {
      Qt.callLater(function() {
        if (targetItem && typeof targetItem.hintActivate === "function") {
          targetItem.hintActivate()
        }
      })
    }
  }

  Keys.onPressed: function(event) {
    if (!root.active) return
    const k = event.key
    const ctrl = !!(event.modifiers & Qt.ControlModifier)
    const alt = !!(event.modifiers & Qt.AltModifier)
    const meta = !!(event.modifiers & Qt.MetaModifier)

    if (k === Qt.Key_Escape || (ctrl && k === Qt.Key_J)) {
      root.closeHints()
      event.accepted = true
      return
    }
    if (k === Qt.Key_Backspace) {
      if (root.typed.length > 0) root.typed = root.typed.slice(0, -1)
      else root.closeHints()
      event.accepted = true
      return
    }
    if (ctrl || alt || meta) return

    const ch = String(event.text || "").toLowerCase()
    if (ch.length === 1 && ch >= "a" && ch <= "z") {
      const next = root.typed + ch
      const res = Model.matchHints(root.hints, next)
      if (res.exact) {
        root.activateTarget(res.exact.item)
      } else if (res.matches.length > 0) {
        root.typed = next
      }
      event.accepted = true
    }
  }

  // Subtle scrim so keycap badges stand out; clicking outside cancels Hint Mode.
  Rectangle {
    anchors.fill: parent
    radius: 16
    color: Qt.rgba(0, 0, 0, 0.16)

    MouseArea {
      anchors.fill: parent
      onClicked: root.closeHints()
    }
  }

  // Keycap hint badges
  Repeater {
    model: root.hints
    delegate: Rectangle {
      id: badge
      required property var modelData
      readonly property string code: String(modelData.code || "")
      readonly property bool matches: root.typed === "" || code.indexOf(root.typed) === 0
      readonly property string typedPart: matches ? code.slice(0, root.typed.length).toUpperCase() : ""
      readonly property string restPart: matches ? code.slice(root.typed.length).toUpperCase() : ""

      visible: matches
      width: Math.max(20, codeRow.implicitWidth + 10)
      height: 20
      radius: 5
      x: Math.round(Model.clamp(modelData.x - 2, 4, Math.max(4, root.width - width - 4)))
      y: Math.round(Model.clamp(modelData.y - 3, 4, Math.max(4, root.height - height - 34)))
      color: SwampTheme.Palette.accent
      border.width: 1
      border.color: SwampTheme.Palette.card

      Row {
        id: codeRow
        anchors.centerIn: parent
        spacing: 0

        CrispText {
          visible: badge.typedPart !== ""
          text: badge.typedPart
          role: "caption"
          font.pixelSize: 11
          font.weight: Font.Bold
          color: SwampTheme.Palette.accentText
          opacity: 0.45
        }
        CrispText {
          text: badge.restPart
          role: "caption"
          font.pixelSize: 11
          font.weight: Font.Bold
          color: SwampTheme.Palette.accentText
        }
      }

      MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.activateTarget(badge.modelData.item)
      }
    }
  }

  // Compact contextual shortcut strip at the bottom while Hint Mode is active
  Rectangle {
    anchors.horizontalCenter: parent.horizontalCenter
    anchors.bottom: parent.bottom
    anchors.bottomMargin: 8
    width: Math.min(parent.width - 16, barRow.implicitWidth + 20)
    height: 26
    radius: 10
    color: SwampTheme.Palette.card
    border.width: 1
    border.color: SwampTheme.Palette.outline

    Row {
      id: barRow
      anchors.centerIn: parent
      spacing: 8

      Rectangle {
        visible: root.typed !== ""
        anchors.verticalCenter: parent.verticalCenter
        width: typedLbl.implicitWidth + 10
        height: 18
        radius: 5
        color: SwampTheme.Palette.accent

        CrispText {
          id: typedLbl
          anchors.centerIn: parent
          text: root.typed.toUpperCase()
          role: "caption"
          font.pixelSize: 10
          font.weight: Font.Bold
          color: SwampTheme.Palette.accentText
        }
      }

      CrispText {
        anchors.verticalCenter: parent.verticalCenter
        width: Math.min(implicitWidth, root.width - (root.typed !== "" ? 74 : 36))
        text: root.shortcutSummary || SwampTheme.Strings.t("hints.defaultBar")
        role: "caption"
        color: SwampTheme.Palette.secondary
      }
    }
  }
}
