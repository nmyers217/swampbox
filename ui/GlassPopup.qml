import QtQuick
import Quickshell
import Quickshell.Wayland
import qs.Commons
import "../player" as Player

// Unified bar-anchored Wayland layer-shell popup used by both Mini-Player and Library Panel.
// Wraps PanelWindow inside an Item so QtQuick Loader instantiates it cleanly and qmllint stays happy.
Item {
  id: root

  property var svc: null
  property Item anchorItem: null
  property QtObject bar: null
  property var owner: null
  property bool open: false
  property int cardWidth: 340
  property int cardHeight: 420
  property int margin: Style.gapsOut
  property bool acceptsKeyboardFocus: true
  readonly property bool albumColors: !svc || String(svc.setting("albumColors", true)) !== "false"
  readonly property bool compositorBlur: !!svc && !!svc.glass && svc.glass.compositor
  readonly property bool calmMotion: !!svc && String(svc.setting("motion", "full")) === "reduced"
  property Item focusTarget: null
  property Item modalFocusRoot: null
  property bool dismissOnEscape: true
  property bool focusPrimed: false
  property bool _countedPosObserver: false

  default property alias body: bodyHost.children

  function collectTabStops(item, out) {
    if (!item || !item.visible || !item.enabled) return
    if (item.activeFocusOnTab) out.push(item)
    const kids = item.children
    if (!kids) return
    for (let i = 0; i < kids.length; i++) {
      collectTabStops(kids[i], out)
    }
  }

  function stepTabFocus(forward) {
    const scopeRoot = (modalFocusRoot && modalFocusRoot.visible) ? modalFocusRoot : bodyHost
    const stops = []
    collectTabStops(scopeRoot, stops)
    if (stops.length === 0) return false
    let curIdx = -1
    for (let i = 0; i < stops.length; i++) {
      if (stops[i].activeFocus) { curIdx = i; break }
    }
    const nextIdx = curIdx < 0
      ? (forward ? 0 : stops.length - 1)
      : ((curIdx + (forward ? 1 : -1) + stops.length) % stops.length)
    stops[nextIdx].forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
    return true
  }

  Timer {
    id: focusPrimeTimer
    interval: 60
    onTriggered: {
      root.focusPrimed = true
      if (root.open && root.focusTarget) root.focusTarget.forceActiveFocus()
    }
  }

  function primeKeyboardFocus() {
    focusPrimeTimer.stop()
    focusPrimed = false
    if (open && acceptsKeyboardFocus) {
      focusPrimeTimer.start()
      if (focusTarget) Qt.callLater(function() { if (root.open && root.focusTarget) root.focusTarget.forceActiveFocus() })
    }
  }

  readonly property var coordinatorKey: owner || root
  readonly property var anchorWindow: anchorItem ? anchorItem.QsWindow.window : null
  readonly property real screenW: win.screen ? win.screen.width : 1920
  readonly property real screenH: win.screen ? win.screen.height : 1080
  readonly property real barThickness: {
    if (!bar) return 0
    if (typeof bar.barSizeFor === "function" && win.screen) return bar.barSizeFor(win.screen.name)
    return bar.barSize || 0
  }

  function close() {
    if (owner && typeof owner.close === "function") owner.close()
    else root.open = false
  }

  onOpenChanged: {
    if (svc) {
      if (open && !_countedPosObserver) {
        _countedPosObserver = true
        svc.positionObservers += 1
      } else if (!open && _countedPosObserver) {
        _countedPosObserver = false
        svc.positionObservers = Math.max(0, svc.positionObservers - 1)
      }
    }
    if (!bar) return
    if (open) {
      if (typeof bar.requestPopout === "function") bar.requestPopout(coordinatorKey)
      primeKeyboardFocus()
    } else {
      focusPrimeTimer.stop()
      focusPrimed = false
      if (typeof bar.releasePopout === "function" && bar.activePopout === coordinatorKey) {
        bar.releasePopout(coordinatorKey)
      }
    }
  }

  Component.onDestruction: {
    if (_countedPosObserver && svc) {
      _countedPosObserver = false
      svc.positionObservers = Math.max(0, svc.positionObservers - 1)
    }
  }

  readonly property point anchorCenter: {
    if (!anchorItem) return Qt.point(screenW / 2, barThickness + margin)
    return anchorItem.mapToGlobal(anchorItem.width / 2, anchorItem.height / 2)
  }

  readonly property real resolvedW: Math.min(cardWidth, Math.max(240, screenW - margin * 2))
  readonly property real resolvedH: Math.min(cardHeight, Math.max(180, screenH - barThickness - margin * 2))

  readonly property real cardX: {
    const pos = bar ? bar.position : "top"
    if (pos === "left") return barThickness + margin
    if (pos === "right") return screenW - barThickness - margin - resolvedW
    const ideal = anchorCenter.x - resolvedW / 2
    return Math.round(Math.max(margin, Math.min(screenW - resolvedW - margin, ideal)))
  }

  readonly property real cardY: {
    const pos = bar ? bar.position : "top"
    if (pos === "bottom") return Math.round(screenH - barThickness - margin - resolvedH)
    if (pos === "left" || pos === "right") {
      const ideal = anchorCenter.y - resolvedH / 2
      return Math.round(Math.max(margin, Math.min(screenH - resolvedH - margin, ideal)))
    }
    return Math.round(barThickness + margin)
  }

  PanelWindow {
    id: win
    screen: root.anchorWindow ? root.anchorWindow.screen : null
    visible: root.open || cardWrap.opacity > 0.01
    color: "transparent"

    WlrLayershell.namespace: "swampbox-glass"
    WlrLayershell.layer: WlrLayer.Overlay
    WlrLayershell.exclusionMode: ExclusionMode.Ignore
    // Prime with Exclusive on every open so Hyprland always hands keyboard focus
    // immediately (even when reopening a warm surface), then settle on OnDemand.
    WlrLayershell.keyboardFocus: (root.open && root.acceptsKeyboardFocus)
      ? (root.focusPrimed ? WlrKeyboardFocus.OnDemand : WlrKeyboardFocus.Exclusive)
      : WlrKeyboardFocus.None

    onVisibleChanged: {
      if (visible && root.open && root.acceptsKeyboardFocus) {
        root.primeKeyboardFocus()
      }
    }

    anchors {
      top: true
      bottom: true
      left: true
      right: true
    }

    // Click anywhere outside the card to dismiss.
    MouseArea {
      anchors.fill: parent
      enabled: root.open
      onPressed: root.close()
    }

    Item {
      id: cardWrap
      x: root.cardX
      y: root.cardY
      width: root.resolvedW
      height: root.resolvedH

      opacity: root.open ? 1.0 : 0.0
      scale: root.open ? 1.0 : (root.calmMotion ? 1.0 : 0.96)
      transformOrigin: Item.Top

      Behavior on opacity {
        NumberAnimation {
          duration: root.open ? Style.duration(180) : Style.duration(120)
          easing.type: Easing.OutCubic
        }
      }
      Behavior on scale {
        NumberAnimation {
          duration: root.open ? Style.duration(180) : Style.duration(120)
          easing.type: Easing.Bezier
          easing.bezierCurve: Style.easeOut
        }
      }
      Behavior on width {
        enabled: root.open && !root.calmMotion
        NumberAnimation {
          duration: Style.duration(180)
          easing.type: Easing.OutCubic
        }
      }
      Behavior on height {
        enabled: root.open && !root.calmMotion
        NumberAnimation {
          duration: Style.duration(180)
          easing.type: Easing.OutCubic
        }
      }

      // Absorb clicks inside the card so they don't hit the backdrop dismissal MouseArea.
      MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        onPressed: function(mouse) { mouse.accepted = true }
      }

      Player.ColorBloomBackdrop {
        anchors.fill: parent
        artworkSource: root.svc ? root.svc.trackThumb : ""
        albumColors: root.albumColors
        compositorBlur: root.compositorBlur
        calmMotion: root.calmMotion
        radius: 16
      }

      Item {
        id: bodyHost
        anchors.fill: parent
        focus: root.open && root.acceptsKeyboardFocus
        Keys.priority: Keys.BeforeItem
        Keys.onPressed: function(event) {
          if (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab) {
            const forward = event.key === Qt.Key_Tab && !(event.modifiers & Qt.ShiftModifier)
            if (root.stepTabFocus(forward)) {
              event.accepted = true
            }
          }
        }
        Keys.onEscapePressed: function(event) {
          if (root.dismissOnEscape) {
            event.accepted = true
            root.close()
          }
        }
      }
    }
  }
}
