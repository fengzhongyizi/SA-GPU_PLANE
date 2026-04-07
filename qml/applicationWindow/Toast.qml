import QtQuick 2.15

Rectangle {
    id: root
    width : 400
    height: 80
    radius: 8

    property string message : ""
    property string type    : "info"
    property int    duration: 2000

    signal dismissed()

    color: {
        switch (type) {
            case "success": return "#4caf50"
            case "error"  : return "#f44336"
            case "warning": return "#ff9800"
            default       : return "#2196f3"
        }
    }
    opacity: 0.95

    Text {
        anchors.centerIn   : parent
        width              : parent.width - 30
        text               : root.message
        font.pixelSize     : 18
        color              : "white"
        wrapMode           : Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
    }

    NumberAnimation on opacity { from: 0; to: 0.95; duration: 200; running: true }

    Timer {
        interval : root.duration
        running  : true
        onTriggered: hideAnim.start()
    }

    NumberAnimation {
        id      : hideAnim
        target  : root
        property: "opacity"
        from: 0.95; to: 0; duration: 200
        onStopped: root.dismissed()
    }

    MouseArea {
        anchors.fill: parent
        onClicked   : hideAnim.start()
    }
}