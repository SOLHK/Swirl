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
            id: knob
            property real thumbPosition: control.checked ? 1 : 0
            readonly property real clamped: Math.max(0, Math.min(1, thumbPosition))
            readonly property real travelSwell: 4 * clamped * (1 - clamped)
            readonly property real lensAmount: SwirlMotion.reduced ? 0 : Math.min(1, 0.9 * travelSwell + (control.down ? 0.58 : 0))
            readonly property real restSize: parent.height - Theme.dp(4)
            width: restSize * (1 + 0.24 * lensAmount)
            height: restSize * (1 + 0.10 * lensAmount)
            x: Theme.dp(2) + (parent.width - restSize - 2 * Theme.dp(2)) * thumbPosition - (width - restSize) * clamped
            y: (parent.height - height) / 2
            radius: height / 2
            readonly property color restColor: control.checked ? Theme.primaryButtonText : Theme.controlThumb
            color: Theme.withAlpha(restColor, 1 - 0.28 * lensAmount)
            border.width: 1 / Screen.devicePixelRatio
            border.color: Theme.withAlpha("#FFFFFF", 0.45 + 0.45 * lensAmount)
            Behavior on thumbPosition {
                enabled: !SwirlMotion.reduced
                SpringAnimation { spring: 4.8; damping: 0.36; mass: 0.24; epsilon: 0.001 }
            }
            Behavior on restColor { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.switchDuration } }
            Rectangle {
                anchors.fill: parent
                anchors.margins: 1 / Screen.devicePixelRatio
                radius: height / 2
                visible: knob.lensAmount > 0.01
                opacity: knob.lensAmount * 0.55
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "#B0FFFFFF" }
                    GradientStop { position: 0.45; color: "#18FFFFFF" }
                    GradientStop { position: 1.0; color: "#22000000" }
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
