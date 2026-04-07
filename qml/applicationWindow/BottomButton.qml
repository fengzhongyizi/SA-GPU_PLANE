import QtQuick 2.12

Rectangle {
    width : 130
    height: 90
    radius: 12
    border.color: "#666666"
    border.width: 2

    property string label   : ""
    property color  btnColor: "#4A90E2"
    signal tapped()

    color: area.pressed ? btnColor : "#333333"
    Behavior on color { ColorAnimation { duration: 150 } }
    scale: area.pressed ? 0.95 : 1.0
    Behavior on scale { NumberAnimation { duration: 100 } }

    Text {
        anchors.centerIn: parent
        text            : parent.label
        font.pixelSize  : 24
        font.bold       : true
        color           : "white"
        horizontalAlignment: Text.AlignHCenter
    }

    MouseArea {
        id      : area
        anchors.fill: parent
        onClicked: parent.tapped()
    }
}
