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

  function settingBool(key, fallback) {
    if (!svc) return fallback
    const v = svc.setting(key, fallback)
    return String(v) === "true"
  }

  function settingStr(key, fallback) {
    return svc ? String(svc.setting(key, fallback)) : fallback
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
          required property var modelData
          readonly property bool selected: root.section === modelData.key
          width: parent.width
          height: 36
          radius: 9
          color: selected ? SwampTheme.Palette.selected : (navMouse.containsMouse ? SwampTheme.Palette.fillHover : "transparent")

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

    // Divider
    Rectangle {
      width: 1
      height: parent.height
      color: SwampTheme.Palette.hairline
    }

    // Right scrollable settings content
    Flickable {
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

              UI.RoundArt {
                width: 50
                height: 50
                anchors.verticalCenter: parent.verticalCenter
                source: (root.svc && root.svc.accountDetails.avatar) ? root.svc.accountDetails.avatar : ""
                glyph: "artist"
                fill: SwampTheme.Palette.bubble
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

          // Native in-popout Brand Account / Channel picker
          Column {
            visible: !!root.svc && root.svc.signedIn && root.svc.channels && root.svc.channels.length > 1
            width: parent.width
            spacing: 6

            UI.CrispText {
              width: parent.width
              text: "ACTIVE CHANNEL"
              role: "section"
            }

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

          UI.CrispText {
            visible: root.actionNote !== ""
            width: parent.width
            text: root.actionNote
            role: "caption"
            color: SwampTheme.Palette.accent
          }
        }

        // ========================================================= APPEARANCE
        Column {
          visible: root.section === "appearance"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "Appearance & Layout"; role: "heading" }

          // Bar style
          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Bar appearance"; role: "body"; font.weight: Font.Bold }
            Row {
              spacing: 6
              UI.HitButton {
                label: "Cover only"
                active: root.settingStr("barStyle", "cover") === "cover"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("barStyle", "cover")
              }
              UI.HitButton {
                label: "Cover + Title"
                active: root.settingStr("barStyle", "cover") === "text"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("barStyle", "text")
              }
            }
          }

          // Artwork style
          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Artwork style"; role: "body"; font.weight: Font.Bold }
            Row {
              spacing: 6
              UI.HitButton {
                label: "CD Wheel"
                active: root.settingStr("artwork", "dial") === "dial"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("artwork", "dial")
              }
              UI.HitButton {
                label: "Cover Flow"
                active: root.settingStr("artwork", "dial") === "flow"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("artwork", "flow")
              }
            }
          }

          // Player size
          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Mini-Player size"; role: "body"; font.weight: Font.Bold }
            Row {
              spacing: 6
              Repeater {
                model: [
                  { k: "full", l: "Full" },
                  { k: "compact", l: "Compact" },
                  { k: "small", l: "Small" }
                ]
                delegate: UI.HitButton {
                  required property var modelData
                  label: modelData.l
                  active: root.settingStr("playerSize", "full") === modelData.k
                  solid: active
                  onClicked: if (root.svc) root.svc.saveSetting("playerSize", modelData.k)
                }
              }
            }
          }

          // Toggle rows
          Repeater {
            model: [
              { key: "albumColors", label: "Colour bloom from album artwork", def: true },
              { key: "desktopBlur", label: "Desktop frosted-glass blur (Hyprland)", def: true },
              { key: "showWhenIdle", label: "Show in bar when nothing is loaded", def: true },
              { key: "compactWheel", label: "Show CD wheel in Compact & Small sizes", def: false }
            ]
            delegate: Item {
              required property var modelData
              readonly property bool val: root.settingBool(modelData.key, modelData.def)
              width: parent.width
              height: 32

              UI.CrispText {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - sw.implicitWidth - 10
                text: modelData.label
                role: "body"
              }

              Ui.ToggleSwitch {
                id: sw
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                checked: val
                onToggled: if (root.svc) root.svc.saveSetting(modelData.key, !val)
              }
            }
          }

          // Motion
          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Motion"; role: "body"; font.weight: Font.Bold }
            Row {
              spacing: 6
              UI.HitButton {
                label: "Full"
                active: root.settingStr("motion", "full") === "full"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("motion", "full")
              }
              UI.HitButton {
                label: "Calm (reduced)"
                active: root.settingStr("motion", "full") === "reduced"
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("motion", "reduced")
              }
            }
          }
        }

        // ================================================== PLAYBACK & SOUND
        Column {
          visible: root.section === "sound"
          width: parent.width
          spacing: 10

          UI.CrispText { text: "Playback & Sound"; role: "heading" }

          Repeater {
            model: [
              { key: "notify", label: "Notify when track changes", def: true },
              { key: "startPaused", label: "Resume paused on startup", def: false },
              { key: "eqEnabled", label: "10-Band Equalizer enabled", def: false },
              { key: "eqLoudness", label: "Even out loudness (compressor)", def: false }
            ]
            delegate: Item {
              required property var modelData
              readonly property bool val: root.settingBool(modelData.key, modelData.def)
              width: parent.width
              height: 32

              UI.CrispText {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - sw2.implicitWidth - 10
                text: modelData.label
                role: "body"
              }

              Ui.ToggleSwitch {
                id: sw2
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                checked: val
                onToggled: if (root.svc) root.svc.saveSetting(modelData.key, !val)
              }
            }
          }

          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Startup volume"; role: "body"; font.weight: Font.Bold }
            Flow {
              width: parent.width
              spacing: 6
              Repeater {
                model: ["last", "25", "50", "75", "100"]
                delegate: UI.HitButton {
                  required property string modelData
                  label: modelData === "last" ? "Last" : modelData + "%"
                  active: root.settingStr("startVolume", "last") === modelData
                  solid: active
                  onClicked: if (root.svc) root.svc.saveSetting("startVolume", modelData)
                }
              }
            }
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
                  onClicked: {
                    if (!root.svc) return
                    const p = Model.EQ_PRESETS[modelData]
                    root.svc.writeSettings({
                      eqEnabled: true,
                      eqPreset: modelData,
                      eqBands: JSON.stringify(p.bands),
                      eqPreamp: p.preamp
                    })
                  }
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
                width: parent.width
                glyph: (root.svc && ((root.svc.selectedSink && root.svc.selectedSink === modelData.name) || (!root.svc.selectedSink && modelData.isDefault))) ? "check" : "output"
                label: modelData.label + (modelData.isDefault ? " (Default)" : "")
                active: !!root.svc && ((root.svc.selectedSink && root.svc.selectedSink === modelData.name) || (!root.svc.selectedSink && modelData.isDefault))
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

          Repeater {
            model: [
              { key: "autostart", label: "Start YouTube Music with shell", def: false },
              { key: "globalKeys", label: "Global shortcuts (Super+Alt+M/P/N/B/L)", def: true },
              { key: "braveAdBlock", label: "Allow Brave ad-blocker list updates", def: false }
            ]
            delegate: Item {
              required property var modelData
              readonly property bool val: root.settingBool(modelData.key, modelData.def)
              width: parent.width
              height: 32

              UI.CrispText {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - sw3.implicitWidth - 10
                text: modelData.label
                role: "body"
              }

              Ui.ToggleSwitch {
                id: sw3
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                checked: val
                onToggled: if (root.svc) root.svc.saveSetting(modelData.key, !val)
              }
            }
          }

          // Browser picker
          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: "Browser engine"; role: "body"; font.weight: Font.Bold }
            Flow {
              width: parent.width
              spacing: 6

              UI.HitButton {
                label: "Auto"
                active: root.settingStr("browser", "") === ""
                solid: active
                onClicked: if (root.svc) root.svc.saveSetting("browser", "")
              }

              Repeater {
                model: (root.svc && Array.isArray(root.svc.engine.browsers)) ? root.svc.engine.browsers : []
                delegate: UI.HitButton {
                  required property string modelData
                  label: modelData.split("/").pop()
                  active: root.settingStr("browser", "") === modelData
                  solid: active
                  onClicked: if (root.svc) root.svc.saveSetting("browser", modelData)
                }
              }
            }
          }

          // Engine control buttons
          Flow {
            width: parent.width
            spacing: 6

            UI.HitButton {
              label: (root.svc && root.svc.engine.visible) ? "Hide engine window" : "Show engine window"
              onClicked: {
                if (!root.svc) return
                if (root.svc.engine.visible) root.svc.hideWindow()
                else root.svc.showWindow()
              }
            }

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
              label: root.eraseArmed ? "Confirm erase profile" : "Erase engine profile"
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
                  root.actionNote = ok ? "Engine profile erased" : "Profile erase failed"
                })
              }
            }
          }

          // Diagnostics card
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
                text: "Browser: " + (root.svc && root.svc.engine.version ? root.svc.engine.version : "—") +
                  " · PID: " + (root.svc ? root.svc.engine.pid : 0) +
                  " · JS Heap: " + (root.svc ? root.svc.engine.heapMb : 0) + " MB"
                role: "caption"
              }
              UI.CrispText {
                width: parent.width
                text: "Art Cache Proxy: " + (root.svc && root.svc.artBaseUrl ? root.svc.artBaseUrl : "—")
                role: "caption"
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
}
