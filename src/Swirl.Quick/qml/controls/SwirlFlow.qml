import QtQuick
import SwirlQuick

// A state consumer, never a source of business success. Callers bind phase to
// actual pending/succeeded/failed receipts. Idle and reduced-motion are static.
Item {
    id: flow
    property string phase:"idle"
    property bool proxyWing: false
    property real sweep:1
    property real clock:0
    property bool initialized:false
    readonly property bool pending:phase==="pending"
    readonly property bool windowVisible:!Window.window || (Window.window.visible && Window.window.visibility!==Window.Minimized)
    readonly property bool animate:!proxyWing && visible && windowVisible && !SwirlMotion.reduced
    readonly property bool moving:proxyWing ? SwirlProxyWingMotion.moving : pendingClock.running || successClock.running
    readonly property real progress:proxyWing ? SwirlProxyWingMotion.progress : phase === "succeeded" ? sweep : 1
    readonly property real head:pending?clock:phase==="succeeded"?sweep:1
    implicitWidth:Theme.dp(40)
    implicitHeight:Theme.dp(18)
    Accessible.ignored:true
    function updatePhase(){
        if(!initialized)return
        successClock.stop()
        if(phase==="succeeded" && animate){sweep=0;successClock.start()}else sweep=1
    }
    onPhaseChanged:updatePhase()
    onAnimateChanged:if(initialized && !animate){successClock.stop();sweep=1}
    Component.onCompleted:{initialized=true;updatePhase()}
    NumberAnimation {id:pendingClock;target:flow;property:"clock";from:0;to:1;duration:Math.max(1,SwirlMotion.activityCycleDuration/SwirlMotion.flowSpeed);loops:Animation.Infinite;running:flow.pending && flow.animate}
    NumberAnimation {id:successClock;target:flow;property:"sweep";from:0;to:1;duration:SwirlMotion.successDuration;easing.type:Easing.OutCubic}
    Rectangle {
        id: glassTrack
        anchors.verticalCenter: parent.verticalCenter
        anchors.right: parent.right
        width: Math.min(parent.width, Theme.dp(34))
        height: Math.min(parent.height, Theme.dp(16))
        radius: height / 2
        visible: !flow.proxyWing || flow.progress > 0 || flow.phase !== "idle"
        color: flow.phase === "failed" ? Theme.dangerSurface
            : (flow.phase === "succeeded" || (flow.proxyWing && flow.progress > 0.5)) ? Theme.successSurface
            : Theme.withAlpha(Theme.buttonBase, Theme.dark ? 0.72 : 0.88)
        border.width: Theme.increaseContrast ? Theme.borderWidth : 1 / Screen.devicePixelRatio
        border.color: Theme.increaseContrast ? Theme.text
            : Theme.withAlpha(Theme.dark ? "#FFFFFF" : "#000000", Theme.dark ? 0.14 : 0.08)
        Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.statusDuration } }
        Rectangle {
            readonly property real travel: flow.pending ? 0.5 - 0.5 * Math.cos(flow.clock * Math.PI * 2)
                : (flow.phase === "succeeded" || (flow.proxyWing && flow.progress > 0.5)) ? flow.sweep : 0
            readonly property real swell: flow.pending && !SwirlMotion.reduced ? Math.sin(travel * Math.PI) : 0
            width: (parent.height - Theme.dp(6)) * (1 + 0.32 * swell)
            height: parent.height - Theme.dp(6)
            y: Theme.dp(3)
            x: Theme.dp(3) + Math.max(0, parent.width - width - Theme.dp(6)) * travel
            radius: height / 2
            color: flow.phase === "failed" ? Theme.red
                : (flow.phase === "succeeded" || (flow.proxyWing && flow.progress > 0.5)) ? Theme.statusGreen
                : flow.pending ? Theme.accent : Theme.withAlpha(Theme.muted, 0.55)
            border.width: 1 / Screen.devicePixelRatio
            border.color: Theme.withAlpha("#FFFFFF", Theme.dark ? 0.28 : 0.65)
            Behavior on color { enabled: !SwirlMotion.reduced; ColorAnimation { duration: SwirlMotion.statusDuration } }
        }
    }
}
