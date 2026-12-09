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
  property bool clearOfflineArmed: false
  property string actionNote: ""

  readonly property var navSections: [
    { key: "account", label: SwampTheme.Strings.t("settings.section.account"), glyph: "artist" },
    { key: "appearance", label: SwampTheme.Strings.t("settings.section.appearance"), glyph: "grid" },
    { key: "sound", label: SwampTheme.Strings.t("settings.section.sound"), glyph: "volume-high" },
    { key: "engine", label: SwampTheme.Strings.t("settings.section.engine"), glyph: "gear" }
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
        readonly property bool isHintTarget: true
        function hintActivate() { if (root.svc) root.svc.saveSetting(modelData.key, !val) }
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
      root.clearOfflineArmed = false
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
          readonly property bool isHintTarget: true
          function hintActivate() { root.section = modelData.key; settingsFlick.contentY = 0 }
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

          UI.CrispText { text: SwampTheme.Strings.t("settings.account.heading"); role: "heading" }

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
                    ? (root.svc.accountDetails.name || SwampTheme.Strings.t("settings.account.signedIn"))
                    : SwampTheme.Strings.t("settings.account.signedOut")
                  role: "title"
                }
                UI.CrispText {
                  width: parent.width
                  visible: text !== ""
                  text: (root.svc && root.svc.signedIn)
                    ? (root.svc.accountDetails.email || (root.svc.premium ? SwampTheme.Strings.t("settings.account.premium") : SwampTheme.Strings.t("settings.account.standard")))
                    : SwampTheme.Strings.t("settings.account.signedOutHint")
                  role: "meta"
                }
                UI.CrispText {
                  width: parent.width
                  visible: !!root.svc && root.svc.signedIn
                  text: (root.svc && root.svc.premium)
                    ? SwampTheme.Strings.t("settings.account.premiumActive")
                    : SwampTheme.Strings.t("settings.account.standardActive")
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
              label: SwampTheme.Strings.t("settings.account.signInGoogle")
              solid: true
              onClicked: if (root.svc) root.svc.beginSignIn()
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signingIn
              label: SwampTheme.Strings.t("settings.account.cancelSignIn")
              foreground: SwampTheme.Palette.danger
              onClicked: if (root.svc) root.svc.cancelSignIn()
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: SwampTheme.Strings.t("settings.account.channels")
              solid: true
              onClicked: {
                if (!root.svc) return
                root.actionNote = SwampTheme.Strings.t("settings.account.loadingChannels")
                root.svc.listAccounts(function(ok, data) {
                  const n = (ok && data && data.accounts) ? data.accounts.length : 0
                  root.actionNote = ok
                    ? (n > 1 ? SwampTheme.Strings.t("settings.account.selectChannel") : SwampTheme.Strings.t("settings.account.oneChannel"))
                    : SwampTheme.Strings.t("settings.account.channelsError")
                })
              }
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: SwampTheme.Strings.t("settings.account.refresh")
              onClicked: {
                if (!root.svc) return
                root.actionNote = SwampTheme.Strings.t("settings.account.refreshing")
                root.svc.refreshAccountDetails(function(ok) {
                  root.actionNote = ok
                    ? SwampTheme.Strings.t("settings.account.refreshed")
                    : SwampTheme.Strings.t("settings.account.refreshError")
                })
              }
            }

            UI.HitButton {
              visible: !!root.svc && root.svc.signedIn
              label: root.signOutArmed
                ? SwampTheme.Strings.t("settings.account.confirmSignOut")
                : SwampTheme.Strings.t("settings.account.signOut")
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
                root.actionNote = SwampTheme.Strings.t("settings.account.signedOut")
              }
            }
          }

          UI.CrispText {
            visible: !!root.svc && root.svc.signingIn
            width: parent.width
            text: SwampTheme.Strings.t("settings.account.waitingSignIn")
            role: "caption"
            color: SwampTheme.Palette.accent
          }

          Column {
            visible: !!root.svc && root.svc.signedIn && root.svc.channels && root.svc.channels.length > 1
            width: parent.width
            spacing: 6

            UI.CrispText { width: parent.width; text: SwampTheme.Strings.t("settings.account.activeChannel"); role: "section" }

            Repeater {
              model: (root.svc && root.svc.channels) ? root.svc.channels : []
              delegate: UI.HitButton {
                required property var modelData
                width: parent ? parent.width : 240
                label: (modelData.selected ? "● " : "") + (modelData.name || SwampTheme.Strings.t("settings.account.channelFallback")) + (modelData.handle ? (" (" + modelData.handle + ")") : "")
                solid: !!modelData.selected
                onClicked: {
                  if (!root.svc) return
                  const chName = modelData.name || SwampTheme.Strings.t("settings.account.channelFallback")
                  root.actionNote = SwampTheme.Strings.t("settings.account.switchingChannel").arg(chName)
                  root.svc.selectAccount(modelData.pageId || "", function(ok) {
                    root.actionNote = ok
                      ? SwampTheme.Strings.t("settings.account.switchedChannel").arg(chName)
                      : SwampTheme.Strings.t("settings.account.switchFailed")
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

          UI.CrispText { text: SwampTheme.Strings.t("settings.appearance.heading"); role: "heading" }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.appearance.barStyle")
            settingKey: "barStyle"
            fallback: "cover"
            options: [
              { k: "cover", l: SwampTheme.Strings.t("settings.appearance.barCover") },
              { k: "text", l: SwampTheme.Strings.t("settings.appearance.barText") }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.appearance.artworkStyle")
            settingKey: "artwork"
            fallback: "dial"
            options: [
              { k: "dial", l: SwampTheme.Strings.t("settings.appearance.cdWheel") },
              { k: "flow", l: SwampTheme.Strings.t("settings.appearance.coverFlow") },
              { k: "visualizer", l: SwampTheme.Strings.t("settings.appearance.visualizerShowcase") }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.appearance.playerSize")
            settingKey: "playerSize"
            fallback: "full"
            options: [
              { k: "full", l: SwampTheme.Strings.t("settings.appearance.sizeFull") },
              { k: "compact", l: SwampTheme.Strings.t("settings.appearance.sizeCompact") },
              { k: "small", l: SwampTheme.Strings.t("settings.appearance.sizeSmall") }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.appearance.visualizer")
            settingKey: "visualizer"
            fallback: "spectrum"
            options: [
              { k: "spectrum", l: SwampTheme.Strings.t("settings.appearance.visualizerSpectrum") },
              { k: "waveform", l: SwampTheme.Strings.t("settings.appearance.visualizerWaveform") },
              { k: "radial", l: SwampTheme.Strings.t("settings.appearance.visualizerRadial") },
              { k: "off", l: SwampTheme.Strings.t("settings.appearance.visualizerOff") }
            ]
          }

          ToggleList {
            items: [
              { key: "albumColors", label: SwampTheme.Strings.t("settings.appearance.albumColors"), def: true },
              { key: "desktopBlur", label: SwampTheme.Strings.t("settings.appearance.desktopBlur"), def: true },
              { key: "showWhenIdle", label: SwampTheme.Strings.t("settings.appearance.showWhenIdle"), def: true },
              { key: "compactWheel", label: SwampTheme.Strings.t("settings.appearance.compactWheel"), def: false }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.appearance.motion")
            settingKey: "motion"
            fallback: "full"
            options: [
              { k: "full", l: SwampTheme.Strings.t("settings.appearance.motionFull") },
              { k: "reduced", l: SwampTheme.Strings.t("settings.appearance.motionCalm") }
            ]
          }
        }

        // ================================================== PLAYBACK & SOUND
        Column {
          visible: root.section === "sound"
          width: parent.width
          spacing: 10

          UI.CrispText { text: SwampTheme.Strings.t("settings.sound.heading"); role: "heading" }

          ToggleList {
            items: [
              { key: "notify", label: SwampTheme.Strings.t("settings.sound.notify"), def: true },
              { key: "startPaused", label: SwampTheme.Strings.t("settings.sound.startPaused"), def: false },
              { key: "normalizeLoudness", label: SwampTheme.Strings.t("settings.sound.normalizeLoudness"), def: true },
              { key: "trimSilence", label: SwampTheme.Strings.t("settings.sound.trimSilence"), def: false },
              { key: "eqEnabled", label: SwampTheme.Strings.t("settings.sound.eqEnabled"), def: false },
              { key: "eqLoudness", label: SwampTheme.Strings.t("settings.sound.eqLoudness"), def: false }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.sound.crossfade")
            settingKey: "crossfadeSecs"
            fallback: "0"
            options: [
              { k: "0", l: SwampTheme.Strings.t("settings.sound.crossfadeOff") },
              { k: "2", l: "2s" }, { k: "4", l: "4s" }, { k: "6", l: "6s" },
              { k: "8", l: "8s" }, { k: "12", l: "12s" }
            ]
          }

          ChoiceGroup {
            heading: SwampTheme.Strings.t("settings.sound.startVolume")
            settingKey: "startVolume"
            fallback: "last"
            options: [
              { k: "last", l: SwampTheme.Strings.t("settings.sound.startVolumeLast") }, { k: "25", l: "25%" }, { k: "50", l: "50%" },
              { k: "75", l: "75%" }, { k: "100", l: "100%" }
            ]
          }

          Column {
            width: parent.width
            spacing: 4
            UI.CrispText { text: SwampTheme.Strings.t("settings.sound.eqPreset"); role: "body"; font.weight: Font.Bold }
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
            UI.CrispText { text: SwampTheme.Strings.t("player.pipewireOutput"); role: "body"; font.weight: Font.Bold }
            Repeater {
              model: root.svc ? root.svc.audioSinks : []
              delegate: UI.HitButton {
                required property var modelData
                readonly property bool chosen: !!root.svc && ((root.svc.selectedSink && root.svc.selectedSink === modelData.name) || (!root.svc.selectedSink && modelData.isDefault))
                width: parent.width
                glyph: chosen ? "check" : "output"
                label: modelData.isDefault
                  ? SwampTheme.Strings.t("drawer.defaultSink").arg(modelData.label)
                  : modelData.label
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

          UI.CrispText { text: SwampTheme.Strings.t("settings.engine.heading"); role: "heading" }

          ToggleList {
            items: [{ key: "globalKeys", label: SwampTheme.Strings.t("settings.engine.globalKeys"), def: true }]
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

              UI.CrispText { text: SwampTheme.Strings.t("settings.engine.keyboardNav"); role: "caption"; font.weight: Font.Bold }
              UI.CrispText {
                width: parent.width
                wrapMode: Text.WordWrap
                elide: Text.ElideNone
                text: SwampTheme.Strings.t("settings.engine.keyboardLine1")
                role: "caption"
              }
              UI.CrispText {
                width: parent.width
                wrapMode: Text.WordWrap
                elide: Text.ElideNone
                text: SwampTheme.Strings.t("settings.engine.keyboardLine2")
                role: "caption"
              }
            }
          }

          // Offline Audio Cache section
          Rectangle {
            width: parent.width
            height: offlineCol.implicitHeight + 16
            radius: 10
            color: SwampTheme.Palette.fill
            border.width: 1
            border.color: SwampTheme.Palette.hairline

            Column {
              id: offlineCol
              anchors.fill: parent
              anchors.margins: 8
              spacing: 8

              Row {
                width: parent.width
                spacing: 8

                UI.CrispText {
                  text: SwampTheme.Strings.t("settings.engine.offlineHeading")
                  role: "body"
                  font.weight: Font.Bold
                }

                UI.CrispText {
                  anchors.verticalCenter: parent.verticalCenter
                  text: root.svc
                    ? SwampTheme.Strings.t("settings.engine.offlineUsage")
                        .arg(Model.formatBytes(root.svc.offlineTotalBytes))
                        .arg(root.svc.offlineTrackCount)
                    : ""
                  role: "caption"
                }
              }

              ChoiceGroup {
                heading: SwampTheme.Strings.t("settings.engine.offlineLimit")
                settingKey: "offlineMaxMb"
                fallback: "2048"
                options: [
                  { value: "500", label: "500 MB" },
                  { value: "1024", label: "1 GB" },
                  { value: "2048", label: "2 GB" },
                  { value: "5120", label: "5 GB" },
                  { value: "0", label: SwampTheme.Strings.t("settings.engine.offlineUnlimited") }
                ]
              }

              UI.HitButton {
                visible: !!root.svc && (root.svc.offlineTrackCount > 0 || root.svc.offlineDownloading)
                glyph: "download"
                glyphSize: 13
                label: root.clearOfflineArmed
                  ? SwampTheme.Strings.t("settings.engine.confirmClearOffline")
                  : SwampTheme.Strings.t("settings.engine.clearOfflineCache")
                foreground: root.clearOfflineArmed ? SwampTheme.Palette.danger : SwampTheme.Palette.text
                onClicked: {
                  if (!root.svc) return
                  if (!root.clearOfflineArmed) {
                    root.clearOfflineArmed = true
                    disarmTimer.restart()
                    return
                  }
                  root.clearOfflineArmed = false
                  root.svc.clearOfflineCache(function(ok) {
                    root.actionNote = ok
                      ? SwampTheme.Strings.t("settings.engine.offlineCleared")
                      : SwampTheme.Strings.t("settings.engine.clearCacheFailed")
                  })
                }
              }
            }
          }

          Flow {
            width: parent.width
            spacing: 6

            UI.HitButton {
              label: SwampTheme.Strings.t("settings.engine.restart")
              onClicked: if (root.svc) root.svc.restartEngine()
            }

            UI.HitButton {
              label: (root.svc && root.svc.engine.status === "stopped")
                ? SwampTheme.Strings.t("settings.engine.start")
                : SwampTheme.Strings.t("settings.engine.stop")
              onClicked: {
                if (!root.svc) return
                if (root.svc.engine.status === "stopped") root.svc.startEngine()
                else root.svc.stopEngine()
              }
            }

            UI.HitButton {
              label: SwampTheme.Strings.t("settings.engine.clearArtCache")
              onClicked: {
                if (!root.svc) return
                root.svc.clearArtCache(function(ok, data) {
                  const n = data ? (data.removed || 0) : 0
                  root.actionNote = ok
                    ? SwampTheme.Strings.tn("settings.engine.clearedImages", n).arg(n)
                    : SwampTheme.Strings.t("settings.engine.clearCacheFailed")
                })
              }
            }

            UI.HitButton {
              label: root.eraseArmed
                ? SwampTheme.Strings.t("settings.engine.confirmReset")
                : SwampTheme.Strings.t("settings.engine.resetSession")
              foreground: root.eraseArmed ? SwampTheme.Palette.danger : SwampTheme.Palette.text
              onClicked: {
                if (!root.svc) return
                if (!root.eraseArmed) {
                  root.eraseArmed = true
                  disarmTimer.restart()
                  return
                }
                root.eraseArmed = false
      root.clearOfflineArmed = false
                root.svc.eraseProfile(function(ok) {
                  root.actionNote = ok
                    ? SwampTheme.Strings.t("settings.engine.sessionCleared")
                    : SwampTheme.Strings.t("settings.engine.resetFailed")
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

              UI.CrispText { text: SwampTheme.Strings.t("settings.engine.diagnostics"); role: "caption"; font.weight: Font.Bold }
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
