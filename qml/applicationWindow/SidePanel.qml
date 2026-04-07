import QtQuick 2.15

Rectangle {
    id  : root
    color: "#3a4a5a"

    property int currentPage: 0

    Column {
        anchors.fill: parent

        // 页签切换
        Row {
            width : parent.width
            height: 60

            Repeater {
                model: ["页面 A", "页面 B"]

                Rectangle {
                    width : root.width / 2
                    height: 60
                    color : root.currentPage === index ? "#5a8aaa" : "#2a3a4a"

                    Text {
                        anchors.centerIn: parent
                        text           : modelData
                        font.pixelSize : 20
                        color          : root.currentPage === index ? "white" : "#888888"
                    }

                    Rectangle {
                        anchors.bottom: parent.bottom
                        width : parent.width
                        height: 3
                        color : root.currentPage === index ? "#88ccff" : "transparent"
                    }

                    MouseArea {
                        anchors.fill: parent
                        onClicked   : root.currentPage = index
                    }
                }
            }
        }

        // 内容占位区
        Rectangle {
            width : parent.width
            height: parent.height - 60
            color : "#2a3a4a"

            Text {
                anchors.centerIn: parent
                text           : root.currentPage === 0 ? "页面 A 内容区" : "页面 B 内容区"
                font.pixelSize : 32
                color          : "#88ccff"
            }
        }
    }
}