import QtQuick
import SwirlQuick
import "../controls"
Rectangle {
    id: badge
    property string label: ""
    property string tone: "neutral"
    property bool busy:false
    Accessible.role:Accessible.StaticText
    Accessible.name:AppState.zh(label)
    Behavior on color{enabled:!SwirlMotion.reduced;ColorAnimation{duration:SwirlMotion.statusDuration}}
    SwirlActivityIndicator{anchors.left:parent.left;anchors.leftMargin:Theme.dp(6);anchors.verticalCenter:parent.verticalCenter;busy:badge.busy}
    implicitWidth: caption.implicitWidth + Theme.dp(busy?40:20)
    implicitHeight:Theme.dp(24)
    radius:Theme.roundedRadius(width,height)
    border.width:Theme.increaseContrast?Theme.borderWidth:1/Screen.devicePixelRatio
    border.color: Theme.increaseContrast ? Theme.glassRim
        : tone === "success" ? Theme.withAlpha(Theme.successText, Theme.dark ? 0.28 : 0.18)
        : tone === "warning" ? Theme.withAlpha(Theme.warningText, Theme.dark ? 0.28 : 0.18)
        : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", Theme.dark ? 0.10 : 0.06)
    color: tone === "success" ? Theme.successSurface : tone === "warning" ? Theme.warningSurface : tone === "accent" ? Theme.selected : Theme.buttonBase
    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 1 / Screen.devicePixelRatio
        height: Math.max(0, parent.height * 0.48)
        radius: Math.max(0, badge.radius - 1 / Screen.devicePixelRatio)
        visible: !Theme.increaseContrast
        opacity: Theme.dark ? 0.08 : 0.45
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#78FFFFFF" }
            GradientStop { position: 1.0; color: "#00FFFFFF" }
        }
        Accessible.ignored: true
    }
    SwirlText {
        id: caption
        anchors.centerIn: parent
        anchors.horizontalCenterOffset:badge.busy?Theme.dp(8):0
        text: AppState.zh(badge.label)
        font.pixelSize:Theme.fontSize(11)
        font.weight: Font.Medium
        color: badge.tone === "success" ? Theme.successText : badge.tone === "warning" ? Theme.warningText : badge.tone === "accent" ? Theme.text : Theme.muted
    }
}
