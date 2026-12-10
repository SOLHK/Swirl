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
            ? Theme.withAlpha("#FFFFFF", (Theme.dark ? 0.20 : 0.28) + 0.14 * feedback.hover)
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", (Theme.dark ? 0.10 : 0.065) + 0.07 * feedback.hover + 0.05 * Math.min(1, feedback.contact))
        Accessible.ignored: true
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1 / Screen.devicePixelRatio
            height: Math.max(0, parent.height * 0.48)
            radius: Math.max(0, surface.radius - 1 / Screen.devicePixelRatio)
            opacity: surface.primary ? (0.16 + 0.10 * feedback.hover) : (Theme.dark ? 0.06 + 0.06 * feedback.hover : 0.42 + 0.22 * feedback.hover)
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#78FFFFFF" }
                GradientStop { position: 1.0; color: "#00FFFFFF" }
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
