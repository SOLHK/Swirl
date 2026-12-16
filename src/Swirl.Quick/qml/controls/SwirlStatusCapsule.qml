import QtQuick
import QtQuick.Layouts
import SwirlQuick
import "../components"

SwirlToolbarButton {
    id: control
    property string label: ""
    property string tone: "neutral"
    property string detail: ""
    property string activityPhase: ""
    property bool proxyWing: false
    surfaceTone: tone
    implicitWidth: Math.ceil(group.implicitWidth + leftPadding + rightPadding)
    Accessible.name: label
    Accessible.description: detail
    contentItem: Item {
        implicitWidth: group.implicitWidth
        implicitHeight: group.implicitHeight
        opacity: control.enabled ? 1 : Theme.disabledOpacity
        RowLayout {
            id: group
            objectName: "statusCapsuleContentGroup"
            anchors.centerIn: parent
            spacing: Theme.dp(7)
            Item {
                objectName: "statusCapsuleAccessory"
                Layout.preferredWidth: Theme.toolbarIconSize
                Layout.preferredHeight: Theme.toolbarIconSize
                Rectangle {
                    id: dotIndicator
                    anchors.centerIn: parent
                    width: Theme.dp(6); height: width; radius: width / 2
                    color: control.tone === "success" ? Theme.successText
                        : control.tone === "warning" ? Theme.orange : Theme.muted
                    opacity: control.activityPhase === "pending" ? 0.58 : 1
                    Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.switchDuration } }
                    Behavior on opacity { enabled: !SwirlMotion.reduced; NumberAnimation { duration: SwirlMotion.statusDuration } }
                }
                Rectangle {
                    anchors.centerIn: parent
                    width: Theme.dp(11); height: width; radius: width / 2
                    visible: opacity > 0.01
                    opacity: (control.tone === "success" || control.tone === "warning" || control.activityPhase === "pending") ? 1 : 0
                    color: "transparent"
                    border.width: 1 / Screen.devicePixelRatio
                    border.color: Theme.withAlpha(dotIndicator.color, Theme.dark ? 0.34 : 0.28)
                    Behavior on opacity { enabled: !SwirlMotion.reduced; NumberAnimation { duration: SwirlMotion.statusDuration } }
                    Accessible.ignored: true
                }
            }
            SwirlText {
                objectName: "statusCapsuleLabel"
                text: control.label; textRole: "smallLabel"; tabularFigures: true
                font.pixelSize: Theme.toolbarFontSize; font.weight: Theme.bodyFontWeight
                color: control.tone === "success" ? Theme.successText : Theme.text
                verticalAlignment: Text.AlignVCenter
            }
        }
    }
    HoverHandler { enabled: control.enabled; cursorShape: Qt.PointingHandCursor }
}
