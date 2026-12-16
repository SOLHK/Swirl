pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import SwirlQuick
import "../components"
Item {
    id: control
    property var options: ["下载", "上传", "总流量"]
    property var optionIcons: []
    property int currentIndex: 0
    property bool accentSelection: false
    property bool clearGlass: false
    property int textPixelSize: 11
    property bool rounded: true
    function segmentStart(index) { return Math.round((width-Theme.dp(4))*index/Math.max(1,options.length)*Screen.devicePixelRatio)/Screen.devicePixelRatio }
    function segmentWidth(index) { return segmentStart(index+1)-segmentStart(index) }
    signal activated(int index, string value)
    implicitHeight:Theme.statusHeight; implicitWidth:Theme.dp(295)
    Rectangle {
        id: trackWell
        anchors.fill: parent
        radius: control.rounded ? Theme.pillRadius(height) : Theme.segmentedRadius
        color: Theme.buttonBase
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.text : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", Theme.dark ? 0.10 : 0.06)
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 1 / Screen.devicePixelRatio
            height: Math.max(0, trackWell.height * 0.42)
            radius: Math.max(0, trackWell.radius - 1 / Screen.devicePixelRatio)
            visible: !Theme.increaseContrast
            opacity: Theme.dark ? 0.08 : 0.16
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#28000000" }
                GradientStop { position: 1.0; color: "#00000000" }
            }
            Accessible.ignored: true
        }
    }
    Rectangle {
        id: lensPill
        property real selectionPosition: control.currentIndex
        readonly property real travelAmount: SwirlMotion.reduced ? 0 : Math.min(1, Math.abs(control.currentIndex - selectionPosition) * 1.65)
        x: Theme.dp(2) + control.segmentStart(selectionPosition)
        y: Theme.dp(2)
        width: control.segmentWidth(control.currentIndex)
        height: control.height - Theme.dp(4)
        scale: 1 + 0.022 * travelAmount
        radius: control.rounded ? Theme.pillRadius(height) : Theme.segmentedSelectedRadius
        readonly property color baseFill: control.accentSelection ? Theme.primaryButton : Theme.segmentSelected
        color: Theme.withAlpha(baseFill, 1 - 0.16 * travelAmount)
        opacity: control.enabled ? 1 : 0.45
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.controlBorder
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", (Theme.dark ? 0.18 : 0.085) + 0.20 * travelAmount)
        Behavior on selectionPosition {
            enabled: !SwirlMotion.reduced
            SpringAnimation { spring: 5.2; damping: 0.46; mass: 0.24; epsilon: 0.0008 }
        }
        Rectangle {
            anchors.fill: parent
            anchors.margins: 1 / Screen.devicePixelRatio
            radius: Math.max(0, lensPill.radius - 1 / Screen.devicePixelRatio)
            visible: !Theme.increaseContrast && !control.accentSelection
            opacity: (Theme.dark ? 0.16 : 0.58) + 0.26 * lensPill.travelAmount
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#8CFFFFFF" }
                GradientStop { position: 0.52; color: "#00FFFFFF" }
                GradientStop { position: 1.0; color: "#12000000" }
            }
            Accessible.ignored: true
        }
    }
    Row {
        anchors.fill: parent; anchors.margins:Theme.dp(2)
        Repeater {
            model: control.options
            delegate: SwirlMotionButton {
                id: segment
                required property int index
                required property var modelData
                width: control.segmentWidth(segment.index); height: control.height-Theme.dp(4)
                hoverEnabled:true
                background: SwirlControlSurface {
                    radius:control.rounded ? Theme.pillRadius(height) : Theme.segmentedSelectedRadius
                    quiet:true
                    hovered:segment.hovered
                    pressed:segment.down
                    focused:segment.visualFocus
                    controlEnabled:segment.enabled
                    color:control && control.currentIndex!==segment.index && segment.enabled && segment.hovered?Theme.withAlpha(Theme.hover,0.5):"transparent"
                }
                contentItem: SwirlText {
                    text: AppState.zh(String(segment.modelData))
                    color:!control.enabled?Theme.muted:control.currentIndex===segment.index&&control.accentSelection?Theme.primaryButtonText:control.currentIndex===segment.index?Theme.text:Theme.muted
                    leftPadding:control.optionIcons.length?Theme.dp(18):0
                    SwirlIcon{visible:control.optionIcons.length>segment.index;name:control.optionIcons[segment.index]||"link";size:Theme.dp(16);color:parent.color;x:Math.round((parent.width-parent.contentWidth)/2-Theme.dp(22));anchors.verticalCenter:parent.verticalCenter}
                    textRole:"button"
                    font.pixelSize:Theme.fontSize(control.textPixelSize); font.family:Theme.fontFamily
                    horizontalAlignment:Text.AlignHCenter; verticalAlignment:Text.AlignVCenter
                }
                Accessible.role: Accessible.RadioButton
                Accessible.name: String(segment.modelData)
                Accessible.checked: control.currentIndex === segment.index
                onClicked: { control.currentIndex = segment.index; control.activated(segment.index,String(segment.modelData)) }
            }
        }
    }
}
