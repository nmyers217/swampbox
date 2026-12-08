import QtQuick
import qs.Ui as Ui
import "../lib/Model.js" as Model
import "../theme" as SwampTheme
import "../ui" as UI

// Complete two-column Settings view (Account + Brand Account switching, Appearance,
// Playback & Sound / EQ / PipeWire, Engine & Shortcuts & Diagnostics).
Item {
  id: root

  property var svc: null
  property string section: "account"
  property bool signOutArmed: false
  property bool eraseArmed: false
  property string actionNote: ""

  readonly property var navSections: [
    { key: "account", label: "Account", glyph: "artist" },
    { key: "appearance", label: "Appearance", glyph: "grid" },
    { key: "sound", label: "Playback & Sound", glyph: "volume-high" },
    { key: "engine", label: "Engine & System", glyph: "gear" }
  ]

  function cycleSubSection(delta) {
    let idx = 0
    for (let i = 0; i < navSections.length; i++) {
      if (navSections[i].key === section) { idx = i; break }
    }
    const next = (idx + (delta > 0 ? 1 : -1) + navSections.length) % navSections.length
    section = navSections[next].key
    settingsFlick.contentY = 0
    return true
  }

  function moveCursor(delta) {
    const maxY = Math.max(0, settingsFlick.contentHeight - settingsFlick.height)
    settingsFlick.contentY = Math.max(0, Math.min(maxY, settingsFlick.contentY + delta * 56))
  }

  function jumpEdge(toEnd) {
    settingsFlick.contentY = toEnd ? Math.max(0, settingsFlick.contentHeight - settingsFlick.height) : 0
  }

  function settingBool(key, fallback) {
    return svc ? String(svc.setting(key, fallback)) === "true" : fallback
  }

  function settingStr(key, fallback) {
    return svc ? String(svc.setting(key, fallback)) : fallback
  }

  component ToggleList: Column {
    property var items: []
    width: parent.width
    spacing: 4

    Repeater {
      model: parent.items
      delegate: Rectangle {
        id: toggleRow
        required property var modelData
        readonly property bool val: root.settingBool(modelData.key, modelData.def)
        activeFocusOnTab: visible
        width: parent.width
        height: 32
        radius: 8
        color: toggleRow.activeFocus ? SwampTheme.Palette.fillHover : "transparent"
        border.width: toggleRow.activeFocus ? 2 : 0
        border.color: SwampTheme.Palette.accent

        Accessible.role: Accessible.CheckBox
        Accessible.name: modelData.label
        Accessible.checked: val

        Keys.onReturnPressed: function(event) { if (root.svc) root.svc.saveSetting(modelData.key, !val); event.accepted = true }
        Keys.onEnterPressed: function(event) { if (root.svc) root.svc.saveSetting(modelData.key, !val); event.accepted = true }
        Keys.onSpacePressed: function(event) { if (root.svc) root.svc.saveSetting(modelData.key, !val); event.accepted = true }

        UI.CrispText {
          anchors.left: parent.left
          anchors.leftMargin: 4
          anchors.verticalCenter: parent.verticalCenter
          width: parent.width - sw.implicitWidth - 14
          text: modelData.label
          role: "body"
        }

        Ui.ToggleSwitch {
          id: sw
          anchors.right: parent.right
          anchors.rightMargin: 4
          anchors.verticalCenter: parent.verticalCenter
          checked: val
          onToggled: if (root.svc) root.svc.saveSetting(modelData.key, !val)
        }
      }
    }
  }

  component ChoiceGroup: Column {
    property string heading: ""
    property string settingKey: ""
    property string fallback: ""
    property var options: []
    width: parent.width
    spacing: 4

    UI.CrispText { text: parent.heading; role: "body"; font.weight: Font.Bold }

    Flow {
      width: parent.width
      spacing: 6

      Repeater {
        model: parent.parent.options
        delegate: UI.HitButton {
          required property var modelData
          readonly property var grp: parent.parent
          label: modelData.l
          active: root.settingStr(grp.settingKey, grp.fallback) === modelData.k
          solid: active
          onClicked: if (root.svc) root.svc.saveSetting(grp.settingKey, modelData.k)
        }
      }
    }
  }

  Timer {
    id: disarmTimer
    interval: 5000
    onTriggered: {
      root.signOutArmed = false
      root.eraseArmed = false
    }
  }

  Row {
    anchors.fill: parent
    spacing: 12

    // Left navigation rail
    Column {
      width: 154
      spacing: 4

      Repeater {
        model: root.navSections
        delegate: Rectangle {
          id: navItem
          required property var modelData
          readonly property bool selected: root.section === modelData.key
          activeFocusOnTab: visible
          width: parent.width
          height: 36
          radius: 9
          color: selected ? SwampTheme.Palette.selected : ((navMouse.containsMouse || navItem.activeFocus) ? SwampTheme.Palette.fillHover : "transparent")
          border.width: navItem.activeFocus ? 2 : 0
          border.color: SwampTheme.Palette.accent

          Accessible.role: Accessible.PageTab
          Accessible.name: modelData.label

          Keys.onReturnPressed: function(event) { root.section = modelData.key; settingsFlick.contentY = 0; event.accepted = true }
          Keys.onEnterPressed: function(event) { root.section = modelData.key; settingsFlick.contentY = 0; event.accepted = true }
          Keys.onSpacePressed: function(event) { root.section = modelData.key; settingsFlick.contentY = 0; event.accepted = true }

          Row {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 10
            spacing: 8

            UI.Glyph {
              anchors.verticalCenter: parent.verticalCenter
              name: modelData.glyph
              size: 14
              color: selected ? SwampTheme.Palette.accent : SwampTheme.Palette.secondary
            }

            UI.CrispText {
              anchors.verticalCenter: parent.verticalCenter
              width: parent.width - 24
              text: modelData.label
              role: "body"
              font.weight: selected ? Font.Bold : Font.Normal
              color: selected ? SwampTheme.Palette.accent : SwampTheme.Palette.text
            }
          }

          MouseArea {
            id: navMouse
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: root.section = modelData.key
          }
        }
      }
    }

    Rectangle {
      width: 1
      height: parent.height
      color: SwampTheme.Palette.hairline
    }

    Flickable {
      id: settingsFlick
      width: Math.max(200, parent.width - 178)
      height: parent.height
      clip: true
      contentWidth: width
      contentHeight: pageCol.implicitHeight + 16
      boundsBehavior: Flickable.StopAtBounds

      Column {
        id: pageCol
        width: parent.width
        spacing: 12

        // ============================================================ ACCOUNT
        Column {
          visible: root.section === "account"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "YouTube Music Account"; role: "heading" }

          Rectangle {
            width: parent.width
            height: 76
            radius: 12
            color: SwampTheme.Palette.fill
            border.width: 1
            border.color: SwampTheme.Palette.hairline

            Row {
              anchors.fill: parent
              anchors.margins: 12
              spacing: 12

              UI.RoundedArt {
                width: 50
                height: 50
                circle: true
                anchors.verticalCenter: parent.verticalCenter
                source: (root.svc && root.svc.accountDetails.avatar) ? root.svc.accountDetails.avatar : ""
                glyph: "artist"
                foreground: SwampTheme.Palette.secondary
              }

              Column {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(100, parent.width - 66)
                spacing: 2

                UI.CrispText {
                  width: parent.width
                  text: (root.svc && root.svc.signedIn)
                    ? (root.svc.accountDetails.name || "Signed in")
                    : "Signed out"
                  role: "title"
                }
                UI.CrispText {
                  width: parent.width
                  visible: text !== ""
                  text: (root.svc && root.svc.signedIn)
                    ? (root.svc.accountDetails.email || (root.svc.premium ? "YouTube Music Premium" : "YouTube Music"))
                    : "Sign in to access playlists, Liked Music, and history"
                  role: "meta"
                }
                UI.CrispText {
                  width: parent.width
                  visible: !!root.svc && root.svc.signedIn
                  text: (root.svc && root.svc.premium)
                    ? "YouTube Music Premium active"
                    : "Standard YouTube Music account"
                  role: "caption"
                  color: SwampTheme.Palette.accent
                }
              }
            }
          }

          Flow {
            width: parent.width
            spacing: 8

            UI.HitButton {
              visible: (!root.svc || !root.svc.signedIn) && !(root.svc && root.svc.signingIn)
              label: "Sign in with Google"
              solid: true
              onClicked: if (root.svc) root.svc.beginSignIn()
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signingIn
              label: "Cancel sign-in"
              foreground: SwampTheme.Palette.danger
              onClicked: if (root.svc) root.svc.cancelSignIn()
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: "Channels / Brand Accounts"
              solid: true
              onClicked: {
                if (!root.svc) return
                root.actionNote = "Loading channels…"
                root.svc.listAccounts(function(ok, data) {
                  const n = (ok && data && data.accounts) ? data.accounts.length : 0
                  root.actionNote = ok ? (n > 1 ? "Select a channel below" : "1 channel found") : "Could not load channels"
                })
              }
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: "Refresh account info"
              onClicked: {
                if (!root.svc) return
                root.actionNote = "Refreshing…"
                root.svc.refreshAccountDetails(function(ok) {
                  root.actionNote = ok ? "Account refreshed" : "Could not refresh account"
                })
              }
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: root.signOutArmed ? "Confirm sign out" : "Sign out"
              foreground: root.signOutArmed ? SwampTheme.Palette.danger : SwampTheme.Palette.text
              onClicked: {
                if (!root.svc) return
                if (!root.signOutArmed) {
                  root.signOutArmed = true
                  disarmTimer.restart()
                  return
                }
                root.signOutArmed = false
                root.svc.signOut()
                root.actionNote = "Signed out"
              }
            }
          }

          UI.CrispText {
            visible: !!root.svc && root.svc.signingIn
            width: parent.width
            text: "Waiting for Google sign-in… the popup will close automatically once signed in."
            role: "caption"
            color: SwampTheme.Palette.accent
          }

          Column {
            visible: !!root.svc && root.svc.signedIn && root.svc.channels && root.svc.channels.length > 1
            width: parent.width
            spacing: 6

            UI.CrispText { width: parent.width; text: "ACTIVE CHANNEL"; role: "section" }

            Repeater {
              model: (root.svc && root.svc.channels) ? root.svc.channels : []
              delegate: UI.HitButton {
                required property var modelData
                width: parent ? parent.width : 240
                label: (modelData.selected ? "● " : "") + (modelData.name || "Channel") + (modelData.handle ? (" (" + modelData.handle + ")") : "")
                solid: !!modelData.selected
                onClicked: {
                  if (!root.svc) return
                  root.actionNote = "Switching to " + (modelData.name || "channel") + "…"
                  root.svc.selectAccount(modelData.pageId || "", function(ok) {
                    root.actionNote = ok ? ("Switched to " + (modelData.name || "channel")) : "Channel switch failed"
                  })
                }
              }
            }
          }
        }

        // ========================================================= APPEARANCE
        Column {
          visible: root.section === "appearance"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "Appearance & Layout"; role: "heading" }

          ChoiceGroup {
            heading: "Bar appearance"
            settingKey: "barStyle"
            fallback: "cover"
            options: [{ k: "cover", l: "Cover only" }, { k: "text", l: "Cover + Title" }]
          }

          ChoiceGroup {
            heading: "Artwork style"
            settingKey: "artwork"
            fallback: "dial"
            options: [{ k: "dial", l: "CD Wheel" }, { k: "flow", l: "Cover Flow" }]
          }

          ChoiceGroup {
            heading: "Mini-Player size"
            settingKey: "playerSize"
            fallback: "full"
            options: [{ k: "full", l: "Full" }, { k: "compact", l: "Compact" }, { k: "small", l: "Small" }]
          }

          ToggleList {
            items: [
              { key: "albumColors", label: "Colour bloom from album artwork", def: true },
              { key: "desktopBlur", label: "Desktop frosted-glass blur (Hyprland)", def: true },
              { key: "showWhenIdle", label: "Show in bar when nothing is loaded", def: true },
              { key: "compactWheel", label: "Show CD wheel in Compact & Small sizes", def: false }
            ]
          }

          ChoiceGroup {
            heading: "Motion"
            settingKey: "motion"
            fallback: "full"
            options: [{ k: "full", l: "Full" }, { k: "reduced", l: "Calm (reduced)" }]
          }
        }

        // ================================================== PLAYBACK & SOUND
        Column {
          visible: root.section === "sound"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "Playback & Sound"; role: "heading" }

          ToggleList {
            items: [
              { key: "notify", label: "Notify when track changes", def: true },
              { key: "startPaused", label: "Resume paused on startup", def: false },
              { key: "normalizeLoudness", label: "Normalize track loudness", def: true },
              { key: "eqEnabled", label: "10-Band Equalizer enabled", def: false },
              { key: "eqLoudness", label: "Even out loudness (compressor)", def: false }
            ]
          }

          ChoiceGroup {
            heading: "Startup volume"
            settingKey: "startVolume"
            fallback: "last"
            options: [
              { k: "last", l: "Last" }, { k: "25", l: "25%" }, { k: "50", l: "50%" },
              { k: "75", l: "75%" }, { k: "100", l: "100%" }
            ]
          }

          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Equalizer preset"; role: "body"; font.weight: Font.Bold }
            Flow {
              width: parent.width
              spacing: 6
              Repeater {
                model: ["flat", "bass", "treble", "vocal", "loudness"]
                delegate: UI.HitButton {
                  required property string modelData
                  label: Model.EQ_PRESETS[modelData].label
                  active: root.settingBool("eqEnabled", false) && root.settingStr("eqPreset", "flat") === modelData
                  solid: active
                  onClicked: if (root.svc) root.svc.applyEqPreset(modelData)
                }
              }
            }
          }

          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "PipeWire Audio Output"; role: "body"; font.weight: Font.Bold }
            Repeater {
              model: root.svc ? root.svc.audioSinks : []
              delegate: UI.HitButton {
                required property var modelData
                readonly property bool chosen: !!root.svc && ((root.svc.selectedSink && root.svc.selectedSink === modelData.name) || (!root.svc.selectedSink && modelData.isDefault))
                width: parent.width
                glyph: chosen ? "check" : "output"
                label: modelData.label + (modelData.isDefault ? " (Default)" : "")
                active: chosen
                onClicked: if (root.svc) root.svc.moveAudioToSink(modelData.name)
              }
            }
          }
        }

        // ================================================== ENGINE & SYSTEM
        Column {
          visible: root.section === "engine"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "Engine, Shortcuts & Diagnostics"; role: "heading" }

          ToggleList {
            items: [{ key: "globalKeys", label: "Global shortcuts (Super+Alt+M/P/N/B/L)", def: true }]
          }

          Rectangle {
            width: parent.width
            height: keysCol.implicitHeight + 16
            radius: 10
            color: SwampTheme.Palette.fill
            border.width: 1
            border.color: SwampTheme.Palette.hairline

            Column {
              id: keysCol
              anchors.fill: parent
              anchors.margins: 8
              spacing: 3

              UI.CrispText { text: "Keyboard Navigation"; role: "caption"; font.weight: Font.Bold }
              UI.CrispText {
                width: parent.width
                wrapMode: Text.WordWrap
                elide: Text.ElideNone
                text: "Tab / Shift+Tab Move focus across all buttons, toggles, sliders, and drawers · Enter / Space Activate or toggle · Esc Close dialog, drawer, or popup"
                role: "caption"
              }
              UI.CrispText {
                width: parent.width
                wrapMode: Text.WordWrap
                elide: Text.ElideNone
                text: "Arrow keys Navigate lists, shelves, grids, lyrics, and adjust focused sliders (or seek/volume in Mini-Player) · / or Ctrl+F Search · 1–6 Switch tabs · Backspace Go back"
                role: "caption"
              }
            }
          }

          Flow {
            width: parent.width
            spacing: 6

            UI.HitButton {
              label: "Restart engine"
              onClicked: if (root.svc) root.svc.restartEngine()
            }

            UI.HitButton {
              label: (root.svc && root.svc.engine.status === "stopped") ? "Start engine" : "Stop engine"
              onClicked: {
                if (!root.svc) return
                if (root.svc.engine.status === "stopped") root.svc.startEngine()
                else root.svc.stopEngine()
              }
            }

            UI.HitButton {
              label: "Clear artwork cache"
              onClicked: {
                if (!root.svc) return
                root.svc.clearArtCache(function(ok, data) {
                  root.actionNote = ok ? ("Cleared " + (data ? data.removed : 0) + " cached images") : "Cache clear failed"
                })
              }
            }

            UI.HitButton {
              label: root.eraseArmed ? "Confirm reset session" : "Reset session & cache"
              foreground: root.eraseArmed ? SwampTheme.Palette.danger : SwampTheme.Palette.text
              onClicked: {
                if (!root.svc) return
                if (!root.eraseArmed) {
                  root.eraseArmed = true
                  disarmTimer.restart()
                  return
                }
                root.eraseArmed = false
                root.svc.eraseProfile(function(ok) {
                  root.actionNote = ok ? "Session & cache cleared" : "Reset failed"
                })
              }
            }
          }

          Rectangle {
            width: parent.width
            height: diagCol.implicitHeight + 16
            radius: 10
            color: SwampTheme.Palette.fill
            border.width: 1
            border.color: SwampTheme.Palette.hairline

            Column {
              id: diagCol
              anchors.fill: parent
              anchors.margins: 8
              spacing: 3

              UI.CrispText { text: "Diagnostics"; role: "caption"; font.weight: Font.Bold }
              UI.CrispText {
                width: parent.width
                text: "Daemon: Native Rust v" + Model.CODE_VERSION + " · Status: " + (root.svc ? root.svc.engine.status : "disconnected")
                role: "caption"
              }
              UI.CrispText {
                width: parent.width
                text: "Engine: " + (root.svc && root.svc.engine.version ? root.svc.engine.version : "—") +
                  " · PID: " + (root.svc ? root.svc.engine.pid : 0)
                role: "caption"
              }
              UI.CrispText {
                width: parent.width
                text: "Art Cache Proxy: " + (root.svc && root.svc.artBaseUrl ? root.svc.artBaseUrl : "—")
                role: "caption"
              }
            }
          }
        }

        UI.CrispText {
          visible: root.actionNote !== ""
          width: parent.width
          text: root.actionNote
          role: "caption"
          color: SwampTheme.Palette.accent
        }
      }
    }
  }
}
