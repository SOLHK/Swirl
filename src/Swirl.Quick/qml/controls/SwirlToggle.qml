import QtQuick
import QtQuick.Controls.Basic
import SwirlQuick

Switch {
    id: control
    property bool large: false
    property real motionScale:1-(1-SwirlMotion.pressScale)*feedback.contact
    readonly property Item ownedInteractionMotion: SwirlInteractionMotion {id:feedback;parent:control;hovered:control.hovered;pressed:control.down;focused:control.visualFocus;controlEnabled:control.enabled}
    implicitWidth: Theme.dp(large ? 52 : 36)
    implicitHeight: Theme.dp(large ? 24 : 17)
    padding: 0
    hoverEnabled: true
    onPressed: SwirlMotion.noteTrigger(control)
    indicator: Rectangle {
        id: track
        width: control.width; height: control.height
        scale: control.motionScale
        radius: height / 2
        color: control.checked ? Theme.primaryButton : Theme.toggleTrack
        opacity: control.enabled ? 1 - 0.06 * feedback.hover : Theme.disabledOpacity
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.text
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", control.checked ? 0.16 : (Theme.dark ? 0.14 : 0.08))
        Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.switchDuration } }
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1 / Screen.devicePixelRatio
            height: Math.max(0, parent.height * 0.45)
            radius: Math.max(0, track.radius - 1 / Screen.devicePixelRatio)
            visible: !Theme.increaseContrast
            opacity: control.checked ? (Theme.dark ? 0.14 : 0.22) : (Theme.dark ? 0.06 : 0.18)
            gradient: Gradient {
                GradientStop { position: 0.0; color: control.checked ? "#80FFFFFF" : "#38000000" }
                GradientStop { position: 1.0; color: "#00FFFFFF" }
            }
            Accessible.ignored: true
        }
        Rectangle {
            id: knob
            property real thumbPosition: control.checked ? 1 : 0
            property color thumbBaseColor: control.checked ? Theme.primaryButtonText : Theme.controlThumb
            readonly property real clamped: Math.max(0, Math.min(1, thumbPosition))
            readonly property real travelSwell: 4 * clamped * (1 - clamped)
            readonly property real lensAmount: SwirlMotion.reduced ? 0 : Math.min(1, 0.92 * travelSwell + 0.62 * Math.max(0, Math.min(1, feedback.contact)) + 0.10 * feedback.hover)
            readonly property real restSize: parent.height - Theme.dp(4)
            width: restSize * (1 + 0.24 * lensAmount)
            height: restSize * (1 + 0.10 * lensAmount)
            x: Theme.dp(2) + (parent.width - restSize - 2 * Theme.dp(2)) * thumbPosition - (width - restSize) * clamped
            y: (parent.height - height) / 2
            radius: height / 2
            color: Theme.withAlpha(thumbBaseColor, 1 - 0.30 * lensAmount)
            border.width: 1 / Screen.devicePixelRatio
            border.color: Theme.withAlpha("#FFFFFF", (Theme.dark ? 0.38 : 0.55) + 0.40 * lensAmount)
            Behavior on thumbPosition {
                enabled: !SwirlMotion.reduced
                SpringAnimation { spring: 4.8; damping: 0.44; mass: 0.24; epsilon: 0.0008 }
            }
            Behavior on thumbBaseColor { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.switchDuration } }
            Rectangle {
                anchors.fill: parent
                anchors.margins: 1 / Screen.devicePixelRatio
                radius: height / 2
                visible: !Theme.increaseContrast
                opacity: 0.22 + knob.lensAmount * 0.52
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#B8FFFFFF" }
                    GradientStop { position: 0.46; color: "#1AFFFFFF" }
                    GradientStop { position: 1.0; color: "#20000000" }
                }
                Accessible.ignored: true
            }
        }
        Rectangle {
            anchors.fill: parent
            visible: opacity > 0; opacity: feedback.focusAmount; color: Theme.withAlpha(Theme.text, 0.12); radius: height / 2
        }
    }
    contentItem: Item {}
}
