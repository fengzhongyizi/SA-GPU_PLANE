import QtQuick 2.12
import QtQuick.Controls 2.5
import "."              // 使 BottomButton 类型可见（来自同目录 qmldir）

Rectangle {
    id: root
    color: "#2d3336"
    border.color: "#78d6ee"
    border.width: 3

    signal signalDetailRequested()
    signal toastRequested()
    signal homeRequested()
    signal sidePanelRequested()
    signal nextFormatRequested()

    Row {
        anchors.centerIn: parent
        spacing: 20

        // SIG
        BottomButton {
            label    : "SIG"
            btnColor : "#4A90E2"
            onTapped : root.signalDetailRequested()
        }
        // TOAST
        BottomButton {
            label    : "TOAST"
            btnColor : "#ff9800"
            onTapped : root.toastRequested()
        }
        // HOME
        BottomButton {
            label    : "Home"
            btnColor : "#4CAF50"
            onTapped : root.homeRequested()
        }
        // SIDE
        BottomButton {
            label    : "Side"
            btnColor : "#9C27B0"
            onTapped : root.sidePanelRequested()
        }
        // NEXT FORMAT
        BottomButton {
            label    : "NEXT\nFMT"
            btnColor : "#00BCD4"
            onTapped : root.nextFormatRequested()
        }
    }
}
