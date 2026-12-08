import QtQuick
import qs.Ui as Ui
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Inline Mini-Player drawers: 10-band EQ, Sleep Timer, Reactive PipeWire Output, and Quick Queue.
Item {
  id: root

  property var svc: null
  // "" | "eq" | "sleep" | "output" | "queue"
  property string activeDrawer: ""

  signal openFullQueueRequested()

  visible: activeDrawer !== ""
  implicitHeight: activeDrawer === "" ? 0 : (drawerFrame.implicitHeight + 12)

  readonly property bool eqEnabled: !!svc && String(svc.setting("eqEnabled", false)) === "true"
  readonly property bool eqLoudness: !!svc && String(svc.setting("eqLoudness", false)) === "true"
  readonly property string eqPreset: svc ? String(svc.setting("eqPreset", "flat")) : "flat"
  readonly property real eqPreamp: svc ? (Number(svc.setting("eqPreamp", 0)) || 0) : 0
  readonly property var eqBands: svc ? Model.parseEqBands(svc.setting("eqBands", "[0,0,0,0,0,0,0,0,0,0]")) : [0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
  readonly property var eqPresetKeys: ["flat", "bass", "treble", "vocal", "loudness"]

  // Keyboard cursors for each inline drawer
  property int eqBandCursor: 0
  property int sleepCursor: 0
  property int outputCursor: 0
  property int queueCursor: 0

  readonly property var upNextList: {
    if (!svc || !svc.queue || !Array.isArray(svc.queue.items)) return []
    const idx = typeof svc.queue.index === "number" ? svc.queue.index : -1
    return svc.queue.items.slice(idx + 1, idx + 7)
  }

  onActiveDrawerChanged: {
    if (activeDrawer === "output") {
      const sinks = svc ? svc.audioSinks : []
      let idx = 0
      for (let i = 0; i < sinks.length; i++) {
        const isChosen = svc && (svc.selectedSink !== "" ? svc.selectedSink === sinks[i].name : sinks[i].isDefault)
        if (isChosen) { idx = i; break }
      }
      outputCursor = idx
    } else if (activeDrawer === "sleep") {
      let idx = 0
      for (let i = 0; i < Model.SLEEP_OPTIONS.length; i++) {
        const opt = Model.SLEEP_OPTIONS[i]
        const sel = !!svc && (
          (opt.minutes === 0 && svc.sleepMinutes === 0 && !svc.sleepEndOfTrack) ||
          (opt.minutes < 0 && svc.sleepEndOfTrack) ||
          (opt.minutes > 0 && svc.sleepMinutes === opt.minutes)
        )
        if (sel) { idx = i; break }
      }
      sleepCursor = idx
    } else if (activeDrawer === "queue") {
      queueCursor = 0
    }
  }

  // Handle keys targeted at the open drawer. Returns true if consumed.
  function handleKey(event) {
    if (!activeDrawer) return false
    const k = event.key
    if (activeDrawer === "eq") {
      if (k === Qt.Key_Left || k === Qt.Key_H) {
        eqBandCursor = (eqBandCursor + 9) % 10
        return true
      }
      if (k === Qt.Key_Right || k === Qt.Key_L) {
        eqBandCursor = (eqBandCursor + 1) % 10
        return true
      }
      if (k === Qt.Key_Up || k === Qt.Key_K) {
        updateBand(eqBandCursor, (eqBands[eqBandCursor] || 0) + 1)
        return true
      }
      if (k === Qt.Key_Down || k === Qt.Key_J) {
        updateBand(eqBandCursor, (eqBands[eqBandCursor] || 0) - 1)
        return true
      }
      if (k === Qt.Key_0) {
        updateBand(eqBandCursor, 0)
        return true
      }
      if (k === Qt.Key_BracketLeft || k === Qt.Key_BracketRight) {
        const cur = eqPresetKeys.indexOf(eqPreset)
        const step = k === Qt.Key_BracketRight ? 1 : -1
        const next = ((cur < 0 ? 0 : cur) + step + eqPresetKeys.length) % eqPresetKeys.length
        if (svc) svc.applyEqPreset(eqPresetKeys[next])
        return true
      }
      if (k === Qt.Key_X) {
        if (svc) svc.saveSetting("eqEnabled", !eqEnabled)
        return true
      }
      return false
    }
    if (activeDrawer === "sleep") {
      const n = Model.SLEEP_OPTIONS.length
      if (n === 0) return false
      if (k === Qt.Key_Left || k === Qt.Key_H || k === Qt.Key_Up || k === Qt.Key_K) {
        sleepCursor = (sleepCursor - 1 + n) % n
        return true
      }
      if (k === Qt.Key_Right || k === Qt.Key_L || k === Qt.Key_Down || k === Qt.Key_J) {
        sleepCursor = (sleepCursor + 1) % n
        return true
      }
      if (k === Qt.Key_Return || k === Qt.Key_Enter) {
        const opt = Model.SLEEP_OPTIONS[sleepCursor]
        if (opt && svc) svc.setSleepTimer(opt.minutes)
        return true
      }
      return false
    }
    if (activeDrawer === "output") {
      const sinks = svc ? svc.audioSinks : []
      if (sinks.length === 0) return false
      if (k === Qt.Key_Up || k === Qt.Key_K) {
        outputCursor = (outputCursor - 1 + sinks.length) % sinks.length
        return true
      }
      if (k === Qt.Key_Down || k === Qt.Key_J) {
        outputCursor = (outputCursor + 1) % sinks.length
        return true
      }
      if (k === Qt.Key_Return || k === Qt.Key_Enter) {
        const s = sinks[outputCursor]
        if (s && svc) svc.moveAudioToSink(s.name)
        return true
      }
      return false
    }
    if (activeDrawer === "queue") {
      const items = upNextList
      if (k === Qt.Key_Up || k === Qt.Key_K) {
        if (items.length > 0) queueCursor = Math.max(0, queueCursor - 1)
        return true
      }
      if (k === Qt.Key_Down || k === Qt.Key_J) {
        if (items.length > 0) queueCursor = Math.min(items.length - 1, queueCursor + 1)
        return true
      }
      if (k === Qt.Key_Return || k === Qt.Key_Enter) {
        const it = items[queueCursor]
        if (it && svc && typeof it.queueIndex === "number") {
          svc.queueJump(it.queueIndex, false)
        }
        return true
      }
      return false
    }
    return false
  }

  function updateBand(idx, val) {
    if (!svc) return
    const next = eqBands.slice()
    next[idx] = Math.round(Model.clamp(val, -12, 12))
    svc.writeSettings({
      eqEnabled: true,
      eqPreset: "custom",
      eqBands: JSON.stringify(next)
    })
  }

  Rectangle {
    id: drawerFrame
    anchors.left: parent.left
    anchors.right: parent.right
    anchors.top: parent.top
    anchors.topMargin: 6
    implicitHeight: innerCol.implicitHeight + 20
    height: implicitHeight
    radius: 12
    color: SwampTheme.Palette.fill
    border.width: 1
    border.color: SwampTheme.Palette.hairline

    Column {
      id: innerCol
      anchors.left: parent.left
      anchors.right: parent.right
      anchors.top: parent.top
      anchors.margins: 10
      spacing: 10

      // ---- 10-Band Equalizer Drawer ----
      Column {
        visible: root.activeDrawer === "eq"
        width: parent.width
        spacing: 8

        Row {
          width: parent.width
          spacing: 8

          UI.CrispText {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - eqSwitch.implicitWidth - 8
            text: "10-Band Equalizer"
            role: "title"
          }

          Ui.ToggleSwitch {
            id: eqSwitch
            checked: root.eqEnabled
            onToggled: if (root.svc) root.svc.saveSetting("eqEnabled", !root.eqEnabled)
          }
        }

        // Preset pills
        Flow {
          width: parent.width
          spacing: 6

          Repeater {
            model: ["flat", "bass", "treble", "vocal", "loudness"]
            delegate: UI.HitButton {
              required property string modelData
              label: Model.EQ_PRESETS[modelData].label
              active: root.eqEnabled && root.eqPreset === modelData
              solid: root.eqEnabled && root.eqPreset === modelData
              onClicked: if (root.svc) root.svc.applyEqPreset(modelData)
            }
          }
        }

        // 10 vertical frequency bands
        Row {
          width: parent.width
          height: 92
          spacing: 2

          Repeater {
            model: 10
            delegate: Item {
              id: bandSlot
              required property int index
              width: (parent.width - 18) / 10
              height: parent.height
              readonly property real gain: root.eqBands[index] || 0
              readonly property bool focused: root.activeDrawer === "eq" && root.eqBandCursor === index

              Rectangle {
                visible: bandSlot.focused
                anchors.fill: parent
                radius: 6
                color: SwampTheme.Palette.selected
                border.width: 1
                border.color: SwampTheme.Palette.accent
              }

              Item {
                id: trackArea
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.top: parent.top
                width: parent.width
                height: 68

                Rectangle {
                  anchors.centerIn: parent
                  width: 4
                  height: parent.height - 8
                  radius: 2
                  color: SwampTheme.Palette.barTrack

                  // Zero line
                  Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 8
                    height: 1
                    color: SwampTheme.Palette.tertiary
                  }

                  // Active fill from center
                  Rectangle {
                    readonly property real norm: (bandSlot.gain + 12) / 24
                    readonly property real yPos: (1 - norm) * parent.height
                    readonly property real midY: parent.height / 2
                    width: parent.width
                    x: 0
                    y: Math.min(yPos, midY)
                    height: Math.max(2, Math.abs(yPos - midY))
                    radius: 2
                    color: root.eqEnabled ? SwampTheme.Palette.accent : SwampTheme.Palette.tertiary
                  }
                }

                MouseArea {
                  anchors.fill: parent
                  cursorShape: Qt.PointingHandCursor
                  function setFromY(py) {
                    const r = 1 - Math.max(0, Math.min(1, py / height))
                    root.updateBand(bandSlot.index, (r * 24) - 12)
                  }
                  onPressed: function(m) { root.eqBandCursor = bandSlot.index; setFromY(m.y) }
                  onPositionChanged: function(m) { if (pressed) setFromY(m.y) }
                }
              }

              UI.CrispText {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                text: Model.EQ_BAND_LABELS[bandSlot.index]
                role: "caption"
                font.pixelSize: 9
              }
            }
          }
        }

        // Preamp + Loudness row
        Row {
          width: parent.width
          spacing: 8

          UI.CrispText {
            anchors.verticalCenter: parent.verticalCenter
            text: "Preamp " + (root.eqPreamp > 0 ? "+" : "") + Math.round(root.eqPreamp) + " dB"
            role: "caption"
          }

          UI.LineSlider {
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(60, parent.width - 150)
            from: -12
            to: 12
            value: root.eqPreamp
            onCommitted: function(v) {
              if (root.svc) root.svc.saveSetting("eqPreamp", Math.round(v))
            }
          }

          UI.HitButton {
            label: "Loudness"
            active: root.eqLoudness
            solid: root.eqLoudness
            onClicked: if (root.svc) root.svc.saveSetting("eqLoudness", !root.eqLoudness)
          }
        }
      }

      // ---- Sleep Timer Drawer ----
      Column {
        visible: root.activeDrawer === "sleep"
        width: parent.width
        spacing: 8

        Row {
          width: parent.width
          spacing: 8

          UI.CrispText {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - sleepStatus.implicitWidth - 8
            text: "Sleep Timer"
            role: "title"
          }

          UI.CrispText {
            id: sleepStatus
            anchors.verticalCenter: parent.verticalCenter
            text: {
              if (!root.svc) return "Off"
              if (root.svc.sleepEndOfTrack) return "After track"
              if (root.svc.sleepRemainingSec > 0) return Model.fmtTime(root.svc.sleepRemainingSec)
              return "Off"
            }
            role: "meta"
            font.weight: Font.Bold
            color: (root.svc && (root.svc.sleepEndOfTrack || root.svc.sleepRemainingSec > 0))
              ? SwampTheme.Palette.accent
              : SwampTheme.Palette.secondary
          }
        }

        Flow {
          width: parent.width
          spacing: 6

          Repeater {
            model: Model.SLEEP_OPTIONS
            delegate: UI.HitButton {
              required property int index
              required property var modelData
              readonly property bool selected: !!root.svc && (
                (modelData.minutes === 0 && root.svc.sleepMinutes === 0 && !root.svc.sleepEndOfTrack) ||
                (modelData.minutes < 0 && root.svc.sleepEndOfTrack) ||
                (modelData.minutes > 0 && root.svc.sleepMinutes === modelData.minutes)
              )
              readonly property bool focused: root.activeDrawer === "sleep" && root.sleepCursor === index
              label: modelData.label
              active: selected || focused
              solid: selected
              onClicked: {
                root.sleepCursor = index
                if (root.svc) root.svc.setSleepTimer(modelData.minutes)
              }
            }
          }
        }
      }

      // ---- Reactive PipeWire Output Switcher Drawer ----
      Column {
        visible: root.activeDrawer === "output"
        width: parent.width
        spacing: 6

        UI.CrispText {
          width: parent.width
          text: "Audio Output (Swampbox stream)"
          role: "title"
        }

        Repeater {
          model: root.svc ? root.svc.audioSinks : []
          delegate: Rectangle {
            required property int index
            required property var modelData
            readonly property bool isChosen: !!root.svc && (
              root.svc.selectedSink !== ""
                ? root.svc.selectedSink === modelData.name
                : modelData.isDefault
            )
            readonly property bool focused: root.activeDrawer === "output" && root.outputCursor === index
            width: parent.width
            height: 32
            radius: 8
            color: (focused || isChosen) ? SwampTheme.Palette.selected : (sinkMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            border.width: focused ? 1 : 0
            border.color: SwampTheme.Palette.accent

            Row {
              anchors.fill: parent
              anchors.leftMargin: 10
              anchors.rightMargin: 10
              spacing: 8

              UI.Glyph {
                anchors.verticalCenter: parent.verticalCenter
                name: isChosen ? "check" : "output"
                size: 14
                color: isChosen ? SwampTheme.Palette.accent : SwampTheme.Palette.secondary
              }

              UI.CrispText {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(40, parent.width - 24)
                text: modelData.label + (modelData.isDefault ? " (Default)" : "")
                role: "body"
                font.weight: isChosen ? Font.Bold : Font.Normal
              }
            }

            MouseArea {
              id: sinkMouse
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onClicked: {
                root.outputCursor = index
                if (root.svc) root.svc.moveAudioToSink(modelData.name)
              }
            }
          }
        }

        UI.CrispText {
          visible: !root.svc || root.svc.audioSinks.length === 0
          text: "No PipeWire audio outputs detected"
          role: "meta"
        }
      }

      // ---- Quick Up Next Queue Drawer ----
      Column {
        visible: root.activeDrawer === "queue"
        width: parent.width
        spacing: 6

        Row {
          width: parent.width
          spacing: 8

          UI.CrispText {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - fullQBtn.implicitWidth - 8
            text: "Up Next"
            role: "title"
          }

          UI.HitButton {
            id: fullQBtn
            label: "Full queue"
            onClicked: root.openFullQueueRequested()
          }
        }

        Repeater {
          model: root.upNextList
          delegate: Rectangle {
            required property int index
            required property var modelData
            readonly property bool focused: root.activeDrawer === "queue" && root.queueCursor === index
            width: parent.width
            height: 40
            radius: 8
            color: focused ? SwampTheme.Palette.selected : (qMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            border.width: focused ? 1 : 0
            border.color: SwampTheme.Palette.accent

            Row {
              anchors.fill: parent
              anchors.leftMargin: 6
              anchors.rightMargin: 6
              spacing: 8

              UI.RoundedArt {
                width: 30
                height: 30
                radius: 6
                anchors.verticalCenter: parent.verticalCenter
                source: modelData.thumb || ""
              }

              Column {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(40, parent.width - 42)
                spacing: 1

                UI.CrispText {
                  width: parent.width
                  text: modelData.title || ""
                  role: "body"
                  font.weight: Font.Bold
                }
                UI.CrispText {
                  width: parent.width
                  text: Model.rowSubtitle(modelData)
                  role: "caption"
                }
              }
            }

            MouseArea {
              id: qMouse
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onClicked: {
                if (root.svc && typeof modelData.queueIndex === "number") {
                  root.svc.queueJump(modelData.queueIndex, false)
                }
              }
            }
          }
        }

        UI.CrispText {
          visible: root.upNextList.length === 0
          text: "No upcoming tracks in queue"
          role: "meta"
        }
      }
    }
  }
}
