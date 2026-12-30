import QtQuick
import SwirlQuick

Rectangle {
    id: surface
    property bool hovered: false
    property bool pressed: false
    property bool focused: false
    property bool controlEnabled: true
    property bool primary: false
    property bool quiet: false
    property bool selected: false
    property bool outlined: false
    property bool field: false
    property bool invalid: false
    readonly property real hoverProgress:feedback.hover
    readonly property real contactProgress:feedback.contact
    readonly property bool moving:feedback.moving
    readonly property bool transientFill: quiet && !primary && !field && !selected && !outlined
    radius: field ? Theme.controlRadius : Theme.pillRadius(height)
    antialiasing: true
    opacity: controlEnabled ? 1 : Theme.disabledOpacity
    color: transientFill ? Theme.withAlpha(
            Qt.tint(Theme.hover, Theme.withAlpha(Theme.pressed, Math.max(0, Math.min(1, feedback.contact)))),
            controlEnabled ? Math.max(hovered ? feedback.hover : 0, pressed ? feedback.contact : 0) : 0)
         : primary ? (controlEnabled && pressed ? Theme.primaryButtonPressed : controlEnabled && hovered ? Theme.primaryButtonHover : Theme.primaryButton)
         : field ? (controlEnabled && hovered && !focused ? Theme.buttonBase : Theme.field) : controlEnabled && pressed ? Theme.pressed : controlEnabled && hovered ? Theme.hover
         : selected || outlined ? Theme.segmentSelected : Theme.buttonBase
    border.width: field || Theme.increaseContrast ? Theme.borderWidth : 0
    border.color: invalid ? Theme.red : Theme.increaseContrast ? Theme.text : Theme.controlBorder
    // Quiet fills share the existing interaction clock. Gating its alpha by
    // pointer state clears a departed row without a second fading color tween.
    Behavior on color {
        enabled: !SwirlMotion.reduced && !surface.transientFill
        ColorAnimation { duration: SwirlMotion.hoverDuration }
    }
    readonly property Item ownedInteractionMotion: SwirlInteractionMotion {id:feedback;parent:surface;hovered:surface.hovered;pressed:surface.pressed;focused:surface.focused;controlEnabled:surface.controlEnabled}
    Rectangle {
        objectName: "liquidGlassRim"
        anchors.fill: parent
        radius: surface.radius
        color: "transparent"
        visible: !surface.transientFill && !surface.field && !Theme.increaseContrast
        border.width: 1 / Screen.devicePixelRatio
        border.color: surface.primary
            ? Theme.withAlpha("#FFFFFF", (Theme.dark ? 0.22 : 0.30) + 0.16 * feedback.hover + 0.10 * Math.min(1, feedback.contact))
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", (Theme.dark ? 0.11 : 0.068) + 0.08 * feedback.hover + 0.06 * Math.min(1, feedback.contact))
        Accessible.ignored: true
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1 / Screen.devicePixelRatio
            height: Math.max(0, parent.height * 0.50)
            radius: Math.max(0, surface.radius - 1 / Screen.devicePixelRatio)
            opacity: surface.primary
                ? (0.18 + 0.12 * feedback.hover + 0.06 * Math.min(1, feedback.contact))
                : (Theme.dark ? 0.07 + 0.07 * feedback.hover + 0.04 * Math.min(1, feedback.contact) : 0.46 + 0.24 * feedback.hover + 0.12 * Math.min(1, feedback.contact))
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#88FFFFFF" }
                GradientStop { position: 1.0; color: "#00FFFFFF" }
            }
            Accessible.ignored: true
        }
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.margins: 1 / Screen.devicePixelRatio
            height: Math.max(0, parent.height * 0.34)
            radius: Math.max(0, surface.radius - 1 / Screen.devicePixelRatio)
            opacity: surface.primary ? (0.10 + 0.06 * feedback.hover) : (Theme.dark ? 0.16 : 0.10 + 0.05 * feedback.hover)
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#00000000" }
                GradientStop { position: 1.0; color: Theme.dark ? "#24FFFFFF" : "#18000000" }
            }
            Accessible.ignored: true
        }
    }
    Rectangle {
        objectName:"controlFocusFill"
        anchors.fill:parent
        radius:surface.radius
        border.width:0
        color:Theme.withAlpha(surface.primary ? Theme.primaryButtonText : Theme.text,0.08)
        opacity:feedback.focusAmount
        visible:opacity>0
        Accessible.ignored:true
    }
}
