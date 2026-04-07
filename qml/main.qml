import QtQuick 2.15
import QtQuick.Window 2.15
import QtQuick.Controls 2.5
import "applicationWindow"
import Managers.Video 1.0   // ScreenshotManager singleton

ApplicationWindow {
    id: window
    visible: true
    width: 1920
    height: 1200
    title: qsTr("SA10H-48G-V04")
    flags: Qt.FramelessWindowHint

    readonly property int displayWidth   : 1920
    readonly property int displayHeight  : 1080
    readonly property int bottomBarHeight: 120

    // ========== View State ==========
    QtObject {
        id: appState
        readonly property int videoOnly     : 0
        readonly property int sidePanelOpen : 1
    }

    property int  viewState          : appState.videoOnly
    property bool signalDetailVisible: false

    readonly property bool sidePanelVisible: viewState === appState.sidePanelOpen

    function openSidePanel()      { viewState = appState.sidePanelOpen }
    function closeSidePanel()     { viewState = appState.videoOnly }
    function toggleSignalDetail() { signalDetailVisible = !signalDetailVisible }
    function closeSignalDetail()  { signalDetailVisible = false }
    function returnHome()         { viewState = appState.videoOnly }

    // ========== Notification ==========
    function showNotification(message, type, duration) {
        if (!message || message.toString().trim() === "") return
        var component = Qt.createComponent("applicationWindow/Toast.qml")
        if (component.status === Component.Ready) {
            var toast = component.createObject(notificationContainer, {
                "message" : message,
                "type"    : type    || "info",
                "duration": duration || 2000
            })
            if (toast) toast.dismissed.connect(function() { toast.destroy() })
        }
    }

    // ========== Layout ==========
    Rectangle {
        anchors.fill: parent
        color: "#1a1a1a"

        // 主显示区 1920×1080
        Item {
            id: mainDisplayArea
            width: window.displayWidth
            height: window.displayHeight
            anchors.top: parent.top
            anchors.left: parent.left

            VideoDisplay {
                anchors.fill: parent
                z: 1
            }

            SidePanel {
                id: sidePanel
                width: window.displayWidth
                height: window.displayHeight
                anchors.top: parent.top
                x: sidePanelVisible ? 0 : parent.width
                z: 3
                Behavior on x { NumberAnimation { duration: 300; easing.type: Easing.InOutQuad } }
            }
        }

        // 底边栏 1920×120
        Bottom {
            width: window.displayWidth
            height: window.bottomBarHeight
            anchors.bottom: parent.bottom
            z: 10

            onSignalDetailRequested: toggleSignalDetail()
            onToastRequested       : showNotification("Hello Toast!", "info", 2000)
            onHomeRequested        : returnHome()
            onSidePanelRequested   : sidePanelVisible ? closeSidePanel() : openSidePanel()
            onNextFormatRequested  : {
                ScreenshotManager.nextFormat()
                showNotification(ScreenshotManager.currentFormatLabel, "info", 3000)
            }
        }

        // SignalDetail 弹窗
        SignalDetail {
            width  : window.displayWidth  * 0.6
            height : window.displayHeight * 0.6
            anchors.centerIn: parent
            visible: signalDetailVisible
            z: 100
        }

        // 弹窗遮罩
        MouseArea {
            anchors.fill: parent
            enabled: signalDetailVisible
            z: 99
            onClicked: closeSignalDetail()
        }

        // 通知容器
        Column {
            id: notificationContainer
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 20
            spacing: 10
            z: 200
        }
    }
}