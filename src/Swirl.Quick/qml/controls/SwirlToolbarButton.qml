import QtQuick
import SwirlQuick

SwirlMotionButton {
    id: control
    property string surfaceTone: "neutral"
    implicitHeight: Theme.toolbarHeight
    leftPadding: Theme.toolbarPadding
    rightPadding: Theme.toolbarPadding
    topPadding: 0
    bottomPadding: 0
    hoverEnabled: true
    pressMotion: false
    motionScale: 1
    transform: []
    background: SwirlControlSurface {
        radius: Theme.pillRadius(height)
        hovered: control.hovered; pressed: control.down
        focused: control.visualFocus; controlEnabled: control.enabled
        color: control.surfaceTone === "success"
            ? (control.down ? (Theme.dark ? "#314C3F" : "#D4EADC")
                : control.hovered ? (Theme.dark ? "#2B4438" : "#DEF0E4")
                : (Theme.dark ? "#24392F" : "#E7F5EC"))
            : control.surfaceTone === "warning"
            ? (control.down ? (Theme.dark ? "#4F3E2D" : "#F7E5CA")
                : control.hovered ? (Theme.dark ? "#473828" : "#FBEBD4")
                : (Theme.dark ? "#3F3123" : "#FFF2DF"))
            : (control.down ? (Theme.dark ? "#383838" : "#E3E3E3")
                : control.hovered ? (Theme.dark ? "#323232" : "#E8E8E8")
                : (Theme.dark ? "#292929" : "#EEEEEE"))
    }
}
