import QtQuick 2.15

Rectangle {
    id: root
    color       : "#2a2a2a"
    radius      : 15
    border.color: "#78d6ee"
    border.width: 3

    Text {
        anchors.centerIn: parent
        text           : "Signal Information"
        font.pixelSize : 36
        font.bold      : true
        color          : "#78d6ee"
    }
}