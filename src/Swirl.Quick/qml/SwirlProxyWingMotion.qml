pragma Singleton
pragma ComponentBehavior: Bound
import QtQuick
import SwirlQuick

QtObject {
    id: motion
    readonly property bool active: engineController.systemProxy.owned && engineController.systemProxy.enabled && engineController.processAlive
    property bool windowVisible: true
    property real progress: 0
    property bool initialized: false
    readonly property bool moving: false
    readonly property int expandDuration: 0
    readonly property int collapseDuration: 0
    function update() {
        if (!initialized) return
        progress = active ? 1 : 0
    }
    onActiveChanged: update()
    onWindowVisibleChanged: update()
    Component.onCompleted: { initialized = true; update() }
}
