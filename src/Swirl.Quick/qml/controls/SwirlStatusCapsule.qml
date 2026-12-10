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
                    opacity: control.activityPhase === "pending" ? 0.55 : 1
                    Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.hoverDuration } }
                }
                Rectangle {
                    anchors.centerIn: parent
                    width: Theme.dp(11); height: width; radius: width / 2
                    visible: control.tone === "success" || control.tone === "warning"
                    color: "transparent"
                    border.width: 1 / Screen.devicePixelRatio
                    border.color: Theme.withAlpha(dotIndicator.color, Theme.dark ? 0.32 : 0.26)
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
