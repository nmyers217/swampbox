import QtQuick
import Quickshell.Io

// Reconnecting Unix domain socket client for the static C11 swampbox daemon.
// Instantiates a fresh Quickshell Socket on each reconnect attempt so failed
// attempts never permanently wedge the connection.
Item {
  id: root

  property string path: ""
  readonly property bool connected: sock !== null && sock.connected
  signal read(string data)

  property var sock: null
  property int tries: 0

  function write(text) {
    if (sock && sock.connected) sock.write(text)
  }

  function flush() {
    if (sock && sock.connected) sock.flush()
  }

  function retry() {
    if (sock !== null && sock.connected) return
    if (sock !== null) sock.destroy()
    tries++
    sock = socketComponent.createObject(root, { path: root.path })
  }

  Component {
    id: socketComponent
    Socket {
      connected: true
      parser: SplitParser {
        onRead: function(data) { root.read(data) }
      }
    }
  }

  onConnectedChanged: {
    if (connected) tries = 0
  }

  onPathChanged: {
    if (sock !== null) {
      sock.destroy()
      sock = null
    }
  }

  Timer {
    interval: root.tries < 15 ? 700 : 3000
    repeat: true
    running: !root.connected && root.path !== ""
    triggeredOnStart: true
    onTriggered: root.retry()
  }
}
