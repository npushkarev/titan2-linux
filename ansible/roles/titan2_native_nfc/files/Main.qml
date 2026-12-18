// SPDX-License-Identifier: GPL-2.0-or-later
// Titan 2 NFC Tag Reader app for Lomiri.
import QtQuick 2.12
import Lomiri.Components 1.3

MainView {
    id: root
    applicationName: "titan2-nfc"
    width: units.gu(46)
    height: units.gu(72)

    Page {
        anchors.fill: parent
        header: PageHeader { id: head; title: "NFC-сканер" }

        Flickable {
            anchors { top: head.bottom; left: parent.left; right: parent.right; bottom: parent.bottom }
            contentWidth: width
            contentHeight: col.height + units.gu(4)
            clip: true

            Column {
                id: col
                anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(2) }
                spacing: units.gu(2)

                Label {
                    width: parent.width
                    text: nfc.statusText
                    textSize: Label.Large
                    font.bold: true
                }

                ActivityIndicator {
                    anchors.horizontalCenter: parent.horizontalCenter
                    running: nfc.busy
                    visible: nfc.busy
                }

                Button {
                    width: parent.width
                    height: units.gu(6.5)
                    enabled: !nfc.busy
                    color: theme.palette.normal.positive
                    text: "Сканировать метку (15 с)"
                    onClicked: nfc.scanTag()
                }

                Row {
                    width: parent.width
                    spacing: units.gu(1.2)
                    Button {
                        width: (parent.width - units.gu(1.2)) / 2
                        height: units.gu(5.5)
                        enabled: !nfc.busy
                        text: "Только типы (summary)"
                        onClicked: nfc.scanSummary()
                    }
                    Button {
                        width: (parent.width - units.gu(1.2)) / 2
                        height: units.gu(5.5)
                        enabled: !nfc.busy
                        text: "Проверить чип"
                        onClicked: nfc.checkInfo()
                    }
                }

                Rectangle {
                    width: parent.width
                    height: Math.max(units.gu(20), outLabel.height + units.gu(3))
                    radius: units.gu(1)
                    color: theme.palette.normal.foreground
                    Label {
                        id: outLabel
                        anchors { top: parent.top; left: parent.left; right: parent.right; margins: units.gu(1.5) }
                        wrapMode: Text.WordWrap
                        text: nfc.outputText
                        font.family: "monospace"
                        textSize: Label.Small
                    }
                }
            }
        }
    }
}
