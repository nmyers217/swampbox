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

  readonly property var upNextList: {
    if (!svc || !svc.queue || !Array.isArray(svc.queue.items)) return []
    const idx = typeof svc.queue.index === "number" ? svc.queue.index : -1
    return svc.queue.items.slice(idx + 1, idx + 7)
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
            text: SwampTheme.Strings.t("player.equalizer")
            role: "title"
          }

          Ui.ToggleSwitch {
            id: eqSwitch
            activeFocusOnTab: root.activeDrawer === "eq"
            checked: root.eqEnabled
            onToggled: if (root.svc) root.svc.saveSetting("eqEnabled", !root.eqEnabled)
            Keys.onReturnPressed: function(event) { if (root.svc) root.svc.saveSetting("eqEnabled", !root.eqEnabled); event.accepted = true }
            Keys.onEnterPressed: function(event) { if (root.svc) root.svc.saveSetting("eqEnabled", !root.eqEnabled); event.accepted = true }
            Keys.onSpacePressed: function(event) { if (root.svc) root.svc.saveSetting("eqEnabled", !root.eqEnabled); event.accepted = true }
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
              activeFocusOnTab: root.activeDrawer === "eq"

              Keys.onUpPressed: function(event) { root.updateBand(index, gain + 1); event.accepted = true }
              Keys.onDownPressed: function(event) { root.updateBand(index, gain - 1); event.accepted = true }
              Keys.onRightPressed: function(event) { root.updateBand(index, gain + 1); event.accepted = true }
              Keys.onLeftPressed: function(event) { root.updateBand(index, gain - 1); event.accepted = true }
              Keys.onPressed: function(event) {
                if (event.key === Qt.Key_0) { root.updateBand(index, 0); event.accepted = true }
              }

              Rectangle {
                visible: bandSlot.activeFocus
                anchors.fill: parent
                radius: 6
                color: SwampTheme.Palette.selected
                border.width: 2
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
                  onPressed: function(m) { setFromY(m.y) }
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
            text: SwampTheme.Strings.t("drawer.preamp").arg((root.eqPreamp > 0 ? "+" : "") + Math.round(root.eqPreamp))
            role: "caption"
          }

          UI.LineSlider {
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(60, parent.width - 150)
            from: -12
            to: 12
            stepSize: 1
            value: root.eqPreamp
            onCommitted: function(v) {
              if (root.svc) root.svc.saveSetting("eqPreamp", Math.round(v))
            }
          }

          UI.HitButton {
            label: SwampTheme.Strings.t("drawer.loudness")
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
            text: SwampTheme.Strings.t("player.sleepTimer")
            role: "title"
          }

          UI.CrispText {
            id: sleepStatus
            anchors.verticalCenter: parent.verticalCenter
            text: {
              if (!root.svc) return SwampTheme.Strings.t("drawer.sleepOff")
              if (root.svc.sleepEndOfTrack) return SwampTheme.Strings.t("drawer.sleepAfterTrack")
              if (root.svc.sleepRemainingSec > 0) return Model.fmtTime(root.svc.sleepRemainingSec)
              return SwampTheme.Strings.t("drawer.sleepOff")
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
              required property var modelData
              readonly property bool selected: !!root.svc && (
                (modelData.minutes === 0 && root.svc.sleepMinutes === 0 && !root.svc.sleepEndOfTrack) ||
                (modelData.minutes < 0 && root.svc.sleepEndOfTrack) ||
                (modelData.minutes > 0 && root.svc.sleepMinutes === modelData.minutes)
              )
              label: modelData.label
              active: selected
              solid: selected
              onClicked: if (root.svc) root.svc.setSleepTimer(modelData.minutes)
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
          text: SwampTheme.Strings.t("drawer.audioOutput")
          role: "title"
        }

        Repeater {
          model: root.svc ? root.svc.audioSinks : []
          delegate: Rectangle {
            id: sinkItem
            required property var modelData
            readonly property bool isHintTarget: root.activeDrawer === "output"
            function hintActivate() { if (root.svc) root.svc.moveAudioToSink(modelData.name) }
            readonly property bool isChosen: !!root.svc && (
              root.svc.selectedSink !== ""
                ? root.svc.selectedSink === modelData.name
                : modelData.isDefault
            )
            activeFocusOnTab: root.activeDrawer === "output"
            width: parent.width
            height: 32
            radius: 8
            color: (sinkItem.activeFocus || isChosen) ? SwampTheme.Palette.selected : (sinkMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            border.width: sinkItem.activeFocus ? 2 : 0
            border.color: SwampTheme.Palette.accent
            Keys.onReturnPressed: function(event) { if (root.svc) root.svc.moveAudioToSink(modelData.name); event.accepted = true }
            Keys.onEnterPressed: function(event) { if (root.svc) root.svc.moveAudioToSink(modelData.name); event.accepted = true }
            Keys.onSpacePressed: function(event) { if (root.svc) root.svc.moveAudioToSink(modelData.name); event.accepted = true }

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
                text: modelData.isDefault
                  ? SwampTheme.Strings.t("drawer.defaultSink").arg(modelData.label)
                  : modelData.label
                role: "body"
                font.weight: isChosen ? Font.Bold : Font.Normal
              }
            }

            MouseArea {
              id: sinkMouse
              anchors.fill: parent
              hoverEnabled: true
              cursorShape: Qt.PointingHandCursor
              onClicked: if (root.svc) root.svc.moveAudioToSink(modelData.name)
            }
          }
        }

        UI.CrispText {
          visible: !root.svc || root.svc.audioSinks.length === 0
          text: SwampTheme.Strings.t("drawer.noOutputs")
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
            text: SwampTheme.Strings.t("drawer.upNext")
            role: "title"
          }

          UI.HitButton {
            id: fullQBtn
            label: SwampTheme.Strings.t("drawer.fullQueue")
            onClicked: root.openFullQueueRequested()
          }
        }

        Repeater {
          model: root.upNextList
          delegate: Rectangle {
            id: qItem
            required property var modelData
            readonly property bool isHintTarget: root.activeDrawer === "queue"
            function hintActivate() {
              if (root.svc && typeof modelData.queueIndex === "number") {
                root.svc.queueJump(modelData.queueIndex, false)
              }
            }
            activeFocusOnTab: root.activeDrawer === "queue"
            width: parent.width
            height: 40
            radius: 8
            color: qItem.activeFocus ? SwampTheme.Palette.selected : (qMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")
            border.width: qItem.activeFocus ? 2 : 0
            border.color: SwampTheme.Palette.accent
            Keys.onReturnPressed: function(event) {
              if (root.svc && typeof modelData.queueIndex === "number") root.svc.queueJump(modelData.queueIndex, false)
              event.accepted = true
            }
            Keys.onEnterPressed: function(event) {
              if (root.svc && typeof modelData.queueIndex === "number") root.svc.queueJump(modelData.queueIndex, false)
              event.accepted = true
            }
            Keys.onSpacePressed: function(event) {
              if (root.svc && typeof modelData.queueIndex === "number") root.svc.queueJump(modelData.queueIndex, false)
              event.accepted = true
            }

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
          text: SwampTheme.Strings.t("drawer.noUpcoming")
          role: "meta"
        }
      }
    }
  }
}
