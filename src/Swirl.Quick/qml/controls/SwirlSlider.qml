import QtQuick
import QtQuick.Controls.Basic
import SwirlQuick

Slider {
    id: control
    readonly property Item ownedInteractionMotion: SwirlInteractionMotion {
        id: feedback
        parent: control
        hovered: control.hovered
        pressed: control.pressed
        focused: control.visualFocus
        controlEnabled: control.enabled
    }
    implicitWidth: horizontal ? Theme.dp(180) : Theme.controlHeight
    implicitHeight: horizontal ? Theme.controlHeight : Theme.dp(180)
    padding: Theme.dp(6)
    hoverEnabled: true
    background: Rectangle {
        id: sliderTrack
        x: control.horizontal ? control.leftPadding : control.leftPadding + (control.availableWidth - width) / 2
        y: control.horizontal ? control.topPadding + (control.availableHeight - height) / 2 : control.topPadding
        width: control.horizontal ? control.availableWidth : Theme.dp(5)
        height: control.horizontal ? Theme.dp(5) : control.availableHeight
        radius: Theme.dp(2.5)
        color: Theme.toggleTrack
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.text : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", Theme.dark ? 0.12 : 0.08)
        opacity: control.enabled ? 1 : Theme.disabledOpacity
        Rectangle {
            x: 0
            y: control.horizontal ? 0 : control.visualPosition * sliderTrack.height
            width: control.horizontal ? control.visualPosition * sliderTrack.width : sliderTrack.width
            height: control.horizontal ? sliderTrack.height : (1 - control.visualPosition) * sliderTrack.height
            radius: sliderTrack.radius
            color: Theme.increaseContrast ? Theme.text : Theme.accent
            Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.hoverDuration } }
        }
    }
    handle: Rectangle {
        id: thumb
        readonly property real lensAmount: SwirlMotion.reduced ? 0 : Math.min(1, 0.18 * feedback.hover + 0.88 * Math.max(0, Math.min(1, feedback.contact)))
        readonly property real baseSize: Theme.dp(20)
        implicitWidth: baseSize
        implicitHeight: baseSize
        width: control.horizontal ? baseSize * (1 + 0.28 * lensAmount) : baseSize * (1 + 0.10 * lensAmount)
        height: control.horizontal ? baseSize * (1 + 0.10 * lensAmount) : baseSize * (1 + 0.28 * lensAmount)
        x: control.horizontal
            ? control.leftPadding + control.visualPosition * (control.availableWidth - baseSize) - (width - baseSize) * control.visualPosition
            : control.leftPadding + (control.availableWidth - width) / 2
        y: control.horizontal
            ? control.topPadding + (control.availableHeight - height) / 2
            : control.topPadding + control.visualPosition * (control.availableHeight - baseSize) - (height - baseSize) * control.visualPosition
        radius: Math.min(width, height) / 2
        property color baseColor: control.enabled && control.visualFocus ? Theme.hover : Theme.controlThumb
        Behavior on baseColor { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.focusDuration } }
        color: Theme.increaseContrast ? baseColor : Theme.withAlpha(baseColor, 1 - 0.34 * lensAmount)
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.controlBorder
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", (Theme.dark ? 0.26 : 0.14) + 0.42 * lensAmount)
        opacity: control.enabled ? 1 : Theme.disabledOpacity
        Rectangle {
            anchors.fill: parent
            anchors.margins: 1 / Screen.devicePixelRatio
            radius: Math.max(0, thumb.radius - 1 / Screen.devicePixelRatio)
            visible: !Theme.increaseContrast
            opacity: (Theme.dark ? 0.18 : 0.55) + 0.35 * thumb.lensAmount
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#B8FFFFFF" }
                GradientStop { position: 0.48; color: "#14FFFFFF" }
                GradientStop { position: 1.0; color: "#1E000000" }
            }
            Accessible.ignored: true
        }
    }
}
